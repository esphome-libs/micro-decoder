# Integration Guide

This guide describes what you need to implement in order to integrate microDecoder into your application. The library handles HTTP streaming, audio format detection, and decoding (FLAC/MP3/Opus/Vorbis/WAV). You provide the PCM audio output via a listener callback.

## Overview

Integration follows this pattern:

1. Add microDecoder to your CMake build
2. Implement the `DecoderListener` interface to receive decoded PCM audio
3. Construct an `DecoderSource` with an optional `DecoderConfig`
4. Call `play_url()` or `play_buffer()` to start decoding
5. Call `loop()` regularly from your thread to receive state callbacks
6. Call `stop()` when done

All three listener methods -- `on_stream_info()`, `on_audio_write()`, and `on_state_change()` -- are pure virtual and must be implemented.

## CMake Integration

### Host (macOS / Linux)

Add microDecoder as a subdirectory or via `FetchContent`, then link against it:

```cmake
add_subdirectory(path/to/micro-decoder)
target_link_libraries(my_app PRIVATE micro_decoder)
```

The library fetches its codec dependencies (`micro-flac`, `micro-mp3`, `micro-opus`, `micro-vorbis`, `micro-wav`) automatically via `FetchContent`. Your system must provide `libcurl` and a C++17 compiler.

### ESP-IDF

Place microDecoder under your project's `components/` directory (or declare it as a managed component). The `CMakeLists.txt` detects an ESP-IDF build automatically when `IDF_TARGET` is defined and registers the component:

```cmake
# No additional CMake changes needed -- idf_component_register is called automatically
```

Declare the dependency in your component's `idf_component.yml` or add `micro_decoder` to your main component's `REQUIRES` list:

```cmake
idf_component_register(
    SRCS "main.cpp"
    REQUIRES micro_decoder
)
```

## Codec Selection

All five codecs (FLAC, MP3, Opus, Vorbis, WAV) are enabled by default. Disable individual codecs to reduce binary size.

### Host (CMake options)

Pass `-D` flags when configuring:

```bash
cmake -B build -DMICRO_DECODER_CODEC_OPUS=OFF -DMICRO_DECODER_CODEC_WAV=OFF
```

| Option | Default |
|---|---|
| `MICRO_DECODER_CODEC_FLAC` | `ON` |
| `MICRO_DECODER_CODEC_MP3` | `ON` |
| `MICRO_DECODER_CODEC_OPUS` | `ON` |
| `MICRO_DECODER_CODEC_VORBIS` | `ON` |
| `MICRO_DECODER_CODEC_WAV` | `ON` |

Disabled codecs are not fetched or compiled.

### ESP-IDF (Kconfig)

Configure via menuconfig:

```bash
idf.py menuconfig
# Navigate to: Micro Decoder
```

Each codec has a `CONFIG_MICRO_DECODER_CODEC_*` bool option (default `y`). Disabling a codec removes all of its code paths from microDecoder and excludes the corresponding codec library from the build.

## Headers

Include `micro_decoder/decoder_source.h` to get `DecoderSource`. Include `micro_decoder/types.h` for `DecoderConfig`, `DecoderListener`, `DecoderState`, `AudioStreamInfo`, and `AudioFileType`.

```cpp
#include "micro_decoder/decoder_source.h"
#include "micro_decoder/types.h"
```

All symbols live in `namespace micro_decoder`.

## Step 1: Implement the DecoderListener

Subclass `DecoderListener` and implement all three callbacks. All methods are pure virtual and required.

```cpp
using namespace micro_decoder;

struct MyAudioSink : DecoderListener {
    // REQUIRED: Write decoded PCM audio to the platform audio output.
    // Called from the decoder thread. May block up to timeout_ms waiting for
    // the sink to accept data -- use this for natural backpressure rather than
    // busy-waiting. Return the number of bytes actually written; returning less
    // than length causes the decoder source to retry with the remainder.
    size_t on_audio_write(const uint8_t* data, size_t length, uint32_t timeout_ms) override {
        return my_audio_output.write(data, length, timeout_ms);
    }

    // REQUIRED: Called once when the stream format is known.
    // Use this to configure your audio output before the first on_audio_write() call.
    void on_stream_info(const AudioStreamInfo& info) override {
        my_audio_output.configure(
            info.get_sample_rate(),
            info.get_channels(),
            info.get_bits_per_sample()
        );
    }

    // REQUIRED: Called on state transitions (IDLE, PLAYING, FAILED).
    void on_state_change(DecoderState state) override {
        if (state == DecoderState::FAILED) {
            log_error("Decoding failed");
        }
    }
};
```

