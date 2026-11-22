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

#include "ring_buffer.h"

#include <algorithm>
#include <cstring>

namespace micro_decoder {

// ============================================================================
// Static constants
// ============================================================================

/// @brief Set by the producer to wake a consumer waiting for data
static constexpr uint32_t FLAG_DATA = (1U << 0);
/// @brief Set by the consumer to wake a producer waiting for space
static constexpr uint32_t FLAG_SPACE = (1U << 1);

// Sleeping and waking
//
// The side that finds nothing to do raises its "waiting" flag and then looks at the other
// side's index once more before it sleeps. The other side publishes its index and then looks
// at that "waiting" flag. All four of those accesses are sequentially consistent, so at
// least one side sees the other: either the sleeper notices the new index and does not
// sleep, or the publisher notices the sleeper and sets its wake-up bit. Everything else
// uses the cheaper acquire/release orderings.
//
// A wake-up bit can still arrive late, after the sleeper it was meant for has moved on, and
// cut a later wait short. That is why the acquire calls may return empty-handed before their
// timeout; it never loses data.

// ============================================================================
// RingBuffer
// ============================================================================

bool RingBuffer::create(size_t size) {
    this->release();
    if (size == 0) {
        return false;
    }
    if (!this->flags_created_) {
        // cppcheck-suppress knownConditionTrueFalse  // always true on host, can fail on ESP
        if (!this->flags_.create()) {
            return false;
        }
        this->flags_created_ = true;
    }
    if (!this->storage_.allocate(size)) {
        return false;
    }
    this->size_ = size;
    return true;
}

void RingBuffer::release() {
    this->reset();
    this->size_ = 0;
    this->storage_.release();
}

bool RingBuffer::reset() {
    if (this->size_ == 0) {
        return false;
    }
    this->acquired_len_ = 0;
    this->write_acquired_len_ = 0;
    this->read_.store(0, std::memory_order_relaxed);
    this->write_.store(0, std::memory_order_relaxed);
    this->reader_waiting_.store(false, std::memory_order_relaxed);
    this->writer_waiting_.store(false, std::memory_order_relaxed);
    this->writer_wake_requested_.store(false, std::memory_order_relaxed);
    this->flags_.clear(FLAG_DATA | FLAG_SPACE);
    return true;
}

void RingBuffer::write_acquire(uint8_t** data, size_t* acquired_len, size_t max_len,
                               uint32_t timeout_ms) {
    *data = nullptr;
    *acquired_len = 0;
    this->write_acquired_len_ = 0;
    if (this->size_ == 0) {
        return;
    }

    size_t write_index = this->write_.load(std::memory_order_relaxed);
    size_t free_bytes =
        this->size_ - this->used(write_index, this->read_.load(std::memory_order_acquire));

    if (free_bytes == 0 && timeout_ms > 0) {
        // Drop any stale wake-up before announcing the wait, then look again before sleeping
        this->flags_.clear(FLAG_SPACE);
        this->writer_waiting_.store(true);
        free_bytes = this->size_ - this->used(write_index, this->read_.load());
        if (this->writer_wake_requested_.load()) {
            // Asked not to sleep. Checked after the wake-up bit was dropped above, so a
            // request that arrives from here on finds the bit clear and sets it again.
            this->writer_wake_requested_.store(false);
        } else if (free_bytes == 0) {
            this->flags_.wait(FLAG_SPACE, false, false, timeout_ms);
            this->writer_wake_requested_.store(false);
            free_bytes =
                this->size_ - this->used(write_index, this->read_.load(std::memory_order_acquire));
        }
        this->writer_waiting_.store(false, std::memory_order_relaxed);
    }

    size_t start = this->offset(write_index);
    size_t len = std::min({free_bytes, this->size_ - start, max_len});
    if (len > 0) {
        *data = this->storage_.data() + start;
        *acquired_len = len;
        this->write_acquired_len_ = len;
    }
}

void RingBuffer::wake_writer() {
    if (this->size_ == 0) {
        return;
    }
    // The request first, then the bit: a producer that has already checked for the request
    // has also already dropped the bit, so this set is the one it will wait on
    this->writer_wake_requested_.store(true);
    this->flags_.set(FLAG_SPACE);
}

void RingBuffer::write_commit(size_t len) {
    // Never publish more than was handed out: an over-commit would push the index past
    // bytes the consumer still owns
    len = std::min(len, this->write_acquired_len_);
    this->write_acquired_len_ = 0;
    if (len == 0) {
        return;
    }
    size_t write_index = this->write_.load(std::memory_order_relaxed);
    this->write_.store(this->advance(write_index, len));
    if (this->reader_waiting_.load()) {
        this->flags_.set(FLAG_DATA);
    }
}

size_t RingBuffer::write(const uint8_t* data, size_t len, uint32_t timeout_ms) {
    size_t written = 0;
    while (written < len) {
        uint8_t* dest = nullptr;
        size_t space = 0;
        // Only the first region waits. A second one exists only when the free space wraps
        // past the end of the storage, and is taken if it is already there.
        this->write_acquire(&dest, &space, len - written, (written == 0) ? timeout_ms : 0);
        if (space == 0) {
            break;
        }
        std::memcpy(dest, data + written, space);
        this->write_commit(space);
        written += space;
    }
    return written;
}

void RingBuffer::receive_acquire(const uint8_t** data, size_t* acquired_len, size_t max_len,
                                 uint32_t timeout_ms) {
    *data = nullptr;
    *acquired_len = 0;
    if (this->size_ == 0) {
        return;
    }

    size_t read_index = this->read_.load(std::memory_order_relaxed);
    size_t used_bytes = this->used(this->write_.load(std::memory_order_acquire), read_index);

    if (used_bytes == 0 && timeout_ms > 0) {
        // Drop any stale wake-up before announcing the wait, then look again before sleeping
        this->flags_.clear(FLAG_DATA);
        this->reader_waiting_.store(true);
        used_bytes = this->used(this->write_.load(), read_index);
        if (used_bytes == 0) {
            this->flags_.wait(FLAG_DATA, false, false, timeout_ms);
            used_bytes = this->used(this->write_.load(std::memory_order_acquire), read_index);
        }
        this->reader_waiting_.store(false, std::memory_order_relaxed);
    }

    size_t start = this->offset(read_index);
    size_t len = std::min({used_bytes, this->size_ - start, max_len});
    if (len > 0) {
        *data = this->storage_.data() + start;
        *acquired_len = len;
        this->acquired_len_ = len;
    }
}

void RingBuffer::receive_release() {
    if (this->acquired_len_ == 0) {
        return;
    }
    size_t read_index = this->read_.load(std::memory_order_relaxed);
    this->read_.store(this->advance(read_index, this->acquired_len_));
    this->acquired_len_ = 0;
    if (this->writer_waiting_.load()) {
        this->flags_.set(FLAG_SPACE);
    }
}

size_t RingBuffer::available() const {
    if (this->size_ == 0) {
        return 0;
    }
    return this->used(this->write_.load(std::memory_order_acquire),
                      this->read_.load(std::memory_order_acquire));
}

}  // namespace micro_decoder
