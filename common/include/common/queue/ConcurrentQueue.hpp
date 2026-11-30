#pragma once

#include <cstddef>
#include <moodycamel/blockingconcurrentqueue.h>
#include <moodycamel/concurrentqueue.h>

namespace Common::Queue {

/**
 * @brief Proxy-tuned traits for `moodycamel::ConcurrentQueue` and `BlockingConcurrentQueue`.
 *
 * - `BLOCK_SIZE = 64`: Matches Proxy's 64-frame ingress batch size so an entire batch fits inside
 *   a single contiguous internal block and uses moodycamel's O(1) atomic block-empty counter.
 * - `EXPLICIT_INITIAL_INDEX_SIZE = 128`: Pre-sizes the explicit-producer block index for up to
 *   8,192 queued elements per producer without resizing.
 * - `RECYCLE_ALLOCATED_BLOCKS = true`: Recycles any burst-allocated blocks into moodycamel's
 *   internal freelist rather than returning them to the system allocator.
 */
struct QueueTraits : moodycamel::ConcurrentQueueDefaultTraits {
    static constexpr std::size_t BLOCK_SIZE = 64;
    static constexpr std::size_t EXPLICIT_INITIAL_INDEX_SIZE = 128;
    static constexpr std::size_t IMPLICIT_INITIAL_INDEX_SIZE = 64;
    static constexpr bool RECYCLE_ALLOCATED_BLOCKS = true;
};

/**
 * @brief Lock-free multi-producer multi-consumer queue tuned for Proxy's batch sizes.
 */
template <typename T, typename Traits = QueueTraits>
using ConcurrentQueue = moodycamel::ConcurrentQueue<T, Traits>;

/**
 * @brief Blocking (lightweight-semaphore) lock-free MPMC queue tuned for Proxy's batch sizes.
 */
template <typename T, typename Traits = QueueTraits>
using BlockingConcurrentQueue = moodycamel::BlockingConcurrentQueue<T, Traits>;

using ProducerToken = moodycamel::ProducerToken;
using ConsumerToken = moodycamel::ConsumerToken;

} // namespace Common::Queue