### Thread Safety

`on_state_change()` is called exclusively from the thread that calls `DecoderSource::loop()`. It is safe to call `stop()`, `play_url()`, or `play_buffer()` from this callback.

`on_stream_info()` and `on_audio_write()` are called from the decoder thread. Do not call `stop()`, `play_url()`, or `play_buffer()` from these callbacks.

Every public method except `state()` must be called from a single thread. Calling them concurrently from more than one thread is not supported.

## Step 2: Configure the DecoderSource

`DecoderConfig` has defaults suitable for most use cases. Override fields only when needed.

```cpp
DecoderConfig config;
config.ring_buffer_size    = 500 * 1024;  // 500 KB (increase for high-bitrate streams)
config.transfer_buffer_size = 16 * 1024; // 16 KB (increase from 8 KB default)
config.http_timeout_ms        = 5000;    // HTTP connect and header timeout
config.http_read_timeout_ms   = 500;     // Bounds how long a single body read blocks
config.audio_write_timeout_ms = 50;      // Override default of 25 ms
```

By default the ring buffer is allocated by `play_url()` and freed by `stop()`, so an idle `DecoderSource` holds no streaming buffers. Set `persistent_ring_buffer` to allocate it once at construction and reuse it for every playback instead -- this trades the memory for moving the fragmentation-sensitive allocation to construction time rather than repeating it on every `play_url()` call. If that construction-time allocation fails it is logged, and `play_url()` falls back to allocating on demand. Either way the buffer starts each playback empty:

```cpp
config.persistent_ring_buffer = true;
```

Threads follow the same pattern. By default each `play_*()` call creates the threads it needs and `stop()` joins them. Set `persistent_threads` to create each thread the first time it is needed and keep it parked between playbacks until the `DecoderSource` is destroyed. This removes the per-playback task creation and stack allocation, which on ESP-IDF is the largest transient allocation in a play/stop cycle, in exchange for holding both stacks for the object's lifetime. Codec state is still rebuilt for every playback, and `stop()` still blocks until both threads have finished with the current one:

```cpp
config.persistent_threads = true;
```

