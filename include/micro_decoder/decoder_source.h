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

/// @file decoder_source.h
/// @brief DecoderSource - top-level entry point for micro-decoder

#pragma once

#include "types.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

// Marks functions whose return value must not be ignored (playback start reports failure only
// through its return value). The library builds at C++17, so [[nodiscard]] always applies; the
// fallbacks keep the macro correct for a consumer compiling this header at an older standard.
#if defined(__cplusplus) && __cplusplus >= 201703L
#define MICRO_DECODER_NODISCARD [[nodiscard]]
#elif defined(__GNUC__)
#define MICRO_DECODER_NODISCARD __attribute__((warn_unused_result))
#else
#define MICRO_DECODER_NODISCARD
#endif

namespace micro_decoder {

/**
 * @brief Decodes audio from an HTTP URL or in-memory buffer and delivers PCM via a callback
 *
 * Typical usage:
 * 1. Construct a DecoderSource with optional DecoderConfig.
 * 2. Call set_listener() with a DecoderListener to receive PCM data.
 * 3. Call play_url() or play_buffer() to start decoding.
 * 4. Call loop() regularly from your thread to receive on_state_change()
 *    callbacks. on_stream_info() fires on the decoder thread.
 * 5. Call stop() when finished, or let the destructor handle cleanup.
 * @code
 * MyListener listener;
 * DecoderSource decoder;
 * decoder.set_listener(&listener);
 * if (decoder.play_url("http://example.com/song.mp3")) {
 *     while (decoder.state() == DecoderState::IDLE) {
 *         decoder.loop();  // pump until no longer IDLE
 *     }
 *     while (decoder.state() == DecoderState::PLAYING) {
 *         decoder.loop();
 *     }
 *     decoder.stop();
 * }
 * @endcode
 *
 * @note Every public method except state() must be called from a single thread. They are
 * safe to call from on_state_change(), which fires on that same thread from loop(), but
 * calling them concurrently from another thread is not supported.
 *
 * Non-copyable, non-movable. Uses pImpl to hide platform internals.
 */
class DecoderSource {
public:
    /// @brief Constructs the decoder source with optional configuration
    /// @param config Configuration (buffer sizes, timeouts)
    explicit DecoderSource(const DecoderConfig& config = {});

    /// @brief Stops playback and releases all resources
    ~DecoderSource();

    // Not copyable or movable
    DecoderSource(const DecoderSource&) = delete;
    DecoderSource& operator=(const DecoderSource&) = delete;
    DecoderSource(DecoderSource&&) = delete;
    DecoderSource& operator=(DecoderSource&&) = delete;

    /// @brief Allocates the resources the config keeps for this object's lifetime, now
    /// rather than at the first play_url() or play_buffer()
    /// With DecoderConfig::persistent_threads this creates the reader and decoder threads
    /// (with their stacks), parked until a playback is handed to them. With
    /// DecoderConfig::persistent_ring_buffer it allocates the ring buffer, unless the
    /// constructor already did. Call it early, for example at boot before other components
    /// allocate, so these long-lived blocks do not land between shorter-lived ones and split
    /// the heap.
    /// @note Optional. Without it, play_url() and play_buffer() allocate on first use as
    /// usual. Only what is not already held is allocated, so calling it again, or after a
    /// playback, does nothing more. With neither persistent option set it does nothing.
    /// @note Both threads are created, even if only play_buffer() will be used, which never
    /// needs the reader.
    /// @note The reader's HTTP client is not created here; it is still built on the first
    /// play_url().
    /// @return true if everything the config keeps is now allocated, including when there is
    /// nothing to keep. false if an allocation failed; the object stays usable, and the next
    /// play_url() or play_buffer() tries again for whatever it needs. Also false, with nothing
    /// allocated, if the constructor could not allocate the event flags: such an object can
    /// never play, and every play_*() call fails as well.
    bool prepare();

    /// @brief Sets the listener that receives decoded PCM and state change events
    /// @note Must be called before play_url() or play_buffer(). Must not be called while
    /// playback is active. The listener must remain valid until stop() returns or the decoder
    /// source is destroyed.
    /// @param listener Pointer to the callback receiver, or nullptr to clear
    void set_listener(DecoderListener* listener);

