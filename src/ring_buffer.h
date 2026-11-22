// Copyright 2026 Kevin Ahrendt
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

/// @file ring_buffer.h
/// @brief Single-producer/single-consumer byte ring buffer with a lock-free data path and
/// zero-copy access on both sides

#pragma once

#include "platform/event_flags.h"
#include "platform/memory.h"

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace micro_decoder {

/**
 * @brief Single-producer/single-consumer byte ring buffer that owns its storage
 *
 * Exactly one thread may produce and exactly one may consume. Each side owns one index and
 * only reads the other's, so no lock is taken to move data; the event flags are only touched
 * when one side has to sleep or has to wake the other.
 *
 * Both sides work directly on the storage. The producer asks for a writable region, fills
 * it (for example by handing it to a socket read), and commits what it wrote. The consumer
 * acquires a readable region and releases it once done. A region never crosses the end of
 * the storage, so either side may be handed less than is free or available.
 *
 * Usage:
 * 1. Call create() with the desired size.
 * 2. Producer calls write_acquire()/write_commit(), or write() to copy from its own buffer.
 * 3. Consumer calls receive_acquire()/receive_release().
 *
 * @code
 * RingBuffer rb;
 * rb.create(1024);
 * uint8_t* dest = nullptr;
 * size_t space = 0;
 * rb.write_acquire(&dest, &space, 512, 100);
 * rb.write_commit(fill(dest, space));
 * @endcode
 */
class RingBuffer {
public:
    RingBuffer() = default;
    ~RingBuffer() = default;

    RingBuffer(const RingBuffer&) = delete;
    RingBuffer& operator=(const RingBuffer&) = delete;

    /// @brief Allocates storage and readies the ring buffer for use
    /// @note No reader or writer may be active. Safe to call again to replace the storage.
    /// @param size Number of bytes to allocate for the ring buffer
    /// @return true on success, false if allocation fails
    bool create(size_t size);

    /// @brief Frees the storage
    /// @note Safe to call when nothing is allocated. No reader or writer may be active.
    void release();

    /// @brief Discards any buffered data, keeping the existing storage
    /// Use between playbacks when the storage is reused, or to flush the stream when the
    /// producer is about to restart from a different position.
    /// @note Neither side may be inside a call or hold a view, and the producer must not be
    /// between a write_acquire() and its write_commit(). The threads themselves may stay
    /// alive: reset() may run on either of them, or on a third, as long as each side's
    /// last call before it and first call after it are separated from it by a
    /// synchronizing hand-off such as an event flag. That hand-off is what makes the
    /// rewound state visible to the other thread; reset() does not provide it.
    /// @return true if the ring buffer is ready for use, false if nothing is allocated
    bool reset();

    /// @brief Returns whether the ring buffer is allocated and ready for use
    /// @return true if create() has succeeded and release() has not been called since
    bool allocated() const {
        return this->size_ != 0;
    }

    /// @brief Acquires a writable region of up to max_len contiguous bytes
    /// The returned pointer points directly into ring buffer storage. Nothing is reserved:
    /// the region only becomes visible to the consumer through write_commit(), and
    /// acquiring again without committing returns the same region.
    /// @note Producer thread only. May return early with no space if woken spuriously.
    /// @param[out] data Set to a pointer into ring buffer storage, or nullptr if full
    /// @param[out] acquired_len Number of contiguous bytes writable at *data
    /// @param max_len Maximum number of bytes to acquire
    /// @param timeout_ms How long to wait if the buffer is full, in milliseconds
    void write_acquire(uint8_t** data, size_t* acquired_len, size_t max_len, uint32_t timeout_ms);

    /// @brief Publishes bytes written into the region from the last write_acquire()
    /// @note Producer thread only.
    /// @param len Number of bytes written. Clamped to the acquired length; zero is a no-op.
    void write_commit(size_t len);

    /// @brief Makes the producer's wait for space end early
    /// A write_acquire() that is asleep returns promptly, and if none is, the next one that
    /// would sleep returns at once instead. Either way it returns whatever region exists,
    /// possibly none. This lets another thread get the producer's attention while the
    /// buffer is full, for example to have it act on a request posted elsewhere.
    ///
    /// The request itself is the caller's to deliver: post it first, through an event flag
    /// or a sequentially consistent atomic, then call this. The producer must check for it
    /// every time write_acquire() returns. Posted any more weakly, the producer can look
    /// before the request is visible and not look again until its wait times out.
    /// @note May be called from any thread while the buffer is in use, but must not
    /// overlap create() or release(). If it overlaps reset(), the wake-up may survive the
    /// reset and cut one later wait short; finish it before letting reset() run to avoid
    /// that. A no-op when nothing is allocated.
    void wake_writer();

    /// @brief Copies up to len bytes into the ring buffer
    /// @note Producer thread only.
    /// @param data Pointer to the data to write
    /// @param len Number of bytes to write
    /// @param timeout_ms How long to wait for any free space, in milliseconds
    /// @return Number of bytes written; less than len if the buffer fills up
    size_t write(const uint8_t* data, size_t len, uint32_t timeout_ms);

    /// @brief Acquires a zero-copy view of up to max_len contiguous bytes
    /// @note Consumer thread only. The returned pointer is valid until receive_release().
    /// @note Only one acquisition may be outstanding at a time.
    /// @note May return early with no data if woken spuriously.
    /// @param[out] data Set to a pointer into ring buffer storage, or nullptr if no data
    /// @param[out] acquired_len Number of contiguous bytes available at *data
    /// @param max_len Maximum number of bytes to acquire
    /// @param timeout_ms How long to wait if no data is available, in milliseconds
    void receive_acquire(const uint8_t** data, size_t* acquired_len, size_t max_len,
                         uint32_t timeout_ms);

    /// @brief Releases a previously acquired view, freeing its bytes for the producer
    /// @note Consumer thread only. Must be called once after each successful
    /// receive_acquire(); a call with nothing acquired is a no-op.
    void receive_release();

    /// @brief Returns the number of bytes available to read
    /// @return Number of bytes available to read
    size_t available() const;

private:
    /// @brief Returns the bytes buffered between two index values
    /// @param write_index Producer index
    /// @param read_index Consumer index
    /// @return Number of committed bytes not yet released
    size_t used(size_t write_index, size_t read_index) const {
        return (write_index >= read_index) ? (write_index - read_index)
                                           : (write_index + 2 * this->size_ - read_index);
    }

    /// @brief Maps an index onto its byte offset within the storage
    /// @param index Producer or consumer index
    /// @return Offset into the storage, in [0, size_)
    size_t offset(size_t index) const {
        return (index >= this->size_) ? (index - this->size_) : index;
    }

    /// @brief Advances an index by len bytes
    /// @param index Producer or consumer index
    /// @param len Number of bytes to advance by; at most size_
    /// @return The advanced index, in [0, 2 * size_)
    size_t advance(size_t index, size_t len) const {
        index += len;
        return (index >= 2 * this->size_) ? (index - 2 * this->size_) : index;
    }

    // Struct fields
    /// @brief Carries the two wake-up bits; only touched when a side sleeps or wakes the other
    EventFlags flags_;
    PlatformBuffer storage_;

    // size_t fields
    /// @brief Length of the consumer's outstanding view. Consumer thread only.
    size_t acquired_len_{0};
    /// @brief Consumer index, in [0, 2 * size_). Stored only by the consumer.
    /// The indices run over twice the storage size so that full (indices size_ apart) and
    /// empty (indices equal) are distinct without giving up a byte of storage. They wrap
    /// rather than run free so a long stream cannot overflow them on a 32-bit target.
    std::atomic<size_t> read_{0};
    /// @brief Storage size in bytes; zero when nothing is allocated
    size_t size_{0};
    /// @brief Producer index, in [0, 2 * size_). Stored only by the producer.
    std::atomic<size_t> write_{0};
    /// @brief Length of the region last handed out by write_acquire(). Producer thread only.
    size_t write_acquired_len_{0};

    // bool fields
    bool flags_created_{false};
    /// @brief Set while the consumer may be asleep waiting for data
    std::atomic<bool> reader_waiting_{false};
    /// @brief Set by wake_writer() and cleared by the write_acquire() it cuts short
    /// Outlives the wake-up bit, which write_acquire() drops before sleeping, so a wake-up
    /// requested just before the producer goes to sleep is not lost.
    std::atomic<bool> writer_wake_requested_{false};
    /// @brief Set while the producer may be asleep waiting for space
    std::atomic<bool> writer_waiting_{false};
};

}  // namespace micro_decoder
