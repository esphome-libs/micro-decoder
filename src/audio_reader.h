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

/// @file audio_reader.h
/// @brief AudioReader: streams HTTP audio data into a RingBuffer

#pragma once

#include "c_string_view.h"
#include "micro_decoder/types.h"
#include "platform/http_client.h"
#include "ring_buffer.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace micro_decoder {

/// @brief State returned by AudioReader::run()
enum class AudioReaderState : uint8_t {
    READING = 0,
    IDLE,
    FINISHED,
    FAILED,
};

/**
 * @brief Reads raw audio data from an HTTP URL into a RingBuffer.
 *
 * Runs on the reader thread. Typical usage:
 *   1. Construct with the HTTP timeouts, receive buffer size, user agent, and CA certificate.
 *      The last two are viewed rather than copied, so their text must outlive the reader.
 *   2. Call set_sink() to set the destination RingBuffer.
 *   3. Call start_url() to connect and detect the file type.
 *   4. Call run() in a loop until it returns FINISHED or FAILED.
 *
 * @code
 * RingBuffer rb;
 * rb.create(65536);
 * AudioReader reader(5000, 500, 20, 2048, "my-agent/1.0", "");
 * reader.set_sink(&rb);
 * if (reader.start_url("http://example.com/song.flac")) {
 *     AudioFileType type = reader.file_type();
 *     while (reader.run() == AudioReaderState::READING) {}
 * }
 * @endcode
 */
class AudioReader {
public:
    explicit AudioReader(uint32_t http_timeout_ms, uint32_t http_read_timeout_ms,
                         uint32_t write_timeout_ms, size_t http_rx_buffer_size,
                         CStringView user_agent, CStringView ca_certificate);
    ~AudioReader();

    AudioReader(const AudioReader&) = delete;
    AudioReader& operator=(const AudioReader&) = delete;

    /// @brief Returns the detected file type (valid after a successful start_url())
    /// @return Detected audio file type
    AudioFileType file_type() const {
        return this->file_type_;
    }

    /// @brief Installs a callback polled while start_url() waits to connect
    /// @note Must be called before start_url(). The callback runs on the reader's own thread
    /// and must not block.
    /// @param check Returns true to abandon the connection attempt; nullptr disables it
    /// @param context Opaque argument passed to check
    void set_cancel_check(HttpCancelCheck check, void* context) {
        this->request_.cancel_check = check;
        this->request_.cancel_context = context;
    }

    /// @brief Sets the ring buffer where raw audio data is written
    /// @param ring_buffer Destination ring buffer for raw audio data
    void set_sink(RingBuffer* ring_buffer) {
        this->ring_buffer_ = ring_buffer;
    }

    /// @brief Starts reading from an HTTP URL. Determines the file type from
    /// the Content-Type header, the URL extension, and the initial stream bytes.
    /// The first body bytes are read into the ring buffer and sniffed there; a
    /// conclusive sniff wins over the headers, and an inconclusive one keeps them.
    /// The sniffed bytes stay in the ring buffer as ordinary stream data.
    /// @note set_sink() must have been called, with an empty ring buffer that no consumer
    /// is reading yet.
    /// @note May be called again once a stream has ended (run() returned FINISHED or FAILED,
    /// or the caller simply stopped calling it). The HTTP client is reused across streams.
    /// @param url HTTP or HTTPS URL to read from
    /// @return true on successful connection
    bool start_url(const std::string& url);

    /// @brief Has the HTTP client read a chunk of data into the ring buffer's storage
    /// @note Call in a loop until the return value is not READING.
    /// @return Current reader state after this iteration
    AudioReaderState run();

    /// @brief Ends the current stream, if any, keeping the HTTP client for the next one
    void finish_stream();

private:
    /// @brief Reads initial body bytes into the ring buffer and detects the file type
    /// from them
    /// Reads until the bytes so far identify the format, DETECT_CONTENT_RECOMMENDED_BYTES
    /// have arrived, EOF, a read error, or the HTTP timeout elapses without progress, then
    /// commits what arrived to the ring buffer as ordinary stream data.
    /// @return Detected audio file type, or AudioFileType::NONE if inconclusive
    AudioFileType sniff_content();

    // Struct fields
    HttpRequest request_;

    // Pointer fields
    std::unique_ptr<HttpClient> client_;
    RingBuffer* ring_buffer_{nullptr};

    // size_t fields
    /// @brief Largest read requested per run() call
    /// Kept to one receive buffer so a single read cannot block for several read timeouts.
    size_t max_read_size_;

    // 32-bit fields
    uint32_t write_timeout_ms_;

    // 8-bit fields
    AudioFileType file_type_{AudioFileType::NONE};

    // bool fields
    /// @brief True between a successful start_url() and the end of that stream
    bool streaming_{false};
};

}  // namespace micro_decoder
