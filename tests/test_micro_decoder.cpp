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

/* Unit tests for micro-decoder's orchestration layer.
 *
 * These tests target this library's own logic: file-type detection from
 * Content-Type/URL, the TransferBuffer and RingBuffer plumbing, EventFlags
 * semantics, and the DecoderSource lifecycle (thread orchestration, state
 * machine, listener callback contracts) on both the play_buffer() and
 * play_url() paths. Codec decode math is validated in each codec's own repo.
 *
 * WAV is raw PCM pass-through, so a synthesized in-memory WAV whose payload
 * must come out of on_audio_write() bit-exact is the end-to-end reference:
 * any byte dropped, duplicated, or reordered anywhere in the pipeline
 * (HTTP client -> RingBuffer -> AudioDecoder -> listener,
 * including backpressure retries) shows up as a mismatch. No fixture files
 * are needed; everything is generated in code.
 *
 * The play_url() tests run against a minimal local HTTP server on a loopback
 * socket, which lets them cover the reader-thread paths where several past
 * bugs lived (M3U playlists misdetected as MP3, the reader continuing to
 * download after the decoder thread exited).
 *
 * Usage: test_micro_decoder [test_name]
 *        test_micro_decoder --check-registered <ctest names...>
 */

#include "micro_decoder/decoder_source.h"
#include "micro_decoder/types.h"

// Internal headers (tests link the static library and poke its internals)
#include "audio_decoder.h"
#include "audio_reader.h"
#include "c_string_view.h"
#include "md_transfer_buffer.h"
#include "platform/event_flags.h"
#include "ring_buffer.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdlib.h>  // setenv() is POSIX, so not guaranteed by <cstdlib>
#include <sys/socket.h>
#include <unistd.h>

#ifdef __APPLE__
#include <mach/mach.h>
#endif

// The sanitizer runtimes count the bytes the program has live on the heap, which lets the
// prepare() tests see whether a ring buffer was allocated. Both CI test jobs run under a
// sanitizer; other builds skip those checks.
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define MD_TEST_HEAP_STATS 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define MD_TEST_HEAP_STATS 1
#endif
#endif
#ifdef MD_TEST_HEAP_STATS
// Declared here rather than through <sanitizer/allocator_interface.h>: the ASan and TSan
// runtimes of both GCC and Clang export it, but GCC's sanitizer headers are not always
// installed alongside its runtimes (they are missing on the CI image).
extern "C" size_t __sanitizer_get_current_allocated_bytes();
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <vector>

using namespace micro_decoder;

// Abort the current test on the first failed condition, reporting the line.
#define CHECK(cond)                                                           \
    do {                                                                      \
        if (!(cond)) {                                                        \
            std::printf("    CHECK failed: %s (line %d)\n", #cond, __LINE__); \
            return false;                                                     \
        }                                                                     \
    } while (0)

// Like CHECK(a == b) but reports both operands' values on failure.
#define CHECK_EQ(a, b)                                                  \
    do {                                                                \
        const long long _va = static_cast<long long>(a);                \
        const long long _vb = static_cast<long long>(b);                \
        if (_va != _vb) {                                               \
            std::printf("    CHECK_EQ failed: %s == %s (%lld vs %lld) " \
                        "(line %d)\n",                                  \
                        #a, #b, _va, _vb, __LINE__);                    \
            return false;                                               \
        }                                                               \
    } while (0)

static uint64_t now_ms() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count());
}

// ============================================================================
// WAV synthesis
//
// Deterministic 16-bit PCM from an LCG so both ends of a test can regenerate
// the exact byte sequence independently.
// ============================================================================

static void push_u16le(std::vector<uint8_t>& v, uint16_t x) {
    v.push_back(static_cast<uint8_t>(x & 0xFF));
    v.push_back(static_cast<uint8_t>((x >> 8) & 0xFF));
}

static void push_u32le(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back(static_cast<uint8_t>(x & 0xFF));
    v.push_back(static_cast<uint8_t>((x >> 8) & 0xFF));
    v.push_back(static_cast<uint8_t>((x >> 16) & 0xFF));
    v.push_back(static_cast<uint8_t>((x >> 24) & 0xFF));
}

// 16-bit PCM payload of `frames * channels` samples
static std::vector<uint8_t> make_pcm(uint8_t channels, size_t frames, uint32_t seed = 0x1234567) {
    std::vector<uint8_t> pcm;
    pcm.reserve(frames * channels * 2);
    uint32_t s = seed;
    for (size_t i = 0; i < frames * channels; i++) {
        s = s * 1103515245U + 12345U;
        push_u16le(pcm, static_cast<uint16_t>(s >> 16));
    }
    return pcm;
}

// Canonical RIFF/WAVE header declaring a 16-bit PCM data chunk of data_size bytes
static std::vector<uint8_t> make_wav_header(uint8_t channels, uint32_t sample_rate,
                                            uint32_t data_size) {
    std::vector<uint8_t> wav;
    wav.insert(wav.end(), {'R', 'I', 'F', 'F'});
    push_u32le(wav, 36 + data_size);
    wav.insert(wav.end(), {'W', 'A', 'V', 'E'});
    wav.insert(wav.end(), {'f', 'm', 't', ' '});
    push_u32le(wav, 16);
    push_u16le(wav, 1);  // PCM
    push_u16le(wav, channels);
    push_u32le(wav, sample_rate);
    push_u32le(wav, sample_rate * channels * 2);  // byte rate
    push_u16le(wav, static_cast<uint16_t>(channels * 2));
    push_u16le(wav, 16);  // bits per sample
    wav.insert(wav.end(), {'d', 'a', 't', 'a'});
    push_u32le(wav, data_size);
    return wav;
}

static std::vector<uint8_t> make_wav(uint8_t channels, uint32_t sample_rate, size_t frames,
                                     std::vector<uint8_t>* payload_out = nullptr,
                                     uint32_t seed = 0x1234567) {
    std::vector<uint8_t> payload = make_pcm(channels, frames, seed);
    std::vector<uint8_t> wav =
        make_wav_header(channels, sample_rate, static_cast<uint32_t>(payload.size()));
    wav.insert(wav.end(), payload.begin(), payload.end());
    if (payload_out != nullptr) {
        *payload_out = std::move(payload);
    }
    return wav;
}

// ============================================================================
// FLAC synthesis
//
// A native FLAC stream of VERBATIM subframes: the samples are stored uncompressed,
// so the stream decodes to exactly make_pcm()'s bytes.
// ============================================================================

static void push_u16be(std::vector<uint8_t>& v, uint16_t x) {
    v.push_back(static_cast<uint8_t>((x >> 8) & 0xFF));
    v.push_back(static_cast<uint8_t>(x & 0xFF));
}

// Frame header CRC-8, polynomial x^8 + x^2 + x + 1
static uint8_t flac_crc8(const uint8_t* data, size_t len) {
    uint8_t crc = 0;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; bit++) {
            crc = static_cast<uint8_t>((crc & 0x80) ? ((crc << 1) ^ 0x07) : (crc << 1));
        }
    }
    return crc;
}

// Whole-frame CRC-16, polynomial x^16 + x^15 + x^2 + 1
static uint16_t flac_crc16(const uint8_t* data, size_t len) {
    uint16_t crc = 0;
    for (size_t i = 0; i < len; i++) {
        crc ^= static_cast<uint16_t>(data[i] << 8);
        for (int bit = 0; bit < 8; bit++) {
            crc = static_cast<uint16_t>((crc & 0x8000) ? ((crc << 1) ^ 0x8005) : (crc << 1));
        }
    }
    return crc;
}

// 16-bit 44.1 kHz FLAC of `frames` sample frames, `block_size` per FLAC frame (the last one
// shorter). The frame number is written as a single UTF-8 byte, so frames / block_size must
// stay under 128.
static std::vector<uint8_t> make_flac(uint8_t channels, size_t frames, uint16_t block_size,
                                      std::vector<uint8_t>* payload_out = nullptr) {
    std::vector<uint8_t> payload = make_pcm(channels, frames);

    std::vector<uint8_t> flac = {'f', 'L', 'a', 'C'};

    // STREAMINFO, the last (and only) metadata block
    flac.insert(flac.end(), {0x80, 0x00, 0x00, 34});
    push_u16be(flac, block_size);   // min block size
    push_u16be(flac, block_size);   // max block size
    flac.insert(flac.end(), 6, 0);  // min and max frame size: unknown
    constexpr uint64_t SAMPLE_RATE = 44100;
    // 20-bit sample rate, 3-bit channels - 1, 5-bit bits per sample - 1, 36-bit total samples
    const uint64_t packed = (SAMPLE_RATE << 44) | (static_cast<uint64_t>(channels - 1) << 41) |
                            (static_cast<uint64_t>(16 - 1) << 36) | static_cast<uint64_t>(frames);
    for (int shift = 56; shift >= 0; shift -= 8) {
        flac.push_back(static_cast<uint8_t>(packed >> shift));
    }
    flac.insert(flac.end(), 16, 0);  // MD5 signature: unset

    size_t frame_number = 0;
    for (size_t first = 0; first < frames; first += block_size, frame_number++) {
        const size_t count = std::min<size_t>(block_size, frames - first);
        const size_t start = flac.size();

        flac.push_back(0xFF);  // sync code
        flac.push_back(0xF8);  // sync code, fixed block size
        flac.push_back(0x79);  // block size in a 16-bit field after the frame number; 44.1 kHz
        // Independent channels, 16 bits per sample
        flac.push_back(static_cast<uint8_t>(((channels - 1) << 4) | 0x08));
        flac.push_back(static_cast<uint8_t>(frame_number));
        push_u16be(flac, static_cast<uint16_t>(count - 1));
        flac.push_back(flac_crc8(&flac[start], flac.size() - start));

        for (uint8_t ch = 0; ch < channels; ch++) {
            flac.push_back(0x02);  // VERBATIM subframe, no wasted bits
            for (size_t i = 0; i < count; i++) {
                // The payload is interleaved little-endian; FLAC stores big-endian
                const size_t at = ((first + i) * channels + ch) * 2;
                flac.push_back(payload[at + 1]);
                flac.push_back(payload[at]);
            }
        }
        // Every subframe is byte-aligned, so no padding precedes the CRC
        push_u16be(flac, flac_crc16(&flac[start], flac.size() - start));
    }

    if (payload_out != nullptr) {
        *payload_out = std::move(payload);
    }
    return flac;
}

// ============================================================================
// MP3 synthesis
//
// Frames of all-zero side info and main data, which decode to silence: enough to change the
// stream format mid-stream without an encoder.
// ============================================================================

enum class Mp3Frame : uint8_t {
    MPEG1_LAYER3,  // 44.1 kHz, 128 kbps, 1152 samples per channel
    MPEG2_LAYER3,  // 22.05 kHz, 64 kbps, 576 samples per channel
    MPEG1_LAYER2,  // 44.1 kHz, 128 kbps, 1152 samples per channel
};

static void append_mp3_frames(std::vector<uint8_t>& mp3, Mp3Frame kind, bool stereo,
                              size_t count) {
    uint8_t version_layer = 0xFB;  // MPEG-1 Layer III, no CRC
    uint8_t rate_byte = 0x90;      // bitrate index 9 (128 kbps), 44.1 kHz, no padding
    size_t frame_bytes = 417;      // 144 * 128000 / 44100
    if (kind == Mp3Frame::MPEG2_LAYER3) {
        version_layer = 0xF3;  // MPEG-2 Layer III, no CRC
        rate_byte = 0x80;      // bitrate index 8 (64 kbps), 22.05 kHz
        frame_bytes = 208;     // 72 * 64000 / 22050
    } else if (kind == Mp3Frame::MPEG1_LAYER2) {
        version_layer = 0xFD;  // MPEG-1 Layer II, no CRC
        rate_byte = 0x80;      // bitrate index 8 (128 kbps), 44.1 kHz
    }
    for (size_t i = 0; i < count; i++) {
        mp3.push_back(0xFF);
        mp3.push_back(version_layer);
        mp3.push_back(rate_byte);
        mp3.push_back(stereo ? 0x00 : 0xC0);  // stereo or single channel
        mp3.insert(mp3.end(), frame_bytes - 4, 0);
    }
}

// ============================================================================
// Ogg synthesis
// ============================================================================

// Minimal Ogg page: 27-byte header plus a one-entry segment table lacing the
// whole first packet (all packets used here are shorter than 255 bytes)
static std::vector<uint8_t> make_ogg_page(const std::vector<uint8_t>& first_packet) {
    std::vector<uint8_t> page;
    page.insert(page.end(), {'O', 'g', 'g', 'S'});
    page.push_back(0);              // stream structure version
    page.push_back(0x02);           // header type: beginning of stream
    page.insert(page.end(), 8, 0);  // granule position
    push_u32le(page, 0x1D0DECAF);   // serial number
    push_u32le(page, 0);            // page sequence number
    push_u32le(page, 0);            // CRC (not validated by detection)
    page.push_back(1);              // segment count
    page.push_back(static_cast<uint8_t>(first_packet.size()));  // lacing value
    page.insert(page.end(), first_packet.begin(), first_packet.end());
    return page;
}

// First packets per codec: FLAC, Opus, Vorbis
static std::vector<uint8_t> ogg_flac_packet() {
    return {0x7F, 'F', 'L', 'A', 'C', 1, 0, 0, 1, 'f', 'L', 'a', 'C'};
}

static std::vector<uint8_t> opus_head_packet() {
    return {'O', 'p', 'u', 's', 'H', 'e', 'a', 'd', 1, 2, 0x38, 0x01, 0x80, 0xBB, 0, 0, 0, 0, 0};
}

static std::vector<uint8_t> vorbis_id_packet() {
    return {0x01, 'v', 'o', 'r', 'b', 'i', 's', 0, 0, 0, 0, 2};
}

// Runs content detection on an exact-size heap copy of the first n bytes so the
// sanitizer build catches any read past the provided length
static AudioFileType detect_prefix(const std::vector<uint8_t>& bytes, size_t n) {
    n = std::min(n, bytes.size());
    std::vector<uint8_t> copy(bytes.begin(), bytes.begin() + static_cast<ptrdiff_t>(n));
    return detect_audio_file_type_from_content(copy.data(), copy.size());
}

// ============================================================================
// Capturing listener + loop pump
// ============================================================================

/// @brief DecoderListener that records everything it receives.
/// PCM and stream infos arrive on the decoder thread (mutex-guarded);
/// state changes arrive on the test thread via loop(), so `states` is
/// accessed without a lock.
class CaptureListener : public DecoderListener {
public:
    void on_stream_info(const AudioStreamInfo& info) override {
        std::lock_guard<std::mutex> lock(this->mtx_);
        this->infos_.push_back(info);
    }

    size_t on_audio_write(const uint8_t* data, size_t length, uint32_t timeout_ms) override {
        size_t take = std::min(length, this->max_consume);
        {
            std::lock_guard<std::mutex> lock(this->mtx_);
            this->last_write_timeout_ms_ = timeout_ms;
            this->pcm_.insert(this->pcm_.end(), data, data + take);
        }
        if (this->consume_delay_ms > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(this->consume_delay_ms));
        }
        return take;
    }

    void on_state_change(DecoderState state) override {
        this->states.push_back(state);
        if (this->on_state) {
            this->on_state(state);
        }
    }

    std::vector<uint8_t> pcm() const {
        std::lock_guard<std::mutex> lock(this->mtx_);
        return this->pcm_;
    }

    size_t pcm_size() const {
        std::lock_guard<std::mutex> lock(this->mtx_);
        return this->pcm_.size();
    }

    std::vector<AudioStreamInfo> infos() const {
        std::lock_guard<std::mutex> lock(this->mtx_);
        return this->infos_;
    }

    uint32_t last_write_timeout_ms() const {
        std::lock_guard<std::mutex> lock(this->mtx_);
        return this->last_write_timeout_ms_;
    }

    bool saw_state(DecoderState s) const {
        return std::find(this->states.begin(), this->states.end(), s) != this->states.end();
    }

    void reset_capture() {
        std::lock_guard<std::mutex> lock(this->mtx_);
        this->pcm_.clear();
        this->infos_.clear();
        this->states.clear();
    }

    // Test knobs / test-thread-only capture
    std::function<void(DecoderState)> on_state;  // extra hook, runs on the loop thread
    std::vector<DecoderState> states;            // loop-thread callbacks, in order
    size_t max_consume{SIZE_MAX};                // backpressure: max bytes accepted per write
    uint32_t consume_delay_ms{0};                // throttle: sleep before accepting

private:
    mutable std::mutex mtx_;
    std::vector<uint8_t> pcm_;
    std::vector<AudioStreamInfo> infos_;
    uint32_t last_write_timeout_ms_{0};
};

