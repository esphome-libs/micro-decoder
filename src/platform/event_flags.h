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

/// @file event_flags.h
/// @brief Platform-abstracted event flag group backed by a FreeRTOS event group on ESP
/// and condition variables on host

#pragma once

#include <cstdint>

#ifdef ESP_PLATFORM

#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>

namespace micro_decoder {

/**
 * @brief Bit-flag group that supports blocking waits on one or more bits
 *
 * Backed by a FreeRTOS event group on ESP and a mutex/condition-variable pair on host.
 *
 * Usage:
 * 1. Construct an EventFlags instance
 * 2. Call create() to initialize the backing event group
 * 3. Use set()/clear()/get() to manipulate bits
 * 4. Use wait() to block until specific bits are set
 *
 * @code
 * EventFlags flags;
 * flags.create();
 * flags.set(0x01);
 * flags.wait(0x01);
 * @endcode
 */
class EventFlags {
public:
    EventFlags() = default;
    ~EventFlags() {
        if (this->handle_ != nullptr) {
            vEventGroupDelete(this->handle_);
        }
    }

    EventFlags(const EventFlags&) = delete;
    EventFlags& operator=(const EventFlags&) = delete;

    /// @brief Creates the event flags group
    /// @return true if the group was created successfully
    bool create() {
        this->handle_ = xEventGroupCreate();
        return this->handle_ != nullptr;
    }

    /// @brief Sets the specified bits
    /// @param bits Bit mask to set
    /// @return Bit pattern after the set operation
    uint32_t set(uint32_t bits) {
        return xEventGroupSetBits(this->handle_, bits);
    }

    /// @brief Clears the specified bits
    /// @param bits Bit mask to clear
    void clear(uint32_t bits) {
        xEventGroupClearBits(this->handle_, bits);
    }

    /// @brief Returns the current bit pattern
    /// @return Current bit pattern
    uint32_t get() const {
        return xEventGroupGetBits(this->handle_);
    }

    /// @brief Waits for bits to be set
    /// @param bits_to_wait Bitmask of bits to wait for
    /// @param wait_all If true, waits until all bits are set; otherwise waits for any
    /// @param clear_on_exit If true, clears the waited bits before returning
    /// @param timeout_ms Maximum time to wait in milliseconds; UINT32_MAX waits indefinitely
    /// @return Bit pattern at the time the wait condition was satisfied or timed out
    uint32_t wait(uint32_t bits_to_wait, bool wait_all, bool clear_on_exit, uint32_t timeout_ms) {
        // pdMS_TO_TICKS(UINT32_MAX) overflows TickType_t into a short wait, so map the
        // "forever" sentinel the host implementation honours onto FreeRTOS's own
        TickType_t ticks = (timeout_ms == UINT32_MAX) ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms);
        return xEventGroupWaitBits(this->handle_, bits_to_wait, clear_on_exit ? pdTRUE : pdFALSE,
                                   wait_all ? pdTRUE : pdFALSE, ticks);
    }

private:
    // Pointer fields
    EventGroupHandle_t handle_{nullptr};
};

}  // namespace micro_decoder

#else  // Host

#include <chrono>
#include <condition_variable>
#include <mutex>

namespace micro_decoder {

/**
 * @brief Bit-flag group that supports blocking waits on one or more bits
 *
 * Backed by a mutex/condition-variable pair.
 *
 * Usage:
 * 1. Construct an EventFlags instance
 * 2. Call create() to initialize the backing event group
 * 3. Use set()/clear()/get() to manipulate bits
 * 4. Use wait() to block until specific bits are set
 *
 * @code
 * EventFlags flags;
 * flags.create();
 * flags.set(0x01);
 * flags.wait(0x01);
 * @endcode
 */
class EventFlags {
public:
    EventFlags() = default;
    ~EventFlags() = default;

    EventFlags(const EventFlags&) = delete;
    EventFlags& operator=(const EventFlags&) = delete;

    /// @brief Creates the event flags group
    /// @return true if the group was created successfully
    // cppcheck-suppress functionStatic  // no-op only on host; the ESP branch stores handle_
    bool create() {
        return true;
    }

    /// @brief Sets the specified bits
    /// @param bits Bit mask to set
    /// @return Bit pattern after the set operation
    uint32_t set(uint32_t bits) {
        std::lock_guard<std::mutex> lock(this->mtx_);
        this->bits_ |= bits;
        this->cv_.notify_all();
        return this->bits_;
    }

    /// @brief Clears the specified bits
    /// @param bits Bit mask to clear
    void clear(uint32_t bits) {
        std::lock_guard<std::mutex> lock(this->mtx_);
        this->bits_ &= ~bits;
    }

    /// @brief Returns the current bit pattern
    /// @return Current bit pattern
    uint32_t get() const {
        std::lock_guard<std::mutex> lock(this->mtx_);
        return this->bits_;
    }

    /// @brief Waits for bits to be set
    /// @param bits_to_wait Bitmask of bits to wait for
    /// @param wait_all If true, waits until all bits are set; otherwise waits for any
    /// @param clear_on_exit If true, clears the waited bits before returning
    /// @param timeout_ms Maximum time to wait in milliseconds
    /// @return Bit pattern at the time the wait condition was satisfied or timed out
    uint32_t wait(uint32_t bits_to_wait, bool wait_all, bool clear_on_exit, uint32_t timeout_ms) {
        std::unique_lock<std::mutex> lock(this->mtx_);

        auto pred = [&]() -> bool {
            if (wait_all) {
                return (this->bits_ & bits_to_wait) == bits_to_wait;
            }
            return (this->bits_ & bits_to_wait) != 0;
        };

        if (!pred()) {
            if (timeout_ms == 0) {
                return this->bits_;
            }
            if (timeout_ms == UINT32_MAX) {
                this->cv_.wait(lock, pred);
            } else {
                this->cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), pred);
            }
        }

        uint32_t result = this->bits_;
        if (clear_on_exit && pred()) {
            this->bits_ &= ~bits_to_wait;
        }
        return result;
    }

private:
    // Struct fields
    std::condition_variable cv_;
    mutable std::mutex mtx_;

    // 32-bit fields
    uint32_t bits_{0};
};

}  // namespace micro_decoder

#endif  // ESP_PLATFORM