To allocate kept resources before the first playback, for example at boot, see [Allocating Kept Resources Up Front](#allocating-kept-resources-up-front).

On ESP-IDF, you can also configure task priorities and stack sizes:

```cpp
// ESP-IDF only
config.reader_priority   = 2;
config.decoder_priority  = 2;
config.reader_stack_size = 8192;          // Increase from 5120 default
config.decoder_stack_size = 8 * 1024;    // Override default of 5120
config.decoder_stack_in_psram = false;  // Set true to put the decoder task stack in PSRAM
```

## Step 3: Create the DecoderSource and Wire the Listener

```cpp
MyAudioSink sink;

DecoderSource decoder(config);  // or DecoderSource decoder; for defaults
decoder.set_listener(&sink);    // Must outlive the decoder
```

`DecoderSource` is non-copyable and non-movable. The listener must remain valid until `stop()` returns or the decoder is destroyed.

### Allocating Kept Resources Up Front

With `persistent_threads` or `persistent_ring_buffer` set (see Step 2), the kept threads and ring buffer land wherever the heap has room when they are first allocated. To choose when that is, call `prepare()` once the `DecoderSource` is constructed, for example at boot before the rest of the firmware allocates around it. With `persistent_threads` it creates both threads, parked until the first playback; with `persistent_ring_buffer` it allocates the ring buffer if construction could not. It is optional: without it, playback allocates on first use as before. It only allocates what is not already held, so calling it twice or after a playback does nothing more, and with neither option set it does nothing and returns `true`. On failure it logs, returns `false` and leaves the object usable; the next `play_*()` call tries again for whatever it needs. The exception is a `DecoderSource` whose constructor could not allocate its event flags: it can never play, so `prepare()` returns `false` without allocating anything, and every `play_*()` call fails too. Both threads are created even if only `play_buffer()` will be used, which never needs the reader. The reader's HTTP client and receive buffer are still created by the first `play_url()`, and TLS session memory is allocated per connection:

```cpp
if (!decoder.prepare()) {
    // Logged already; playback will retry the allocation
}
```

## Step 4: Play a URL or Buffer

### Streaming from a URL

```cpp
bool ok = decoder.play_url("http://example.com/song.flac");
if (!ok) {
    // Failed to start (e.g., ring buffer allocation failure)
}
```

`play_url()` always calls `stop()` first, then spawns a reader thread (HTTP → ring buffer) and a decoder thread (ring buffer → PCM). Returns `false` if initialization failed (e.g., the constructor could not allocate event flags), if the ring buffer cannot be allocated, or if either thread cannot be created; format and connection errors are surfaced later via `DecoderState::FAILED`.

On constrained targets, thread creation is the failure most worth handling: the reader stack is allocated from internal RAM, so a device short on it fails here. Surface the `false` to the user instead of treating `play_url()` as infallible.

Supported schemes: `http://`, `https://`. The audio format is detected from the `Content-Type` response header, falling back to the URL file extension. The reader also checks the first bytes of the body with `detect_audio_file_type_from_content()`, and a match there wins over the headers. Those bytes are read straight into the ring buffer and decoded as usual, so checking them costs no extra copy, and the check stops as soon as the format is recognized. A generic `application/octet-stream` response, an Opus stream served as plain `audio/ogg` (which does not say whether the stream is FLAC, Opus, or Vorbis), or a stream the server mislabels therefore plays correctly. When the first bytes match nothing, the header result stands: an MP3 radio stream is usually joined mid-frame, with no tag or frame header at the start, so it plays by its `Content-Type`.

For HTTPS, server certificates are verified against the platform default trust store: on ESP-IDF this is the built-in MbedTLS certificate bundle (requires `CONFIG_MBEDTLS_CERTIFICATE_BUNDLE`); on host it is the system trust store. To pin a custom CA — for example a private server — set `DecoderConfig::http_ca_certificate` to the PEM-encoded certificate content (not a file path):

```cpp
DecoderConfig config;
config.http_ca_certificate = R"(-----BEGIN CERTIFICATE-----
MIID...
-----END CERTIFICATE-----
)";
```

### Decoding from an In-Memory Buffer

```cpp
std::vector<uint8_t> file_data = load_file("song.mp3");

AudioFileType type = detect_audio_file_type(nullptr, "song.mp3");

bool ok = decoder.play_buffer(file_data.data(), file_data.size(), type);
```

The buffer must remain valid until `stop()` returns or the decoder is destroyed. `play_buffer()` always calls `stop()` first, then spawns only a decoder thread -- no reader thread is needed. Returns `false` if `data` is null, `length` is zero, or `type` is `AudioFileType::NONE` (state unchanged), or if initialization fails or the decoder thread cannot be created (state transitions to `FAILED`). Decode errors are surfaced later via `DecoderState::FAILED`.

To detect the format from the buffer's own bytes instead, leave out the type:

```cpp
bool ok = decoder.play_buffer(file_data.data(), file_data.size());
```

This overload also returns `false`, with the state unchanged, when the format cannot be detected from the content.

### Detecting the Audio Format

`detect_audio_file_type()` takes a Content-Type string (or `nullptr`) and a URL or filename. It checks the Content-Type header first and falls back to the file extension.

```cpp
// From a URL (no Content-Type available yet)
AudioFileType type = detect_audio_file_type(nullptr, "http://example.com/track.mp3");

// From a local file path
AudioFileType type = detect_audio_file_type(nullptr, "/sdcard/track.flac");

// From an HTTP response header
AudioFileType type = detect_audio_file_type("audio/flac", nullptr);

// Ogg is ambiguous: a codecs=opus parameter selects Opus, otherwise Vorbis
AudioFileType opus = detect_audio_file_type("audio/ogg; codecs=opus", nullptr);  // OPUS
AudioFileType vorbis = detect_audio_file_type(nullptr, "track.ogg");             // VORBIS
```

Returns `AudioFileType::NONE` if the format cannot be determined.

The recognized Content-Types and extensions are:

| Type | Content-Type | Extension |
|---|---|---|
| `FLAC` | `audio/flac`, `audio/x-flac` | `.flac` |
| `MP3` | `audio/mpeg`, `audio/mp3`, `audio/x-mpeg` | `.mp3` |
| `OPUS` | `audio/opus`, or `audio/ogg` / `application/ogg` whose codecs parameter names opus | `.opus` |
| `VORBIS` | `audio/vorbis`, or plain `audio/ogg` / `application/ogg` | `.ogg` |
| `WAV` | `audio/wav`, `audio/x-wav`, `audio/wave` | `.wav` |

Ogg can carry either codec, so a plain `audio/ogg` Content-Type and the `.ogg` extension resolve to Vorbis; Opus requires an explicit signal (`audio/opus`, a `codecs=opus` parameter, or the `.opus` extension). Detection never returns a type whose codec is compiled out; it yields `AudioFileType::NONE` instead.

`detect_audio_file_type_from_content()` identifies the format from the first bytes of the stream itself. `DETECT_CONTENT_RECOMMENDED_BYTES` (64) is enough for every signature it knows; a shorter buffer may still match, and it never reads past `length`.

```cpp
AudioFileType type = detect_audio_file_type_from_content(file_data.data(), file_data.size());
```

| Type | Signature |
|---|---|
| `FLAC` | `fLaC` marker, or an Ogg page whose first packet starts with `\x7fFLAC` |
| `MP3` | An `ID3` tag, or an MPEG Layer III frame header with valid version, bitrate, and sample-rate fields |
| `OPUS` | An Ogg page whose first packet starts with `OpusHead` |
| `VORBIS` | An Ogg page whose first packet starts with `\x01vorbis` |
| `WAV` | `RIFF` followed by `WAVE` at offset 8 |

An Ogg page whose first packet is none of these returns `AudioFileType::NONE` rather than a guess. Like `detect_audio_file_type()`, it never returns a type whose codec is compiled out.

## Step 5: Pump Events with loop()

Call `decoder.loop()` regularly from your thread. This pumps pending events and fires `on_state_change()` callbacks on the calling thread. `on_stream_info()` and `on_audio_write()` fire directly from the decoder thread for lowest latency.

```cpp
// Wait for decoding to begin
while (decoder.state() == DecoderState::IDLE) {
    decoder.loop();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
}
// Check for early failure (e.g., connection refused, unsupported format)
if (decoder.state() == DecoderState::FAILED) {
    // Handle error...
}
// Wait for decoding to finish
while (decoder.state() == DecoderState::PLAYING) {
    decoder.loop();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
}
```

If you never call `loop()`, `on_state_change()` will not fire. Decoding, `on_stream_info()`, and `on_audio_write()` still work regardless.

## Step 6: Stop Playback

Call `stop()` to abort playback and join all threads. It is safe to call `stop()` at any time, including from `on_state_change()` callbacks fired by `loop()`. If the decoder was `PLAYING` or `FAILED`, the state transitions to `IDLE` (deferred -- the `on_state_change(IDLE)` callback fires on the next `loop()` call). If the decoder was already `IDLE`, the state is unchanged.

```cpp
decoder.stop();  // Blocks until reader and decoder threads have exited
```

`stop()` also frees the ring buffer, unless `persistent_ring_buffer` is set. With `persistent_threads` set, `stop()` waits for both threads to finish the current playback but leaves them parked for the next one instead of joining them; only the destructor joins.

How long it blocks is bounded by how quickly the threads notice the request. The reader can only check between HTTP reads, so once a stream is running the worst case is roughly `http_read_timeout_ms` against a server that has gone quiet. While a connection is still being established the bound is `http_timeout_ms` instead, since a stop is noticed between connection attempts rather than during one. Lower those values if a caller driving `loop()` from a main loop cannot tolerate the pause; `play_url()` inherits them, since it calls `stop()` first.

The destructor calls `stop()` automatically.

## Logging

Control log verbosity before creating the decoder source:

```cpp
// host builds only; no-op on ESP-IDF
micro_decoder::set_log_level(micro_decoder::LOG_LEVEL_DEBUG);
```

| Constant | Value | Description |
|---|---|---|
| `LOG_LEVEL_ERROR` | 1 | Errors only |
| `LOG_LEVEL_WARN` | 2 | Warnings and above |
| `LOG_LEVEL_INFO` | 3 | Informational and above (default) |
| `LOG_LEVEL_DEBUG` | 4 | All messages |

On ESP-IDF, use the standard `LOG_LOCAL_LEVEL` mechanism instead.

## Minimal Example

A minimal integration that plays a URL and discards the decoded audio:

```cpp
#include "micro_decoder/decoder_source.h"
#include "micro_decoder/types.h"

#include <chrono>
#include <thread>

using namespace micro_decoder;

struct NullSink : DecoderListener {
    void on_stream_info(const AudioStreamInfo&) override {}
    size_t on_audio_write(const uint8_t* data, size_t length, uint32_t /*timeout_ms*/) override {
        return length;  // Discard audio
    }
    void on_state_change(DecoderState) override {}
};

int main() {
    NullSink sink;
    DecoderSource decoder;
    decoder.set_listener(&sink);

    if (!decoder.play_url("http://example.com/song.mp3")) {
        return 1;
    }

    while (decoder.state() == DecoderState::IDLE) {
        decoder.loop();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    bool failed = decoder.state() == DecoderState::FAILED;
    if (!failed) {
        while (decoder.state() == DecoderState::PLAYING) {
            decoder.loop();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        failed = decoder.state() == DecoderState::FAILED;
    }

    decoder.stop();
    return failed ? 1 : 0;
}
```

## Configuration Reference

### DecoderConfig

| Field | Type | Default | Description |
|---|---|---|---|
| `ring_buffer_size` | `size_t` | `49152` (48 KB) | Ring buffer size in bytes between the reader and decoder threads. Larger values absorb more HTTP jitter at the cost of memory. Values below `MIN_RING_BUFFER_SIZE` (512 bytes) are raised to it, so the start of a stream always fits for format detection. |
| `persistent_ring_buffer` | `bool` | `false` | Keep the ring buffer allocated for the lifetime of the `DecoderSource`. When `false`, `play_url()` allocates it and `stop()` frees it. When `true`, it is allocated once at construction and reused, trading the memory for moving the fragmentation-sensitive allocation to construction time. A construction-time failure is logged and `prepare()` or `play_url()` retries it. A reused buffer is emptied before each playback. Buffer playback never allocates a ring buffer either way. |
| `persistent_threads` | `bool` | `false` | Keep the reader and decoder threads alive between playbacks. When `false`, each `play_*()` call creates the threads it needs and `stop()` joins them. When `true`, each thread is created the first time it is needed and then parks between playbacks until the `DecoderSource` is destroyed, removing the per-playback task creation and stack allocation at the cost of holding both stacks for the object's lifetime. Call `prepare()` to create both threads up front instead. Codec state is still rebuilt for every playback. |
| `transfer_buffer_size` | `size_t` | `8192` (8 KB) | Size in bytes of the flat buffer the decoder stages decoded audio in before `on_audio_write()`. The decoder grows it if a codec needs more room for one call: to a whole frame for FLAC and MP3; for Opus, to 20 ms, or to a whole packet with more than two channels or with micro-opus before 0.5.0; and to one sample per channel for Vorbis. Opus (from micro-opus 0.5.0) and Vorbis split a packet that doesn't fit over several calls. It decodes only into an empty buffer, so each `on_audio_write()` carries at most one call's output: one FLAC or MP3 frame, one Opus or Vorbis packet or the part of one that fits, or up to the buffer's size of WAV. Also caps how many encoded bytes the decoder takes from the ring buffer at once. The reader keeps no staging buffer of its own: it hands ring buffer storage straight to the HTTP client. |
| `http_timeout_ms` | `uint32_t` | `5000` | Timeout for one connect and header-fetch attempt, in milliseconds. A server that is slow to produce headers gets up to six attempts, so the worst case before `play_url()` fails is six times this value. On ESP-IDF each attempt is a fresh connection; on host the budget is spent waiting on one. Also bounds how long `stop()` waits while connecting, since a stop is noticed once per attempt at worst. While checking the first body bytes for the format, the reader gives up waiting after this long without any new data and goes by the headers. On host (libcurl), a stream that stops delivering data fails once it has stayed below 1 byte/s for six times this value (30 s by default), rounded up to whole seconds; `0` turns this check off. |
| `http_read_timeout_ms` | `uint32_t` | `500` | Maximum time a single HTTP body read may block, in milliseconds, applied once the headers have arrived. Bounds how long `stop()` waits for the reader thread while a stream is running, since it can only observe a stop request between reads. No effect on host, where reads do not block. |
| `http_user_agent` | `std::string` | `"micro-decoder/<version> (https://github.com/esphome-libs/micro-decoder)"` | User-Agent header value sent with streaming requests. Set to empty to fall back to the underlying HTTP client's default. |
| `http_ca_certificate` | `std::string` | `""` | PEM-encoded CA certificate(s) used to verify HTTPS servers. Empty falls back to the platform default trust store (MbedTLS certificate bundle on ESP-IDF when `CONFIG_MBEDTLS_CERTIFICATE_BUNDLE` is enabled; system trust store on host). Ignored for plain HTTP. |
| `audio_write_timeout_ms` | `uint32_t` | `25` | Maximum time to block in `on_audio_write()` per call, in milliseconds. |
| `reader_write_timeout_ms` | `uint32_t` | `25` | Maximum time the reader waits for free space in the ring buffer per call, in milliseconds. Also how long it backs off when the HTTP client has no data yet. |
| `http_rx_buffer_size` | `size_t` | `2048` | ESP-IDF HTTP client receive buffer size in bytes. On every platform it also caps how much the reader requests from a single HTTP read (512 bytes when set to 0), which on ESP-IDF bounds how long one read can block along with `http_read_timeout_ms`. |
| `reader_stack_size` | `size_t` | `5120` (5 KB) | Reader task stack size in bytes. ESP-IDF only. |
| `decoder_stack_size` | `size_t` | `5120` (5 KB) | Decoder task stack size in bytes. ESP-IDF only. |
| `reader_priority` | `int` | `2` | FreeRTOS priority for the reader task. ESP-IDF only. |
| `decoder_priority` | `int` | `2` | FreeRTOS priority for the decoder task. ESP-IDF only. |
| `decoder_stack_in_psram` | `bool` | `false` | Allocate the decoder task stack in PSRAM. The reader task stack is always in internal RAM. ESP-IDF only. |

---

## Types Reference

### AudioStreamInfo

Describes the decoded PCM format delivered via `on_audio_write()`.

| Method | Return type | Description |
|---|---|---|
| `get_bits_per_sample()` | `uint8_t` | Bits per sample |
| `get_channels()` | `uint8_t` | Number of channels |
| `get_sample_rate()` | `uint32_t` | Sample rate in Hz |
| `frames_to_bytes(uint32_t)` | `size_t` | Convert frame count to bytes |
| `samples_to_bytes(uint32_t)` | `size_t` | Convert sample count to bytes |

The default `AudioStreamInfo` constructor produces 16-bit, mono, 16000 Hz. The actual stream format is delivered via `on_stream_info()` before the first `on_audio_write()` call.

`on_stream_info()` fires once per playback: the listener can't be reconfigured mid-stream, so a stream whose format changes partway through fails at the change, after all the audio before it has been delivered. Chained Ogg Vorbis streams, such as Ogg Vorbis radio streams that start a new logical stream at each track change, play through every link without interruption as long as each link has the same sample rate and channel count. A link in a different format ends the playback in `FAILED`. Data after a link that is not another Vorbis stream, such as a trailing tag, is skipped, and the playback ends normally when the input does. More than 64 KiB of it ends the playback in `FAILED` instead, so a stream that keeps sending data the decoder can't follow fails rather than playing silence. A next link that is a Vorbis stream the decoder can't set up ends the playback in `FAILED` rather than being skipped. A new link must follow the previous link's end-of-stream page: a stream that starts a new link without ending the old one, or that skips Ogg page sequence numbers, fails. Icecast skips sequence numbers between the cached header pages it sends a new listener and the live pages that follow, so live Icecast Ogg streams (Vorbis and Opus) fail when playback starts until the Ogg demuxer the codecs share accepts that gap. Chained Opus and Ogg FLAC streams are not followed.

---

### AudioFileType

| Value | Description |
|---|---|
| `NONE` | Unknown or undetected format (always available) |
| `FLAC` | FLAC (only when `MICRO_DECODER_CODEC_FLAC` is enabled) |
| `MP3` | MP3 (only when `MICRO_DECODER_CODEC_MP3` is enabled) |
| `OPUS` | Opus in Ogg (only when `MICRO_DECODER_CODEC_OPUS` is enabled) |
| `VORBIS` | Vorbis in Ogg (only when `MICRO_DECODER_CODEC_VORBIS` is enabled) |
| `WAV` | WAV (only when `MICRO_DECODER_CODEC_WAV` is enabled) |

Use `audio_file_type_to_string(AudioFileType)` to get a human-readable name.

---

### DecoderState

| Value | Description |
|---|---|
| `IDLE` | No active playback; ready |
| `PLAYING` | Decoding and delivering audio |
| `FAILED` | Unrecoverable error (e.g., HTTP failure, unsupported format) |

Transitions fire `on_state_change()` on the thread calling `loop()`. After `FAILED`, call `play_url()` or `play_buffer()` to start a new stream (they call `stop()` internally).
