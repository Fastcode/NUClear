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
#ifndef NUCLEAR_THREADING_SCHEDULER_QUEUE_TASK_QUEUE_HPP
#define NUCLEAR_THREADING_SCHEDULER_QUEUE_TASK_QUEUE_HPP

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <utility>

#include "Queue.hpp"
#include "detail/BlockList.hpp"

namespace NUClear {
namespace threading {
    namespace scheduler {
        namespace queue {

            /**
             * Lock-free multi-producer multi-consumer unbounded FIFO queue.
             *
             * Storage is organised in fixed-size blocks linked in a list. Once every item has been moved out of a block
             * it is reused rather than freed, see detail::BlockList. Per-producer FIFO is preserved; cross-producer
             * ordering is not guaranteed.
             *
             * Progress guarantees:
             * - Wait-free: slot claim via write.fetch_add and enqueue/dequeue on a non-overflow block
             *   once the slot is committed.
             * - Lock-free but not wait-free: block linking, tail/head CAS, taking blocks from and returning them to
             *   the free list, and MPMC read-index CAS.
             * - Brief spinning: consumer may win read before producer sets committed.
             * End-to-end wait-freedom is not achievable without bounded preallocation or a different
             * slot protocol; block allocation via operator new is not wait-free. It only happens when the backlog grows
             * beyond the largest the queue has held before.
             *
             * @tparam T the element type stored in the queue
             */
            template <typename T>
            class TaskQueue : public Queue<T> {
                static_assert(std::is_move_constructible<T>::value, "TaskQueue requires move constructible T");

            public:
                /// Number of slots in each fixed-size block.
                static constexpr std::size_t BLOCK_SIZE = detail::BlockList<T>::BLOCK_SIZE;

                TaskQueue() : head(blocks.last()) {}

                TaskQueue(const TaskQueue&)            = delete;
                TaskQueue& operator=(const TaskQueue&) = delete;
                TaskQueue(TaskQueue&&)                 = delete;
                TaskQueue& operator=(TaskQueue&&)      = delete;
                ~TaskQueue() override                  = default;

                /**
                 * Enqueue a copy of an item.
                 *
                 * @param item the value to copy into the queue
                 */
                void enqueue(const T& item) {
                    T copy(item);
                    enqueue(std::move(copy));
                }

                /**
                 * Enqueue an item, moving it into place.
                 *
                 * Safe to call concurrently from any number of producer threads.
                 *
                 * @param item the value to move into the queue
                 */
                void enqueue(T&& item) override {
                    blocks.enqueue(std::move(item));
                }

                /**
                 * Try to dequeue one item without blocking.
                 *
                 * Safe to call concurrently from any number of consumer threads.
                 *
                 * @param out receives the dequeued value when this returns true
                 *
                 * @return true if `out` was populated; false if the queue was empty
                 */
                bool try_dequeue(T& out) override {
                    while (true) {
                        Tagged current                 = head.load(std::memory_order_acquire);
                        const std::uint32_t generation = List::generation_of(current);
                        Block* block                   = blocks.find(current);

                        Tagged read = block->read.load(std::memory_order_acquire);
                        if (List::generation_of(read) != generation) {
                            // The block has been reused, so `head` has moved on
                            continue;
                        }

                        // Only leave a block once every one of its slots has been claimed. `read` never goes down
                        // within a generation, so it cannot be out of date by the time we look at `next`.
                        if (List::value_of(read) < BLOCK_SIZE) {
                            if (!has_unclaimed(block, read)) {
                                return false;
                            }

                            // This fails if the block has been reused, so on success it stays ours until we finish with
                            // it
                            if (block->read.compare_exchange_weak(read,
                                                                  read + 1,
                                                                  std::memory_order_acq_rel,
                                                                  std::memory_order_relaxed)) {
                                List::take(block->slots[List::value_of(read)], out);
                                finish(block);
                                return true;
                            }
                        }
                        else {
                            const Tagged next = block->next.load(std::memory_order_acquire);
                            if (next == List::unlinked(generation)) {
                                // If the next block isn't linked yet, no enqueue into it can have finished.
                                return false;
                            }

                            // If the block has been reused `next` may be wrong, but then neither of these will succeed
                            if (!List::is_unlinked(next)) {
                                blocks.advance_tail(current, next);
                                if (head.compare_exchange_strong(current,
                                                                 next,
                                                                 std::memory_order_acq_rel,
                                                                 std::memory_order_relaxed)) {
                                    finish(block);
                                }
                            }
                        }
                    }
                }

                /**
                 * Returns whether the queue currently holds no dequeueable items.
                 *
                 * @return true if no unclaimed items remain in the queue
                 */
                bool empty() const {
                    while (true) {
                        const Tagged current           = head.load(std::memory_order_acquire);
                        const std::uint32_t generation = List::generation_of(current);
                        const Block* block             = blocks.find(current);

                        const Tagged read = block->read.load(std::memory_order_acquire);
                        const Tagged next = block->next.load(std::memory_order_acquire);
                        if (List::generation_of(read) == generation) {
                            if (List::value_of(read) < BLOCK_SIZE) {
                                return !has_unclaimed(block, read);
                            }
                            if (next == List::unlinked(generation)) {
                                return true;
                            }
                            // Every slot here is claimed, and nobody has moved `head` on yet. The next block can't have
                            // been finished before that happens, so if `head` is unchanged what we see there is
                            // current.
                            const Block* following = blocks.find(next);
                            const bool unclaimed   = has_unclaimed(following, List::tag(List::generation_of(next), 0));
                            if (head.load(std::memory_order_acquire) == current) {
                                return !unclaimed;
                            }
                        }
                    }
                }

                /**
                 * Get how many blocks the queue has allocated. This only grows when the backlog reaches a new peak.
                 *
                 * @return the number of blocks, in use or waiting to be reused
                 */
                std::size_t allocated_blocks() const {
                    return blocks.allocated_blocks();
                }

            private:
                using List   = detail::BlockList<T>;
                using Block  = typename List::Block;
                using Tagged = typename List::Tagged;

                /**
                 * Check if producers have claimed more slots in a block than consumers have.
                 *
                 * @param block the block to check
                 * @param read  a value of the block's `read`
                 *
                 * @return true if there are slots to claim, false if there aren't or the block isn't open yet
                 */
                static bool has_unclaimed(const Block* block, const Tagged& read) {
                    // Tagged words from a later generation are always larger, and those from an earlier one always
                    // smaller. If the block has been reused this returns true, and claiming the slot will fail.
                    return block->write.load(std::memory_order_acquire) > read;
                }

                /**
                 * Record that this thread is finished with a block, and recycle it if it was the last.
                 *
                 * One is counted for each slot, and one for moving `head` past the block.
                 *
                 * @param block the block that is finished with
                 */
                void finish(Block* block) {
                    if (block->finished.fetch_add(1, std::memory_order_acq_rel) == BLOCK_SIZE) {
                        blocks.recycle(block);
                    }
                }

                /// The blocks and the producer side of the queue.
                List blocks;
                /// The block that consumers are reading from.
                std::atomic<Tagged> head;
            };

            template <typename T>
            constexpr std::size_t TaskQueue<T>::BLOCK_SIZE;

        }  // namespace queue
    }  // namespace scheduler
}  // namespace threading
}  // namespace NUClear

#endif  // NUCLEAR_THREADING_SCHEDULER_QUEUE_TASK_QUEUE_HPP
