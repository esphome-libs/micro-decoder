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

/// @file types.h
/// @brief Public types for micro-decoder: AudioFileType, AudioStreamInfo, DecoderConfig,
/// DecoderListener, DecoderState

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#ifndef MICRO_DECODER_VERSION
#define MICRO_DECODER_VERSION "0.0.0"
#endif

namespace micro_decoder {

// ============================================================================
// Log level control (host only; no-op on ESP)
// ============================================================================

inline constexpr int LOG_LEVEL_ERROR = 1;
inline constexpr int LOG_LEVEL_WARN = 2;
inline constexpr int LOG_LEVEL_INFO = 3;
inline constexpr int LOG_LEVEL_DEBUG = 4;

/// @brief Sets the runtime log verbosity (host only; ignored on ESP)
/// @param level One of LOG_LEVEL_ERROR, LOG_LEVEL_WARN, LOG_LEVEL_INFO, or LOG_LEVEL_DEBUG
void set_log_level(int level);

// ============================================================================
// AudioFileType
// ============================================================================

/// @brief Supported audio file types
/// @note Numeric values are fixed but not part of the public API; do not serialize or persist them.
enum class AudioFileType : uint8_t {
    NONE = 0,  // Unknown, undetected, or unsupported format
#ifdef MICRO_DECODER_CODEC_FLAC
    FLAC = 1,
#endif
#ifdef MICRO_DECODER_CODEC_MP3
    MP3 = 2,
#endif
#ifdef MICRO_DECODER_CODEC_OPUS
    OPUS = 3,
#endif
#ifdef MICRO_DECODER_CODEC_VORBIS
    VORBIS = 4,
#endif
#ifdef MICRO_DECODER_CODEC_WAV
    WAV = 5,
#endif
};

/// @brief Returns a human-readable string for the given AudioFileType
/// @param file_type The AudioFileType value to convert
/// @return A null-terminated string naming the codec (e.g., "WAV", "MP3", "NONE")
const char* audio_file_type_to_string(AudioFileType file_type);

/// @brief Detect audio file type from a Content-Type header value and/or URL extension
/// Tries Content-Type first, then falls back to URL extension. Either parameter may be null.
/// @note Returns AudioFileType::NONE for formats whose codec is compiled out
/// (disabled via MICRO_DECODER_CODEC_* defines).
/// @param content_type HTTP Content-Type header value, or nullptr
/// @param url URL string used as fallback via file extension, or nullptr
/// @return Detected AudioFileType, or AudioFileType::NONE if unrecognized
AudioFileType detect_audio_file_type(const char* content_type, const char* url);

/// @brief Recommended number of leading stream bytes for reliable content detection
/// Every signature detect_audio_file_type_from_content() recognizes fits well within
/// this size, including an Ogg page header with a typical single-entry segment table
/// followed by the first packet's codec magic. Fewer bytes may still detect (a bare
/// magic needs as little as 3); pathological Ogg pages with very large segment tables
/// may need more, in which case detection returns AudioFileType::NONE rather than
/// guessing.
inline constexpr size_t DETECT_CONTENT_RECOMMENDED_BYTES = 64;

/// @brief Detect audio file type from the leading bytes of the stream itself
/// Recognizes, in alphabetical codec order: FLAC (native "fLaC" marker or
/// Ogg-encapsulated), MP3 (ID3 tag or validated MPEG audio frame sync), Opus
/// (Ogg page with an "OpusHead" first packet), Vorbis (Ogg page with a
/// "\x01vorbis" first packet), and WAV (RIFF/WAVE). Complements
/// detect_audio_file_type(): content is authoritative where headers can only
/// guess (e.g. audio/ogg does not identify the codec inside the container).
/// @note Returns AudioFileType::NONE for formats whose codec is compiled out
/// (disabled via MICRO_DECODER_CODEC_* defines).
/// @param data Pointer to the first bytes of the audio stream
/// @param length Number of valid bytes at data; DETECT_CONTENT_RECOMMENDED_BYTES
/// is enough for a reliable result. Never reads past data + length.
/// @return Detected AudioFileType, or AudioFileType::NONE if unrecognized or if
/// length is too short to identify a format unambiguously
AudioFileType detect_audio_file_type_from_content(const uint8_t* data, size_t length);

// ============================================================================
// AudioStreamInfo
// ============================================================================

/**
 * @brief Describes the PCM audio format of a decoded stream
 *
 * - A sample represents one channel's unit of audio.
 * - A frame represents one sample per channel.
 */
class AudioStreamInfo {
public:
    /// @brief Constructs a default AudioStreamInfo (16-bit, mono, 16000 Hz)
    AudioStreamInfo() : AudioStreamInfo(16, 1, 16000) {}  // NOLINT(readability-magic-numbers)
    /// @brief Constructs an AudioStreamInfo with the given PCM format parameters
    /// @param bits_per_sample Bits per sample (e.g., 8, 16, 24, or 32)
    /// @param channels Number of audio channels (e.g., 1 for mono, 2 for stereo)
    /// @param sample_rate Sample rate in Hz (e.g., 44100, 48000)
    AudioStreamInfo(uint8_t bits_per_sample, uint8_t channels, uint32_t sample_rate);

