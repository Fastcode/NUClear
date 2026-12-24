/*
 * MIT License
 *
 * Copyright (c) 2026 NUClear Contributors
 *
 * This file is part of the NUClear codebase.
 * See https://github.com/Fastcode/NUClear for further info.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated
 * documentation files (the "Software"), to deal in the Software without restriction, including without limitation the
 * rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and to
 * permit persons to whom the Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE
 * WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR
 * COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
 * OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */
#ifndef NUCLEAR_THREADING_SCHEDULER_QUEUE_DETAIL_BLOCK_LIST_HPP
#define NUCLEAR_THREADING_SCHEDULER_QUEUE_DETAIL_BLOCK_LIST_HPP

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <thread>
#include <utility>

#ifdef _MSC_VER
    #include <intrin.h>
#endif

namespace NUClear {
namespace threading {
    namespace scheduler {
        namespace queue {
            namespace detail {

                /**
                 * The linked list of fixed-size blocks shared by the MPSC and MPMC queues.
                 *
                 * This owns the blocks, the producer side of the queue, and the reuse of finished blocks. The queues
                 * add their own consumer side on top.
                 *
                 * Finished blocks go on a free list and are reused before anything new is allocated. They are never
                 * given back to the allocator while the queue is alive, so once a queue has seen its largest backlog it
                 * does not allocate again, and a burst never pays for memory an earlier burst already obtained.
                 *
                 * Reusing a block is only safe if a thread that still refers to its previous use cannot mistake the new
                 * use for the old one. Each use of a block is therefore a new "generation":
                 *
                 * - Blocks are referred to by a tagged word holding the block's id and the generation meant. A tagged
                 * word is never repeated, so a compare exchange on one fails if the block has been reused in between.
                 * - `write`, `read` and an unlinked `next` hold the generation they belong to, so a thread can tell
                 * when the block it is looking at has moved on.
                 * - A block only opens for writing once it is linked into the list. A producer with an old reference
                 *   can only ever claim a slot in a block that consumers will reach.
                 * - Blocks are never freed while the queue is alive, so an old reference always points at a valid
                 * block.
                 *
                 * @tparam T the element type stored in the queue
                 */
                template <typename T>
                class BlockList {
                public:
                    /// Number of slots in each fixed-size block.
                    static constexpr std::size_t BLOCK_SIZE = 64;

                    /// A generation in the high 32 bits, and a count or block id in the low 32 bits.
                    using Tagged = std::uint64_t;

                    /// Keeps data written by different threads on different cache lines. This is 128 bytes as Apple
                    /// silicon has lines that long, and x86 fetches lines in pairs.
                    using Padding = std::array<unsigned char, 128>;

                    struct Slot {
                        std::atomic<bool> committed{false};
                        /// Raw aligned storage for the T payload, constructed in place on enqueue.
                        alignas(T) std::array<unsigned char, sizeof(T)> storage{};
                    };

                    struct Block {
                        std::array<Slot, BLOCK_SIZE> slots{};
                        Padding before_write{};
                        /// Number of slots claimed by producers. At least BLOCK_SIZE whenever the block is not open.
                        std::atomic<Tagged> write{BLOCK_SIZE};
                        Padding before_read{};
                        /// Number of slots claimed by consumers. Unused by MPSCQueue, which keeps its own count.
                        std::atomic<Tagged> read{0};
                        Padding before_finished{};
                        /// Number of consumers finished with the block. Unused by MPSCQueue.
                        std::atomic<std::size_t> finished{0};
                        Padding before_next{};
                        /// The block after this one, or this block's generation and NO_BLOCK if there isn't one yet.
                        std::atomic<Tagged> next{NO_BLOCK};
                        /// Id of the block below this one on the free list.
                        std::atomic<std::uint32_t> next_free{NO_BLOCK};
                        /// Position in the directory.
                        std::uint32_t id{0};
                        /// The current generation. Only touched by the thread preparing the block for use.
                        std::uint32_t generation{0};
                    };

                    BlockList() {
                        Block* initial = allocate_block();
                        prepare(initial);
                        open(initial, initial->generation);
                        tail.store(reference(initial), std::memory_order_relaxed);
                    }

