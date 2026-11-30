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

#include "audio_reader.h"

#include "platform/logging.h"

#include <algorithm>
#include <chrono>
#include <thread>
#include <utility>

namespace micro_decoder {

// ============================================================================
// Static constants
// ============================================================================

static constexpr const char* TAG = "micro_decoder.audio_reader";

/// @brief Receive buffer assumed when the caller lets the platform choose one
/// Matches the ESP-IDF HTTP client default. Guessing low is the safe direction: it only
/// costs an extra run() call per receive buffer, while guessing high would let one read
/// block for several read timeouts.
static constexpr size_t DEFAULT_RX_BUFFER_SIZE = 512;

// Poll interval while waiting for sniffable body bytes from a slow server
static constexpr uint32_t SNIFF_POLL_MS = 5;

static uint64_t now_ms() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count());
}

// ============================================================================
// AudioReader
// ============================================================================

AudioReader::AudioReader(uint32_t http_timeout_ms, uint32_t http_read_timeout_ms,
                         uint32_t write_timeout_ms, size_t http_rx_buffer_size,
                         std::string user_agent, std::string ca_certificate)
    : max_read_size_(http_rx_buffer_size == 0 ? DEFAULT_RX_BUFFER_SIZE : http_rx_buffer_size),
      write_timeout_ms_(write_timeout_ms) {
    this->request_.user_agent = std::move(user_agent);
    this->request_.ca_certificate = std::move(ca_certificate);
    this->request_.rx_buffer_size = http_rx_buffer_size;
    this->request_.connect_timeout_ms = http_timeout_ms;
    this->request_.read_timeout_ms = http_read_timeout_ms;
}

AudioReader::~AudioReader() {
    this->finish_stream();
}

bool AudioReader::start_url(const std::string& url) {
    this->file_type_ = AudioFileType::NONE;
    this->streaming_ = false;
    // Reuse the client from an earlier stream when there is one. It is only closed between
    // streams, so the platform can keep its handle and buffers rather than rebuild them.
    if (!this->client_) {
        this->client_ = create_http_client();
    }
    this->request_.url = url;

    if (!this->client_->open(this->request_)) {
        MD_LOGE(TAG, "Failed to connect to URL: %s", url.c_str());
        this->client_->close();
        return false;
    }

    const HttpResponse& resp = this->client_->response_info();

    // Detect file type from Content-Type, then URL extension
    this->file_type_ = detect_audio_file_type(
        resp.content_type.empty() ? nullptr : resp.content_type.c_str(), url.c_str());

    // Check the stream's first bytes as well, and let a conclusive result win. Headers can
    // only guess: audio/ogg names a container, not the codec inside it, servers mislabel
    // streams, and a URL extension can contradict the Content-Type. Every signature is
    // specific enough that a correctly labelled stream never matches a different format.
    // An inconclusive sniff keeps the header result; that covers MP3 radio, which a
    // listener usually joins mid-frame, with no tag or frame header at the start.
    AudioFileType sniffed = this->sniff_content();
    if (sniffed != AudioFileType::NONE) {
        if (this->file_type_ != AudioFileType::NONE && this->file_type_ != sniffed) {
            MD_LOGD(TAG, "Content is %s, overriding %s from the headers",
                    audio_file_type_to_string(sniffed),
                    audio_file_type_to_string(this->file_type_));
        }
        this->file_type_ = sniffed;
    }

    if (this->file_type_ == AudioFileType::NONE) {
        MD_LOGE(TAG, "Could not determine audio file type from URL, Content-Type, or content");
        this->client_->close();
        return false;
    }

    this->streaming_ = true;

    MD_LOGI(TAG, "Streaming %s (%s)", url.c_str(), audio_file_type_to_string(this->file_type_));
    return true;
}