    /// @brief Returns the bits per sample
    /// @return Bits per sample (8, 16, 24, or 32).
    uint8_t get_bits_per_sample() const {
        return this->bits_per_sample_;
    }

    /// @brief Returns the number of audio channels
    /// @return Number of channels (e.g., 1 for mono, 2 for stereo).
    uint8_t get_channels() const {
        return this->channels_;
    }

    /// @brief Convert frames to bytes
    /// @param frames Number of PCM frames to convert
    /// @return Number of bytes.
    size_t frames_to_bytes(uint32_t frames) const {
        return static_cast<size_t>(frames) * this->bytes_per_sample_ * this->channels_;
    }

    /// @brief Returns the sample rate
    /// @return Sample rate in Hz (e.g., 44100, 48000).
    uint32_t get_sample_rate() const {
        return this->sample_rate_;
    }

    /// @brief Convert samples to bytes
    /// @param samples Number of PCM samples to convert
    /// @return Number of bytes.
    size_t samples_to_bytes(uint32_t samples) const {
        return static_cast<size_t>(samples) * this->bytes_per_sample_;
    }

    /// @brief Returns true if both AudioStreamInfo objects describe the same PCM format
    /// @param rhs The AudioStreamInfo to compare against
    /// @return true if the PCM formats match
    bool operator==(const AudioStreamInfo& rhs) const;
    /// @brief Returns true if the two AudioStreamInfo objects describe different PCM formats
    /// @param rhs The AudioStreamInfo to compare against
    /// @return true if the PCM formats differ
    bool operator!=(const AudioStreamInfo& rhs) const {
        return !this->operator==(rhs);
    }

private:
    // 32-bit fields
    uint32_t sample_rate_{0};

    // 8-bit fields
    uint8_t bits_per_sample_{0};
    uint8_t bytes_per_sample_{0};
    uint8_t channels_{0};
};

// ============================================================================
// DecoderState
// ============================================================================

/// @brief Decoder lifecycle states
enum class DecoderState : uint8_t {
    IDLE = 0,     ///< Not playing; initial state and state after stop() completes
    PLAYING = 1,  ///< Decoder is actively producing audio
    FAILED = 2,   ///< An error occurred; call play_*() to start a new stream
};

// ============================================================================
// DecoderListener
// ============================================================================

/**
 * @brief Callback interface for DecoderSource events.
 *
 * Implement this interface and pass a pointer to DecoderSource::set_listener().
 *
 * Usage:
 *  1. Subclass DecoderListener and override the three pure-virtual methods.
 *  2. Construct your listener and call DecoderSource::set_listener() before
 *     calling play_url() or play_buffer().
 *  3. on_stream_info() fires once per stream; on_audio_write() fires
 *     repeatedly with PCM frames; on_state_change() fires on every
 *     DecoderState transition.
 *
 * ## Threading model
 *
 * - on_state_change() is called exclusively from the thread that calls
 *   DecoderSource::loop(). It is safe to call stop(), play_url(), or
 *   play_buffer() from this callback.
 * - on_stream_info() and on_audio_write() are called from the decoder
 *   thread. Do NOT call DecoderSource::stop(), play_url(), or
 *   play_buffer() from these callbacks.
 *
 * @code
 * struct MyListener : micro_decoder::DecoderListener {
 *     void on_stream_info(const micro_decoder::AudioStreamInfo& info) override {
 *         // configure your audio sink here
 *     }
 *     size_t on_audio_write(const uint8_t* data, size_t length, uint32_t timeout_ms) override {
 *         // write PCM data to your sink; return bytes actually consumed
 *         return length;
 *     }
 *     void on_state_change(micro_decoder::DecoderState state) override {
 *         // react to PLAYING, FAILED, IDLE transitions
 *     }
 * };
 * @endcode
 */
class DecoderListener {
public:
    virtual ~DecoderListener() = default;