                    BlockList(const BlockList&)            = delete;
                    BlockList& operator=(const BlockList&) = delete;
                    BlockList(BlockList&&)                 = delete;
                    BlockList& operator=(BlockList&&)      = delete;

                    ~BlockList() {
                        // Nothing else is using the queue now, so a committed slot is one that was never dequeued
                        const std::uint32_t count = block_count.load(std::memory_order_relaxed);
                        for (std::uint32_t id = 0; id < count; ++id) {
                            const std::unique_ptr<Block> block(find(id));
                            for (auto& slot : block->slots) {
                                if (slot.committed.load(std::memory_order_relaxed)) {
                                    destroy(slot);
                                }
                            }
                        }
                        for (auto& segment : directory) {
                            const Segment entries(segment.load(std::memory_order_relaxed));
                        }
                    }

                    /// @return the generation held in a tagged word
                    static std::uint32_t generation_of(const Tagged& word) {
                        return static_cast<std::uint32_t>(word >> 32);
                    }

                    /// @return the count or block id held in a tagged word
                    static std::uint32_t value_of(const Tagged& word) {
                        return static_cast<std::uint32_t>(word);
                    }

                    /// @return a tagged word made from a generation and a count or block id
                    static Tagged tag(const std::uint32_t& generation, const std::uint32_t& value) {
                        return (static_cast<Tagged>(generation) << 32) | value;
                    }

                    /// @return true if a block's `next` says that no block has been linked after it
                    static bool is_unlinked(const Tagged& next) {
                        return value_of(next) == NO_BLOCK;
                    }

                    /// @return the `next` of a block in the given generation when no block has been linked after it
                    static Tagged unlinked(const std::uint32_t& generation) {
                        return tag(generation, NO_BLOCK);
                    }

                    /**
                     * Find the block that a reference is to.
                     *
                     * @param reference the reference, only its id is used
                     *
                     * @return the block, which may since have been reused for a later generation
                     */
                    Block* find(const Tagged& reference) const {
                        const std::uint32_t position = value_of(reference) + FIRST_SEGMENT_SIZE;
                        const std::uint32_t top_bit  = highest_bit(position);
                        const DirectoryEntry* segment =
                            directory[top_bit - FIRST_SEGMENT_BITS].load(std::memory_order_acquire);
                        return segment[position - (static_cast<std::uint32_t>(1) << top_bit)].load(
                            std::memory_order_acquire);
                    }

                    /// @return the number of blocks that have been allocated, which are all kept until the list is
                    /// destroyed
                    std::size_t allocated_blocks() const {
                        return block_count.load(std::memory_order_relaxed);
                    }

                    /// @return a reference to the block at the end of the list
                    Tagged last() const {
                        return tail.load(std::memory_order_acquire);
                    }

                    /**
                     * Add an item to the end of the list. Safe to call from any number of threads.
                     *
                     * @param item the value to move into the list
                     */
                    void enqueue(T&& item) {
                        while (true) {
                            const Tagged current           = tail.load(std::memory_order_acquire);
                            const std::uint32_t generation = generation_of(current);
                            Block* block                   = find(current);

                            const Tagged claim = block->write.fetch_add(1, std::memory_order_relaxed);

                            // The slot is ours whichever generation it is from, as only linked blocks are open
                            if (value_of(claim) < BLOCK_SIZE) {
                                if (generation_of(claim) != generation) {
                                    // `block` was reused since we loaded `tail`. This synchronises with it being
                                    // opened, so that the previous use's last accesses to the slot are visible to us.
                                    static_cast<void>(block->write.load(std::memory_order_acquire));
                                }
                                Slot& slot = block->slots[value_of(claim)];
                                new (slot.storage.data()) T(std::move(item));
                                slot.committed.store(true, std::memory_order_release);
                                return;
                            }

                            if (generation_of(claim) != generation) {
                                // Either the block was linked but not opened yet, or it has been reused and `tail`
                                // moved on
                                open(block, generation);
                                continue;
                            }

                            const Tagged next = link_next(block, generation);
                            if (!is_unlinked(next)) {
                                advance_tail(current, next);
                            }
                        }
                    }