// Pump src.loop() until pred() holds or timeout_ms elapses.
static bool pump_until(DecoderSource& src, const std::function<bool()>& pred,
                       uint32_t timeout_ms = 15000) {
    uint64_t deadline = now_ms() + timeout_ms;
    while (now_ms() < deadline) {
        src.loop();
        if (pred()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}

/// @brief Waits until an endless stream backs up all the way to the server
/// The server always has data to send, so once its send count holds still for longer than
/// any HTTP-idle backoff, nothing is reading the socket: the reader is parked in its wait
/// for ring buffer space, not polling the network. Use with a listener that consumes
/// nothing, so the ring buffer never drains.
///
/// A failed playback also goes still, once the reader hangs up, so leaving PLAYING or
/// losing the connection fails the wait rather than passing for backpressure.
template <typename Server>
static bool wait_for_backpressure(DecoderSource& src, const Server& server,
                                  uint32_t timeout_ms = 15000) {
    static constexpr uint64_t STILL_MS = 500;  // well past the reader's 100 ms idle cap
    uint64_t deadline = now_ms() + timeout_ms;
    size_t last = server.bytes_sent();
    uint64_t still_since = now_ms();
    while (now_ms() < deadline) {
        src.loop();
        if (src.state() != DecoderState::PLAYING || server.client_disconnected()) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        size_t sent = server.bytes_sent();
        if (sent != last) {
            last = sent;
            still_since = now_ms();
        } else if (now_ms() - still_since >= STILL_MS) {
            return true;
        }
    }
    return false;
}

// Pump until the listener has observed a terminal state (IDLE after PLAYING,
// or FAILED at any point).
static bool pump_to_completion(DecoderSource& src, const CaptureListener& listener,
                               uint32_t timeout_ms = 15000) {
    return pump_until(
        src,
        [&]() {
            return listener.saw_state(DecoderState::FAILED) ||
                   (listener.saw_state(DecoderState::PLAYING) &&
                    listener.saw_state(DecoderState::IDLE));
        },
        timeout_ms);
}

// ============================================================================
// Minimal loopback HTTP server for the play_url() tests
// ============================================================================

/// @brief Single-threaded HTTP/1.1 server bound to 127.0.0.1:<ephemeral>.
/// Serves the same configured response to every connection, optionally
/// throttled or endless, and records what it observed for assertions.
class TestHttpServer {
public:
    struct Response {
        std::string status{"200 OK"};
        std::string content_type{"audio/wav"};  // empty string: omit the header
        std::vector<uint8_t> body;
        std::vector<uint8_t> infinite_pattern;  // non-empty: after body, loop this forever
        size_t chunk_size{0};                   // 0: send everything in one call
        uint32_t chunk_delay_ms{0};
        // After the body, hold the connection open without sending anything more until
        // stop(). No Content-Length is sent, so the client cannot tell the body has ended.
        bool stall_after_body{false};
        bool keep_alive{false};  // serve further requests on the connection instead of closing
    };

    ~TestHttpServer() {
        this->stop();
    }

    bool start(Response response) {
        this->response_ = std::move(response);
        this->listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        if (this->listen_fd_ < 0) {
            return false;
        }
        int one = 1;
        ::setsockopt(this->listen_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        if (::bind(this->listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
            ::listen(this->listen_fd_, 4) != 0) {
            ::close(this->listen_fd_);
            this->listen_fd_ = -1;
            return false;
        }
        socklen_t addr_len = sizeof(addr);
        if (::getsockname(this->listen_fd_, reinterpret_cast<sockaddr*>(&addr), &addr_len) != 0) {
            ::close(this->listen_fd_);
            this->listen_fd_ = -1;
            return false;
        }
        this->port_ = ntohs(addr.sin_port);

        this->running_.store(true);
        this->thread_ = std::thread([this]() { this->serve_loop(); });
        return true;
    }

    void stop() {
        this->running_.store(false);
        // serve_loop() only observes running_ between blocking syscalls, so a thread parked
        // in send() to a peer that stopped reading but has not hung up would never see the
        // stop and join() would hang forever. Shutting the accepted socket down from here
        // makes that send() fail immediately, so a failing test fails fast instead of
        // wedging until the ctest timeout.
        int conn = this->conn_fd_.load();
        if (conn >= 0) {
            ::shutdown(conn, SHUT_RDWR);
        }
        if (this->thread_.joinable()) {
            this->thread_.join();
        }
        if (this->listen_fd_ >= 0) {
            ::close(this->listen_fd_);
            this->listen_fd_ = -1;
        }
    }

    std::string url(const std::string& path) const {
        return "http://127.0.0.1:" + std::to_string(this->port_) + path;
    }

    // True once a send() failed because the client hung up mid-body
    bool client_disconnected() const {
        return this->client_disconnected_.load();
    }

    // Connections accepted and requests answered since start()
    int connections() const {
        return this->connections_.load();
    }
    int requests() const {
        return this->requests_.load();
    }
    // Body bytes the client has taken off the socket's send side since start()
    size_t bytes_sent() const {
        return this->bytes_sent_.load();
    }
    // Head of every request answered since start(), oldest first
    std::vector<std::string> request_heads() const {
        std::lock_guard<std::mutex> lock(this->heads_mutex_);
        return this->request_heads_;
    }

private:
    void serve_loop() {
        while (this->running_.load()) {
            pollfd pfd{};
            pfd.fd = this->listen_fd_;
            pfd.events = POLLIN;
            int r = ::poll(&pfd, 1, 50);
            if (r <= 0) {
                continue;
            }
            int conn = ::accept(this->listen_fd_, nullptr, nullptr);
            if (conn < 0) {
                continue;
            }
            this->connections_.fetch_add(1);
#ifdef SO_NOSIGPIPE
            int one = 1;
            ::setsockopt(conn, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
            // Published so stop() can unblock a send() that is stuck on this connection
            this->conn_fd_.store(conn);
            this->handle(conn);
            this->conn_fd_.store(-1);
            ::close(conn);
        }
    }

    // Send everything or report the client hung up
    bool send_all(int conn, const uint8_t* data, size_t len) {
        size_t off = 0;
        while (off < len && this->running_.load()) {
#ifdef MSG_NOSIGNAL
            ssize_t n = ::send(conn, data + off, len - off, MSG_NOSIGNAL);
#else
            ssize_t n = ::send(conn, data + off, len - off, 0);
#endif
            if (n <= 0) {
                this->client_disconnected_.store(true);
                return false;
            }
            off += static_cast<size_t>(n);
            this->bytes_sent_.fetch_add(static_cast<size_t>(n));
        }
        return off == len;
    }

    // Serves requests on one connection: just the first, or with keep_alive every one the
    // client sends until it hangs up or goes idle
    void handle(int conn) {
        bool first = true;
        while (this->respond(conn, first) && this->response_.keep_alive &&
               this->response_.infinite_pattern.empty()) {
            first = false;
        }
    }

    // Reads one request and sends the response; false once the connection is finished
    bool respond(int conn, bool first) {
        // Read the request head (discarded; every request gets the same response)
        char buf[2048];
        std::string request;
        uint64_t deadline = now_ms() + 5000;
        while (this->running_.load() && now_ms() < deadline &&
               request.find("\r\n\r\n") == std::string::npos) {
            pollfd pfd{};
            pfd.fd = conn;
            pfd.events = POLLIN;
            if (::poll(&pfd, 1, 50) <= 0) {
                continue;
            }
            ssize_t n = ::recv(conn, buf, sizeof(buf), 0);
            if (n <= 0) {
                return false;
            }
            request.append(buf, static_cast<size_t>(n));
        }

        if (request.find("\r\n\r\n") == std::string::npos && !first) {
            return false;  // an idle keep-alive connection, not a request
        }
        this->requests_.fetch_add(1);
        {
            std::lock_guard<std::mutex> lock(this->heads_mutex_);
            this->request_heads_.push_back(request.substr(0, request.find("\r\n\r\n")));
        }

        const Response& resp = this->response_;
        const bool endless = !resp.infinite_pattern.empty();

        std::string head = "HTTP/1.1 " + resp.status + "\r\n";
        if (!resp.content_type.empty()) {
            head += "Content-Type: " + resp.content_type + "\r\n";
        }
        if (!endless && !resp.stall_after_body) {
            head += "Content-Length: " + std::to_string(resp.body.size()) + "\r\n";
        }
        head += resp.keep_alive ? "Connection: keep-alive\r\n\r\n" : "Connection: close\r\n\r\n";
        if (!this->send_all(conn, reinterpret_cast<const uint8_t*>(head.data()), head.size())) {
            return false;
        }

        // Finite body, optionally throttled
        size_t chunk = resp.chunk_size == 0 ? resp.body.size() : resp.chunk_size;
        size_t off = 0;
        while (off < resp.body.size() && this->running_.load()) {
            size_t n = std::min(chunk, resp.body.size() - off);
            if (!this->send_all(conn, resp.body.data() + off, n)) {
                return false;
            }
            off += n;
            if (resp.chunk_delay_ms > 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(resp.chunk_delay_ms));
            }
        }

        // Stalled tail: nothing more is sent, but the connection stays open until stop()
        while (resp.stall_after_body && this->running_.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }

        // Endless tail: keep streaming until the client disconnects or stop()
        while (endless && this->running_.load()) {
            if (!this->send_all(conn, resp.infinite_pattern.data(), resp.infinite_pattern.size())) {
                return false;
            }
            if (resp.chunk_delay_ms > 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(resp.chunk_delay_ms));
            }
        }
        return true;
    }

    // Struct fields
    Response response_;
    std::thread thread_;
    mutable std::mutex heads_mutex_;
    std::vector<std::string> request_heads_;  // guarded by heads_mutex_

    // size_t / atomic fields
    std::atomic<size_t> bytes_sent_{0};
    std::atomic<int> connections_{0};
    std::atomic<int> requests_{0};
    /// @brief Accepted connection currently being served, or -1; see stop()
    std::atomic<int> conn_fd_{-1};
    std::atomic<bool> client_disconnected_{false};
    std::atomic<bool> running_{false};

    // 32-bit and smaller fields
    int listen_fd_{-1};
    uint16_t port_{0};
};

// ============================================================================
// File type detection
// ============================================================================

static bool test_detect_content_type() {
    struct Case {
        const char* content_type;
        const char* url;
        AudioFileType expected;
    };
    const Case cases[] = {
        // One accepted MIME type per codec: FLAC, MP3, Opus, Vorbis, WAV
        {"audio/flac", nullptr, AudioFileType::FLAC},
        {"audio/x-flac", nullptr, AudioFileType::FLAC},
        {"audio/mpeg", nullptr, AudioFileType::MP3},
        {"audio/mp3", nullptr, AudioFileType::MP3},
        {"audio/x-mpeg", nullptr, AudioFileType::MP3},
        {"audio/opus", nullptr, AudioFileType::OPUS},
        {"audio/vorbis", nullptr, AudioFileType::VORBIS},
        {"audio/wav", nullptr, AudioFileType::WAV},
        {"audio/x-wav", nullptr, AudioFileType::WAV},
        {"audio/wave", nullptr, AudioFileType::WAV},
        {"audio/vnd.wave", nullptr, AudioFileType::WAV},
        {"audio/vnd.wave; codec=1", "http://x.example/chime", AudioFileType::WAV},
        {"Audio/Vnd.Wave; codec=1", "http://x.example/chime?token=1", AudioFileType::WAV},

        // Parameters and case-insensitivity
        {"audio/mpeg; charset=UTF-8", nullptr, AudioFileType::MP3},
        {"Audio/MPEG", nullptr, AudioFileType::MP3},
        {"AUDIO/FLAC", nullptr, AudioFileType::FLAC},

        // M3U playlist types must NOT be detected as MP3 even though they
        // contain the substring "audio/mpeg" (regression: playlists were
        // fed to the MP3 decoder)
        {"audio/mpegurl", nullptr, AudioFileType::NONE},
        {"audio/x-mpegurl", nullptr, AudioFileType::NONE},
        {"application/vnd.apple.mpegurl", nullptr, AudioFileType::NONE},
        {"audio/mpegurl", "http://radio.example/listen.m3u", AudioFileType::NONE},

        // Ogg container classification: an explicit opus token means Opus,
        // any other Ogg type is Vorbis. "notopus" must not match the token.
        {"audio/ogg;codecs=opus", nullptr, AudioFileType::OPUS},
        {"application/ogg; codecs=\"opus\"", nullptr, AudioFileType::OPUS},
        {"AUDIO/OGG;CODECS=OPUS", nullptr, AudioFileType::OPUS},
        {"audio/ogg;codecs=notopus", nullptr, AudioFileType::VORBIS},
        {"audio/ogg;codecs=vorbis", nullptr, AudioFileType::VORBIS},
        {"audio/ogg", nullptr, AudioFileType::VORBIS},
        {"application/ogg", nullptr, AudioFileType::VORBIS},

        // Unknown types with no usable URL
        {"text/html", nullptr, AudioFileType::NONE},
        {"application/octet-stream", nullptr, AudioFileType::NONE},
        {"application/vnd.wave", nullptr, AudioFileType::NONE},
        {"", nullptr, AudioFileType::NONE},
        {nullptr, nullptr, AudioFileType::NONE},

        // Content-Type wins over the URL extension when both are usable
        {"audio/flac", "http://x.example/song.mp3", AudioFileType::FLAC},
    };

    for (const Case& c : cases) {
        AudioFileType got = detect_audio_file_type(c.content_type, c.url);
        if (got != c.expected) {
            std::printf("    content_type='%s' url='%s': got %s, expected %s (line %d)\n",
                        c.content_type != nullptr ? c.content_type : "(null)",
                        c.url != nullptr ? c.url : "(null)", audio_file_type_to_string(got),
                        audio_file_type_to_string(c.expected), __LINE__);
            return false;
        }
    }
    return true;
}

static bool test_detect_url_extension() {
    struct Case {
        const char* content_type;
        const char* url;
        AudioFileType expected;
    };
    const Case cases[] = {
        // Extension fallback per codec: FLAC, MP3, Opus, Vorbis, WAV
        {nullptr, "http://x.example/song.flac", AudioFileType::FLAC},
        {nullptr, "http://x.example/song.mp3", AudioFileType::MP3},
        {nullptr, "http://x.example/song.opus", AudioFileType::OPUS},
        {nullptr, "http://x.example/song.ogg", AudioFileType::VORBIS},
        {nullptr, "http://x.example/song.wav", AudioFileType::WAV},

        // Unusable Content-Type falls back to the extension
        {"application/octet-stream", "http://x.example/song.wav", AudioFileType::WAV},

        // Case-insensitive extensions
        {nullptr, "http://x.example/SONG.MP3", AudioFileType::MP3},
        {nullptr, "http://x.example/song.Flac", AudioFileType::FLAC},

        // Query strings are excluded from extension matching, even when the
        // query itself looks like a filename
        {nullptr, "http://x.example/song.mp3?session=1", AudioFileType::MP3},
        {nullptr, "http://x.example/a.flac?next=b.mp3", AudioFileType::FLAC},
        {nullptr, "http://x.example/stream?file=song.mp3", AudioFileType::NONE},

        // No usable extension
        {nullptr, "http://x.example/stream", AudioFileType::NONE},
        {nullptr, "http://x.example/song.aac", AudioFileType::NONE},
        {nullptr, "http://x.example/playlist.m3u8", AudioFileType::NONE},
        {nullptr, "", AudioFileType::NONE},
    };

    for (const Case& c : cases) {
        AudioFileType got = detect_audio_file_type(c.content_type, c.url);
        if (got != c.expected) {
            std::printf("    content_type='%s' url='%s': got %s, expected %s\n",
                        c.content_type != nullptr ? c.content_type : "(null)", c.url,
                        audio_file_type_to_string(got), audio_file_type_to_string(c.expected));
            return false;
        }
    }
    return true;
}

static bool test_detect_content_signatures() {
    // Positive detection per codec from minimal synthetic headers:
    // FLAC, MP3, Opus, Vorbis, WAV

    // FLAC: native marker followed by a STREAMINFO block header
    std::vector<uint8_t> flac = {'f', 'L', 'a', 'C', 0x00, 0x00, 0x00, 0x22};
    CHECK(detect_audio_file_type_from_content(flac.data(), flac.size()) == AudioFileType::FLAC);
    CHECK(detect_prefix(flac, 4) == AudioFileType::FLAC);  // marker alone suffices

    // FLAC: Ogg-encapsulated (first packet begins \x7fFLAC)
    std::vector<uint8_t> ogg_flac = make_ogg_page(ogg_flac_packet());
    CHECK(detect_audio_file_type_from_content(ogg_flac.data(), ogg_flac.size()) ==
          AudioFileType::FLAC);

    // MP3: ID3v2 tag
    std::vector<uint8_t> id3 = {'I', 'D', '3', 4, 0, 0, 0, 0, 0x02, 0x00};
    CHECK(detect_audio_file_type_from_content(id3.data(), id3.size()) == AudioFileType::MP3);
    CHECK(detect_prefix(id3, 3) == AudioFileType::MP3);

    // MP3: bare frame sync with valid header fields (MPEG1 Layer III,
    // 128 kbps, 44.1 kHz)
    std::vector<uint8_t> mp3 = {0xFF, 0xFB, 0x90, 0x64, 0x00, 0x00};
    CHECK(detect_audio_file_type_from_content(mp3.data(), mp3.size()) == AudioFileType::MP3);
    CHECK(detect_prefix(mp3, 3) == AudioFileType::MP3);

    // Opus: Ogg page whose first packet begins OpusHead
    std::vector<uint8_t> opus = make_ogg_page(opus_head_packet());
    CHECK(detect_audio_file_type_from_content(opus.data(), opus.size()) == AudioFileType::OPUS);

    // Vorbis: Ogg page whose first packet begins \x01vorbis
    std::vector<uint8_t> vorbis = make_ogg_page(vorbis_id_packet());
    CHECK(detect_audio_file_type_from_content(vorbis.data(), vorbis.size()) ==
          AudioFileType::VORBIS);

    // WAV: RIFF/WAVE, header alone and a full file
    std::vector<uint8_t> wav_header = make_wav_header(2, 44100, 1000);
    CHECK(detect_audio_file_type_from_content(wav_header.data(), wav_header.size()) ==
          AudioFileType::WAV);
    std::vector<uint8_t> wav = make_wav(1, 16000, 64);
    CHECK(detect_audio_file_type_from_content(wav.data(), wav.size()) == AudioFileType::WAV);

    // The recommended byte count covers every signature above
    CHECK(ogg_flac.size() <= DETECT_CONTENT_RECOMMENDED_BYTES);
    CHECK(opus.size() <= DETECT_CONTENT_RECOMMENDED_BYTES);
    CHECK(vorbis.size() <= DETECT_CONTENT_RECOMMENDED_BYTES);
    return true;
}

static bool test_detect_content_short_buffers() {
    // Null and empty input
    CHECK(detect_audio_file_type_from_content(nullptr, 0) == AudioFileType::NONE);
    CHECK(detect_audio_file_type_from_content(nullptr, 16) == AudioFileType::NONE);

    // WAV needs RIFF + WAVE: every prefix short of 12 bytes is NONE
    std::vector<uint8_t> wav = make_wav(1, 8000, 16);
    for (size_t n = 0; n <= 4; n++) {
        CHECK(detect_prefix(wav, n) == AudioFileType::NONE);
    }
    CHECK(detect_prefix(wav, 11) == AudioFileType::NONE);
    CHECK(detect_prefix(wav, 12) == AudioFileType::WAV);

    // FLAC marker cut short
    std::vector<uint8_t> flac = {'f', 'L', 'a', 'C'};
    CHECK(detect_prefix(flac, 3) == AudioFileType::NONE);

    // MP3: ID3 cut short; frame sync without its validated header byte
    std::vector<uint8_t> id3 = {'I', 'D', '3'};
    CHECK(detect_prefix(id3, 2) == AudioFileType::NONE);
    std::vector<uint8_t> sync = {0xFF, 0xFB};
    CHECK(detect_audio_file_type_from_content(sync.data(), sync.size()) == AudioFileType::NONE);

    // Ogg page truncated at every interesting boundary: inside the magic,
    // before the segment count, inside the segment table, inside the first
    // packet's codec magic. The packet payload starts at 28 (27-byte header
    // plus the single lacing value).
    std::vector<uint8_t> opus = make_ogg_page(opus_head_packet());
    for (size_t n = 0; n <= 4; n++) {
        CHECK(detect_prefix(opus, n) == AudioFileType::NONE);
    }
    CHECK(detect_prefix(opus, 26) == AudioFileType::NONE);
    CHECK(detect_prefix(opus, 27) == AudioFileType::NONE);
    CHECK(detect_prefix(opus, 28 + 4) == AudioFileType::NONE);   // "Opus" only
    CHECK(detect_prefix(opus, 28 + 8) == AudioFileType::OPUS);   // full magic

    // Header claiming a 200-entry segment table but truncated inside it
    std::vector<uint8_t> truncated(opus.begin(), opus.begin() + 27);
    truncated[26] = 200;
    truncated.insert(truncated.end(), 3, 0);
    CHECK(detect_audio_file_type_from_content(truncated.data(), truncated.size()) ==
          AudioFileType::NONE);
    return true;
}

static bool test_detect_content_false_positives() {
    // Plain ASCII, including the classic real-world case of an M3U playlist
    const char* m3u = "#EXTM3U\nhttp://radio.example/real-stream\n";
    CHECK(detect_audio_file_type_from_content(reinterpret_cast<const uint8_t*>(m3u),
                                              std::strlen(m3u)) == AudioFileType::NONE);
    const char* text = "The quick brown fox jumps over the lazy dog.";
    CHECK(detect_audio_file_type_from_content(reinterpret_cast<const uint8_t*>(text),
                                              std::strlen(text)) == AudioFileType::NONE);

    // Arbitrary bytes: LCG noise whose first byte matches no magic, and the
    // 0xA5 fill pattern the pipeline failure tests feed the decoder
    std::vector<uint8_t> noise;
    uint32_t lcg = 0xDEADBEEF;
    for (size_t i = 0; i < 64; i++) {
        lcg = lcg * 1103515245U + 12345U;
        noise.push_back(static_cast<uint8_t>(lcg >> 16));
    }
    noise[0] = 0x00;
    CHECK(detect_audio_file_type_from_content(noise.data(), noise.size()) == AudioFileType::NONE);
    std::vector<uint8_t> fill(64, 0xA5);
    CHECK(detect_audio_file_type_from_content(fill.data(), fill.size()) == AudioFileType::NONE);

    // 0xFF not followed by the remaining 3 sync bits
    std::vector<uint8_t> no_sync = {0xFF, 0x00, 0x90, 0x00};
    CHECK(detect_audio_file_type_from_content(no_sync.data(), no_sync.size()) ==
          AudioFileType::NONE);
    std::vector<uint8_t> almost_sync = {0xFF, 0xDF, 0x90, 0x00};  // top bits 110
    CHECK(detect_audio_file_type_from_content(almost_sync.data(), almost_sync.size()) ==
          AudioFileType::NONE);

    // Valid sync but each MPEG header field reserved/invalid in turn
    std::vector<uint8_t> bad_version = {0xFF, 0xEB, 0x90, 0x00};
    CHECK(detect_audio_file_type_from_content(bad_version.data(), bad_version.size()) ==
          AudioFileType::NONE);
    std::vector<uint8_t> bad_layer = {0xFF, 0xF9, 0x90, 0x00};
    CHECK(detect_audio_file_type_from_content(bad_layer.data(), bad_layer.size()) ==
          AudioFileType::NONE);
    // A valid MPEG-1 Layer II header: real MPEG audio, but not decodable as MP3
    std::vector<uint8_t> layer_ii = {0xFF, 0xFD, 0x90, 0x00};
    CHECK(detect_audio_file_type_from_content(layer_ii.data(), layer_ii.size()) ==
          AudioFileType::NONE);
    std::vector<uint8_t> bad_bitrate = {0xFF, 0xFB, 0xF0, 0x00};
    CHECK(detect_audio_file_type_from_content(bad_bitrate.data(), bad_bitrate.size()) ==
          AudioFileType::NONE);
    std::vector<uint8_t> bad_sample_rate = {0xFF, 0xFB, 0x9C, 0x00};
    CHECK(detect_audio_file_type_from_content(bad_sample_rate.data(), bad_sample_rate.size()) ==
          AudioFileType::NONE);

    // Ogg page whose first packet is no supported codec
    std::vector<uint8_t> unknown = make_ogg_page({'j', 'u', 'n', 'k', 'j', 'u', 'n', 'k'});
    CHECK(detect_audio_file_type_from_content(unknown.data(), unknown.size()) ==
          AudioFileType::NONE);
    return true;
}

// ============================================================================
// AudioStreamInfo
// ============================================================================

static bool test_stream_info() {
    // Default: 16-bit mono 16 kHz
    AudioStreamInfo def;
    CHECK_EQ(def.get_bits_per_sample(), 16);
    CHECK_EQ(def.get_channels(), 1);
    CHECK_EQ(def.get_sample_rate(), 16000u);

    // 16-bit stereo: a frame is 4 bytes
    AudioStreamInfo cd(16, 2, 44100);
    CHECK_EQ(cd.frames_to_bytes(1), 4u);
    CHECK_EQ(cd.frames_to_bytes(441), 1764u);
    CHECK_EQ(cd.samples_to_bytes(3), 6u);

    // 24-bit rounds up to 3 bytes per sample
    AudioStreamInfo hires(24, 2, 96000);
    CHECK_EQ(hires.samples_to_bytes(10), 30u);
    CHECK_EQ(hires.frames_to_bytes(10), 60u);

    // Equality covers every field
    CHECK(cd == AudioStreamInfo(16, 2, 44100));
    CHECK(cd != AudioStreamInfo(24, 2, 44100));
    CHECK(cd != AudioStreamInfo(16, 1, 44100));
    CHECK(cd != AudioStreamInfo(16, 2, 48000));
    return true;
}

// ============================================================================
// TransferBuffer
// ============================================================================

static bool test_transfer_buffer() {
    TransferBuffer buf;
    CHECK(buf.allocate(64));
    CHECK_EQ(buf.capacity(), 64u);
    CHECK_EQ(buf.available(), 0u);
    CHECK_EQ(buf.free(), 64u);
    CHECK(buf.get_buffer_start() == buf.get_buffer_end());

    // Commit 10 bytes
    uint8_t pattern[10];
    for (size_t i = 0; i < sizeof(pattern); i++) {
        pattern[i] = static_cast<uint8_t>(i + 1);
    }
    std::memcpy(buf.get_buffer_end(), pattern, sizeof(pattern));
    buf.increase_length(sizeof(pattern));
    CHECK_EQ(buf.available(), 10u);
    CHECK_EQ(buf.free(), 54u);

    // Partial consume advances the start cursor without reclaiming space:
    // free() stays fixed until the buffer fully drains (no memmove compaction)
    buf.decrease_length(4);
    CHECK_EQ(buf.available(), 6u);
    CHECK_EQ(buf.free(), 54u);
    CHECK_EQ(buf.get_buffer_start()[0], 5);
    CHECK(std::memcmp(buf.get_buffer_start(), pattern + 4, 6) == 0);

    // Full drain resets the start pointer, reclaiming the whole allocation
    buf.decrease_length(6);
    CHECK_EQ(buf.available(), 0u);
    CHECK_EQ(buf.free(), 64u);

    // decrease_length clamps to the available length
    buf.increase_length(5);
    buf.decrease_length(100);
    CHECK_EQ(buf.available(), 0u);
    CHECK_EQ(buf.free(), 64u);

    // reallocate preserves unconsumed data and the start-cursor offset
    std::memcpy(buf.get_buffer_end(), pattern, sizeof(pattern));
    buf.increase_length(sizeof(pattern));
    buf.decrease_length(3);  // start cursor now at offset 3
    CHECK(buf.reallocate(128));
    CHECK_EQ(buf.capacity(), 128u);
    CHECK_EQ(buf.available(), 7u);
    CHECK(std::memcmp(buf.get_buffer_start(), pattern + 3, 7) == 0);
    CHECK_EQ(buf.free(), 128u - 3u - 7u);
    return true;
}

// ============================================================================
// RingBuffer
// ============================================================================

static bool test_ring_buffer_write_acquire() {
    // Both sides of the zero-copy API on one thread: regions point into storage, never cross
    // its end, and stay invisible to the consumer until committed; data comes back in order
    // across the wrap; a wait with nothing to do sleeps for its timeout instead of spinning.
    uint8_t pattern[64];
    for (size_t i = 0; i < sizeof(pattern); i++) {
        pattern[i] = static_cast<uint8_t>(i * 7 + 3);
    }
    RingBuffer rb;

    // Nothing allocated: every entry point reports empty rather than touching storage
    uint8_t* dest = nullptr;
    size_t space = 0;
    rb.write_acquire(&dest, &space, 16, 0);
    CHECK(dest == nullptr);
    CHECK_EQ(space, 0u);
    CHECK(!rb.allocated());
    CHECK(!rb.reset());

    CHECK(rb.create(64));
    CHECK(rb.allocated());
    CHECK_EQ(rb.available(), 0u);

    // Empty, with no wait: no data, at once
    const uint8_t* data = nullptr;
    size_t len = 0;
    rb.receive_acquire(&data, &len, 64, 0);
    CHECK(data == nullptr);
    CHECK_EQ(len, 0u);

    // max_len caps the region; an uncommitted region is not readable
    rb.write_acquire(&dest, &space, 16, 0);
    CHECK(dest != nullptr);
    CHECK_EQ(space, 16u);
    CHECK_EQ(rb.available(), 0u);

    // Acquiring again without committing hands back the same region
    uint8_t* again = nullptr;
    rb.write_acquire(&again, &space, 64, 0);
    CHECK(again == dest);
    CHECK_EQ(space, 64u);
    uint8_t* storage = dest;

    // A partial commit publishes only what was written
    std::memcpy(dest, pattern, 40);
    rb.write_commit(40);
    CHECK_EQ(rb.available(), 40u);
    rb.write_commit(0);
    CHECK_EQ(rb.available(), 40u);
    // A commit with nothing acquired, or for more than was acquired, cannot overrun
    rb.write_commit(8);
    CHECK_EQ(rb.available(), 40u);

    rb.receive_acquire(&data, &len, 64, 0);
    CHECK(data == storage);
    CHECK_EQ(len, 40u);
    CHECK(std::memcmp(data, pattern, 40) == 0);
    rb.receive_release();
    CHECK_EQ(rb.available(), 0u);

    // Empty again, and the data bit is still up from the commit above, already used. A wait
    // must drop that bit and sleep out its timeout, not return at once and spin.
    uint64_t start = now_ms();
    rb.receive_acquire(&data, &len, 64, 60);
    CHECK(now_ms() - start >= 50);
    CHECK(data == nullptr);

    // Write offset is 40 with the whole buffer free: the region stops at the end of the
    // storage (24 bytes), and the rest of the free space follows from the start
    rb.write_acquire(&dest, &space, 64, 0);
    CHECK(dest == storage + 40);
    CHECK_EQ(space, 24u);
    std::memcpy(dest, pattern, space);
    rb.write_commit(space);
    rb.write_acquire(&dest, &space, 64, 0);
    CHECK(dest == storage);
    CHECK_EQ(space, 40u);
    std::memcpy(dest, pattern + 24, space);
    rb.write_commit(space);
    CHECK_EQ(rb.available(), 64u);

    // Completely full: no region without a wait. The space bit is still up from the release
    // above, so as on the consumer side the wait must sleep out its timeout.
    rb.write_acquire(&dest, &space, 64, 0);
    CHECK(dest == nullptr);
    start = now_ms();
    rb.write_acquire(&dest, &space, 64, 60);
    CHECK(now_ms() - start >= 50);
    CHECK(dest == nullptr);
    CHECK_EQ(space, 0u);

    // The consumer gets the two halves in order
    rb.receive_acquire(&data, &len, 64, 0);
    CHECK_EQ(len, 24u);
    CHECK(std::memcmp(data, pattern, 24) == 0);
    rb.receive_release();
    rb.receive_acquire(&data, &len, 64, 0);
    CHECK_EQ(len, 40u);
    CHECK(std::memcmp(data, pattern + 24, 40) == 0);

    // reset() discards buffered data and the outstanding view, and rewinds to the start
    CHECK(rb.reset());
    CHECK_EQ(rb.available(), 0u);
    rb.receive_release();
    CHECK_EQ(rb.available(), 0u);
    rb.write_acquire(&dest, &space, 64, 0);
    CHECK(dest == storage);
    CHECK_EQ(space, 64u);

    // An acquire that hands out nothing also takes back the region before it: committing
    // the earlier region's length then publishes nothing
    rb.write_acquire(&dest, &space, 0, 0);
    CHECK(dest == nullptr);
    rb.write_commit(64);
    CHECK_EQ(rb.available(), 0u);

    // A zero-length commit leaves the region acquired, so a retry into it still publishes
    rb.write_acquire(&dest, &space, 8, 0);
    CHECK_EQ(space, 8u);
    rb.write_commit(0);
    rb.write_commit(8);
    CHECK_EQ(rb.available(), 8u);

    rb.release();
    CHECK(!rb.allocated());
    CHECK_EQ(rb.available(), 0u);
    rb.write_acquire(&dest, &space, 1, 0);
    CHECK(dest == nullptr);
    return true;
}

static bool test_ring_buffer_threaded_zero_copy() {
    // Multi-byte producer and consumer threads with random region sizes, partial commits and
    // an odd buffer size, so wraps land on every alignment. Any byte dropped, duplicated or
    // reordered breaks the comparison, and under ThreadSanitizer it checks that the index
    // orderings publish the data. Lost wake-ups are the ping-pong and one-byte tests' job.
    static constexpr size_t TOTAL = 256 * 1024;
    static constexpr size_t RB_SIZE = 1021;

    RingBuffer rb;
    CHECK(rb.create(RB_SIZE));

    std::atomic<bool> producer_failed{false};
    std::thread producer([&]() {
        uint32_t lcg = 0xBADC0DE;
        uint32_t chunk_rng = 7;
        size_t sent = 0;
        uint64_t deadline = now_ms() + 30000;
        while (sent < TOTAL && now_ms() < deadline) {
            chunk_rng = chunk_rng * 1103515245U + 12345U;
            size_t want = std::min<size_t>(1 + (chunk_rng >> 16) % 700, TOTAL - sent);
            uint8_t* dest = nullptr;
            size_t space = 0;
            rb.write_acquire(&dest, &space, want, 100);
            if (dest == nullptr) {
                continue;
            }
            // Commit less than was offered now and then, as a short socket read would
            size_t fill = (chunk_rng & 1U) ? space : (space + 1) / 2;
            for (size_t i = 0; i < fill; i++) {
                lcg = lcg * 1103515245U + 12345U;
                dest[i] = static_cast<uint8_t>(lcg >> 16);
            }
            rb.write_commit(fill);
            sent += fill;
        }
        if (sent != TOTAL) {
            producer_failed.store(true);
        }
    });

    uint32_t lcg = 0xBADC0DE;
    size_t received = 0;
    bool mismatch = false;
    uint64_t deadline = now_ms() + 30000;
    while (received < TOTAL && now_ms() < deadline) {
        const uint8_t* data = nullptr;
        size_t len = 0;
        rb.receive_acquire(&data, &len, 333, 100);
        if (data == nullptr) {
            continue;
        }
        for (size_t i = 0; i < len; i++) {
            lcg = lcg * 1103515245U + 12345U;
            if (data[i] != static_cast<uint8_t>(lcg >> 16)) {
                mismatch = true;
                break;
            }
        }
        received += len;
        rb.receive_release();
        if (mismatch) {
            break;
        }
    }
    producer.join();

    CHECK(!producer_failed.load());
    CHECK(!mismatch);
    CHECK_EQ(received, TOTAL);
    CHECK_EQ(rb.available(), 0u);
    return true;
}

/// Puts one byte, retrying until there is space. Counts waits that ran most of their
/// timeout, and gives up once any stall has been counted so a failing test cannot hang.
/// @return true if the byte was put
static bool rb_put_byte(RingBuffer& rb, uint8_t value, uint32_t timeout_ms,
                        std::atomic<size_t>& stalls) {
    while (stalls.load() == 0) {
        uint8_t* dest = nullptr;
        size_t space = 0;
        uint64_t start = now_ms();
        rb.write_acquire(&dest, &space, 1, timeout_ms);
        if (now_ms() - start >= timeout_ms / 2) {
            stalls.fetch_add(1);
        }
        if (dest != nullptr) {
            *dest = value;
            rb.write_commit(1);
            return true;
        }
    }
    return false;
}

/// Takes one byte, retrying until there is data; stalls are handled as in rb_put_byte()
/// @return true if a byte was taken into value
static bool rb_get_byte(RingBuffer& rb, uint8_t& value, uint32_t timeout_ms,
                        std::atomic<size_t>& stalls) {
    while (stalls.load() == 0) {
        const uint8_t* data = nullptr;
        size_t len = 0;
        uint64_t start = now_ms();
        rb.receive_acquire(&data, &len, 1, timeout_ms);
        if (now_ms() - start >= timeout_ms / 2) {
            stalls.fetch_add(1);
        }
        if (data != nullptr) {
            value = *data;
            rb.receive_release();
            return true;
        }
    }
    return false;
}

static bool test_ring_buffer_ping_pong() {
    // Two one-byte rings passed back and forth, so on every round each thread goes to sleep
    // waiting for data just as the other commits it. Only the consumer side sleeps here (a
    // ring is always empty when it is written), but its tight lock-step is what catches a
    // commit that sets the data bit before publishing the index: measured, about 6 runs in
    // 10, against at most 2 in 10 for the one-byte stream. A lost wake-up loses no data but
    // sits out the whole 2 s timeout, which counts as a stall.
    static constexpr size_t ROUNDS = 20000;
    static constexpr uint32_t TIMEOUT_MS = 2000;

    RingBuffer ping;
    RingBuffer pong;
    CHECK(ping.create(1));
    CHECK(pong.create(1));
    std::atomic<size_t> stalls{0};

    std::thread peer([&]() {
        for (size_t i = 0; i < ROUNDS; i++) {
            uint8_t value = 0;
            if (!rb_get_byte(ping, value, TIMEOUT_MS, stalls) ||
                !rb_put_byte(pong, static_cast<uint8_t>(value + 1), TIMEOUT_MS, stalls)) {
                return;
            }
        }
    });
    bool ok = true;
    size_t rounds = 0;
    for (; rounds < ROUNDS; rounds++) {
        uint8_t value = 0;
        if (!rb_put_byte(ping, static_cast<uint8_t>(rounds), TIMEOUT_MS, stalls) ||
            !rb_get_byte(pong, value, TIMEOUT_MS, stalls)) {
            break;
        }
        ok = ok && (value == static_cast<uint8_t>(rounds + 1));
    }
    peer.join();

    CHECK(ok);
    CHECK_EQ(stalls.load(), 0u);
    CHECK_EQ(rounds, ROUNDS);
    return true;
}

static bool test_ring_buffer_one_byte_stream() {
    // A one-byte ring between a producer and a consumer: after the first byte every put
    // waits for space and every get waits for data, so both sleep paths race their
    // publisher on every byte. A lost wake-up loses no data but sits out the whole 2 s
    // timeout, which rb_put_byte() and rb_get_byte() count as a stall.
    static constexpr size_t ROUNDS = 20000;
    static constexpr uint32_t TIMEOUT_MS = 2000;

    RingBuffer rb;
    CHECK(rb.create(1));
    std::atomic<size_t> stalls{0};

    std::thread producer([&]() {
        for (size_t i = 0; i < ROUNDS; i++) {
            if (!rb_put_byte(rb, static_cast<uint8_t>(i), TIMEOUT_MS, stalls)) {
                return;
            }
        }
    });
    bool ok = true;
    size_t received = 0;
    for (; received < ROUNDS; received++) {
        uint8_t value = 0;
        if (!rb_get_byte(rb, value, TIMEOUT_MS, stalls)) {
            break;
        }
        ok = ok && (value == static_cast<uint8_t>(received));
    }
    producer.join();

    CHECK(ok);
    CHECK_EQ(stalls.load(), 0u);
    CHECK_EQ(received, ROUNDS);
    return true;
}

/// Fills an empty, rewound ring buffer in one region
/// @return true if the whole storage was acquired and committed
static bool fill_ring(RingBuffer& rb) {
    uint8_t* dest = nullptr;
    size_t space = 0;
    rb.write_acquire(&dest, &space, SIZE_MAX, 0);
    if (dest == nullptr) {
        return false;
    }
    std::memset(dest, 0, space);
    rb.write_commit(space);
    return rb.available() == space;
}

static bool test_ring_buffer_wake_writer() {
    // The consumer can cut the producer's wait for space short without freeing any,
    // which is how it gets the producer's attention while the buffer is full.
    RingBuffer rb;

    CHECK(rb.create(64));
    CHECK(fill_ring(rb));

    // Requested before the producer waits: the next wait returns at once, empty-handed
    rb.wake_writer();
    uint8_t* dest = nullptr;
    size_t space = 0;
    uint64_t start = now_ms();
    rb.write_acquire(&dest, &space, 16, 5000);
    CHECK(now_ms() - start < 1000);
    CHECK(dest == nullptr);
    CHECK_EQ(space, 0u);

    // The request was used up: the following wait runs its full course
    start = now_ms();
    rb.write_acquire(&dest, &space, 16, 60);
    CHECK(now_ms() - start >= 50);
    CHECK(dest == nullptr);

    // Requested while the producer is already asleep
    std::atomic<uint64_t> waited_ms{0};
    std::atomic<bool> got_space{true};
    std::thread producer([&]() {
        uint8_t* d = nullptr;
        size_t n = 0;
        uint64_t t = now_ms();
        rb.write_acquire(&d, &n, 16, 5000);
        waited_ms.store(now_ms() - t);
        got_space.store(d != nullptr);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    rb.wake_writer();
    producer.join();
    CHECK(waited_ms.load() < 2000);
    CHECK(!got_space.load());

    // The request that ended that wait was used up with it: the next wait runs its course
    start = now_ms();
    rb.write_acquire(&dest, &space, 16, 60);
    CHECK(now_ms() - start >= 50);
    CHECK(dest == nullptr);

    // Nothing was written or freed along the way
    CHECK_EQ(rb.available(), 64u);

    // reset() drops a pending request along with the data: after refilling, the wait
    // runs its full course instead of being cut short by a request from before the reset
    rb.wake_writer();
    CHECK(rb.reset());
    CHECK(fill_ring(rb));
    start = now_ms();
    rb.write_acquire(&dest, &space, 16, 60);
    CHECK(now_ms() - start >= 50);
    CHECK(dest == nullptr);
    return true;
}

// ============================================================================
// EventFlags (host implementation)
// ============================================================================

static bool test_event_flags() {
    EventFlags flags;
    CHECK(flags.create());
    CHECK_EQ(flags.get(), 0u);

    // set / get / clear
    flags.set(0x5);
    CHECK_EQ(flags.get(), 0x5u);
    flags.clear(0x4);
    CHECK_EQ(flags.get(), 0x1u);

    // Already-set bit: wait returns immediately without clearing
    CHECK_EQ(flags.wait(0x1, false, false, 1000) & 0x1u, 0x1u);
    CHECK_EQ(flags.get(), 0x1u);

    // clear_on_exit clears only the waited bits
    flags.set(0x2);
    uint32_t bits = flags.wait(0x2, false, true, 1000);
    CHECK_EQ(bits & 0x2u, 0x2u);
    CHECK_EQ(flags.get(), 0x1u);

    // wait-any returns when one of several bits is set
    flags.clear(0xFF);
    flags.set(0x8);
    CHECK_EQ(flags.wait(0xC, false, false, 1000) & 0xCu, 0x8u);

    // Timeout: an unset bit expires after ~timeout_ms with the bit still unset
    flags.clear(0xFF);
    uint64_t start = now_ms();
    bits = flags.wait(0x10, false, false, 50);
    uint64_t elapsed = now_ms() - start;
    CHECK_EQ(bits & 0x10u, 0u);
    CHECK(elapsed >= 40);
    CHECK(elapsed < 5000);

    // Zero timeout returns immediately
    start = now_ms();
    bits = flags.wait(0x10, false, false, 0);
    CHECK_EQ(bits & 0x10u, 0u);
    CHECK(now_ms() - start < 1000);

    // wait-all blocks until every bit is set (second bit arrives from
    // another thread) and clear_on_exit then clears both
    flags.clear(0xFF);
    flags.set(0x1);
    std::thread setter([&flags]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        flags.set(0x2);
    });
    bits = flags.wait(0x3, true, true, 10000);
    setter.join();
    CHECK_EQ(bits & 0x3u, 0x3u);
    CHECK_EQ(flags.get() & 0x3u, 0u);
    return true;
}

// ============================================================================
// DecoderSource: play_buffer() path
// ============================================================================

static bool test_play_buffer_validation() {
    std::vector<uint8_t> wav = make_wav(1, 16000, 256);

    // No listener: play_*() must fail immediately (regression: they used to
    // spawn threads that decoded into a null listener)
    {
        DecoderSource src;
        CHECK(!src.play_buffer(wav.data(), wav.size(), AudioFileType::WAV));
        CHECK(!src.play_url("http://127.0.0.1:9/nothing.mp3"));
        CHECK(src.state() == DecoderState::IDLE);
    }

    // Invalid arguments with a listener set: rejected synchronously, no state
    // change, no callbacks on a later loop()
    {
        CaptureListener listener;
        DecoderSource src;
        src.set_listener(&listener);
        CHECK(!src.play_buffer(nullptr, wav.size(), AudioFileType::WAV));
        CHECK(!src.play_buffer(wav.data(), 0, AudioFileType::WAV));
        CHECK(!src.play_buffer(wav.data(), wav.size(), AudioFileType::NONE));
        CHECK(src.state() == DecoderState::IDLE);
        for (int i = 0; i < 10; i++) {
            src.loop();
        }
        CHECK(listener.states.empty());
        CHECK_EQ(listener.pcm_size(), 0u);
    }
    return true;
}

static bool test_play_buffer_passthrough() {
    // WAV in, identical PCM out: exercises the full buffer-path pipeline
    // (decoder thread, output staging, listener delivery, state machine)
    struct Case {
        uint8_t channels;
        uint32_t sample_rate;
        size_t frames;
    };
    const Case cases[] = {
        {2, 44100, 4096},
        {1, 22050, 3333},  // odd frame count, mono
    };

    for (const Case& c : cases) {
        std::vector<uint8_t> payload;
        std::vector<uint8_t> wav = make_wav(c.channels, c.sample_rate, c.frames, &payload);

        CaptureListener listener;
        DecoderConfig config;
        config.audio_write_timeout_ms = 7;  // recognizable value, checked below
        DecoderSource src(config);
        src.set_listener(&listener);

        CHECK(src.play_buffer(wav.data(), wav.size(), AudioFileType::WAV));
        CHECK(pump_to_completion(src, listener));

        // Exactly one PLAYING then one IDLE, in order
        CHECK_EQ(listener.states.size(), 2u);
        CHECK(listener.states[0] == DecoderState::PLAYING);
        CHECK(listener.states[1] == DecoderState::IDLE);
        CHECK(src.state() == DecoderState::IDLE);

        // Stream info fired exactly once with the WAV header's format
        std::vector<AudioStreamInfo> infos = listener.infos();
        CHECK_EQ(infos.size(), 1u);
        CHECK(infos[0] == AudioStreamInfo(16, c.channels, c.sample_rate));

        // Bit-exact PCM pass-through
        std::vector<uint8_t> pcm = listener.pcm();
        CHECK_EQ(pcm.size(), payload.size());
        CHECK(pcm == payload);

        // on_audio_write() received the configured timeout
        CHECK_EQ(listener.last_write_timeout_ms(), 7u);
    }
    return true;
}

static bool test_play_buffer_autodetect() {
    // The WAV pass-through round trip, driven through the auto-detect overload:
    // no AudioFileType supplied, the content identifies itself
    std::vector<uint8_t> payload;
    std::vector<uint8_t> wav = make_wav(2, 44100, 4096, &payload);

    CaptureListener listener;
    DecoderSource src;
    src.set_listener(&listener);

    CHECK(src.play_buffer(wav.data(), wav.size()));
    CHECK(pump_to_completion(src, listener));

    CHECK_EQ(listener.states.size(), 2u);
    CHECK(listener.states[0] == DecoderState::PLAYING);
    CHECK(listener.states[1] == DecoderState::IDLE);
    std::vector<AudioStreamInfo> infos = listener.infos();
    CHECK_EQ(infos.size(), 1u);
    CHECK(infos[0] == AudioStreamInfo(16, 2, 44100));
    CHECK(listener.pcm() == payload);

    // Undetectable content: rejected synchronously, no state change, no
    // callbacks on a later loop()
    listener.reset_capture();
    std::vector<uint8_t> garbage(512, 0xA5);
    CHECK(!src.play_buffer(garbage.data(), garbage.size()));
    CHECK(!src.play_buffer(nullptr, 16));
    CHECK(!src.play_buffer(wav.data(), 0));
    CHECK(src.state() == DecoderState::IDLE);
    for (int i = 0; i < 10; i++) {
        src.loop();
    }
    CHECK(listener.states.empty());
    CHECK_EQ(listener.pcm_size(), 0u);
    return true;
}

static bool test_play_buffer_backpressure() {
    // A listener that accepts only a sliver per call forces the decoder to
    // retry with the unconsumed remainder; output must still be bit-exact.
    std::vector<uint8_t> payload;
    std::vector<uint8_t> wav = make_wav(2, 48000, 8192, &payload);

    CaptureListener listener;
    listener.max_consume = 97;  // deliberately odd and small
    DecoderSource src;
    src.set_listener(&listener);

    CHECK(src.play_buffer(wav.data(), wav.size(), AudioFileType::WAV));
    CHECK(pump_to_completion(src, listener, 30000));

    CHECK(src.state() == DecoderState::IDLE);
    std::vector<uint8_t> pcm = listener.pcm();
    CHECK_EQ(pcm.size(), payload.size());
    CHECK(pcm == payload);
    return true;
}

static bool test_play_buffer_stop_deferred() {
    // stop() mid-playback: state() flips to IDLE synchronously, but the
    // on_state_change(IDLE) callback is deferred to the next loop() call.
    std::vector<uint8_t> payload;
    std::vector<uint8_t> wav = make_wav(2, 44100, 131072, &payload);  // 512 KiB of PCM

    CaptureListener listener;
    listener.max_consume = 2048;
    listener.consume_delay_ms = 1;  // keep playback alive while we stop it
    DecoderSource src;
    src.set_listener(&listener);

    CHECK(src.play_buffer(wav.data(), wav.size(), AudioFileType::WAV));
    CHECK(pump_until(src, [&]() { return listener.saw_state(DecoderState::PLAYING); }));

    src.stop();
    CHECK(src.state() == DecoderState::IDLE);
    CHECK(!listener.saw_state(DecoderState::IDLE));  // callback not fired yet

    src.loop();
    CHECK_EQ(listener.states.size(), 2u);
    CHECK(listener.states[1] == DecoderState::IDLE);

    // Playback genuinely stopped early
    CHECK(listener.pcm_size() < payload.size());

    // Redundant stop() while already IDLE stays IDLE with no extra callback
    src.stop();
    src.loop();
    CHECK_EQ(listener.states.size(), 2u);
    return true;
}

static bool test_stop_from_callback() {
    // The header documents that calling stop() from on_state_change() is safe;
    // the re-entrancy guard must prevent deadlock or recursion.
    std::vector<uint8_t> wav = make_wav(2, 44100, 131072);

    CaptureListener listener;
    listener.max_consume = 2048;
    listener.consume_delay_ms = 1;
    DecoderSource src;
    src.set_listener(&listener);
    listener.on_state = [&src](DecoderState s) {
        if (s == DecoderState::PLAYING) {
            src.stop();  // re-entrant: called from inside loop()
        }
    };

    CHECK(src.play_buffer(wav.data(), wav.size(), AudioFileType::WAV));
    CHECK(pump_until(src, [&]() { return listener.saw_state(DecoderState::IDLE); }));
    CHECK(src.state() == DecoderState::IDLE);
    CHECK_EQ(listener.states.size(), 2u);
    CHECK(listener.states[0] == DecoderState::PLAYING);
    CHECK(listener.states[1] == DecoderState::IDLE);
    return true;
}

static bool test_play_buffer_failure_and_reuse() {
    // One DecoderSource across several plays: success, garbage failure,
    // then success again. Each stream must get its own on_stream_info and
    // bit-exact PCM; the FAILED transition must be recoverable.
    CaptureListener listener;
    DecoderSource src;
    src.set_listener(&listener);

    std::vector<uint8_t> payload_a;
    std::vector<uint8_t> wav_a = make_wav(2, 44100, 2048, &payload_a, 0xAAAA1111);
    CHECK(src.play_buffer(wav_a.data(), wav_a.size(), AudioFileType::WAV));
    CHECK(pump_to_completion(src, listener));
    CHECK(src.state() == DecoderState::IDLE);
    CHECK(listener.infos().size() == 1 && listener.infos()[0] == AudioStreamInfo(16, 2, 44100));
    CHECK(listener.pcm() == payload_a);

    // Garbage that is not a RIFF file: the decoder gives up and reports FAILED
    listener.reset_capture();
    std::vector<uint8_t> garbage(8192, 0xA5);
    CHECK(src.play_buffer(garbage.data(), garbage.size(), AudioFileType::WAV));
    CHECK(pump_until(src, [&]() { return listener.saw_state(DecoderState::FAILED); }));
    CHECK(src.state() == DecoderState::FAILED);
    CHECK_EQ(listener.pcm_size(), 0u);  // no audio invented from garbage

    // Reuse after FAILED: a different stream on the same source plays fine
    listener.reset_capture();
    std::vector<uint8_t> payload_b;
    std::vector<uint8_t> wav_b = make_wav(1, 8000, 1000, &payload_b, 0xBBBB2222);
    CHECK(src.play_buffer(wav_b.data(), wav_b.size(), AudioFileType::WAV));
    CHECK(pump_to_completion(src, listener));
    CHECK(src.state() == DecoderState::IDLE);
    std::vector<AudioStreamInfo> infos = listener.infos();
    CHECK_EQ(infos.size(), 1u);
    CHECK(infos[0] == AudioStreamInfo(16, 1, 8000));
    CHECK(listener.pcm() == payload_b);
    return true;
}

static bool test_destructor_while_playing() {
    // Destroying an actively playing DecoderSource must join its threads
    // cleanly (no crash, no leak -- run under sanitizers to verify).
    std::vector<uint8_t> wav = make_wav(2, 44100, 131072);

    CaptureListener listener;
    listener.max_consume = 2048;
    listener.consume_delay_ms = 1;
    {
        DecoderSource src;
        src.set_listener(&listener);
        CHECK(src.play_buffer(wav.data(), wav.size(), AudioFileType::WAV));
        CHECK(pump_until(src, [&]() { return listener.saw_state(DecoderState::PLAYING); }));
        // ~DecoderSource() runs here, mid-decode
    }
    return true;
}

// ============================================================================
// DecoderSource: play_url() path
// ============================================================================

static bool check_play_url_stream(const char* content_type) {
    // Full HTTP pipeline with the file type coming from Content-Type alone
    // (the URL path has no extension): PCM must arrive bit-exact and the
    // stream must end in IDLE.
    std::vector<uint8_t> payload;
    std::vector<uint8_t> wav = make_wav(2, 44100, 8192, &payload);

    TestHttpServer::Response resp;
    resp.content_type = content_type;
    resp.body = wav;
    resp.chunk_size = 4096;  // stream in pieces so the ring buffer matters
    TestHttpServer server;
    CHECK(server.start(resp));

    CaptureListener listener;
    DecoderSource src;
    src.set_listener(&listener);
    CHECK(src.play_url(server.url("/stream")));
    CHECK(pump_to_completion(src, listener));

    CHECK(!listener.saw_state(DecoderState::FAILED));
    CHECK(src.state() == DecoderState::IDLE);
    std::vector<AudioStreamInfo> infos = listener.infos();
    CHECK_EQ(infos.size(), 1u);
    CHECK(infos[0] == AudioStreamInfo(16, 2, 44100));
    std::vector<uint8_t> pcm = listener.pcm();
    CHECK_EQ(pcm.size(), payload.size());
    CHECK(pcm == payload);

    src.stop();
    server.stop();
    return true;
}

static bool test_play_url_stream() {
    return check_play_url_stream("audio/wav") && check_play_url_stream("audio/vnd.wave; codec=1");
}

static bool check_flac_round_trip(uint8_t channels, size_t frames, bool url, size_t chunk_size,
                                  bool streaminfo = true) {
    std::vector<uint8_t> payload;
    std::vector<uint8_t> flac = make_flac(channels, frames, 4096, &payload);
    if (!streaminfo) {
        // Frames only, as when joining a multicast stream mid-way. micro-flac reads the
        // format from the first frame and holds that frame back at HEADER_READY.
        flac.erase(flac.begin(), flac.begin() + 4 + 4 + 34);  // magic, STREAMINFO
    }

    CaptureListener listener;
    DecoderSource src;
    src.set_listener(&listener);
    TestHttpServer server;
    if (url) {
        TestHttpServer::Response resp;
        resp.content_type = "audio/flac";
        resp.body = flac;
        resp.chunk_size = chunk_size;
        CHECK(server.start(resp));
        CHECK(src.play_url(server.url("/stream")));
    } else {
        CHECK(src.play_buffer(flac.data(), flac.size(), AudioFileType::FLAC));
    }
    CHECK(pump_to_completion(src, listener));

    CHECK(!listener.saw_state(DecoderState::FAILED));
    CHECK(src.state() == DecoderState::IDLE);
    std::vector<AudioStreamInfo> infos = listener.infos();
    CHECK_EQ(infos.size(), 1u);
    CHECK(infos[0] == AudioStreamInfo(16, channels, 44100));
    std::vector<uint8_t> pcm = listener.pcm();
    CHECK_EQ(pcm.size(), payload.size());
    CHECK(pcm == payload);

    src.stop();
    if (url) {
        server.stop();
    }
    return true;
}

static bool test_flac_round_trip() {
    // FLAC through both paths, PCM bit-exact, ending in a frame shorter than the block size.
    // The odd HTTP chunk sizes leave the ring buffer empty mid-frame, so the decoder runs
    // out of input partway through frames and must pick them up where it left off.
    return check_flac_round_trip(2, 10000, false, 0) &&   // const buffer, stereo
           check_flac_round_trip(1, 5000, false, 0) &&    // const buffer, mono
           check_flac_round_trip(2, 10000, true, 777) &&  // HTTP, stereo
           check_flac_round_trip(1, 5000, true, 13)       // HTTP, mono, tiny chunks
#ifdef MD_TEST_FLAC_NO_STREAMINFO
           // No STREAMINFO: a single frame, held back whole until the input runs out, and
           // several frames over HTTP
           && check_flac_round_trip(2, 3000, false, 0, false) &&
           check_flac_round_trip(2, 10000, true, 777, false)
#endif
        ;
}

static bool test_flac_header_error_fails_at_once() {
    // An error before the stream info is known latches in micro-flac, so retrying is
    // pointless: the first decode() call must fail rather than mark it potentially failed
    std::vector<uint8_t> flac = make_flac(2, 4096, 4096);
    flac[7] = 33;  // STREAMINFO length: the spec fixes it at 34

    CaptureListener listener;
    AudioDecoder decoder(64 * 1024);
    decoder.set_source(flac.data(), flac.size());
    CHECK(decoder.start(AudioFileType::FLAC));
    CHECK(decoder.decode(true, &listener, 0) == AudioDecoderState::FAILED);
    CHECK(listener.pcm().empty());
    return true;
}

static bool test_flac_recovers_after_corrupt_frame() {
    // A frame with a broken sync code is dropped and decoding resumes at the next frame.
    // micro-flac 0.4.0 checks for a sync code every 5 bytes after an error, and micro-flac
    // before 0.3.0 skips the previous frame's length, so frames of 4020 bytes (1002 stereo
    // samples, a multiple of 5) let both land on the next frame.
    constexpr uint16_t BLOCK = 1002;
    constexpr size_t FRAME_BYTES = 8 + 2 * (1 + 2 * BLOCK) + 2;  // header, subframes, CRC
    constexpr size_t FIRST_FRAME = 4 + 4 + 34;                   // magic, STREAMINFO
    constexpr size_t SAMPLE_BYTES = static_cast<size_t>(BLOCK) * 2 * 2;
    static_assert(FRAME_BYTES % 5 == 0, "frame length must keep the resync aligned");

    std::vector<uint8_t> payload;
    std::vector<uint8_t> flac = make_flac(2, 4 * BLOCK, BLOCK, &payload);
    CHECK(flac[FIRST_FRAME + FRAME_BYTES] == 0xFF);
    flac[FIRST_FRAME + FRAME_BYTES] = 0x00;  // frame 1's sync code

    CaptureListener listener;
    DecoderSource src;
    src.set_listener(&listener);
    CHECK(src.play_buffer(flac.data(), flac.size(), AudioFileType::FLAC));
    CHECK(pump_to_completion(src, listener));

    CHECK(!listener.saw_state(DecoderState::FAILED));
    CHECK(src.state() == DecoderState::IDLE);
    // Every frame but frame 1
    std::vector<uint8_t> expected(payload.begin(), payload.begin() + SAMPLE_BYTES);
    expected.insert(expected.end(), payload.begin() + 2 * SAMPLE_BYTES, payload.end());
    std::vector<uint8_t> pcm = listener.pcm();
    CHECK_EQ(pcm.size(), expected.size());
    CHECK(pcm == expected);
    return true;
}

static bool test_flac_corrupt_tail() {
    // Garbage after the last frame. micro-flac before 0.3.0 reports the previous frame's
    // length as consumed, more than is left; that must not move the input cursor past the
    // end (the sanitizer build catches the over-read). Either ending is fine, but every
    // frame before the garbage must come out.
    std::vector<uint8_t> payload;
    std::vector<uint8_t> flac = make_flac(2, 8192, 4096, &payload);
    flac.insert(flac.end(), {0x12, 0x34, 0x56, 0x78, 0x9A});

    CaptureListener listener;
    DecoderSource src;
    src.set_listener(&listener);
    CHECK(src.play_buffer(flac.data(), flac.size(), AudioFileType::FLAC));
    CHECK(pump_to_completion(src, listener));
    CHECK(listener.pcm() == payload);
    return true;
}

/// @brief Plays `stereo_frames` 1024-sample stereo FLAC frames followed by mono ones, and checks
/// that the stream fails with every stereo sample delivered
static bool check_flac_format_change(size_t stereo_frames, size_t transfer_buffer_size,
                                     size_t max_consume) {
    std::vector<uint8_t> payload;
    std::vector<uint8_t> flac = make_flac(2, stereo_frames * 1024, 1024, &payload);
    std::vector<uint8_t> mono = make_flac(1, 8 * 1024, 1024);
    flac.insert(flac.end(), mono.begin() + 4 + 4 + 34, mono.end());  // mono frames only

    DecoderConfig config;
    config.transfer_buffer_size = transfer_buffer_size;
    CaptureListener listener;
    listener.max_consume = max_consume;
    DecoderSource src(config);
    src.set_listener(&listener);
    CHECK(src.play_buffer(flac.data(), flac.size(), AudioFileType::FLAC));
    CHECK(pump_to_completion(src, listener));
    CHECK(listener.saw_state(DecoderState::FAILED));
    CHECK_EQ(listener.pcm().size(), payload.size());
    CHECK(listener.pcm() == payload);
    return true;
}

static bool test_flac_format_change_fails() {
    // The listener can't be reconfigured mid-stream, so a frame in a new channel count fails
    // the stream: micro-flac 0.4.x returns STREAM_INFO_CHANGED, the rest FRAME_MISMATCH.
    // Treated as a frame error, FRAME_MISMATCH dropped every later frame and ended the
    // stream as though it had finished. Every frame before the change must come out, even
    // when several fit in the transfer buffer (a stereo frame is 4 KiB), so the decoder must
    // send each frame before decoding the next.
    return check_flac_format_change(3, 8192, SIZE_MAX) &&
           check_flac_format_change(4, 8192, SIZE_MAX) &&
           check_flac_format_change(3, 64 * 1024, SIZE_MAX) &&
           check_flac_format_change(3, 64 * 1024, 333);  // partial writes
}

// ============================================================================
// Encoded clips
//
// The decode benchmark's clips (examples/decode_benchmark/main), each checked against a
// reference decode made by calling the codec directly with a whole-frame output buffer.
// ============================================================================

static std::vector<uint8_t> read_clip(const char* name, const char* dir = MD_TEST_CLIPS_DIR) {
    std::string path = std::string(dir) + "/" + name;
    std::vector<uint8_t> data;
    FILE* f = std::fopen(path.c_str(), "rb");
    if (f == nullptr) {
        std::printf("    cannot open %s\n", path.c_str());
        return data;
    }
    uint8_t chunk[4096];
    size_t n = 0;
    while ((n = std::fread(chunk, 1, sizeof(chunk), f)) > 0) {
        data.insert(data.end(), chunk, chunk + n);
    }
    std::fclose(f);
    return data;
}

// Interleaved 16-bit PCM of an MP3 stream, or empty on any error. Each call gets room for a
// whole MP3 frame, so nothing is ever left pending and the input running out ends the stream.
static std::vector<uint8_t> reference_mp3(const std::vector<uint8_t>& mp3) {
    micro_mp3::Mp3Decoder decoder;
    std::vector<uint8_t> out(micro_mp3::MP3_MIN_OUTPUT_BUFFER_BYTES);
    std::vector<uint8_t> pcm;
    size_t pos = 0;
    int stalls = 0;
    while (pos < mp3.size() && stalls < 2) {
        size_t consumed = 0;
        size_t samples = 0;
        micro_mp3::Mp3Result result = decoder.decode(mp3.data() + pos, mp3.size() - pos,
                                                     out.data(), out.size(), consumed, samples);
        if (result < 0) {
            return {};
        }
        pos += consumed;
        const size_t bytes = samples * decoder.get_channels() * 2;
        pcm.insert(pcm.end(), out.begin(), out.begin() + static_cast<ptrdiff_t>(bytes));
        // A truncated last frame is left buffered: two calls in a row with nothing done
        stalls = (consumed == 0 && samples == 0) ? stalls + 1 : 0;
    }
    return pcm;
}

// Interleaved 16-bit PCM of an Ogg Opus stream, or empty on any error. Each call gets room for
// a 120 ms packet, the longest, so nothing is ever left pending.
static std::vector<uint8_t> reference_opus(const std::vector<uint8_t>& ogg) {
    micro_opus::OggOpusDecoder decoder;
    std::vector<uint8_t> out(static_cast<size_t>(5760) * 2 * 2);  // 120 ms of 48 kHz stereo
    std::vector<uint8_t> pcm;
    size_t pos = 0;
    while (pos < ogg.size()) {
        size_t consumed = 0;
        size_t samples = 0;
        micro_opus::OggOpusResult result = decoder.decode(
            ogg.data() + pos, ogg.size() - pos, out.data(), out.size(), consumed, samples);
        if (result != micro_opus::OGG_OPUS_OK || (consumed == 0 && samples == 0)) {
            return {};
        }
        pos += consumed;
        const size_t bytes = samples * decoder.get_channels() * 2;
        pcm.insert(pcm.end(), out.begin(), out.begin() + static_cast<ptrdiff_t>(bytes));
    }
    return pcm;
}

// Interleaved 16-bit PCM of an Ogg Vorbis stream, or empty on any error. Each call gets room for
// a whole packet (max_output_bytes()), so nothing is ever left pending.
static std::vector<uint8_t> reference_vorbis(const std::vector<uint8_t>& ogg) {
    micro_vorbis::OggVorbisDecoder decoder;
    std::vector<uint8_t> out;
    std::vector<uint8_t> pcm;
    size_t pos = 0;
    while (pos < ogg.size()) {
        size_t consumed = 0;
        size_t bytes = 0;
        micro_vorbis::OggVorbisResult result =
            decoder.decode(ogg.data() + pos, ogg.size() - pos, out.empty() ? nullptr : out.data(),
                           out.size(), consumed, bytes);
        pos += consumed;
        if (result == micro_vorbis::OGG_VORBIS_DECODER_STREAM_INFO_READY) {
            out.resize(decoder.get_pcm_format().max_output_bytes());
        } else if (result == micro_vorbis::OGG_VORBIS_DECODER_END_OF_STREAM) {
            break;
        } else if (result < 0) {
            return {};
        }
        pcm.insert(pcm.end(), out.begin(), out.begin() + static_cast<ptrdiff_t>(bytes));
    }
    return pcm;
}

// Plays an encoded clip through play_buffer() or play_url() and checks the PCM against the
// reference decode
static bool check_clip(const std::vector<uint8_t>& encoded, const std::vector<uint8_t>& reference,
                       AudioFileType type, const char* content_type, const AudioStreamInfo& info,
                       size_t transfer_buffer_size, bool url) {
    CHECK(!encoded.empty());
    CHECK(!reference.empty());

    DecoderConfig config;
    config.transfer_buffer_size = transfer_buffer_size;
    CaptureListener listener;
    listener.max_consume = 333;  // the output buffer rarely empties in one write
    DecoderSource src(config);
    src.set_listener(&listener);
    TestHttpServer server;
    if (url) {
        TestHttpServer::Response resp;
        resp.content_type = content_type;
        resp.body = encoded;
        resp.chunk_size = 777;
        CHECK(server.start(resp));
        CHECK(src.play_url(server.url("/stream")));
    } else {
        CHECK(src.play_buffer(encoded.data(), encoded.size(), type));
    }
    CHECK(pump_to_completion(src, listener, 30000));

    CHECK(!listener.saw_state(DecoderState::FAILED));
    CHECK(src.state() == DecoderState::IDLE);
    std::vector<AudioStreamInfo> infos = listener.infos();
    CHECK_EQ(infos.size(), 1u);
    CHECK(infos[0] == info);
    std::vector<uint8_t> pcm = listener.pcm();
    CHECK_EQ(pcm.size(), reference.size());
    CHECK(pcm == reference);

    src.stop();
    if (url) {
        server.stop();
    }
    return true;
}

static bool test_mp3_clip() {
    // The decoder gives micro-mp3 room for a whole frame per call however small the transfer
    // buffer, so nothing is ever left pending and the stream ends with its last frame
    std::vector<uint8_t> mp3 = read_clip("clip.mp3");
    std::vector<uint8_t> reference = reference_mp3(mp3);
    const AudioStreamInfo info(16, 1, 48000);
    return check_clip(mp3, reference, AudioFileType::MP3, "audio/mpeg", info, 8192, false) &&
           check_clip(mp3, reference, AudioFileType::MP3, "audio/mpeg", info, 16, false) &&
           check_clip(mp3, reference, AudioFileType::MP3, "audio/mpeg", info, 16, true);
}

// Decodes an Opus clip into transfer buffers of each size, from a buffer and from a URL
static bool check_opus_clip(const char* name, const char* dir,
                            std::initializer_list<size_t> transfer_buffer_sizes) {
    std::vector<uint8_t> opus = read_clip(name, dir);
    std::vector<uint8_t> reference = reference_opus(opus);
    const AudioStreamInfo info(16, 1, 48000);
    const char* type = "audio/ogg; codecs=opus";
    for (size_t size : transfer_buffer_sizes) {
        CHECK(check_clip(opus, reference, AudioFileType::OPUS, type, info, size, false));
        CHECK(check_clip(opus, reference, AudioFileType::OPUS, type, info, size, true));
    }
    return true;
}

static bool test_opus_clip() {
    // The clips are mono, so 20 ms is 1920 bytes. clip.opus has 20 ms packets; the others have
    // 60 ms ones, three 20 ms CELT frames or one 60 ms SILK frame (5760 bytes), which every
    // release decodes whole into the default buffer
    return check_opus_clip("clip.opus", MD_TEST_CLIPS_DIR, {8192}) &&
           check_opus_clip("clip_celt_60ms.opus", MD_TEST_DATA_DIR, {8192}) &&
           check_opus_clip("clip_silk_60ms.opus", MD_TEST_DATA_DIR, {8192})
#ifdef MD_TEST_OPUS_SPLITS_PACKETS
           // Smaller buffers split a packet over several calls, so the end of the last one is
           // lost unless the decoder drains it after the input runs out. micro-opus 0.5.x
           // takes any buffer of one sample per channel; 0.6.0 asks for 20 ms (SILK's 60 ms
           // frame in 20 ms parts), and the decoder must grow the buffer to it rather than
           // call it again forever. Older releases, which drop a packet that doesn't fit,
           // skip these.
           && check_opus_clip("clip.opus", MD_TEST_CLIPS_DIR, {1, 500}) &&
           check_opus_clip("clip_celt_60ms.opus", MD_TEST_DATA_DIR, {1, 500, 1920}) &&
           check_opus_clip("clip_silk_60ms.opus", MD_TEST_DATA_DIR, {1, 500, 1920})
#endif
        ;
}

static bool check_mp3_stream(const std::vector<uint8_t>& mp3, bool url, size_t chunk_size,
                             bool expect_failure, const AudioStreamInfo& info,
                             size_t expect_pcm_bytes, size_t transfer_buffer_size = 8192) {
    DecoderConfig config;
    config.transfer_buffer_size = transfer_buffer_size;
    CaptureListener listener;
    DecoderSource src(config);
    src.set_listener(&listener);
    TestHttpServer server;
    if (url) {
        TestHttpServer::Response resp;
        resp.content_type = "audio/mpeg";
        resp.body = mp3;
        resp.chunk_size = chunk_size;
        CHECK(server.start(resp));
        CHECK(src.play_url(server.url("/stream")));
    } else {
        CHECK(src.play_buffer(mp3.data(), mp3.size(), AudioFileType::MP3));
    }
    CHECK(pump_to_completion(src, listener));

    CHECK(listener.saw_state(DecoderState::FAILED) == expect_failure);
    std::vector<AudioStreamInfo> infos = listener.infos();
    CHECK_EQ(infos.size(), 1u);
    CHECK(infos[0] == info);
    std::vector<uint8_t> pcm = listener.pcm();
    CHECK_EQ(pcm.size(), expect_pcm_bytes);
    CHECK(std::all_of(pcm.begin(), pcm.end(), [](uint8_t b) { return b == 0; }));

    src.stop();
    if (url) {
        server.stop();
    }
    return true;
}

static bool test_vorbis_clip() {
    // micro-vorbis (>= 0.2.0) outputs a packet larger than the output buffer over several
    // calls, so the decoder keeps its transfer buffer instead of growing it to a whole packet.
    // The clip is mono: a long block's 1024 samples are 2048 bytes, and a 500-byte transfer
    // buffer splits most packets, the last one included, which needs the drain.
    std::vector<uint8_t> vorbis = read_clip("clip.ogg");
    std::vector<uint8_t> reference = reference_vorbis(vorbis);
    const AudioStreamInfo info(16, 1, 48000);
    const char* type = "audio/ogg";
    return check_clip(vorbis, reference, AudioFileType::VORBIS, type, info, 8192, false) &&
           check_clip(vorbis, reference, AudioFileType::VORBIS, type, info, 8192, true) &&
           check_clip(vorbis, reference, AudioFileType::VORBIS, type, info, 500, false) &&
           check_clip(vorbis, reference, AudioFileType::VORBIS, type, info, 500, true) &&
           // Less than one frame: grown to one at STREAM_INFO_READY
           check_clip(vorbis, reference, AudioFileType::VORBIS, type, info, 1, false);
}

// Ogg page checksum: CRC-32 with polynomial 0x04C11DB7, not reflected, initial value 0
static uint32_t ogg_crc32(const uint8_t* data, size_t len) {
    uint32_t crc = 0;
    for (size_t i = 0; i < len; ++i) {
        crc ^= static_cast<uint32_t>(data[i]) << 24;
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc & 0x80000000u) != 0 ? (crc << 1) ^ 0x04C11DB7u : crc << 1;
        }
    }
    return crc;
}

// Copy of an Ogg Vorbis stream as another link of a chained stream: every page gets the serial
// number serial and a recomputed CRC. A nonzero sample_rate replaces the rate in the
// identification header, which decoding never reads, so the link still decodes. corrupt_setup
// breaks the first codebook's sync pattern in the setup header, so the link is still a valid Ogg
// Vorbis stream to look at but micro-vorbis can't set it up.
static std::vector<uint8_t> ogg_vorbis_link(const std::vector<uint8_t>& ogg, uint32_t serial,
                                            uint32_t sample_rate = 0, bool corrupt_setup = false) {
    std::vector<uint8_t> out = ogg;
    if (corrupt_setup) {
        static const uint8_t SETUP[] = {0x05, 'v', 'o', 'r', 'b', 'i', 's'};
        const size_t at = static_cast<size_t>(
            std::search(out.begin(), out.end(), std::begin(SETUP), std::end(SETUP)) - out.begin());
        if (at + 11 > out.size()) {
            return {};
        }
        // Packet type and "vorbis" (7), codebook count (1), then the sync "BCV" (3)
        for (size_t i = at + 8; i < at + 11; ++i) {
            out[i] = 0;
        }
    }
    size_t pos = 0;
    bool first_page = true;
    while (pos + 27 <= out.size() && std::memcmp(&out[pos], "OggS", 4) == 0) {
        const size_t segments = out[pos + 26];
        if (pos + 27 + segments > out.size()) {
            return {};
        }
        size_t body = 0;
        for (size_t i = 0; i < segments; ++i) {
            body += out[pos + 27 + i];
        }
        const size_t page_len = 27 + segments + body;
        if (pos + page_len > out.size()) {
            return {};
        }
        for (size_t i = 0; i < 4; ++i) {
            out[pos + 14 + i] = static_cast<uint8_t>(serial >> (8 * i));
        }
        if (first_page && sample_rate != 0) {
            // Identification header: packet type, "vorbis", version (4), channels (1), rate (4)
            const size_t rate_pos = pos + 27 + segments + 12;
            for (size_t i = 0; i < 4; ++i) {
                out[rate_pos + i] = static_cast<uint8_t>(sample_rate >> (8 * i));
            }
        }
        std::memset(&out[pos + 22], 0, 4);
        const uint32_t crc = ogg_crc32(&out[pos], page_len);
        for (size_t i = 0; i < 4; ++i) {
            out[pos + 22 + i] = static_cast<uint8_t>(crc >> (8 * i));
        }
        pos += page_len;
        first_page = false;
    }
    if (pos != out.size()) {
        return {};
    }
    return out;
}

static bool test_vorbis_chained() {
    // An Ogg Vorbis radio stream starts a new logical stream at each track change. Each link
    // ends with an end-of-stream page; the decoder resets micro-vorbis there and decodes the
    // next link from its first page, so the listener hears every link and one stream info.
    // Before, the first link's end stopped decoding and the rest of the input was never read.
    std::vector<uint8_t> clip = read_clip("clip.ogg");
    std::vector<uint8_t> link_reference = reference_vorbis(clip);
    CHECK(!link_reference.empty());

    std::vector<uint8_t> chained;
    std::vector<uint8_t> reference;
    for (uint32_t serial : {0x11111111u, 0x22222222u, 0x33333333u}) {
        std::vector<uint8_t> link = ogg_vorbis_link(clip, serial);
        CHECK(!link.empty());
        chained.insert(chained.end(), link.begin(), link.end());
        reference.insert(reference.end(), link_reference.begin(), link_reference.end());
    }

    // Files concatenated as they are keep one serial number for every link
    std::vector<uint8_t> concatenated = clip;
    concatenated.insert(concatenated.end(), clip.begin(), clip.end());
    std::vector<uint8_t> concatenated_reference = link_reference;
    concatenated_reference.insert(concatenated_reference.end(), link_reference.begin(),
                                  link_reference.end());

    // Data after the last link that isn't another one ends the playback cleanly, as it did
    // when the first end-of-stream page stopped decoding
    std::vector<uint8_t> junk_tail = clip;
    junk_tail.insert(junk_tail.end(), 300, 0x5A);

    const AudioStreamInfo info(16, 1, 48000);
    const char* type = "audio/ogg";
    const auto vorbis = AudioFileType::VORBIS;
    // A 500-byte transfer buffer leaves part of each link's last packet pending in
    // micro-vorbis at its end-of-stream page; the URL cases split pages across ring buffer reads
    return check_clip(chained, reference, vorbis, type, info, 8192, false) &&
           check_clip(chained, reference, vorbis, type, info, 8192, true) &&
           check_clip(chained, reference, vorbis, type, info, 500, false) &&
           check_clip(chained, reference, vorbis, type, info, 500, true) &&
           check_clip(concatenated, concatenated_reference, vorbis, type, info, 8192, false) &&
           check_clip(junk_tail, link_reference, vorbis, type, info, 8192, false) &&
           check_clip(junk_tail, link_reference, vorbis, type, info, 8192, true);
}

// Plays an Ogg Vorbis stream that must fail after delivering exactly expect_pcm, in the clip's
// format. A non-empty infinite_pattern is sent after it forever (URL only).
static bool check_vorbis_fails(const std::vector<uint8_t>& ogg,
                               const std::vector<uint8_t>& expect_pcm, bool url,
                               const std::vector<uint8_t>& infinite_pattern = {}) {
    DecoderConfig config;
    CaptureListener listener;
    listener.max_consume = 333;
    DecoderSource src(config);
    src.set_listener(&listener);
    TestHttpServer server;
    if (url) {
        TestHttpServer::Response resp;
        resp.content_type = "audio/ogg";
        resp.body = ogg;
        resp.infinite_pattern = infinite_pattern;
        resp.chunk_size = 777;
        CHECK(server.start(resp));
        CHECK(src.play_url(server.url("/stream")));
    } else {
        CHECK(src.play_buffer(ogg.data(), ogg.size(), AudioFileType::VORBIS));
    }
    CHECK(pump_to_completion(src, listener, 30000));

    CHECK(listener.saw_state(DecoderState::FAILED));
    std::vector<AudioStreamInfo> infos = listener.infos();
    CHECK_EQ(infos.size(), 1u);
    CHECK(infos[0] == AudioStreamInfo(16, 1, 48000));
    std::vector<uint8_t> pcm = listener.pcm();
    CHECK_EQ(pcm.size(), expect_pcm.size());
    CHECK(pcm == expect_pcm);

    src.stop();
    if (url) {
        server.stop();
    }
    return true;
}

static bool test_vorbis_chained_format_change_fails() {
    // The listener can't be reconfigured mid-stream, so a next link in another format fails
    // the playback once every earlier link's audio is out
    std::vector<uint8_t> clip = read_clip("clip.ogg");
    std::vector<uint8_t> reference = reference_vorbis(clip);
    CHECK(!reference.empty());
    std::vector<uint8_t> changed = ogg_vorbis_link(clip, 0x22222222u, 44100);
    CHECK(!changed.empty());
    std::vector<uint8_t> ogg = clip;
    ogg.insert(ogg.end(), changed.begin(), changed.end());
    return check_vorbis_fails(ogg, reference, false) && check_vorbis_fails(ogg, reference, true);
}

// Decodes a clip and then first, from a ring buffer, until all of it has been read; then writes
// second and reports how the playback ended. Splits what follows a link however a test needs.
static bool decode_vorbis_split(const std::vector<uint8_t>& clip, const std::vector<uint8_t>& first,
                                const std::vector<uint8_t>& second, AudioDecoderState& end_state) {
    RingBuffer rb;
    CHECK(rb.create(256 * 1024));
    auto write = [&](const std::vector<uint8_t>& bytes) {
        uint8_t* dest = nullptr;
        size_t space = 0;
        rb.write_acquire(&dest, &space, bytes.size(), 0);
        if (space != bytes.size()) {
            return false;
        }
        std::memcpy(dest, bytes.data(), bytes.size());
        rb.write_commit(bytes.size());
        return true;
    };

    CaptureListener listener;
    AudioDecoder decoder(8192);
    decoder.set_source(&rb);
    CHECK(decoder.start(AudioFileType::VORBIS));
    CHECK(write(clip));
    CHECK(write(first));
    // Decode the whole clip and take all of first before second arrives. The playback may
    // already end there.
    end_state = AudioDecoderState::DECODING;
    for (int i = 0; i < 1000 && rb.available() > 0; i++) {
        end_state = decoder.decode(false, &listener, 0);
        if (end_state != AudioDecoderState::DECODING) {
            return true;
        }
    }
    CHECK_EQ(rb.available(), 0u);
    CHECK(write(second));

    for (int i = 0; i < 1000 && end_state == AudioDecoderState::DECODING; i++) {
        end_state = decoder.decode(true, &listener, 0);
    }
    return true;
}

static bool test_vorbis_failed_next_link_fails() {
    // Data after a link that is another Vorbis stream, but one micro-vorbis can't set up, fails
    // the playback rather than being skipped as trailing data: it would otherwise finish with the
    // link silently dropped. micro-vorbis reports some allocation failures while unpacking the
    // setup header as invalid input too, so this is also how running out of memory there ends.
    std::vector<uint8_t> clip = read_clip("clip.ogg");
    std::vector<uint8_t> reference = reference_vorbis(clip);
    CHECK(!reference.empty());
    std::vector<uint8_t> broken = ogg_vorbis_link(clip, 0x22222222u, 0, true);
    CHECK(broken.size() > 8192);
    // Its headers and a little audio: well under the 64 KiB of trailing data that fails anyway
    std::vector<uint8_t> ogg = clip;
    ogg.insert(ogg.end(), broken.begin(), broken.begin() + 8192);
    CHECK(check_vorbis_fails(ogg, reference, false) && check_vorbis_fails(ogg, reference, true));

    // A next link whose first page has an unsupported Ogg version fails as soon as its page
    // header is read. Whether it is another Vorbis link must not depend on how the input was
    // split: arriving on its own, the header is too short to tell, and the link must still fail
    // once the rest shows a Vorbis identification header.
    std::vector<uint8_t> bad_version_clip = clip;
    bad_version_clip[4] = 1;  // stream structure version of the first page
    std::vector<uint8_t> bad_version = ogg_vorbis_link(bad_version_clip, 0x33333333u);
    CHECK(bad_version.size() > 8192);
    std::vector<uint8_t> header(bad_version.begin(), bad_version.begin() + 27);
    std::vector<uint8_t> rest(bad_version.begin() + 27, bad_version.begin() + 8192);
    AudioDecoderState end_state = AudioDecoderState::DECODING;
    CHECK(decode_vorbis_split(clip, header, rest, end_state));
    CHECK(end_state == AudioDecoderState::FAILED);
    std::vector<uint8_t> whole(bad_version.begin(), bad_version.begin() + 8192);
    CHECK(decode_vorbis_split(clip, whole, {}, end_state));
    CHECK(end_state == AudioDecoderState::FAILED);
    return true;
}

static bool test_vorbis_trailing_data_limit() {
    // Data after the last link that isn't another one is skipped, not decoded, up to 64 KiB.
    // More fails the playback once every link's audio is out. A stream that keeps sending such
    // data, as a radio station whose next track doesn't parse would, must fail rather than
    // play nothing forever; before the skip, the decoder thread spun on the same bytes.
    std::vector<uint8_t> clip = read_clip("clip.ogg");
    std::vector<uint8_t> reference = reference_vorbis(clip);
    CHECK(!reference.empty());
    std::vector<uint8_t> long_tail = clip;
    long_tail.insert(long_tail.end(), 70 * 1024, 0x5A);
    const std::vector<uint8_t> junk(1000, 0x5A);
    CHECK(check_vorbis_fails(long_tail, reference, false) &&
          check_vorbis_fails(long_tail, reference, true) &&
          check_vorbis_fails(clip, reference, true, junk));

    // The limit counts every byte after the link's end, however the input arrives: bytes
    // micro-vorbis took before reporting the error count too
    const std::vector<uint8_t> one_junk_byte(1, 0x5A);
    AudioDecoderState end_state = AudioDecoderState::DECODING;
    CHECK(decode_vorbis_split(clip, one_junk_byte, std::vector<uint8_t>(64 * 1024 - 1, 0x5A),
                              end_state));
    CHECK(end_state == AudioDecoderState::FINISHED);
    CHECK(
        decode_vorbis_split(clip, one_junk_byte, std::vector<uint8_t>(64 * 1024, 0x5A), end_state));
    CHECK(end_state == AudioDecoderState::FAILED);
    return true;
}

static bool test_mp3_format_change_fails() {
    // The listener can't be reconfigured mid-stream, so a change of sample rate or channel
    // count fails the stream at the first frame in the new format. Before, it counted as a
    // recoverable error and the new frames played as the old format.
    constexpr size_t FRAMES = 8;
    constexpr size_t FIRST_PART = FRAMES * 1152 * 2 * 2;  // 16-bit stereo

    std::vector<uint8_t> rate_change;  // 44.1 kHz to 22.05 kHz
    append_mp3_frames(rate_change, Mp3Frame::MPEG1_LAYER3, true, FRAMES);
    append_mp3_frames(rate_change, Mp3Frame::MPEG2_LAYER3, true, FRAMES);
    std::vector<uint8_t> channel_change;  // stereo to mono
    append_mp3_frames(channel_change, Mp3Frame::MPEG1_LAYER3, true, FRAMES);
    append_mp3_frames(channel_change, Mp3Frame::MPEG1_LAYER3, false, FRAMES);

    // One frame before the change. Nothing else is queued with it in a 64 KiB transfer
    // buffer, so it must still reach the listener, stream info first, rather than be taken for
    // a false frame whose format nobody heard.
    std::vector<uint8_t> one_then_change;
    append_mp3_frames(one_then_change, Mp3Frame::MPEG1_LAYER3, true, 1);
    append_mp3_frames(one_then_change, Mp3Frame::MPEG2_LAYER3, true, FRAMES);

    // A 64 KiB transfer buffer holds all the frames before the change (4608 bytes each), and
    // they must all come out before the stream fails
    constexpr size_t BIG = 64 * 1024;
    const AudioStreamInfo info(16, 2, 44100);
    return check_mp3_stream(rate_change, false, 0, true, info, FIRST_PART) &&
           check_mp3_stream(rate_change, true, 13, true, info, FIRST_PART) &&
           check_mp3_stream(channel_change, false, 0, true, info, FIRST_PART) &&
           check_mp3_stream(channel_change, true, 13, true, info, FIRST_PART) &&
           check_mp3_stream(rate_change, false, 0, true, info, FIRST_PART, BIG) &&
           check_mp3_stream(channel_change, true, 13, true, info, FIRST_PART, BIG) &&
           check_mp3_stream(one_then_change, false, 0, true, info, 1152 * 2 * 2, BIG);
}

static bool test_mp3_false_sync_takes_real_format() {
    // A stream joined mid-frame can start with junk that micro-mp3 accepts as a Layer III header,
    // since it doesn't confirm those. Here that false header says 48 kHz and its frame fails to
    // decode; the real stream that follows is 44.1 kHz. Nothing has reached the listener when
    // the real header reports the change, so the stream must play in the real format rather
    // than fail.
    std::vector<uint8_t> mp3 = {0xFF, 0xFB, 0x94, 0x00};  // 48 kHz, 128 kbps: a 384-byte frame
    mp3.insert(mp3.end(), 384 - 4, 0x5A);                // side info that doesn't decode
    constexpr size_t FRAMES = 8;
    append_mp3_frames(mp3, Mp3Frame::MPEG1_LAYER3, true, FRAMES);

    const AudioStreamInfo info(16, 2, 44100);
    const size_t all = FRAMES * 1152 * 2 * 2;
    return check_mp3_stream(mp3, false, 0, false, info, all) &&
           check_mp3_stream(mp3, true, 13, false, info, all) &&
           check_mp3_stream(mp3, true, 417, false, info, all);
}

#ifdef MD_TEST_MP3_LAYER12
/// @brief Decodes an MP3 stream from a ring buffer whose input pauses after pause_at bytes
///
/// The decoder runs a few times while the reader is still connected but has nothing more to
/// give, then gets the rest of the input and runs until it finishes or fails.
static bool play_mp3_with_pause(const std::vector<uint8_t>& mp3, size_t pause_at,
                                CaptureListener& listener, AudioDecoderState& end_state) {
    RingBuffer rb;
    CHECK(rb.create(64 * 1024));
    auto write = [&](size_t from, size_t to) {
        uint8_t* dest = nullptr;
        size_t space = 0;
        rb.write_acquire(&dest, &space, to - from, 0);
        if (space != to - from) {
            return false;
        }
        std::memcpy(dest, mp3.data() + from, space);
        rb.write_commit(space);
        return true;
    };

    AudioDecoder decoder(8192);
    decoder.set_source(&rb);
    CHECK(decoder.start(AudioFileType::MP3));

    CHECK(write(0, pause_at));
    for (int i = 0; i < 3; i++) {
        CHECK(decoder.decode(false, &listener, 0) == AudioDecoderState::DECODING);
    }
    CHECK(write(pause_at, mp3.size()));

    end_state = AudioDecoderState::DECODING;
    for (int i = 0; i < 1000 && end_state == AudioDecoderState::DECODING; i++) {
        end_state = decoder.decode(true, &listener, 0);
    }
    return true;
}
#endif

static bool test_mp3_layer_switch_continues() {
    // A switch from Layer III to Layer II at the same rate and channel count changes nothing
    // the listener hears, so the stream plays on. micro-mp3 holds the first Layer II frame back
    // when it reports the change; it must still come out, last frames included, and also when
    // it is the last frame of the stream. A stream of a single Layer II frame must come out too.
#ifdef MD_TEST_MP3_LAYER12
    constexpr size_t FRAMES = 8;
    std::vector<uint8_t> mp3;
    append_mp3_frames(mp3, Mp3Frame::MPEG1_LAYER3, true, FRAMES);
    append_mp3_frames(mp3, Mp3Frame::MPEG1_LAYER2, true, FRAMES);

    const AudioStreamInfo info(16, 2, 44100);
    const size_t all = 2 * FRAMES * 1152 * 2 * 2;

    // A stream of one Layer II frame: no header follows to confirm it, so micro-mp3 releases
    // it only to a call with no input after everything was consumed without output
    std::vector<uint8_t> one_frame;
    append_mp3_frames(one_frame, Mp3Frame::MPEG1_LAYER2, true, 1);
    const size_t one_frame_pcm = static_cast<size_t>(1152) * 2 * 2;

    CHECK(check_mp3_stream(mp3, false, 0, false, info, all) &&
          check_mp3_stream(mp3, true, 13, false, info, all) &&
          check_mp3_stream(mp3, true, 417, false, info, all) &&
          check_mp3_stream(one_frame, false, 0, false, info, one_frame_pcm) &&
          check_mp3_stream(one_frame, true, 13, false, info, one_frame_pcm));

    // The switched frame as the last one. micro-mp3 takes a layer switch only once the next
    // header confirms it, so the stream ends on that frame plus the first 4 bytes of another.
    // The input pauses partway through the frame, so micro-mp3 buffers it; the
    // STREAM_INFO_CHANGED call then consumes the last of the input and holds the frame, which
    // only the drain at the end of the input outputs.
    constexpr size_t SWITCH_LEAD = 3;
    std::vector<uint8_t> switch_last;
    append_mp3_frames(switch_last, Mp3Frame::MPEG1_LAYER3, true, SWITCH_LEAD);
    append_mp3_frames(switch_last, Mp3Frame::MPEG1_LAYER2, true, 1);
    switch_last.insert(switch_last.end(), {0xFF, 0xFD, 0x80, 0x00});

    CaptureListener listener;
    AudioDecoderState end_state = AudioDecoderState::DECODING;
    CHECK(play_mp3_with_pause(switch_last, switch_last.size() - 200, listener, end_state));
    CHECK(end_state == AudioDecoderState::FINISHED);
    std::vector<AudioStreamInfo> infos = listener.infos();
    CHECK_EQ(infos.size(), 1u);
    CHECK(infos[0] == info);
    CHECK_EQ(listener.pcm_size(), (SWITCH_LEAD + 1) * 1152 * 2 * 2);
    return true;
#else
    return true;  // micro-mp3 before 0.5.0 has no Layer II decoding
#endif
}

static bool test_mp3_input_pause_keeps_layer3() {
    // micro-mp3 takes a call with no input as the end of the stream, and then accepts an
    // unconfirmed header that would start a Layer I/II stream. A Layer III stream joined
    // mid-frame can begin with junk that looks like one. If the input pauses right after that
    // junk, the decoder must wait for more input rather than drain, or it locks onto the false
    // header: the wrong stream format, then a format change that fails the stream.
#ifdef MD_TEST_MP3_LAYER12
    // A Layer II header at 48 kHz (bitrate index 8, 128 kbps: a 384-byte frame), not followed
    // by a header, then junk, then the real Layer III stream at 44.1 kHz
    constexpr size_t FALSE_FRAME = 384;
    constexpr size_t FRAMES = 8;
    std::vector<uint8_t> mp3 = {0xFF, 0xFD, 0x84, 0x00};
    mp3.insert(mp3.end(), FALSE_FRAME - 4 + 50, 0);
    append_mp3_frames(mp3, Mp3Frame::MPEG1_LAYER3, true, FRAMES);

    // The reader stalls right after the false frame, still connected
    CaptureListener listener;
    AudioDecoderState state = AudioDecoderState::DECODING;
    CHECK(play_mp3_with_pause(mp3, FALSE_FRAME, listener, state));
    CHECK(state == AudioDecoderState::FINISHED);
    std::vector<AudioStreamInfo> infos = listener.infos();
    CHECK_EQ(infos.size(), 1u);
    CHECK(infos[0] == AudioStreamInfo(16, 2, 44100));
    CHECK_EQ(listener.pcm_size(), FRAMES * 1152 * 2 * 2);
#endif
    return true;
}

static bool check_wav_tiny_transfer_buffer(uint8_t channels, bool url) {
    // A transfer buffer smaller than one WAV frame: micro-wav (>= 0.2.1) outputs whole frames
    // only and returns WAV_DECODER_WARNING_OUTPUT_TOO_SMALL for less, so the decoder must
    // grow the buffer before the first call
    DecoderConfig config;
    config.transfer_buffer_size = 16;

    std::vector<uint8_t> payload;
    std::vector<uint8_t> wav = make_wav(channels, 16000, 3001, &payload);

    CaptureListener listener;
    // Takes part of a frame at a time, so the output buffer's free space never lands on a
    // frame boundary
    listener.max_consume = 333;
    DecoderSource src(config);
    src.set_listener(&listener);
    TestHttpServer server;
    if (url) {
        TestHttpServer::Response resp;
        resp.content_type = "audio/wav";
        resp.body = wav;
        resp.chunk_size = 777;  // splits frames across ring buffer reads
        CHECK(server.start(resp));
        CHECK(src.play_url(server.url("/stream")));
    } else {
        CHECK(src.play_buffer(wav.data(), wav.size(), AudioFileType::WAV));
    }
    CHECK(pump_to_completion(src, listener));

    CHECK(!listener.saw_state(DecoderState::FAILED));
    std::vector<AudioStreamInfo> infos = listener.infos();
    CHECK_EQ(infos.size(), 1u);
    CHECK(infos[0] == AudioStreamInfo(16, channels, 16000));
    std::vector<uint8_t> pcm = listener.pcm();
    CHECK_EQ(pcm.size(), payload.size());
    CHECK(pcm == payload);

    src.stop();
    if (url) {
        server.stop();
    }
    return true;
}

static bool test_wav_tiny_transfer_buffer() {
    // 3 channels: 6-byte frames, which don't divide the buffer. 32 channels: micro-wav's
    // largest, 64-byte frames at 16 bits.
    return check_wav_tiny_transfer_buffer(3, false) && check_wav_tiny_transfer_buffer(3, true) &&
           check_wav_tiny_transfer_buffer(32, false) && check_wav_tiny_transfer_buffer(32, true);
}

static bool test_play_url_small_ring_buffer() {
    // A ring buffer far smaller than the stream, with a slow listener, keeps the ring
    // full and makes the reader's reads land on every wrap alignment: the HTTP client
    // writes into short regions at the end of the storage, and the reader spends most of
    // its time waiting for space. The payload must still arrive bit-exact.
    DecoderConfig config;
    config.ring_buffer_size = 1021;
    config.http_rx_buffer_size = 300;
    config.transfer_buffer_size = 512;

    std::vector<uint8_t> payload;
    std::vector<uint8_t> wav = make_wav(2, 44100, 8192, &payload);

    TestHttpServer::Response resp;
    resp.content_type = "audio/wav";
    resp.body = wav;
    resp.chunk_size = 777;
    TestHttpServer server;
    CHECK(server.start(resp));

    CaptureListener listener;
    listener.max_consume = 333;
    listener.consume_delay_ms = 1;
    DecoderSource src(config);
    src.set_listener(&listener);
    CHECK(src.play_url(server.url("/stream")));
    CHECK(pump_to_completion(src, listener));

    CHECK(!listener.saw_state(DecoderState::FAILED));
    CHECK(src.state() == DecoderState::IDLE);
    std::vector<uint8_t> pcm = listener.pcm();
    CHECK_EQ(pcm.size(), payload.size());
    CHECK(pcm == payload);

    src.stop();
    server.stop();
    return true;
}

static bool test_play_url_persistent_ring_buffer_reuse() {
    // With persistent_ring_buffer the same storage carries every playback, and reset() is
    // all that stands between the next stream and whatever the last one left behind. Stop a
    // live stream while a stalled listener has the ring full of unread data, then play a
    // finite one: it must come out bit-exact, with nothing from the first stream in front
    // of it.
    DecoderConfig config;
    config.persistent_ring_buffer = true;
    config.ring_buffer_size = 4093;

    TestHttpServer::Response live;
    live.content_type = "audio/wav";
    live.body = make_wav_header(2, 44100, 0x7FFFFFF0);  // claims a ~2 GiB payload
    live.infinite_pattern = make_pcm(2, 512, 0xDEADBEEF);
    live.chunk_delay_ms = 1;
    TestHttpServer live_server;
    CHECK(live_server.start(live));

    std::vector<uint8_t> payload;
    TestHttpServer::Response finite;
    finite.content_type = "audio/wav";
    finite.body = make_wav(2, 44100, 8192, &payload);
    finite.chunk_size = 777;
    TestHttpServer finite_server;
    CHECK(finite_server.start(finite));

    // Accept nothing, so the decoder stalls and the reader fills the ring buffer
    CaptureListener listener;
    listener.max_consume = 0;
    listener.consume_delay_ms = 2;
    DecoderSource src(config);
    src.set_listener(&listener);
    CHECK(src.play_url(live_server.url("/live")));
    CHECK(pump_until(src, [&]() { return listener.saw_state(DecoderState::PLAYING); }));
    // The whole stream has backed up to the server, so the ring is full of unread data
    CHECK(wait_for_backpressure(src, live_server));
    src.stop();
    src.loop();

    listener.reset_capture();
    listener.max_consume = SIZE_MAX;
    listener.consume_delay_ms = 0;
    CHECK(src.play_url(finite_server.url("/stream")));
    CHECK(pump_to_completion(src, listener));
    CHECK(!listener.saw_state(DecoderState::FAILED));
    std::vector<uint8_t> pcm = listener.pcm();
    CHECK_EQ(pcm.size(), payload.size());
    CHECK(pcm == payload);

    src.stop();
    live_server.stop();
    finite_server.stop();
    return true;
}

static bool test_play_url_extension_fallback() {
    // No Content-Type header at all: the file type must come from the URL
    // extension.
    std::vector<uint8_t> payload;
    std::vector<uint8_t> wav = make_wav(1, 16000, 4000, &payload);

    TestHttpServer::Response resp;
    resp.content_type = "";  // omit the header entirely
    resp.body = wav;
    TestHttpServer server;
    CHECK(server.start(resp));

    CaptureListener listener;
    DecoderSource src;
    src.set_listener(&listener);
    CHECK(src.play_url(server.url("/tone.wav")));
    CHECK(pump_to_completion(src, listener));

    CHECK(!listener.saw_state(DecoderState::FAILED));
    CHECK(src.state() == DecoderState::IDLE);
    CHECK(listener.pcm() == payload);

    src.stop();
    server.stop();
    return true;
}

static bool test_play_url_content_sniff() {
    std::vector<uint8_t> payload;
    std::vector<uint8_t> wav = make_wav(2, 44100, 1024, &payload);

    // Generic Content-Type and an extensionless URL: only the body bytes can
    // identify the format. Trickled in tiny chunks so the sniff has to loop
    // waiting for enough bytes.
    {
        TestHttpServer::Response resp;
        resp.content_type = "application/octet-stream";
        resp.body = wav;
        resp.chunk_size = 7;
        resp.chunk_delay_ms = 1;
        TestHttpServer server;
        CHECK(server.start(resp));

        CaptureListener listener;
        DecoderSource src;
        src.set_listener(&listener);
        CHECK(src.play_url(server.url("/stream")));
        CHECK(pump_to_completion(src, listener));

        CHECK(!listener.saw_state(DecoderState::FAILED));
        CHECK(src.state() == DecoderState::IDLE);
        CHECK(listener.pcm() == payload);
        src.stop();
        server.stop();
    }

    // Headers claim Ogg (audio/ogg with no codec parameter is assumed Vorbis)
    // but the body is WAV: the conclusive sniff must override the header guess.
    // This is the same precedence that routes audio/ogg Opus streams to the
    // Opus decoder instead of the Vorbis one.
    {
        TestHttpServer::Response resp;
        resp.content_type = "audio/ogg";
        resp.body = wav;
        TestHttpServer server;
        CHECK(server.start(resp));

        CaptureListener listener;
        DecoderSource src;
        src.set_listener(&listener);
        CHECK(src.play_url(server.url("/stream")));
        CHECK(pump_to_completion(src, listener));

        CHECK(!listener.saw_state(DecoderState::FAILED));
        CHECK(src.state() == DecoderState::IDLE);
        CHECK(listener.pcm() == payload);
        src.stop();
        server.stop();
    }

    // A Content-Type naming a different known format: the content still wins, so a
    // mislabelled stream (here WAV served as audio/mpeg) reaches the right decoder
    {
        TestHttpServer::Response resp;
        resp.content_type = "audio/mpeg";
        resp.body = wav;
        TestHttpServer server;
        CHECK(server.start(resp));

        CaptureListener listener;
        DecoderSource src;
        src.set_listener(&listener);
        CHECK(src.play_url(server.url("/stream.mp3")));
        CHECK(pump_to_completion(src, listener));

        CHECK(!listener.saw_state(DecoderState::FAILED));
        CHECK(listener.pcm() == payload);
        src.stop();
        server.stop();
    }

    // Stream shorter than the recommended sniff size: EOF ends the sniff and
    // detection still succeeds on what arrived
    {
        std::vector<uint8_t> tiny_payload;
        std::vector<uint8_t> tiny = make_wav(1, 8000, 2, &tiny_payload);
        CHECK(tiny.size() < DETECT_CONTENT_RECOMMENDED_BYTES);

        TestHttpServer::Response resp;
        resp.content_type = "application/octet-stream";
        resp.body = tiny;
        TestHttpServer server;
        CHECK(server.start(resp));

        CaptureListener listener;
        DecoderSource src;
        src.set_listener(&listener);
        CHECK(src.play_url(server.url("/clip")));
        CHECK(pump_to_completion(src, listener));

        CHECK(!listener.saw_state(DecoderState::FAILED));
        CHECK(src.state() == DecoderState::IDLE);
        CHECK(listener.pcm() == tiny_payload);
        src.stop();
        server.stop();
    }

    // The sniff reads into the ring buffer itself. A ring_buffer_size below the minimum is
    // raised to MIN_RING_BUFFER_SIZE so the sniff window still fits, and a persistent ring
    // buffer reset after a previous playback must sniff just as well. The requested 8 bytes
    // are fewer than the 12 the WAV signature needs, so without the raise this
    // generic-typed stream could not be identified and would fail.
    {
        TestHttpServer::Response resp;
        resp.content_type = "application/octet-stream";
        resp.body = wav;
        resp.chunk_size = 7;
        TestHttpServer server;
        CHECK(server.start(resp));

        DecoderConfig config;
        config.ring_buffer_size = 8;
        config.persistent_ring_buffer = true;
        CaptureListener listener;
        DecoderSource src(config);
        src.set_listener(&listener);
        for (int round = 0; round < 2; ++round) {
            listener.reset_capture();
            CHECK(src.play_url(server.url("/stream")));
            CHECK(pump_to_completion(src, listener));
            CHECK(!listener.saw_state(DecoderState::FAILED));
            CHECK(listener.pcm() == payload);
        }
        src.stop();
        server.stop();
    }

    // Undetectable content behind generic headers still fails asynchronously
    {
        const char* html = "<!doctype html><html><body>not audio</body></html>";
        TestHttpServer::Response resp;
        resp.content_type = "application/octet-stream";
        resp.body.assign(html, html + std::strlen(html));
        TestHttpServer server;
        CHECK(server.start(resp));

        CaptureListener listener;
        DecoderSource src;
        src.set_listener(&listener);
        CHECK(src.play_url(server.url("/stream")));
        CHECK(pump_until(src, [&]() { return listener.saw_state(DecoderState::FAILED); }));
        CHECK(src.state() == DecoderState::FAILED);
        CHECK(!listener.saw_state(DecoderState::PLAYING));
        CHECK_EQ(listener.pcm_size(), 0u);
        src.stop();
        server.stop();
    }
    return true;
}

static bool test_play_url_slow_sniff() {
    // The reader sniffs the first body bytes before it reports the file type, and a slow
    // server can stretch that well past the time connecting takes. The decoder must keep
    // waiting for as long as the reader makes progress (regression: it gave up after
    // http_timeout_ms * HTTP_MAX_CONNECT_ATTEMPTS + 2 s and failed the stream).
    //
    // With http_timeout_ms = 500 that old limit was 5 s. One byte every 100 ms keeps each
    // gap well inside the sniff's own 500 ms no-progress deadline, and bytes that match no
    // signature keep the sniff going for its full 64-byte window: about 6.4 s.
    DecoderConfig config;
    config.http_timeout_ms = 500;

    TestHttpServer::Response resp;
    resp.content_type = "audio/mpeg";  // MP3 radio joined mid-frame: no tag, no frame sync
    resp.body.assign(256, 0xA5);
    resp.chunk_size = 1;
    resp.chunk_delay_ms = 100;
    TestHttpServer server;
    CHECK(server.start(resp));

    CaptureListener listener;
    DecoderSource src(config);
    src.set_listener(&listener);
    CHECK(src.play_url(server.url("/live")));
    // The decoder starts (PLAYING) once the reader reports MP3 from the header. The bytes
    // are not real MP3, so it may fail later; what matters is that it got that far.
    CHECK(pump_until(
        src,
        [&]() {
            return listener.saw_state(DecoderState::PLAYING) ||
                   listener.saw_state(DecoderState::FAILED);
        },
        20000));
    CHECK(listener.saw_state(DecoderState::PLAYING));

    src.stop();
    server.stop();
    return true;
}

static bool test_play_url_sniff_stops_at_match() {
    // The sniff stops as soon as the bytes so far identify the format, rather than
    // waiting for its whole 64-byte window. The server sends a WAV header plus four bytes
    // of audio (48 bytes) and then holds the connection open, and the sniff's own timeout
    // is ten minutes, so only the early stop lets playback start: without it, this test
    // waits out pump_until() instead. Nothing here is checked against a clock.
    std::vector<uint8_t> payload;
    std::vector<uint8_t> wav = make_wav(1, 8000, 2, &payload);
    CHECK_EQ(wav.size(), 48u);

    TestHttpServer::Response resp;
    resp.content_type = "application/octet-stream";
    resp.body = wav;
    resp.stall_after_body = true;
    TestHttpServer server;
    CHECK(server.start(resp));

    DecoderConfig config;
    config.http_timeout_ms = 600000;  // ten minutes
    CaptureListener listener;
    DecoderSource src(config);
    src.set_listener(&listener);
    CHECK(src.play_url(server.url("/live")));
    CHECK(pump_until(
        src, [&]() { return listener.saw_state(DecoderState::PLAYING); }, 60000));
    // The sniffed bytes reach the decoder as ordinary stream data
    CHECK(pump_until(
        src, [&]() { return listener.pcm_size() == payload.size(); }, 60000));
    CHECK(listener.pcm() == payload);

    src.stop();
    server.stop();
    return true;
}

static bool test_reader_sniff_cancel() {
    // A stop has to be able to cut the sniff short. The server sends one byte that matches
    // no signature and then holds the connection open, and the sniff's own timeout is ten
    // minutes, so only the cancel check can end start_url(): without it, this test hangs
    // until the ctest timeout rather than failing on a clock.
    //
    // The reader sets file_type() from the headers after open() returns and before it
    // sniffs, so a cancel that waits for file_type() to be set always lands in the sniff
    // loop, never in the connect phase. It fires on the second sniff-phase check, after at
    // least one read.
    TestHttpServer::Response resp;
    resp.content_type = "audio/wav";
    resp.body = {0xA5};
    resp.stall_after_body = true;
    TestHttpServer server;
    CHECK(server.start(resp));

    RingBuffer ring;
    CHECK(ring.create(MIN_RING_BUFFER_SIZE));
    static constexpr uint32_t TEN_MINUTES_MS = 600000;
    AudioReader reader(TEN_MINUTES_MS, 500, 25, 2048, "micro-decoder-test", "");
    reader.set_sink(&ring);

    struct CancelState {
        AudioReader* reader;
        int sniff_checks;
    };
    CancelState state{&reader, 0};
    reader.set_cancel_check(
        [](void* context) -> bool {
            auto* st = static_cast<CancelState*>(context);
            if (st->reader->file_type() == AudioFileType::NONE) {
                return false;  // still connecting
            }
            return ++st->sniff_checks >= 2;
        },
        &state);

    // Cancelled mid-sniff with nothing recognized: the header type stands
    CHECK(reader.start_url(server.url("/live")));
    CHECK_EQ(state.sniff_checks, 2);
    CHECK(reader.file_type() == AudioFileType::WAV);

    server.stop();
    return true;
}

static bool test_play_url_sniff_timeout() {
    // When the first bytes stop arriving, the sniff gives up after http_timeout_ms without
    // progress and goes by the headers. The server sends one byte that matches no
    // signature and then holds the connection open, so that timeout is the only way the
    // sniff can end. Nothing here is checked against a clock.

    // Generic Content-Type: nothing identifies the format, so the playback fails, without
    // ever reaching PLAYING
    {
        TestHttpServer::Response resp;
        resp.content_type = "application/octet-stream";
        resp.body = {0xA5};
        resp.stall_after_body = true;
        TestHttpServer server;
        CHECK(server.start(resp));

        DecoderConfig config;
        config.http_timeout_ms = 300;
        CaptureListener listener;
        DecoderSource src(config);
        src.set_listener(&listener);
        CHECK(src.play_url(server.url("/live")));
        CHECK(pump_until(
            src, [&]() { return listener.saw_state(DecoderState::FAILED); }, 60000));
        CHECK(!listener.saw_state(DecoderState::PLAYING));
        src.stop();
        server.stop();
    }

    // Known Content-Type: the inconclusive sniff keeps the header type, so the decoder
    // starts. The default http_timeout_ms keeps the connect budget the same as every other
    // play_url() test here.
    {
        TestHttpServer::Response resp;
        resp.content_type = "audio/wav";
        resp.body = {0xA5};
        resp.stall_after_body = true;
        TestHttpServer server;
        CHECK(server.start(resp));

        CaptureListener listener;
        DecoderSource src;
        src.set_listener(&listener);
        CHECK(src.play_url(server.url("/live")));
        CHECK(pump_until(
            src,
            [&]() {
                return listener.saw_state(DecoderState::PLAYING) ||
                       listener.saw_state(DecoderState::FAILED);
            },
            60000));
        CHECK(listener.saw_state(DecoderState::PLAYING));
        src.stop();
        server.stop();
    }
    return true;
}

static bool test_play_url_error_states() {
    // Connection and detection failures must surface asynchronously as a
    // FAILED state via loop(), never hang, and never invent audio.

    // HTTP 404
    {
        TestHttpServer::Response resp;
        resp.status = "404 Not Found";
        resp.content_type = "text/plain";
        resp.body = {'n', 'o', 'p', 'e'};
        TestHttpServer server;
        CHECK(server.start(resp));

        CaptureListener listener;
        DecoderSource src;
        src.set_listener(&listener);
        CHECK(src.play_url(server.url("/gone.mp3")));
        CHECK(pump_until(src, [&]() { return listener.saw_state(DecoderState::FAILED); }));
        CHECK(src.state() == DecoderState::FAILED);
        CHECK(!listener.saw_state(DecoderState::PLAYING));
        CHECK_EQ(listener.pcm_size(), 0u);
        src.stop();
        server.stop();
    }

    // M3U playlist: served successfully but undecodable, so the reader must
    // reject it (regression: audio/mpegurl was misdetected as MP3 and the
    // playlist text was fed to the MP3 decoder)
    {
        const char* m3u = "#EXTM3U\nhttp://radio.example/real-stream\n";
        TestHttpServer::Response resp;
        resp.content_type = "audio/mpegurl";
        resp.body.assign(m3u, m3u + std::strlen(m3u));
        TestHttpServer server;
        CHECK(server.start(resp));

        CaptureListener listener;
        DecoderSource src;
        src.set_listener(&listener);
        CHECK(src.play_url(server.url("/listen.m3u")));
        CHECK(pump_until(src, [&]() { return listener.saw_state(DecoderState::FAILED); }));
        CHECK(src.state() == DecoderState::FAILED);
        CHECK(!listener.saw_state(DecoderState::PLAYING));
        CHECK_EQ(listener.pcm_size(), 0u);
        src.stop();
        server.stop();
    }

    // Connection refused (server stopped; nothing listens on the port)
    {
        TestHttpServer server;
        CHECK(server.start(TestHttpServer::Response{}));
        std::string dead_url = server.url("/song.wav");
        server.stop();

        CaptureListener listener;
        DecoderSource src;
        src.set_listener(&listener);
        CHECK(src.play_url(dead_url));
        CHECK(pump_until(src, [&]() { return listener.saw_state(DecoderState::FAILED); }));
        CHECK(src.state() == DecoderState::FAILED);
        src.stop();
    }
    return true;
}

static bool test_play_url_stop_mid_stream() {
    // Endless live stream: stop() must interrupt both threads promptly and
    // the reader must close its HTTP connection.
    TestHttpServer::Response resp;
    resp.content_type = "audio/wav";
    resp.body = make_wav_header(2, 44100, 0x7FFFFFF0);  // claims a ~2 GiB payload
    resp.infinite_pattern = make_pcm(2, 512);
    resp.chunk_delay_ms = 1;
    TestHttpServer server;
    CHECK(server.start(resp));

    CaptureListener listener;
    DecoderSource src;
    src.set_listener(&listener);
    CHECK(src.play_url(server.url("/live")));
    CHECK(pump_until(src, [&]() {
        return listener.saw_state(DecoderState::PLAYING) && listener.pcm_size() > 0;
    }));

    uint64_t start = now_ms();
    src.stop();
    uint64_t stop_duration = now_ms() - start;
    CHECK(src.state() == DecoderState::IDLE);
    CHECK(stop_duration < 5000);

    src.loop();
    CHECK(listener.saw_state(DecoderState::IDLE));

    // The reader hung up on the server
    uint64_t deadline = now_ms() + 5000;
    while (!server.client_disconnected() && now_ms() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(server.client_disconnected());
    server.stop();
    return true;
}

static bool test_play_url_stop_with_full_ring_buffer() {
    // The reader waits up to reader_write_timeout_ms for ring buffer space, and a
    // stopping decoder never frees any. stop() must cut that wait short rather than
    // sit it out, even when the timeout is "forever" (regression: stop() hung).
    DecoderConfig config;
    config.ring_buffer_size = 4096;
    config.reader_write_timeout_ms = UINT32_MAX;
    // WAV takes more input only with a full 1024 bytes of output space free, so with a
    // 1024-byte output buffer every input view fits and is consumed whole. Once the
    // listener stalls, the decoder holds no input view, and so releases none when it
    // stops: nothing but the explicit wake frees the reader.
    config.transfer_buffer_size = 1024;

    TestHttpServer::Response resp;
    resp.content_type = "audio/wav";
    resp.body = make_wav_header(2, 44100, 0x7FFFFFF0);  // claims a ~2 GiB payload
    resp.infinite_pattern = make_pcm(2, 512);
    TestHttpServer server;
    CHECK(server.start(resp));

    // Accept nothing, so the decoder stalls and the reader fills the ring buffer
    CaptureListener listener;
    listener.max_consume = 0;
    listener.consume_delay_ms = 5;
    DecoderSource src(config);
    src.set_listener(&listener);
    CHECK(src.play_url(server.url("/live")));
    CHECK(pump_until(src, [&]() { return listener.saw_state(DecoderState::PLAYING); }));
    // Wait until the reader sits in its wait for ring buffer space. The HTTP-idle backoff
    // is bounded, so a reader parked there would keep pulling bytes and never let the
    // server go still; only the space wait, which only wake_writer() can end, does.
    CHECK(wait_for_backpressure(src, server));

    uint64_t start = now_ms();
    src.stop();
    CHECK(now_ms() - start < 2000);
    CHECK(src.state() == DecoderState::IDLE);

    server.stop();
    return true;
}

static bool test_play_url_pausing_server_with_unbounded_space_wait() {
    // reader_write_timeout_ms of UINT32_MAX makes the wait for ring buffer space unbounded,
    // but must not make the reader's HTTP-idle backoff unbounded too: nothing signals that
    // the network has data again, so a server that pauses between chunks would stall the
    // playback until stop() (regression: the reader slept forever after the first pause).
    DecoderConfig config;
    config.reader_write_timeout_ms = UINT32_MAX;

    std::vector<uint8_t> payload;
    TestHttpServer::Response resp;
    resp.content_type = "audio/wav";
    resp.body = make_wav(2, 44100, 4096, &payload);
    // Many short pauses: the bug needs only one idle read to strike, and missing every one
    // of ~30 gaps would take the reader being descheduled for most of the stream
    resp.chunk_size = 512;
    resp.chunk_delay_ms = 20;
    TestHttpServer server;
    CHECK(server.start(resp));

    CaptureListener listener;
    DecoderSource src(config);
    src.set_listener(&listener);
    CHECK(src.play_url(server.url("/stream")));
    CHECK(pump_to_completion(src, listener));
    CHECK(!listener.saw_state(DecoderState::FAILED));
    CHECK(listener.pcm() == payload);

    src.stop();
    server.stop();
    return true;
}

static bool test_play_url_reader_stops_on_decoder_exit() {
    // Endless stream of undecodable bytes: the decoder thread gives up and
    // exits, and the reader must notice and stop downloading (regression:
    // the reader kept streaming into a ring buffer nobody drained until the
    // stream ended or stop() was called).
    TestHttpServer::Response resp;
    resp.content_type = "audio/wav";
    resp.infinite_pattern.assign(1024, 0xA5);  // never a RIFF header
    resp.chunk_delay_ms = 1;
    TestHttpServer server;
    CHECK(server.start(resp));

    CaptureListener listener;
    DecoderSource src;
    src.set_listener(&listener);
    CHECK(src.play_url(server.url("/live")));
    CHECK(pump_until(src, [&]() { return listener.saw_state(DecoderState::FAILED); }));
    CHECK(src.state() == DecoderState::FAILED);
    CHECK_EQ(listener.pcm_size(), 0u);

    // Without any stop() call, the reader must hang up on its own
    uint64_t deadline = now_ms() + 10000;
    while (!server.client_disconnected() && now_ms() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(server.client_disconnected());

    src.stop();
    server.stop();
    return true;
}

// ============================================================================
// Runner
// ============================================================================

struct TestCase {
    const char* name;
    bool (*fn)();
};

// ============================================================================
// DecoderSource: persistent threads
// ============================================================================

/// CaptureListener that also records which thread delivered each playback's audio
/// A thread is identified by a token drawn once per thread lifetime rather than by
/// std::thread::id, which the platform may hand to a new thread once the old one is
/// joined: one-shot workers would then all look like a single persistent one.
class ThreadIdListener : public CaptureListener {
public:
    size_t on_audio_write(const uint8_t* data, size_t length, uint32_t timeout_ms) override {
        {
            std::lock_guard<std::mutex> lock(this->id_mtx_);
            this->decoder_tokens_.insert(thread_token());
        }
        return CaptureListener::on_audio_write(data, length, timeout_ms);
    }

    size_t distinct_decoder_threads() const {
        std::lock_guard<std::mutex> lock(this->id_mtx_);
        return this->decoder_tokens_.size();
    }

private:
    /// @brief Returns a value unique to the calling thread's lifetime
    static uint64_t thread_token() {
        static std::atomic<uint64_t> next_token{1};
        thread_local uint64_t token = next_token.fetch_add(1, std::memory_order_relaxed);
        return token;
    }

    mutable std::mutex id_mtx_;
    std::set<uint64_t> decoder_tokens_;
};

static bool test_thread_token_detects_one_shot_threads() {
    // Control for the persistent-thread tests: with the default one-shot workers,
    // every playback runs on a new decoder thread, and ThreadIdListener must tell
    // them apart even when the platform reuses the joined thread's id.
    std::vector<uint8_t> payload;
    std::vector<uint8_t> wav = make_wav(2, 44100, 1024, &payload);

    ThreadIdListener listener;
    DecoderSource src;
    src.set_listener(&listener);

    static constexpr size_t PLAYBACKS = 4;
    for (size_t i = 0; i < PLAYBACKS; ++i) {
        // Keeps the thread tokens; clears the states pump_to_completion() watches
        listener.reset_capture();
        CHECK(src.play_buffer(wav.data(), wav.size(), AudioFileType::WAV));
        CHECK(pump_to_completion(src, listener));
        CHECK(listener.pcm() == payload);
    }
    CHECK_EQ(listener.distinct_decoder_threads(), PLAYBACKS);
    return true;
}

static bool run_persistent_threads_reuse(bool persistent_ring_buffer) {
    // With persistent_threads, one decoder thread must serve buffer and URL
    // playbacks alike across the object's lifetime, and every playback must
    // still come out bit-exact with its own on_stream_info. With a persistent
    // ring buffer as well, the buffer is reset between playbacks while both
    // threads stay alive instead of being freed and reallocated.
    DecoderConfig config;
    config.persistent_threads = true;
    config.persistent_ring_buffer = persistent_ring_buffer;

    std::vector<uint8_t> payload_a;
    std::vector<uint8_t> wav_a = make_wav(2, 44100, 2048, &payload_a, 0xAAAA1111);
    std::vector<uint8_t> payload_b;
    std::vector<uint8_t> wav_b = make_wav(1, 8000, 1000, &payload_b, 0xBBBB2222);
    std::vector<uint8_t> payload_url;
    std::vector<uint8_t> wav_url = make_wav(2, 44100, 8192, &payload_url, 0xCCCC3333);

    TestHttpServer::Response resp;
    resp.content_type = "audio/wav";
    resp.body = wav_url;
    resp.chunk_size = 4096;
    TestHttpServer server;
    CHECK(server.start(resp));

    ThreadIdListener listener;
    DecoderSource src(config);
    src.set_listener(&listener);

    // Buffer playback creates the decoder thread; no reader is needed yet
    CHECK(src.play_buffer(wav_a.data(), wav_a.size(), AudioFileType::WAV));
    CHECK(pump_to_completion(src, listener));
    CHECK(src.state() == DecoderState::IDLE);
    CHECK(listener.pcm() == payload_a);
    CHECK_EQ(listener.distinct_decoder_threads(), 1u);

    // URL playback creates the reader and reuses the parked decoder
    listener.reset_capture();
    CHECK(src.play_url(server.url("/stream")));
    CHECK(pump_to_completion(src, listener));
    CHECK(!listener.saw_state(DecoderState::FAILED));
    CHECK(src.state() == DecoderState::IDLE);
    CHECK(listener.pcm() == payload_url);
    CHECK_EQ(listener.distinct_decoder_threads(), 1u);

    // A second URL playback reuses both parked threads
    listener.reset_capture();
    CHECK(src.play_url(server.url("/stream")));
    CHECK(pump_to_completion(src, listener));
    CHECK(!listener.saw_state(DecoderState::FAILED));
    CHECK(listener.pcm() == payload_url);
    CHECK_EQ(listener.distinct_decoder_threads(), 1u);

    // Back to a buffer with the reader still parked from the URL playbacks
    listener.reset_capture();
    CHECK(src.play_buffer(wav_b.data(), wav_b.size(), AudioFileType::WAV));
    CHECK(pump_to_completion(src, listener));
    CHECK(src.state() == DecoderState::IDLE);
    std::vector<AudioStreamInfo> infos = listener.infos();
    CHECK_EQ(infos.size(), 1u);
    CHECK(infos[0] == AudioStreamInfo(16, 1, 8000));
    CHECK(listener.pcm() == payload_b);
    CHECK_EQ(listener.distinct_decoder_threads(), 1u);

    // An explicit stop() while idle must be harmless and leave the threads usable
    src.stop();
    listener.reset_capture();
    CHECK(src.play_buffer(wav_a.data(), wav_a.size(), AudioFileType::WAV));
    CHECK(pump_to_completion(src, listener));
    CHECK(listener.pcm() == payload_a);
    CHECK_EQ(listener.distinct_decoder_threads(), 1u);

    server.stop();
    return true;
}

static bool test_persistent_threads_reuse() {
    return run_persistent_threads_reuse(false);
}

static bool test_persistent_threads_reuse_persistent_ring_buffer() {
    return run_persistent_threads_reuse(true);
}

static bool test_persistent_threads_restart_after_stop() {
    // Stopping a URL playback mid-stream with both the threads and the ring buffer
    // kept leaves stale bytes in the buffer and the reader possibly waiting for space.
    // The next URL playback on the same parked threads must start from a clean
    // buffer: bit-exact output, with nothing carried over from the stopped stream.
    DecoderConfig config;
    config.persistent_threads = true;
    config.persistent_ring_buffer = true;
    config.ring_buffer_size = 4096;  // small, so the stopped stream fills it

    TestHttpServer::Response live_resp;
    live_resp.content_type = "audio/wav";
    live_resp.body = make_wav_header(2, 44100, 0x7FFFFFF0);  // claims a ~2 GiB payload
    live_resp.infinite_pattern = make_pcm(2, 512);
    TestHttpServer live_server;
    CHECK(live_server.start(live_resp));

    std::vector<uint8_t> payload;
    TestHttpServer::Response finite_resp;
    finite_resp.content_type = "audio/wav";
    finite_resp.body = make_wav(1, 8000, 4096, &payload, 0xDDDD4444);
    finite_resp.chunk_size = 1024;
    TestHttpServer finite_server;
    CHECK(finite_server.start(finite_resp));

    ThreadIdListener listener;
    DecoderSource src(config);
    src.set_listener(&listener);

    for (int round = 0; round < 3; ++round) {
        listener.reset_capture();
        CHECK(src.play_url(live_server.url("/live")));
        CHECK(pump_until(src, [&]() {
            return listener.saw_state(DecoderState::PLAYING) && listener.pcm_size() > 0;
        }));
        src.stop();
        CHECK(src.state() == DecoderState::IDLE);

        listener.reset_capture();
        CHECK(src.play_url(finite_server.url("/stream")));
        CHECK(pump_to_completion(src, listener));
        CHECK(!listener.saw_state(DecoderState::FAILED));
        CHECK(src.state() == DecoderState::IDLE);
        std::vector<AudioStreamInfo> infos = listener.infos();
        CHECK_EQ(infos.size(), 1u);
        CHECK(infos[0] == AudioStreamInfo(16, 1, 8000));
        CHECK(listener.pcm() == payload);
        CHECK_EQ(listener.distinct_decoder_threads(), 1u);
    }

    live_server.stop();
    finite_server.stop();
    return true;
}

static bool test_persistent_threads_stop_and_destroy() {
    // Persistent workers must still be interruptible mid-stream, must be
    // reusable after that interruption, and must be shut down cleanly by the
    // destructor both while idle and while playing (run under sanitizers to
    // verify nothing leaks or races).
    DecoderConfig config;
    config.persistent_threads = true;

    TestHttpServer::Response resp;
    resp.content_type = "audio/wav";
    resp.body = make_wav_header(2, 44100, 0x7FFFFFF0);  // claims a ~2 GiB payload
    resp.infinite_pattern = make_pcm(2, 512);
    resp.chunk_delay_ms = 1;
    TestHttpServer server;
    CHECK(server.start(resp));

    std::vector<uint8_t> payload;
    std::vector<uint8_t> wav = make_wav(2, 44100, 2048, &payload);

    {
        CaptureListener listener;
        DecoderSource src(config);
        src.set_listener(&listener);
        CHECK(src.play_url(server.url("/live")));
        CHECK(pump_until(src, [&]() {
            return listener.saw_state(DecoderState::PLAYING) && listener.pcm_size() > 0;
        }));

        uint64_t start = now_ms();
        src.stop();
        CHECK(now_ms() - start < 5000);
        CHECK(src.state() == DecoderState::IDLE);

        // The parked threads pick up the next playback
        listener.reset_capture();
        CHECK(src.play_buffer(wav.data(), wav.size(), AudioFileType::WAV));
        CHECK(pump_to_completion(src, listener));
        CHECK(listener.pcm() == payload);
        // ~DecoderSource() runs here with both threads parked
    }

    {
        CaptureListener listener;
        listener.max_consume = 2048;
        listener.consume_delay_ms = 1;
        DecoderSource src(config);
        src.set_listener(&listener);
        CHECK(src.play_url(server.url("/live")));
        CHECK(pump_until(src, [&]() { return listener.saw_state(DecoderState::PLAYING); }));
        // ~DecoderSource() runs here mid-stream: stop, then shut the parked threads down
    }

    server.stop();
    return true;
}

static bool test_persistent_threads_reader_recovers_after_failure() {
    // A persistent reader keeps one HTTP client for its whole life and only closes it between
    // playbacks. A request that fails on the HTTP status, or connects fine but serves
    // something undecodable, must leave that client ready for the next URL: each good
    // playback after a failure has to come out bit-exact.
    DecoderConfig config;
    config.persistent_threads = true;

    TestHttpServer::Response missing;
    missing.status = "404 Not Found";
    missing.content_type = "text/plain";
    missing.body = {'n', 'o', 'p', 'e'};
    TestHttpServer missing_server;
    CHECK(missing_server.start(missing));

    const char* m3u = "#EXTM3U\nhttp://radio.example/real-stream\n";
    TestHttpServer::Response playlist;
    playlist.content_type = "audio/mpegurl";
    playlist.body.assign(m3u, m3u + std::strlen(m3u));
    TestHttpServer playlist_server;
    CHECK(playlist_server.start(playlist));

    std::vector<uint8_t> payload;
    TestHttpServer::Response good;
    good.content_type = "audio/wav";
    good.body = make_wav(2, 44100, 4096, &payload, 0xEEEE5555);
    good.chunk_size = 1024;
    TestHttpServer good_server;
    CHECK(good_server.start(good));

    CaptureListener listener;
    DecoderSource src(config);
    src.set_listener(&listener);

    const std::string failing_urls[] = {missing_server.url("/gone.mp3"),
                                        playlist_server.url("/listen.m3u")};
    for (int round = 0; round < 2; ++round) {
        for (const std::string& url : failing_urls) {
            listener.reset_capture();
            CHECK(src.play_url(url));
            CHECK(pump_until(src, [&]() { return listener.saw_state(DecoderState::FAILED); }));
            CHECK(!listener.saw_state(DecoderState::PLAYING));
            CHECK_EQ(listener.pcm_size(), 0u);
            src.stop();

            listener.reset_capture();
            CHECK(src.play_url(good_server.url("/stream")));
            CHECK(pump_to_completion(src, listener));
            CHECK(!listener.saw_state(DecoderState::FAILED));
            CHECK(src.state() == DecoderState::IDLE);
            CHECK(listener.pcm() == payload);
        }
    }

    missing_server.stop();
    playlist_server.stop();
    good_server.stop();
    return true;
}

static bool test_persistent_threads_reader_reuses_connection() {
    // A persistent reader keeps its HTTP client between playbacks, so a keep-alive
    // connection from one playback carries the next. Two finite playbacks of the same URL
    // must both come out bit-exact over a single connection; a client rebuilt per playback
    // would open a second one.
    DecoderConfig config;
    config.persistent_threads = true;

    std::vector<uint8_t> payload;
    TestHttpServer::Response resp;
    resp.content_type = "audio/wav";
    resp.body = make_wav(2, 44100, 4096, &payload, 0xFFFF6666);
    resp.chunk_size = 1024;
    resp.keep_alive = true;
    TestHttpServer server;
    CHECK(server.start(resp));

    CaptureListener listener;
    DecoderSource src(config);
    src.set_listener(&listener);

    for (int playback = 0; playback < 2; ++playback) {
        listener.reset_capture();
        CHECK(src.play_url(server.url("/stream")));
        CHECK(pump_to_completion(src, listener));
        CHECK(!listener.saw_state(DecoderState::FAILED));
        CHECK(src.state() == DecoderState::IDLE);
        CHECK(listener.pcm() == payload);
    }
    CHECK_EQ(server.requests(), 2);
    CHECK_EQ(server.connections(), 1);

    server.stop();
    return true;
}

// ============================================================================
// DecoderSource: prepare()
// ============================================================================

/// @brief Counts this process's threads named like the library's workers
/// Host thread stacks are mapped rather than taken from the heap, and libcurl and the OS
/// start threads of their own, so counting the workers by name is how these tests see one
/// being created or joined.
/// @return false where thread names cannot be read
static bool count_worker_threads(size_t& readers, size_t& decoders) {
    readers = 0;
    decoders = 0;
    auto tally = [&](const char* name) {
        if (std::strcmp(name, "md_reader") == 0) {
            ++readers;
        } else if (std::strcmp(name, "md_decoder") == 0) {
            ++decoders;
        }
    };
#if defined(__APPLE__)
    thread_act_array_t threads = nullptr;
    mach_msg_type_number_t count = 0;
    if (task_threads(mach_task_self(), &threads, &count) != KERN_SUCCESS) {
        return false;
    }
    for (mach_msg_type_number_t i = 0; i < count; ++i) {
        thread_extended_info_data_t info{};
        mach_msg_type_number_t info_count = THREAD_EXTENDED_INFO_COUNT;
        if (thread_info(threads[i], THREAD_EXTENDED_INFO, reinterpret_cast<thread_info_t>(&info),
                        &info_count) == KERN_SUCCESS) {
            tally(info.pth_name);
        }
        mach_port_deallocate(mach_task_self(), threads[i]);
    }
    vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(threads),
                  count * sizeof(thread_act_t));
    return true;
#elif defined(__linux__)
    DIR* dir = opendir("/proc/self/task");
    if (dir == nullptr) {
        return false;
    }
    while (const dirent* entry = readdir(dir)) {
        if (entry->d_name[0] == '.') {
            continue;
        }
        std::string path = std::string("/proc/self/task/") + entry->d_name + "/comm";
        FILE* f = std::fopen(path.c_str(), "r");
        if (f == nullptr) {
            continue;  // the thread exited while listing
        }
        char name[32] = {};
        if (std::fgets(name, sizeof(name), f) != nullptr) {
            name[std::strcspn(name, "\n")] = '\0';
            tally(name);
        }
        std::fclose(f);
    }
    closedir(dir);
    return true;
#else
    return false;
#endif
}

/// @brief Waits for exactly this many reader and decoder threads to be running
/// A new thread names itself once it runs, and a joined one can take a moment to leave the
/// OS's list, so this polls briefly. A match must then hold for a short settle window, so
/// that a thread started by mistake cannot slip past before it has named itself.
/// @return true if the counts matched and held, or if thread names cannot be read here
static bool wait_worker_threads(size_t readers, size_t decoders) {
    static constexpr uint64_t SETTLE_MS = 100;
    size_t r = 0;
    size_t d = 0;
    uint64_t deadline = now_ms() + 2000;
    uint64_t matched_since = 0;
    do {
        // cppcheck-suppress knownConditionTrueFalse  // false only off macOS and Linux
        if (!count_worker_threads(r, d)) {
            return true;
        }
        if (r != readers || d != decoders) {
            matched_since = 0;
        } else if (matched_since == 0) {
            matched_since = now_ms();
        } else if (now_ms() - matched_since >= SETTLE_MS) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    } while (now_ms() < deadline);
    std::printf("    expected %zu reader / %zu decoder threads, have %zu / %zu\n", readers,
                decoders, r, d);
    return false;
}

/// @brief Returns the bytes the program has live on the heap, or 0 without a sanitizer
static size_t heap_bytes() {
#ifdef MD_TEST_HEAP_STATS
    return __sanitizer_get_current_allocated_bytes();
#else
    return 0;
#endif
}

/// @brief Large enough that a ring buffer stands out from every other allocation
static constexpr size_t PREPARE_RING_BUFFER_SIZE = 1024 * 1024;

static bool check_prepare_allocations(bool persistent_threads, bool persistent_ring_buffer) {
    std::printf("  persistent_threads=%d persistent_ring_buffer=%d\n", persistent_threads,
                persistent_ring_buffer);
    DecoderConfig config;
    config.persistent_threads = persistent_threads;
    config.persistent_ring_buffer = persistent_ring_buffer;
    config.ring_buffer_size = PREPARE_RING_BUFFER_SIZE;

    // Declared before src so they outlive it: if a check fails mid-playback, the destructor
    // stops the decoder while the listener and buffer it is using still exist
    std::vector<uint8_t> payload;
    std::vector<uint8_t> wav = make_wav(2, 44100, 1024, &payload);
    CaptureListener listener;

    size_t heap_before_construct = heap_bytes();
    const size_t workers = persistent_threads ? 1 : 0;
    DecoderSource src(config);
    // Construction itself starts no threads, with or without prepare() to follow
    CHECK(wait_worker_threads(0, 0));
    size_t heap_before_prepare = heap_bytes();
#ifdef MD_TEST_HEAP_STATS
    // A persistent ring buffer is still claimed at construction, as before prepare() existed
    CHECK_EQ(heap_before_prepare - heap_before_construct >= PREPARE_RING_BUFFER_SIZE,
             persistent_ring_buffer);
#else
    (void)heap_before_construct;
#endif

    CHECK(src.prepare());
    CHECK(wait_worker_threads(workers, workers));
#ifdef MD_TEST_HEAP_STATS
    if (!persistent_threads) {
        // Nothing to create: not a single byte, and certainly no ring buffer
        CHECK_EQ(heap_bytes(), heap_before_prepare);
    } else {
        // The workers allocate a little as they start, but no ring buffer
        CHECK(heap_bytes() < heap_before_prepare + PREPARE_RING_BUFFER_SIZE / 2);
    }
#else
    (void)heap_before_prepare;
#endif

    // Playback still works, and one-shot workers are still joined after it
    src.set_listener(&listener);
    CHECK(src.play_buffer(wav.data(), wav.size(), AudioFileType::WAV));
    CHECK(pump_to_completion(src, listener));
    CHECK(listener.pcm() == payload);
    src.stop();
    CHECK(wait_worker_threads(workers, workers));
    return true;
}

static bool test_prepare_allocates_only_what_config_keeps() {
    // prepare() allocates what the persistent options say to keep and nothing else. With
    // neither option it must not start a thread or allocate a byte; with only
    // persistent_ring_buffer the constructor already holds the buffer, so it adds nothing.
    CHECK(check_prepare_allocations(false, false));
    CHECK(check_prepare_allocations(false, true));
    CHECK(check_prepare_allocations(true, false));
    CHECK(check_prepare_allocations(true, true));
    return true;
}

static bool test_prepare_reuses_threads_and_ring_buffer() {
    // The threads prepare() creates must be the ones every later playback runs on: exactly
    // one reader and one decoder exist from prepare() on, one decoder thread
    // delivers all the audio, and one keep-alive connection carries every URL playback,
    // which only a single reader (and so a single HTTP client) can do. The ring buffer
    // is the one held since construction: the heap does not grow by another one.
    DecoderConfig config;
    config.persistent_threads = true;
    config.persistent_ring_buffer = true;
    config.ring_buffer_size = PREPARE_RING_BUFFER_SIZE;

    std::vector<uint8_t> payload_url;
    TestHttpServer::Response resp;
    resp.content_type = "audio/wav";
    resp.body = make_wav(2, 44100, 4096, &payload_url, 0x12345678);
    resp.chunk_size = 1024;
    resp.keep_alive = true;
    TestHttpServer server;
    CHECK(server.start(resp));

    std::vector<uint8_t> payload_buf;
    std::vector<uint8_t> wav = make_wav(1, 8000, 1000, &payload_buf, 0x9ABCDEF0);

    ThreadIdListener listener;
    DecoderSource src(config);
    src.set_listener(&listener);
    CHECK(src.prepare());
    CHECK(wait_worker_threads(1, 1));
    size_t heap_after_prepare = heap_bytes();

    static constexpr int ROUNDS = 3;
    for (int round = 0; round < ROUNDS; ++round) {
        listener.reset_capture();
        CHECK(src.play_url(server.url("/stream")));
        CHECK(pump_to_completion(src, listener));
        CHECK(!listener.saw_state(DecoderState::FAILED));
        CHECK(listener.pcm() == payload_url);
        CHECK(wait_worker_threads(1, 1));

        listener.reset_capture();
        CHECK(src.play_buffer(wav.data(), wav.size(), AudioFileType::WAV));
        CHECK(pump_to_completion(src, listener));
        CHECK(listener.pcm() == payload_buf);
        CHECK(wait_worker_threads(1, 1));
    }
    src.stop();

    CHECK_EQ(listener.distinct_decoder_threads(), 1u);
    CHECK_EQ(server.requests(), ROUNDS);
    CHECK_EQ(server.connections(), 1);
#ifdef MD_TEST_HEAP_STATS
    CHECK(heap_bytes() < heap_after_prepare + PREPARE_RING_BUFFER_SIZE / 2);
#else
    (void)heap_after_prepare;
#endif

    server.stop();
    return true;
}

static bool test_prepare_twice_and_after_play() {
    // A second prepare(), or one after a playback, creates only what is missing. A
    // persistent decoder created by play_buffer() gets its reader from a prepare() called
    // mid-playback, and the next URL playback runs on those same two threads.
    DecoderConfig config;
    config.persistent_threads = true;
    config.persistent_ring_buffer = true;
    config.ring_buffer_size = PREPARE_RING_BUFFER_SIZE;

    std::vector<uint8_t> payload_url;
    TestHttpServer::Response resp;
    resp.content_type = "audio/wav";
    resp.body = make_wav(2, 44100, 2048, &payload_url, 0x0F0F0F0F);
    TestHttpServer server;
    CHECK(server.start(resp));

    std::vector<uint8_t> payload_buf;
    std::vector<uint8_t> wav = make_wav(2, 44100, 1024, &payload_buf, 0xF0F0F0F0);
    std::vector<uint8_t> long_payload;
    std::vector<uint8_t> long_wav = make_wav(2, 44100, 16384, &long_payload, 0x3C3C3C3C);

    {
        // Twice before any playback
        ThreadIdListener listener;
        DecoderSource src(config);
        src.set_listener(&listener);
        CHECK(src.prepare());
        CHECK(wait_worker_threads(1, 1));
        size_t heap_after_first = heap_bytes();
        CHECK(src.prepare());
        CHECK(wait_worker_threads(1, 1));
#ifdef MD_TEST_HEAP_STATS
        CHECK(heap_bytes() < heap_after_first + PREPARE_RING_BUFFER_SIZE / 2);
#else
        (void)heap_after_first;
#endif
        CHECK(src.play_buffer(wav.data(), wav.size(), AudioFileType::WAV));
        CHECK(pump_to_completion(src, listener));
        CHECK(listener.pcm() == payload_buf);
        CHECK(src.prepare());
        CHECK(wait_worker_threads(1, 1));
        CHECK_EQ(listener.distinct_decoder_threads(), 1u);
    }
    CHECK(wait_worker_threads(0, 0));

    {
        // After a buffer playback has created only the decoder, while a second one is playing
        ThreadIdListener listener;
        DecoderSource src(config);
        src.set_listener(&listener);
        CHECK(src.play_buffer(wav.data(), wav.size(), AudioFileType::WAV));
        CHECK(pump_to_completion(src, listener));
        CHECK(wait_worker_threads(0, 1));

        // A long, throttled playback, so prepare() is certain to land in the middle of it
        listener.reset_capture();
        listener.max_consume = 256;
        listener.consume_delay_ms = 1;
        CHECK(src.play_buffer(long_wav.data(), long_wav.size(), AudioFileType::WAV));
        CHECK(pump_until(src, [&]() {
            return listener.saw_state(DecoderState::PLAYING) && listener.pcm_size() > 0;
        }));
        CHECK(listener.pcm_size() < long_payload.size());
        CHECK(src.prepare());
        CHECK(wait_worker_threads(1, 1));
        CHECK(pump_to_completion(src, listener));
        CHECK(!listener.saw_state(DecoderState::FAILED));
        CHECK(listener.pcm() == long_payload);

        listener.reset_capture();
        listener.max_consume = SIZE_MAX;
        listener.consume_delay_ms = 0;
        CHECK(src.play_url(server.url("/stream")));
        CHECK(pump_to_completion(src, listener));
        CHECK(!listener.saw_state(DecoderState::FAILED));
        CHECK(listener.pcm() == payload_url);
        CHECK(wait_worker_threads(1, 1));
        CHECK_EQ(listener.distinct_decoder_threads(), 1u);
    }
    CHECK(wait_worker_threads(0, 0));

    server.stop();
    return true;
}

static bool test_prepare_during_url_playback() {
    // prepare() mid-stream must leave the held ring buffer alone: it never resets or
    // frees, so a URL playback with unread data in a persistent ring buffer has to come
    // out bit-exact. The listener is throttled so the ring buffer is backed up with data
    // when prepare() runs, and the playback is checked to be unfinished at that point.
    DecoderConfig config;
    config.persistent_threads = true;
    config.persistent_ring_buffer = true;
    config.ring_buffer_size = 16 * 1024;

    std::vector<uint8_t> payload;
    TestHttpServer::Response resp;
    resp.content_type = "audio/wav";
    resp.body = make_wav(2, 44100, 32768, &payload, 0x7E7E7E7E);
    TestHttpServer server;
    CHECK(server.start(resp));

    ThreadIdListener listener;
    listener.max_consume = 256;
    listener.consume_delay_ms = 1;
    DecoderSource src(config);
    src.set_listener(&listener);

    for (int round = 0; round < 2; ++round) {
        // The first round's prepare() finds both threads already created by play_url()
        listener.reset_capture();
        CHECK(src.play_url(server.url("/stream")));
        CHECK(pump_until(src, [&]() {
            return listener.saw_state(DecoderState::PLAYING) && listener.pcm_size() > 0;
        }));
        CHECK(listener.pcm_size() < payload.size());
        CHECK(src.prepare());
        CHECK(src.prepare());
        CHECK(pump_to_completion(src, listener));
        CHECK(!listener.saw_state(DecoderState::FAILED));
        CHECK(listener.pcm() == payload);
        CHECK(wait_worker_threads(1, 1));
    }
    CHECK_EQ(listener.distinct_decoder_threads(), 1u);

    server.stop();
    return true;
}

static bool test_prepare_then_destroy() {
    // Destroying right after prepare(), with no playback ever handed to the workers, must
    // shut both down cleanly, including while the reader may still be setting itself up.
    // Repeated to give the sanitizers several chances at that window.
    DecoderConfig config;
    config.persistent_threads = true;
    config.persistent_ring_buffer = true;

    for (int i = 0; i < 20; ++i) {
        CaptureListener listener;
        {
            DecoderSource src(config);
            src.set_listener(&listener);
            CHECK(src.prepare());
        }
        CHECK(wait_worker_threads(0, 0));
        CHECK(listener.states.empty());
    }

    // Without a listener ever set, too
    {
        DecoderSource src(config);
        CHECK(src.prepare());
    }
    CHECK(wait_worker_threads(0, 0));
    return true;
}

static bool test_prepare_then_stop() {
    // stop() with nothing playing after prepare() must leave the parked workers alone,
    // report no state change, and leave them ready for the next playback.
    DecoderConfig config;
    config.persistent_threads = true;

    std::vector<uint8_t> payload_url;
    TestHttpServer::Response resp;
    resp.content_type = "audio/wav";
    resp.body = make_wav(2, 44100, 2048, &payload_url, 0x55AA55AA);
    TestHttpServer server;
    CHECK(server.start(resp));

    std::vector<uint8_t> payload_buf;
    std::vector<uint8_t> wav = make_wav(1, 22050, 1500, &payload_buf, 0xAA55AA55);

    ThreadIdListener listener;
    DecoderSource src(config);
    src.set_listener(&listener);
    CHECK(src.prepare());
    CHECK(wait_worker_threads(1, 1));

    uint64_t start = now_ms();
    src.stop();
    src.stop();
    CHECK(now_ms() - start < 1000);
    src.loop();
    CHECK(listener.states.empty());
    CHECK(src.state() == DecoderState::IDLE);
    CHECK(wait_worker_threads(1, 1));

    CHECK(src.play_url(server.url("/stream")));
    CHECK(pump_to_completion(src, listener));
    CHECK(!listener.saw_state(DecoderState::FAILED));
    CHECK(listener.pcm() == payload_url);

    listener.reset_capture();
    CHECK(src.play_buffer(wav.data(), wav.size(), AudioFileType::WAV));
    CHECK(pump_to_completion(src, listener));
    CHECK(listener.pcm() == payload_buf);

    CHECK(wait_worker_threads(1, 1));
    CHECK_EQ(listener.distinct_decoder_threads(), 1u);

    server.stop();
    return true;
}

static bool test_reader_views_request_text() {
    // The reader views the user agent and CA certificate it is given instead of copying
    // them, so a reader holds nothing on the heap, however long the text. A PEM bundle can
    // run to several KB, which a copy would hold twice on a device. The sanitizer counts
    // live bytes, so this shows nothing is kept, not that nothing was briefly allocated.
    // Nothing here opens a connection, so the CA text need not be a real certificate.
    const std::string user_agent(512, 'u');
    const std::string ca_certificate(8192, 'c');
    // A view of a temporary would dangle as soon as the constructor returned
    static_assert(!std::is_constructible<CStringView, std::string&&>::value &&
                      !std::is_constructible<CStringView, const std::string&&>::value,
                  "CStringView must refuse a temporary std::string");
    // None of these promise a NUL at the end, or text that stays unchanged
    static_assert(!std::is_constructible<CStringView, const char*>::value &&
                      !std::is_constructible<CStringView, std::string_view>::value &&
                      !std::is_constructible<CStringView, std::nullptr_t>::value &&
                      !std::is_constructible<CStringView, char(&)[4]>::value,
                  "CStringView must refuse text without a NUL-termination guarantee");
    static_assert(CStringView("abc").size() == 3 && CStringView("ab\0cd").size() == 2,
                  "CStringView measures a literal up to its first NUL");
    static_assert(std::is_constructible<CStringView, const std::string&>::value &&
                      std::is_constructible<CStringView, const char(&)[4]>::value,
                  "CStringView must accept a std::string the caller keeps and a literal");
#ifdef MD_TEST_HEAP_STATS
    const size_t heap_before = heap_bytes();
#else
    std::printf("  no sanitizer: heap check skipped\n");
#endif
    {
        AudioReader reader(5000, 500, 25, 2048, user_agent, ca_certificate);
#ifdef MD_TEST_HEAP_STATS
        CHECK_EQ(heap_bytes(), heap_before);
#endif
    }
    return true;
}

/// @brief Returns the User-Agent header line of an HTTP request head, or "" if it has none
static std::string user_agent_line(const std::string& head) {
    static constexpr const char* NAME = "\r\nUser-Agent:";
    size_t start = head.find(NAME);
    if (start == std::string::npos) {
        return "";
    }
    start += 2;  // past the CRLF that ends the previous line
    return head.substr(start, head.find("\r\n", start) - start);
}

static bool test_play_url_user_agent() {
    // The configured user agent reaches the server on every request, including those of a
    // later playback by a persistent reader, which reuses the view taken when its thread
    // started. An empty one sends no User-Agent header at all on the host client.
    std::vector<uint8_t> payload;
    TestHttpServer::Response resp;
    resp.content_type = "audio/wav";
    resp.body = make_wav(2, 44100, 1024, &payload);

    for (bool persistent : {false, true}) {
        std::printf("  persistent_threads=%d\n", persistent);
        TestHttpServer server;
        CHECK(server.start(resp));
        DecoderConfig config;
        config.persistent_threads = persistent;
        config.http_user_agent = "micro-decoder-test-agent/1.0 (user-agent check)";
        CaptureListener listener;
        DecoderSource src(config);
        src.set_listener(&listener);
        for (int playback = 0; playback < 2; ++playback) {
            listener.reset_capture();
            CHECK(src.play_url(server.url("/stream.wav")));
            CHECK(pump_to_completion(src, listener));
            CHECK(listener.pcm() == payload);
        }
        std::vector<std::string> heads = server.request_heads();
        CHECK_EQ(heads.size(), 2);
        for (const std::string& head : heads) {
            CHECK(user_agent_line(head) ==
                  "User-Agent: micro-decoder-test-agent/1.0 (user-agent check)");
        }
        server.stop();
    }

    // Empty: the platform client's default, which for libcurl is no header
    TestHttpServer server;
    CHECK(server.start(resp));
    DecoderConfig config;
    config.http_user_agent.clear();
    CaptureListener listener;
    DecoderSource src(config);
    src.set_listener(&listener);
    CHECK(src.play_url(server.url("/stream.wav")));
    CHECK(pump_to_completion(src, listener));
    CHECK(listener.pcm() == payload);
    std::vector<std::string> heads = server.request_heads();
    CHECK_EQ(heads.size(), 1);
    CHECK(user_agent_line(heads[0]).empty());
    server.stop();
    return true;
}

static const TestCase TESTS[] = {
    {"detect_content_type", test_detect_content_type},
    {"detect_url_extension", test_detect_url_extension},
    {"detect_content_signatures", test_detect_content_signatures},
    {"detect_content_short_buffers", test_detect_content_short_buffers},
    {"detect_content_false_positives", test_detect_content_false_positives},
    {"stream_info", test_stream_info},
    {"transfer_buffer", test_transfer_buffer},
    {"ring_buffer_write_acquire", test_ring_buffer_write_acquire},
    {"ring_buffer_threaded_zero_copy", test_ring_buffer_threaded_zero_copy},
    {"ring_buffer_ping_pong", test_ring_buffer_ping_pong},
    {"ring_buffer_one_byte_stream", test_ring_buffer_one_byte_stream},
    {"ring_buffer_wake_writer", test_ring_buffer_wake_writer},
    {"event_flags", test_event_flags},
    {"play_buffer_validation", test_play_buffer_validation},
    {"play_buffer_passthrough", test_play_buffer_passthrough},
    {"play_buffer_autodetect", test_play_buffer_autodetect},
    {"play_buffer_backpressure", test_play_buffer_backpressure},
    {"play_buffer_stop_deferred", test_play_buffer_stop_deferred},
    {"stop_from_callback", test_stop_from_callback},
    {"play_buffer_failure_and_reuse", test_play_buffer_failure_and_reuse},
    {"destructor_while_playing", test_destructor_while_playing},
    {"play_url_stream", test_play_url_stream},
    {"flac_round_trip", test_flac_round_trip},
    {"flac_header_error_fails_at_once", test_flac_header_error_fails_at_once},
    {"flac_recovers_after_corrupt_frame", test_flac_recovers_after_corrupt_frame},
    {"flac_corrupt_tail", test_flac_corrupt_tail},
    {"flac_format_change_fails", test_flac_format_change_fails},
    {"wav_tiny_transfer_buffer", test_wav_tiny_transfer_buffer},
    {"mp3_clip", test_mp3_clip},
    {"opus_clip", test_opus_clip},
    {"vorbis_clip", test_vorbis_clip},
    {"vorbis_chained", test_vorbis_chained},
    {"vorbis_chained_format_change_fails", test_vorbis_chained_format_change_fails},
    {"vorbis_failed_next_link_fails", test_vorbis_failed_next_link_fails},
    {"vorbis_trailing_data_limit", test_vorbis_trailing_data_limit},
    {"mp3_format_change_fails", test_mp3_format_change_fails},
    {"mp3_false_sync_takes_real_format", test_mp3_false_sync_takes_real_format},
    {"mp3_layer_switch_continues", test_mp3_layer_switch_continues},
    {"mp3_input_pause_keeps_layer3", test_mp3_input_pause_keeps_layer3},
    {"play_url_small_ring_buffer", test_play_url_small_ring_buffer},
    {"play_url_persistent_ring_buffer_reuse", test_play_url_persistent_ring_buffer_reuse},
    {"play_url_extension_fallback", test_play_url_extension_fallback},
    {"play_url_content_sniff", test_play_url_content_sniff},
    {"play_url_slow_sniff", test_play_url_slow_sniff},
    {"play_url_sniff_stops_at_match", test_play_url_sniff_stops_at_match},
    {"reader_sniff_cancel", test_reader_sniff_cancel},
    {"play_url_sniff_timeout", test_play_url_sniff_timeout},
    {"play_url_error_states", test_play_url_error_states},
    {"play_url_stop_mid_stream", test_play_url_stop_mid_stream},
    {"play_url_stop_with_full_ring_buffer", test_play_url_stop_with_full_ring_buffer},
    {"play_url_pausing_server_with_unbounded_space_wait",
     test_play_url_pausing_server_with_unbounded_space_wait},
    {"play_url_reader_stops_on_decoder_exit", test_play_url_reader_stops_on_decoder_exit},
    {"thread_token_detects_one_shot_threads", test_thread_token_detects_one_shot_threads},
    {"persistent_threads_reuse", test_persistent_threads_reuse},
    {"persistent_threads_reuse_persistent_ring_buffer",
     test_persistent_threads_reuse_persistent_ring_buffer},
    {"persistent_threads_restart_after_stop", test_persistent_threads_restart_after_stop},
    {"persistent_threads_stop_and_destroy", test_persistent_threads_stop_and_destroy},
    {"persistent_threads_reader_recovers_after_failure",
     test_persistent_threads_reader_recovers_after_failure},
    {"persistent_threads_reader_reuses_connection",
     test_persistent_threads_reader_reuses_connection},
    {"prepare_allocates_only_what_config_keeps", test_prepare_allocates_only_what_config_keeps},
    {"prepare_reuses_threads_and_ring_buffer", test_prepare_reuses_threads_and_ring_buffer},
    {"prepare_twice_and_after_play", test_prepare_twice_and_after_play},
    {"prepare_during_url_playback", test_prepare_during_url_playback},
    {"prepare_then_destroy", test_prepare_then_destroy},
    {"prepare_then_stop", test_prepare_then_stop},
    {"reader_views_request_text", test_reader_views_request_text},
    {"play_url_user_agent", test_play_url_user_agent},
};

/// @brief Compares the TESTS table with the names CMake registers with ctest
/// @return Process exit code: 0 if both list exactly the same tests
static int check_registered(int count, char* names[]) {
    std::set<std::string> registered(names, names + count);
    int problems = 0;
    for (const TestCase& t : TESTS) {
        if (registered.erase(t.name) == 0) {
            std::printf("%s is not in DECODER_TESTS in tests/CMakeLists.txt\n", t.name);
            ++problems;
        }
    }
    for (const std::string& name : registered) {
        std::printf("%s is registered with ctest but not in the TESTS table\n", name.c_str());
        ++problems;
    }
    return problems == 0 ? 0 : 1;
}

int main(int argc, char* argv[]) {
    if (argc > 1 && std::strcmp(argv[1], "--check-registered") == 0) {
        return check_registered(argc - 2, argv + 2);
    }

    const char* filter = (argc > 1) ? argv[1] : nullptr;
    set_log_level(LOG_LEVEL_ERROR);  // keep expected-failure noise out of test output

    // libcurl does not special-case loopback: with http_proxy or ALL_PROXY set it sends
    // the play_url() requests to the proxy instead of the local fixture, which fails five
    // tests for reasons that look like library bugs. Done here rather than as a CTest
    // property so it also covers running this binary directly. Safe before any test
    // spawns a thread; libcurl reads the proxy environment per transfer.
    setenv("no_proxy", "*", 1);

    int ran = 0;
    int failed = 0;
    for (const TestCase& t : TESTS) {
        if (filter && std::strcmp(filter, t.name) != 0) {
            continue;
        }
        ran++;
        std::printf("[ RUN  ] %s\n", t.name);
        bool ok = t.fn();
        std::printf("[ %s ] %s\n", ok ? "PASS" : "FAIL", t.name);
        if (!ok) {
            failed++;
        }
    }
    if (ran == 0) {
        std::fprintf(stderr, "no test matches '%s'\n", filter);
        return 2;
    }
    std::printf("%d/%d tests passed\n", ran - failed, ran);
    return failed == 0 ? 0 : 1;
}