    /// @brief Called exactly once per play_url() or play_buffer() call, before the first
    /// on_audio_write(). Called from the decoder thread. Must not call DecoderSource::stop(),
    /// play_url(), or play_buffer().
    /// @param info PCM format of the decoded stream.
    virtual void on_stream_info(const AudioStreamInfo& info) = 0;

    /// @brief Called with decoded PCM data from the decoder thread
    /// May block up to timeout_ms waiting for the sink to accept data.
    /// Returning fewer than `length` bytes applies backpressure;
    /// the decoder will retry with the unconsumed remainder.
    /// Must not call DecoderSource::stop(), play_url(), or play_buffer().
    /// @param data    Pointer to the decoded PCM bytes (read-only; valid only for the
    ///                 duration of this callback).
    /// @param length  Number of bytes available in `data`.
    /// @param timeout_ms  Maximum time in milliseconds to block waiting for the sink.
    /// @return Number of bytes actually consumed (must be <= length).
    virtual size_t on_audio_write(const uint8_t* data, size_t length, uint32_t timeout_ms) = 0;

    /// @brief Called when the decoder transitions to a new state
    /// Called exclusively from the thread invoking DecoderSource::loop().
    /// @param state The new DecoderState value.
    virtual void on_state_change(DecoderState state) = 0;
};

// ============================================================================
// DecoderConfig
// ============================================================================

/// @brief Smallest ring buffer DecoderSource uses, in bytes
/// A smaller DecoderConfig::ring_buffer_size is raised to this. The floor keeps the
/// first DETECT_CONTENT_RECOMMENDED_BYTES of a stream in one contiguous region of the
/// ring buffer, where play_url() sniffs them to detect the format.
inline constexpr size_t MIN_RING_BUFFER_SIZE = 512;
static_assert(MIN_RING_BUFFER_SIZE >= DETECT_CONTENT_RECOMMENDED_BYTES,
              "the ring buffer must hold the content-detection window");

/// @brief Configuration for DecoderSource
struct DecoderConfig {
    /// @brief HTTP User-Agent header value sent with streaming requests.
    /// Defaults to "micro-decoder/<version> (https://github.com/esphome-libs/micro-decoder)".
    /// Set to an empty string to fall back to the underlying HTTP client's default.
    std::string http_user_agent{"micro-decoder/" MICRO_DECODER_VERSION
                                " (https://github.com/esphome-libs/micro-decoder)"};

    /// @brief PEM-encoded CA certificate(s) used to verify HTTPS server certificates.
    /// When empty, the platform default is used: on ESP-IDF the built-in
    /// MbedTLS certificate bundle (when CONFIG_MBEDTLS_CERTIFICATE_BUNDLE is
    /// enabled); on host (libcurl) the system trust store.
    /// When non-empty, the string must contain one or more PEM-formatted
    /// certificates and is used as the sole trust anchor for HTTPS requests.
    /// Ignored for plain HTTP URLs.
    std::string http_ca_certificate;

    /// @brief Size of the ring buffer between reader and decoder threads (bytes)
    /// Values below MIN_RING_BUFFER_SIZE are raised to it.
    size_t ring_buffer_size{static_cast<size_t>(48) * 1024};  // NOLINT(readability-magic-numbers)

    /// @brief Size of the decoder's output staging buffer in bytes
    /// The decoder grows it if a codec needs more room for one call: to a whole frame for FLAC
    /// and MP3; for Opus, to 20 ms, or to a whole packet with more than two channels or with
    /// micro-opus before 0.5.0; and to one sample per channel for Vorbis. Opus (from micro-opus
    /// 0.5.0) and Vorbis split a packet that doesn't fit over several calls. It decodes only
    /// into an empty buffer, so each on_audio_write() carries at most one call's output: one FLAC
    /// or MP3 frame, one Opus or Vorbis packet or the part of one that fits, or up to the buffer's
    /// size of WAV. Also caps how many encoded bytes the decoder takes from the ring buffer at
    /// once. The reader keeps no staging buffer of its own: it hands ring buffer storage straight
    /// to the HTTP client.
    size_t transfer_buffer_size{8192};  // NOLINT(readability-magic-numbers)