                    /**
                     * Move the tail on from a block, if it is still there.
                     *
                     * Must be called before a block is recycled, so that the tail never refers to a block that isn't in
                     * use.
                     *
                     * @param current the reference to move on from
                     * @param next    the reference to the block after it
                     */
                    void advance_tail(Tagged current, const Tagged& next) {
                        tail.compare_exchange_strong(current,
                                                     next,
                                                     std::memory_order_acq_rel,
                                                     std::memory_order_relaxed);
                    }

                    /**
                     * Make a finished block available for reuse.
                     *
                     * Both ends of the list must have moved past the block, and every item must have been moved out of
                     * it.
                     *
                     * @param block the block to reuse
                     */
                    void recycle(Block* block) {
                        Tagged top    = free_blocks.load(std::memory_order_relaxed);
                        bool recycled = false;
                        while (!recycled) {
                            block->next_free.store(value_of(top), std::memory_order_relaxed);
                            recycled = free_blocks.compare_exchange_weak(top,
                                                                         tag(generation_of(top) + 1, block->id),
                                                                         std::memory_order_release,
                                                                         std::memory_order_relaxed);
                        }
                    }

                    /**
                     * Move the item out of a claimed slot, waiting for its producer to finish writing it if needed.
                     *
                     * @param slot the slot to take from
                     * @param out  receives the item
                     */
                    static void take(Slot& slot, T& out) {
                        while (!slot.committed.load(std::memory_order_acquire)) {
                            std::this_thread::yield();
                        }
                        out = std::move(*payload(slot));
                        destroy(slot);
                    }

                private:
                    using DirectoryEntry = std::atomic<Block*>;
                    /// Owns a segment of the directory, whose size is only known at runtime.
                    using Segment = std::unique_ptr<DirectoryEntry[]>;  // NOLINT(*-avoid-c-arrays)

                    /// Marks the absence of a block where there would be a block id.
                    static constexpr std::uint32_t NO_BLOCK = 0xFFFFFFFF;
                    /// The first segment of the directory has 2^FIRST_SEGMENT_BITS entries, and each one after has
                    /// double.
                    static constexpr std::uint32_t FIRST_SEGMENT_BITS = 3;
                    static constexpr std::uint32_t FIRST_SEGMENT_SIZE = static_cast<std::uint32_t>(1)
                                                                        << FIRST_SEGMENT_BITS;

                    static T* payload(Slot& slot) {
                        return reinterpret_cast<T*>(slot.storage.data());
                    }

                    static void destroy(Slot& slot) {
                        payload(slot)->~T();
                        slot.committed.store(false, std::memory_order_relaxed);
                    }

                    static Tagged reference(const Block* block) {
                        return tag(block->generation, block->id);
                    }

                    static std::uint32_t highest_bit(const std::uint32_t& value) {
#ifdef _MSC_VER
                        unsigned long index = 0;  // NOLINT(google-runtime-int)
                        _BitScanReverse(&index, value);
                        return static_cast<std::uint32_t>(index);
#else
                        return 31U - static_cast<std::uint32_t>(__builtin_clz(value));
#endif
                    }

                    /**
                     * Start a new generation of a block that this thread has exclusive use of.
                     *
                     * This leaves `write` alone, so the block stays closed to producers with an old reference to it. It
                     * is opened after it is linked.
                     *
                     * @param block the block to prepare
                     */
                    static void prepare(Block* block) {
                        const std::uint32_t generation = ++block->generation;
                        block->finished.store(0, std::memory_order_relaxed);
                        block->read.store(tag(generation, 0), std::memory_order_relaxed);
                        block->next.store(unlinked(generation), std::memory_order_relaxed);
                    }

                    /**
                     * Open a linked block for writing, if nobody else has yet.
                     *
                     * @param block      the block to open
                     * @param generation the generation to open it for, ignored if the block has already reached it
                     */
                    static void open(Block* block, const std::uint32_t& generation) {
                        Tagged write = block->write.load(std::memory_order_relaxed);
                        // Compare by difference so that this still works if the generation wraps around
                        while (static_cast<std::int32_t>(generation - generation_of(write)) > 0) {
                            if (block->write.compare_exchange_weak(write,
                                                                   tag(generation, 0),
                                                                   std::memory_order_acq_rel,
                                                                   std::memory_order_relaxed)) {
                                return;
                            }
                        }
                    }

