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
#ifndef NUCLEAR_THREADING_SCHEDULER_QUEUE_MPSC_QUEUE_HPP
#define NUCLEAR_THREADING_SCHEDULER_QUEUE_MPSC_QUEUE_HPP

#include <cstddef>
#include <cstdint>
#include <thread>
#include <type_traits>
#include <utility>

#include "Queue.hpp"
#include "detail/BlockList.hpp"

namespace NUClear {
namespace threading {
    namespace scheduler {
        namespace queue {

            /**
             * Lock-free multi-producer single-consumer unbounded FIFO queue.
             *
             * The producer side is shared with the MPMC TaskQueue. The consumer side is simpler because there is by
             * contract only ever one consumer thread: its position is held in plain variables, no CAS is needed to
             * claim a slot, and a block can be reused as soon as the consumer has moved on from it.
             *
             * Blocks are reused rather than freed, see detail::BlockList.
             *
             * Use this in pools that are declared with `concurrency = 1` (e.g. MainThread,
             * the TraceController pool, or any user pool with a single worker thread).
             *
             * @tparam T the element type stored in the queue
             */
            template <typename T>
            class MPSCQueue : public Queue<T> {
                static_assert(std::is_move_constructible<T>::value, "MPSCQueue requires move constructible T");

            public:
                /// Number of slots in each fixed-size block.
                static constexpr std::size_t BLOCK_SIZE = detail::BlockList<T>::BLOCK_SIZE;

                MPSCQueue() : head(blocks.last()), head_block(blocks.find(head)) {}

                MPSCQueue(const MPSCQueue&)            = delete;
                MPSCQueue& operator=(const MPSCQueue&) = delete;
                MPSCQueue(MPSCQueue&&)                 = delete;
                MPSCQueue& operator=(MPSCQueue&&)      = delete;
                ~MPSCQueue() override                  = default;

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
                 * Must only be called from the single consumer thread.
                 *
                 * @param out receives the dequeued value when this returns true
                 *
                 * @return true if `out` was populated; false if the queue was empty
                 */
                bool try_dequeue(T& out) override {
                    while (true) {
                        // Until the block is opened `write` is still from the previous time it was used
                        const Tagged write        = head_block->write.load(std::memory_order_acquire);
                        const bool opened         = List::generation_of(write) == List::generation_of(head);
                        const std::size_t written = opened ? List::value_of(write) : 0;

                        // Only leave a block once every one of its slots has been read. `read` is our own count,
                        // so unlike `written` it cannot be out of date by the time we look at `next`.
                        if (read < BLOCK_SIZE) {
                            if (read >= written) {
                                return false;
                            }
                            List::take(head_block->slots[read], out);
                            ++read;
                            return true;
                        }

                        const Tagged next = head_block->next.load(std::memory_order_acquire);
                        if (List::is_unlinked(next)) {
                            // If a producer has already overflowed past BLOCK_SIZE we know they're
                            // mid-way through linking the next block; wait briefly for it to appear.
                            if (written <= BLOCK_SIZE) {
                                return false;
                            }
                            std::this_thread::yield();
                        }
                        else {
                            Block* finished = head_block;
                            blocks.advance_tail(head, next);
                            head       = next;
                            head_block = blocks.find(next);
                            read       = 0;
                            blocks.recycle(finished);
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

                /// The blocks and the producer side of the queue.
                List blocks;
                /// Reference to the block being read. Non-atomic because only the consumer uses it, as for the rest.
                Tagged head;
                /// The block that `head` refers to.
                Block* head_block;
                /// Number of slots read from the block.
                std::size_t read{0};
            };

            template <typename T>
            constexpr std::size_t MPSCQueue<T>::BLOCK_SIZE;

        }  // namespace queue
    }  // namespace scheduler
}  // namespace threading
}  // namespace NUClear

#endif  // NUCLEAR_THREADING_SCHEDULER_QUEUE_MPSC_QUEUE_HPP