    /// @brief Timeout for one connect and header-fetch attempt, in milliseconds
    /// A server that accepts the connection and then takes its time -- speech synthesised on
    /// demand, for instance -- is given up to six such attempts, so the worst case before
    /// play_url() reports a failure is six times this value. On ESP-IDF each attempt is a
    /// fresh connection; on host the budget is spent waiting on one. It also bounds how long
    /// stop() waits while connecting, since a stop is noticed once per attempt at worst. Body
    /// reads use http_read_timeout_ms instead. On host (libcurl), a stream that stops
    /// delivering data fails once it has stayed below 1 byte/s for that same six-attempt
    /// budget (30 s by default), rounded up to whole seconds; zero turns this check off.
    uint32_t http_timeout_ms{5000};  // NOLINT(readability-magic-numbers)

    /// @brief Maximum time a single HTTP body read may block, in milliseconds (ESP-IDF only)
    /// Applies once the headers have arrived. Bounds how long stop() waits for the reader
    /// thread while a stream is running, since the reader can only observe a stop request
    /// between reads.
    uint32_t http_read_timeout_ms{500};  // NOLINT(readability-magic-numbers)

    /// @brief Maximum time to block in on_audio_write() per call (milliseconds)
    uint32_t audio_write_timeout_ms{25};  // NOLINT(readability-magic-numbers)

    /// @brief Maximum time the reader waits per call for free space in the ring buffer
    /// (milliseconds); UINT32_MAX waits until space frees up or playback stops. Also how
    /// long it backs off when the HTTP client has no data yet, capped at 100 ms.
    uint32_t reader_write_timeout_ms{25};  // NOLINT(readability-magic-numbers)

    /// @brief Size of the ESP-IDF HTTP client receive buffer in bytes
    /// Sets the buffer only on ESP-IDF. On every platform it also caps how much the reader
    /// requests from a single HTTP read (512 bytes when zero), which on ESP-IDF bounds how
    /// long one read can block along with http_read_timeout_ms.
    size_t http_rx_buffer_size{2048};

    /// @brief Keep the ring buffer allocated for the lifetime of the DecoderSource
    /// When false (the default), the ring buffer is allocated by play_url() and freed by
    /// stop(), so an idle DecoderSource holds no ring buffer memory. When true, it is
    /// allocated once at construction and reused by every playback, which trades the memory
    /// for moving the fragmentation-sensitive allocation to construction time instead of
    /// every play_url() call -- as long as that allocation succeeds. A failure there is
    /// logged and play_url() falls back to allocating on demand, carrying the same
    /// fragmentation risk as the false case for that playback. A reused buffer is emptied
    /// before each playback either way. Buffer-sourced playback never allocates a ring
    /// buffer. DecoderSource::prepare() also retries a failed construction-time allocation.
    bool persistent_ring_buffer{false};

    /// @brief Keep the reader and decoder threads alive between playbacks
    /// When false (the default), each play_*() call creates the threads it needs and
    /// stop() joins them, so an idle DecoderSource holds no thread stacks. When true, a
    /// thread is created the first time it is needed and then parks between playbacks,
    /// waiting for the next one, until the DecoderSource is destroyed. That removes the
    /// per-playback task creation and stack allocation, which on ESP-IDF is the largest
    /// transient allocation in a play/stop cycle, in exchange for holding both stacks for
    /// the object's lifetime. Playback behaviour is otherwise identical: codec state is
    /// still built fresh for every playback, and stop() still blocks until both threads
    /// have finished with the current one. Call DecoderSource::prepare() to create both
    /// threads up front rather than at the first playback.
    bool persistent_threads{false};

    // ========================================
    // ESP-IDF thread config (ignored on host)
    // ========================================

    /// @brief Stack size for the reader thread (bytes, ESP-IDF only)
    size_t reader_stack_size{5120};  // NOLINT(readability-magic-numbers)

    /// @brief Stack size for the decoder thread (bytes, ESP-IDF only)
    size_t decoder_stack_size{5120};  // NOLINT(readability-magic-numbers)

    /// @brief FreeRTOS priority for the reader thread (ESP-IDF only)
    int reader_priority{2};

    /// @brief FreeRTOS priority for the decoder thread (ESP-IDF only)
    int decoder_priority{2};

    /// @brief Allocate the decoder task stack in PSRAM (ESP-IDF only)
    /// The reader task stack is always allocated in internal RAM.
    bool decoder_stack_in_psram{false};
};

}  // namespace micro_decoder