AudioFileType AudioReader::sniff_content() {
    // A playback starts with an empty ring buffer, so the first write_acquire() hands out
    // one contiguous region of up to DETECT_CONTENT_RECOMMENDED_BYTES (the ring buffer is
    // never smaller; see MIN_RING_BUFFER_SIZE). The first body bytes are read straight into
    // it and sniffed there, then committed: they reach the decoder as ordinary stream data,
    // with no staging buffer and no copy. Nothing consumes them early, since the decoder
    // only starts reading once start_url() has returned.
    //
    // Loop until the format is recognized, the region is full, EOF (streams shorter than
    // the region are sniffed as-is), a read error, or timeout. Stopping at the first match
    // is safe because every signature is decided by the bytes it has already seen: a
    // longer prefix never changes the answer. Any read progress resets the timeout so
    // trickling servers are not cut off.
    if (this->ring_buffer_ == nullptr) {
        return AudioFileType::NONE;
    }
    uint8_t* region = nullptr;
    size_t region_len = 0;
    this->ring_buffer_->write_acquire(&region, &region_len, DETECT_CONTENT_RECOMMENDED_BYTES, 0);

    size_t staged = 0;
    AudioFileType sniffed = AudioFileType::NONE;
    uint64_t deadline = now_ms() + this->request_.connect_timeout_ms;

    while (staged < region_len) {
        // Sniffing runs inside start_url(), so the caller is still blocked in play_url() or
        // waiting on stop(). Honour the same cancellation hook the connect phase uses rather
        // than making them wait out the whole sniff budget.
        if (this->request_.cancel_check != nullptr &&
            this->request_.cancel_check(this->request_.cancel_context)) {
            MD_LOGD(TAG, "Cancelled while sniffing content");
            break;
        }

        // Bounded like run()'s read: the HTTP client keeps issuing socket reads until the
        // request is filled, so a larger ask could block for several read timeouts and
        // delay both the cancel check and the deadline below.
        size_t space = std::min(region_len - staged, this->max_read_size_);
        int received = this->client_->read(region + staged, space);
        if (received < 0) {
            MD_LOGW(TAG, "HTTP read error while sniffing content");
            break;
        }
        if (received > 0) {
            staged += static_cast<size_t>(received);
            sniffed = detect_audio_file_type_from_content(region, staged);
            if (sniffed != AudioFileType::NONE) {
                break;
            }
            deadline = now_ms() + this->request_.connect_timeout_ms;
            continue;
        }
        // received == 0: end of stream or no data yet
        if (this->client_->is_complete()) {
            break;
        }
        if (now_ms() >= deadline) {
            MD_LOGW(TAG, "Timed out reading content to sniff");
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(SNIFF_POLL_MS));
    }

    // Publish whatever was read, even if detection failed and start_url() is about to give
    // up: the ring buffer is reset before its next use anyway
    this->ring_buffer_->write_commit(staged);
    return sniffed;
}

AudioReaderState AudioReader::run() {
    if (!this->streaming_) {
        return AudioReaderState::FAILED;
    }

    // Have the HTTP client read straight into the ring buffer's storage, so the body is
    // never staged in a buffer of our own. Ask for at most one receive buffer's worth: the
    // client keeps issuing socket reads until the request is filled, so a larger ask lets a
    // single call block for several read timeouts, and the stop request can only be seen
    // between calls. Less is offered when the free space runs up against the end of the
    // storage; the next call picks up at the start.
    uint8_t* dest = nullptr;
    size_t space = 0;
    this->ring_buffer_->write_acquire(&dest, &space, this->max_read_size_, this->write_timeout_ms_);
    if (space == 0) {
        // Ring buffer full, try again next call
        return AudioReaderState::READING;
    }

    int received = this->client_->read(dest, space);

    if (received < 0) {
        MD_LOGE(TAG, "HTTP read error");
        this->finish_stream();
        return AudioReaderState::FAILED;
    }

    if (received > 0) {
        this->ring_buffer_->write_commit(static_cast<size_t>(received));
        return AudioReaderState::READING;
    }

    // received == 0: no new data this call; check if the transfer is fully done
    if (this->client_->is_complete()) {
        MD_LOGD(TAG, "HTTP read complete");
        this->finish_stream();
        return AudioReaderState::FINISHED;
    }

    return AudioReaderState::IDLE;
}

void AudioReader::finish_stream() {
    this->streaming_ = false;
    if (this->client_) {
        this->client_->close();
    }
}

}  // namespace micro_decoder
