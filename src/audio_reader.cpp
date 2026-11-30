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

    if (this->file_type_ == AudioFileType::NONE) {
        MD_LOGE(TAG, "Could not determine audio file type from URL or Content-Type");
        this->client_->close();
        return false;
    }

    this->streaming_ = true;

    MD_LOGI(TAG, "Streaming %s (%s)", url.c_str(), audio_file_type_to_string(this->file_type_));
    return true;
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