    /// @brief Starts streaming and decoding audio from an HTTP/HTTPS URL
    /// Spawns a reader thread and a decoder thread.
    /// @note Calls `stop()` first if already active.
    /// @note All public methods except state() must be called from the same thread.
    /// @param url HTTP or HTTPS URL of the audio stream
    /// @return true if the threads were started successfully. Returns false if no listener is
    /// set, after stopping any active playback. Returns false (and transitions to FAILED) on
    /// initialization failure, if the ring buffer cannot be allocated, or if either thread
    /// cannot be created. Connection and decode errors are reported asynchronously via
    /// on_state_change(FAILED).
    MICRO_DECODER_NODISCARD
    bool play_url(const std::string& url);

    /// @brief Starts decoding audio from an in-memory buffer
    /// @note The buffer must remain valid until `stop()` returns or the decoder source is
    /// destroyed. Spawns a decoder thread.
    /// @note Calls `stop()` first if already active.
    /// @param data Pointer to the audio data buffer (must not be nullptr)
    /// @param length Length of the buffer in bytes (must be > 0)
    /// @param type Audio file format of the buffer contents
    /// @return false if data is null, length is zero, or the format is unsupported
    /// (AudioFileType::NONE), leaving the state unchanged. Returns false if no listener is set,
    /// after stopping any active playback. Returns false (and transitions to FAILED) on
    /// initialization failure or if the decoder thread cannot be created. Decode errors are
    /// reported asynchronously via on_state_change(FAILED).
    MICRO_DECODER_NODISCARD
    bool play_buffer(const uint8_t* data, size_t length, AudioFileType type);

    /// @brief Starts decoding audio from an in-memory buffer, detecting the format
    /// from the buffer contents
    /// Equivalent to the three-argument overload with the type resolved via
    /// detect_audio_file_type_from_content().
    /// @note The buffer must remain valid until `stop()` returns or the decoder source is
    /// destroyed. Spawns a decoder thread.
    /// @note Calls `stop()` first if already active.
    /// @param data Pointer to the audio data buffer (must not be nullptr)
    /// @param length Length of the buffer in bytes (must be > 0)
    /// @return false if data is null, length is zero, or the format cannot be detected from
    /// the content, leaving the state unchanged. Returns false if no listener is set, after
    /// stopping any active playback. Returns false (and transitions to FAILED) on
    /// initialization failure or if the decoder thread cannot be created. Decode errors are
    /// reported asynchronously via on_state_change(FAILED).
    MICRO_DECODER_NODISCARD
    bool play_buffer(const uint8_t* data, size_t length);

    /// @brief Requests a stop and waits for all threads to finish
    /// After stop() returns, the state is IDLE (if previously PLAYING or FAILED)
    /// or unchanged (if already IDLE). The ring buffer is freed unless
    /// DecoderConfig::persistent_ring_buffer is set, so an idle DecoderSource holds no
    /// streaming buffers.
    /// @note How long this blocks depends on how quickly the reader notices: roughly
    /// DecoderConfig::http_read_timeout_ms while streaming, or up to
    /// DecoderConfig::http_timeout_ms while a connection is still being established.
    /// @note The on_state_change(IDLE) callback is deferred; it fires on the next loop() call,
    /// not before stop() returns.
    void stop();

    /// @brief Pumps pending events and fires listener callbacks on the calling thread
    /// Call regularly from your main loop. All on_state_change() callbacks fire from here.
    /// on_stream_info() and on_audio_write() fire from the decoder thread directly.
    /// Safe to call stop() or play_url()/play_buffer() from on_state_change() callbacks.
    /// @note Must be called from the same thread as play_url(), play_buffer(), and stop().
    void loop();

    /// @brief Returns the current decoder state (thread-safe)
    /// @return Current decoder state
    DecoderState state() const;

private:
    struct Impl;

    // Pointer fields
    std::unique_ptr<Impl> impl_;
};

}  // namespace micro_decoder
