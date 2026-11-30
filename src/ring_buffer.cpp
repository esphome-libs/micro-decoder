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

namespace micro_decoder {

// ============================================================================
// Static constants
// ============================================================================

/// @brief Set by every commit; a consumer waiting for data sleeps on it
static constexpr uint32_t FLAG_DATA = (1U << 0);
/// @brief Set by every release; a producer waiting for space sleeps on it
static constexpr uint32_t FLAG_SPACE = (1U << 1);
/// @brief Set by wake_writer(); a producer waiting for space also wakes on it
static constexpr uint32_t FLAG_WAKE = (1U << 2);

// Sleeping and waking
//
// Each side publishes its index and then sets the other side's bit, every time. A side with
// nothing to do clears its own bit, looks at the other side's index again, and sleeps on the
// bit only if there is still nothing. The event group's lock puts the clear and any set in a
// single order. If the set came first, the index it published was stored before it, so the
// second look sees that index. If the clear came first, the set leaves the bit for the wait
// to find. Either way nothing is missed, and the indices only need acquire/release.
//
// The clear is what makes sleeping work at all: with a set on every commit and release the
// bit is nearly always up, so a wait that skipped the clear would return at once and the
// task would spin.
//
// A bit can still be left over from data or space the side has already used, and cut its
// next wait short. That is why the acquire calls may return empty-handed before their
// timeout. It costs at most one extra pass per set, and never loses data.
//
// wake_writer() uses its own bit rather than a flag in memory. The producer consumes it with
// a clear under the same lock, so whatever the caller posted before setting it is visible to
// the producer by the time write_acquire() returns, with no read-modify-write on memory of
// ours (which on the original ESP32 is not safe if it lands in PSRAM).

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
    this->flags_.clear(FLAG_DATA | FLAG_SPACE | FLAG_WAKE);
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
        // Drop any stale space bit, and take a pending wake_writer() request with it in the
        // same locked step. A request means: do not sleep at all.
        uint32_t before = this->flags_.clear(FLAG_SPACE | FLAG_WAKE);
        if ((before & FLAG_WAKE) == 0) {
            free_bytes =
                this->size_ - this->used(write_index, this->read_.load(std::memory_order_acquire));
            if (free_bytes == 0) {
                this->flags_.wait(FLAG_SPACE | FLAG_WAKE, false, false, timeout_ms);
                // Consume a request that ended the wait, or that arrived just after it
                // ended for another reason; the caller checks for its request either way
                this->flags_.clear(FLAG_WAKE);
                free_bytes = this->size_ -
                             this->used(write_index, this->read_.load(std::memory_order_acquire));
            }
        }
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
    this->flags_.set(FLAG_WAKE);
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
    this->write_.store(this->advance(write_index, len), std::memory_order_release);
    this->flags_.set(FLAG_DATA);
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
        // Drop any stale data bit, then look again before sleeping
        this->flags_.clear(FLAG_DATA);
        used_bytes = this->used(this->write_.load(std::memory_order_acquire), read_index);
        if (used_bytes == 0) {
            this->flags_.wait(FLAG_DATA, false, false, timeout_ms);
            used_bytes = this->used(this->write_.load(std::memory_order_acquire), read_index);
        }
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
    this->read_.store(this->advance(read_index, this->acquired_len_), std::memory_order_release);
    this->acquired_len_ = 0;
    this->flags_.set(FLAG_SPACE);
}

size_t RingBuffer::available() const {
    if (this->size_ == 0) {
        return 0;
    }
    return this->used(this->write_.load(std::memory_order_acquire),
                      this->read_.load(std::memory_order_acquire));
}

}  // namespace micro_decoder