                    /**
                     * Get the block after a full one, linking a new one if there isn't one yet.
                     *
                     * @param block      the full block
                     * @param generation the generation of the block that was full
                     *
                     * @return a reference to the next block, or an unlinked `next` if the block has since been reused
                     */
                    Tagged link_next(Block* block, const std::uint32_t& generation) {
                        Tagged next = block->next.load(std::memory_order_acquire);
                        if (next != unlinked(generation)) {
                            return next;
                        }

                        Block* candidate = pop_free();
                        if (candidate == nullptr) {
                            candidate = allocate_block();
                        }
                        prepare(candidate);

                        const Tagged linked = reference(candidate);
                        if (block->next.compare_exchange_strong(next,
                                                                linked,
                                                                std::memory_order_acq_rel,
                                                                std::memory_order_acquire)) {
                            open(candidate, generation_of(linked));
                            return linked;
                        }

                        // Another producer linked first, so keep ours for next time
                        recycle(candidate);
                        return next;
                    }

                    /// @return a block from the free list, or nullptr if it is empty
                    Block* pop_free() {
                        Tagged top = free_blocks.load(std::memory_order_acquire);
                        while (value_of(top) != NO_BLOCK) {
                            Block* block = find(top);
                            // If another thread takes this block first `next_free` may be wrong, but then so is `top`
                            const std::uint32_t below = block->next_free.load(std::memory_order_relaxed);
                            if (free_blocks.compare_exchange_weak(top,
                                                                  tag(generation_of(top) + 1, below),
                                                                  std::memory_order_acquire,
                                                                  std::memory_order_acquire)) {
                                return block;
                            }
                        }
                        return nullptr;
                    }

                    /// @return a new block that has been added to the directory
                    Block* allocate_block() {
                        std::unique_ptr<Block> block = std::make_unique<Block>();
                        block->id                    = block_count.fetch_add(1, std::memory_order_relaxed);

                        const std::uint32_t position = block->id + FIRST_SEGMENT_SIZE;
                        const std::uint32_t top_bit  = highest_bit(position);
                        auto& segment                = directory[top_bit - FIRST_SEGMENT_BITS];

                        DirectoryEntry* entries = segment.load(std::memory_order_acquire);
                        if (entries == nullptr) {
                            Segment created(new DirectoryEntry[static_cast<std::size_t>(1) << top_bit]());
                            if (segment.compare_exchange_strong(entries,
                                                                created.get(),
                                                                std::memory_order_acq_rel,
                                                                std::memory_order_acquire)) {
                                entries = created.release();
                            }
                        }

                        Block* result = block.release();
                        entries[position - (static_cast<std::uint32_t>(1) << top_bit)].store(result,
                                                                                             std::memory_order_release);
                        return result;
                    }

                    /// Finds blocks by id. Segments double in size and never move, so lookups need no locking.
                    std::array<std::atomic<DirectoryEntry*>, 32 - FIRST_SEGMENT_BITS> directory{};
                    /// Number of blocks ever allocated.
                    std::atomic<std::uint32_t> block_count{0};
                    Padding before_tail{};
                    /// The block that producers are writing to.
                    std::atomic<Tagged> tail{0};
                    Padding before_free_blocks{};
                    /// Top of the stack of blocks ready for reuse. Its generation counts changes to the stack.
                    std::atomic<Tagged> free_blocks{NO_BLOCK};
                    Padding after_free_blocks{};
                };

                template <typename T>
                constexpr std::size_t BlockList<T>::BLOCK_SIZE;
                template <typename T>
                constexpr std::uint32_t BlockList<T>::NO_BLOCK;
                template <typename T>
                constexpr std::uint32_t BlockList<T>::FIRST_SEGMENT_BITS;
                template <typename T>
                constexpr std::uint32_t BlockList<T>::FIRST_SEGMENT_SIZE;

            }  // namespace detail
        }  // namespace queue
    }  // namespace scheduler
}  // namespace threading
}  // namespace NUClear

#endif  // NUCLEAR_THREADING_SCHEDULER_QUEUE_DETAIL_BLOCK_LIST_HPP
