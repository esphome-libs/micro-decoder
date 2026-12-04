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

#include "micro_decoder/decoder_source.h"

#include "audio_decoder.h"
#include "audio_reader.h"
#include "micro_decoder/types.h"
#include "platform/event_flags.h"
#include "platform/logging.h"
#include "platform/thread.h"
#include "ring_buffer.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <string>

namespace micro_decoder {

static constexpr const char* TAG = "micro_decoder.decoder_source";

// Worker thread names: the FreeRTOS task names on ESP-IDF, the pthread names on host
static constexpr const char* READER_THREAD_NAME = "md_reader";
static constexpr const char* DECODER_THREAD_NAME = "md_decoder";

// ============================================================================
// Event flag bits
// ============================================================================

static constexpr uint32_t FLAG_READER_READY = (1U << 0);
static constexpr uint32_t FLAG_READER_FINISHED = (1U << 1);
static constexpr uint32_t FLAG_READER_ERROR = (1U << 2);
static constexpr uint32_t FLAG_COMMAND_STOP = (1U << 3);
static constexpr uint32_t FLAG_DECODER_STARTED = (1U << 4);
static constexpr uint32_t FLAG_DECODER_FINISHED = (1U << 5);
static constexpr uint32_t FLAG_DECODER_FAILED = (1U << 6);
// Set when the decoder thread is done with a playback for any reason: nothing will
// drain the ring buffer any more, so the reader should hang up. Unlike
// FLAG_DECODER_FAILED (consumed by pump_events on the user's thread), this flag stays
// set until the next play_*()/stop(), so the reader cannot miss it.
static constexpr uint32_t FLAG_DECODER_DONE = (1U << 7);
// Set after FLAG_DECODER_DONE, once the decoder thread has stopped touching the ring
// buffer altogether. stop() waits on it as the decoder's end-of-playback handshake.
static constexpr uint32_t FLAG_DECODER_EXITED = (1U << 8);
// Reader-side counterpart of FLAG_DECODER_EXITED, waited on by stop()
static constexpr uint32_t FLAG_READER_EXITED = (1U << 9);
// Hand a playback to a worker thread. Each worker clears its own start bit before
// running so a persistent worker cannot pick the same playback up twice.
static constexpr uint32_t FLAG_READER_START = (1U << 10);
static constexpr uint32_t FLAG_DECODER_START = (1U << 11);
// Tells the worker threads to exit. Set only by the destructor, once no playback is
// active, and never cleared: it is the one flag that outlives a playback.
static constexpr uint32_t FLAG_SHUTDOWN = (1U << 12);

// Every per-playback flag. Cleared between playbacks; FLAG_SHUTDOWN is deliberately absent.
static constexpr uint32_t ALL_FLAGS =
    FLAG_READER_READY | FLAG_READER_FINISHED | FLAG_READER_ERROR | FLAG_COMMAND_STOP |
    FLAG_DECODER_STARTED | FLAG_DECODER_FINISHED | FLAG_DECODER_FAILED | FLAG_DECODER_DONE |
    FLAG_DECODER_EXITED | FLAG_READER_EXITED | FLAG_READER_START | FLAG_DECODER_START;

// Waits with no timeout. The event flags treat this value as "forever" on every platform.
static constexpr uint32_t WAIT_FOREVER_MS = UINT32_MAX;

// Longest the reader backs off when the HTTP client has no data yet. Readiness of the
// network sets no flag, so a longer backoff only delays the next read.
static constexpr uint32_t MAX_HTTP_IDLE_BACKOFF_MS = 100;

// ============================================================================
// DecoderSource::Impl
// ============================================================================

/// @brief Internal implementation state for DecoderSource (pImpl)
struct DecoderSource::Impl {
    // Struct fields
    /// @brief The caller's settings, fixed for the object's lifetime
    /// @note Declared first so it is destroyed last, after both worker threads are joined:
    /// the reader's HTTP client views http_user_agent and http_ca_certificate here rather
    /// than copying them. Nothing changes this after the constructor, so those views never
    /// see the strings reallocate.
    DecoderConfig config;
    EventFlags event_flags;
    RingBuffer ring_buffer;
    /// @brief URL for the active URL-sourced playback
    /// Owned here rather than captured per thread so that starting a thread needs no
    /// allocation. Only written by play_url(), which runs after the previous playback has
    /// finished, so no worker is reading it.
    std::string url;

    /// @brief Worker threads, declared last so their destructors run first
    /// Members are destroyed in reverse declaration order, so the backstop join in
    /// ~PlatformThread has to happen before the event flags, ring buffer, and URL the threads
    /// touch are gone. Everything declared after these is trivially destructible.
    /// @note ~DecoderSource() stops any playback and then shuts both threads down explicitly;
    /// this only decides what an unjoined thread would find still alive. A persistent worker
    /// blocks until FLAG_SHUTDOWN is set, so that backstop must never be the first join.
    PlatformThread decoder_thread;
    PlatformThread reader_thread;

    // Pointer fields
    /// @brief Source buffer for the active buffer-sourced playback; owned by the caller
    const uint8_t* buffer_data{nullptr};
    std::atomic<DecoderListener*> listener{nullptr};

    // size_t fields
    size_t buffer_length{0};

    // 8-bit fields
    std::atomic<DecoderState> decoder_state{DecoderState::IDLE};
    std::atomic<AudioFileType> detected_file_type{AudioFileType::NONE};

    // bool fields
    bool initialized_{false};
    /// @brief Whether the active playback streams from this->url rather than buffer_data
    /// Only written by play_*(), which runs after the previous playback has finished.
    bool source_is_url_{false};
    /// @brief Set while a worker has been handed a playback it has not yet reported done
    /// Touched only by the caller's thread. Distinct from PlatformThread::joinable(): a
    /// persistent worker stays joinable while idle between playbacks.
    bool reader_active_{false};
    bool decoder_active_{false};
    std::atomic<bool> pending_state_notification_{false};

    explicit Impl(const DecoderConfig& cfg)
        : config(cfg), initialized_(this->event_flags.create()) {
        if (this->config.ring_buffer_size < MIN_RING_BUFFER_SIZE) {
            // Both values are below 512, so they fit %u; newlib-nano's printf on ESP-IDF may
            // not support %zu
            MD_LOGW(TAG, "ring_buffer_size %u is below the minimum; using %u bytes",
                    static_cast<unsigned>(this->config.ring_buffer_size),
                    static_cast<unsigned>(MIN_RING_BUFFER_SIZE));
            this->config.ring_buffer_size = MIN_RING_BUFFER_SIZE;
        }
        // Claim the ring buffer up front so the fragmentation-sensitive allocation happens
        // once, here, rather than on every play_url(). A failure is not fatal: it costs that
        // head start, and ensure_ring_buffer() retries at play time.
        if (this->config.persistent_ring_buffer &&
            !this->ring_buffer.create(this->config.ring_buffer_size)) {
            MD_LOGW(TAG, "Failed to preallocate the ring buffer; will retry on playback");
        }
    }

    /// @brief Makes an empty ring buffer available, allocating one if none is held
    /// @note A retained buffer still holds whatever the previous playback left unread, so it
    /// is reset rather than reused as-is.
    /// @return true if the ring buffer is ready for use
    bool ensure_ring_buffer() {
        if (this->ring_buffer.allocated()) {
            return this->ring_buffer.reset();
        }
        return this->ring_buffer.create(this->config.ring_buffer_size);
    }

    /// @brief Allocates whatever the config keeps for the object's lifetime and is not yet held
    /// The ring buffer when persistent_ring_buffer is set, and both worker threads, parked on
    /// their start flags, when persistent_threads is set. Never resets or frees anything, so
    /// it is safe while a playback is active: a held ring buffer is left as is, and a worker
    /// created here waits for a start bit that only play_*() sets.
    /// @return true if everything the config keeps is now held
    bool prepare() {
        if (!this->config.persistent_ring_buffer && !this->config.persistent_threads) {
            return true;
        }
        // Without event flags nothing can ever play, and a worker could never be handed a
        // playback or told to exit, so there is nothing worth allocating
        if (!this->initialized_) {
            MD_LOGE(TAG, "Not initialized (event flags allocation failed)");
            return false;
        }
        bool ok = true;
        if (this->config.persistent_ring_buffer && !this->ring_buffer.allocated()) {
            if (!this->ring_buffer.create(this->config.ring_buffer_size)) {
                MD_LOGW(TAG, "Failed to allocate the ring buffer; will retry on playback");
                ok = false;
            }
        }
        if (this->config.persistent_threads) {
            // Each is attempted even if the other fails; play_*() creates whatever is missing
            if (!this->ensure_reader_thread()) {
                MD_LOGW(TAG, "Failed to create the reader thread; will retry on playback");
                ok = false;
            }
            if (!this->ensure_decoder_thread()) {
                MD_LOGW(TAG, "Failed to create the decoder thread; will retry on playback");
                ok = false;
            }
        }
        return ok;
    }

    /// @brief Frees the ring buffer unless it is configured to persist
    /// @note Both workers must have reported the playback done first; they read and write
    /// the ring buffer.
    void release_ring_buffer() {
        if (!this->config.persistent_ring_buffer) {
            this->ring_buffer.release();
        }
    }

    /// @brief Updates the decoder state and notifies the listener immediately
    /// Only called from pump_events(), which runs on the user's thread via loop().
    void set_state(DecoderState s) {
        this->decoder_state.store(s, std::memory_order_release);
        DecoderListener* l = this->listener.load(std::memory_order_acquire);
        if (l != nullptr) {
            l->on_state_change(s);
        }
    }

    /// @brief Updates the decoder state without notifying the listener.
    /// The notification is deferred to the next pump_events() call via loop().
    void store_state(DecoderState s) {
        this->decoder_state.store(s, std::memory_order_release);
        this->pending_state_notification_.store(true, std::memory_order_release);
    }

    /// @brief Fires a state change deferred by stop() or a play_*() error path
    /// @note Touches no event flags, so it is safe even when they were never created.
    void drain_pending_notification() {
        if (!this->pending_state_notification_.exchange(false, std::memory_order_acq_rel)) {
            return;
        }
        DecoderState s = this->decoder_state.load(std::memory_order_acquire);
        DecoderListener* l = this->listener.load(std::memory_order_acquire);
        if (l != nullptr) {
            l->on_state_change(s);
        }
    }

    /// @brief Reads pending event flags and fires listener callbacks
    /// Called from DecoderSource::loop() on the user's thread.
    void pump_events() {
        uint32_t flags = this->event_flags.get();

        // Check FAILED first -- if the decoder failed, skip STARTED/FINISHED to avoid
        // spurious PLAYING or IDLE callbacks before the FAILED transition.
        bool failed = (flags & FLAG_DECODER_FAILED) != 0;
        bool started = !failed && (flags & FLAG_DECODER_STARTED) != 0;
        bool finished = !failed && (flags & FLAG_DECODER_FINISHED) != 0;

        // Clear everything this call consumes before running any callback. A listener may
        // call stop() or play_url() from on_state_change(), and clearing afterwards would
        // discard flags belonging to the playback it just started.
        this->event_flags.clear(
            flags & (FLAG_DECODER_FAILED | FLAG_DECODER_STARTED | FLAG_DECODER_FINISHED));

        if (failed) {
            this->set_state(DecoderState::FAILED);
            return;
        }

        if (started &&
            this->decoder_state.load(std::memory_order_acquire) != DecoderState::FAILED) {
            this->set_state(DecoderState::PLAYING);
        }

        if (finished &&
            this->decoder_state.load(std::memory_order_acquire) == DecoderState::PLAYING) {
            this->set_state(DecoderState::IDLE);
        }
    }

    // ========================================
    // Worker thread lifecycle
    // ========================================

    /// @brief Asks both workers to abandon the active playback
    /// The reader may be waiting for ring buffer space that nothing will free: the decoder
    /// stops draining, or never started. So besides the stop flag, cut that wait short.
    /// @note Caller's thread only. It is the only thread that creates, resets, or releases
    /// the ring buffer, so the wake cannot overlap any of those; with nothing allocated it
    /// does nothing.
    void request_stop() {
        this->event_flags.set(FLAG_COMMAND_STOP);
        this->ring_buffer.wake_writer();
    }

    /// @brief Makes sure a reader thread exists, parked until a playback is handed to it
    /// @return false if no thread is alive and one could not be created
    bool ensure_reader_thread() {
        if (this->reader_thread.joinable()) {
            return true;
        }
        // Always in internal RAM for lwip settings compatibility
        ThreadConfig cfg{READER_THREAD_NAME, this->config.reader_stack_size,
                         this->config.reader_priority, false};
        return this->reader_thread.start(cfg, &Impl::reader_entry, this);
    }

    /// @brief Makes sure a decoder thread exists, parked until a playback is handed to it
    /// @return false if no thread is alive and one could not be created
    bool ensure_decoder_thread() {
        if (this->decoder_thread.joinable()) {
            return true;
        }
        ThreadConfig cfg{DECODER_THREAD_NAME, this->config.decoder_stack_size,
                         this->config.decoder_priority, this->config.decoder_stack_in_psram};
        return this->decoder_thread.start(cfg, &Impl::decoder_entry, this);
    }

    /// @brief Makes sure a reader thread exists and hands it the playback in this->url
    /// @return false if no thread is alive and one could not be created
    bool launch_reader() {
        if (!this->ensure_reader_thread()) {
            return false;
        }
        this->reader_active_ = true;
        this->event_flags.set(FLAG_READER_START);
        return true;
    }

    /// @brief Makes sure a decoder thread exists and hands it the active playback
    /// @return false if no thread is alive and one could not be created
    bool launch_decoder() {
        if (!this->ensure_decoder_thread()) {
            return false;
        }
        this->decoder_active_ = true;
        this->event_flags.set(FLAG_DECODER_START);
        return true;
    }

    /// @brief Blocks until the reader has finished the playback it was handed, if any
    /// A one-shot worker exits right after reporting, so it is joined here as well; a
    /// persistent one goes back to waiting for the next start and is left alone.
    void wait_reader_finished() {
        if (!this->reader_active_) {
            return;
        }
        this->event_flags.wait(FLAG_READER_EXITED, false, false, WAIT_FOREVER_MS);
        this->reader_active_ = false;
        if (!this->config.persistent_threads) {
            this->reader_thread.join();
        }
    }

    /// @brief Blocks until the decoder has finished the playback it was handed, if any
    /// @see wait_reader_finished
    void wait_decoder_finished() {
        if (!this->decoder_active_) {
            return;
        }
        this->event_flags.wait(FLAG_DECODER_EXITED, false, false, WAIT_FOREVER_MS);
        this->decoder_active_ = false;
        if (!this->config.persistent_threads) {
            this->decoder_thread.join();
        }
    }

    /// @brief Tells idle workers to exit and joins them
    /// @note Only valid once no playback is active, i.e. after stop(). One-shot workers
    /// were already joined there, so this only ever waits on persistent ones.
    void shutdown_threads() {
        if (this->initialized_) {
            this->event_flags.set(FLAG_SHUTDOWN);
        }
        this->reader_thread.join();
        this->decoder_thread.join();
    }

    // ========================================
    // HTTP reader thread body
    // ========================================

    /// @brief pthread trampoline for the reader thread
    /// @param arg Pointer to the owning Impl
    /// @return Always nullptr; the result is unused
    static void* reader_entry(void* arg) {
        set_current_thread_name(READER_THREAD_NAME);
        static_cast<Impl*>(arg)->reader_thread_main();
        return nullptr;
    }

    /// @brief Reader thread outer loop: one playback per start request
    /// Runs exactly once when threads are not persistent, so stop() can join it, and
    /// otherwise until FLAG_SHUTDOWN. The start bit is consumed before the playback runs
    /// so that looping back cannot re-run a playback the caller has already been told is
    /// done.
    void reader_thread_main() {
        // One AudioReader for the thread's whole life, so a persistent reader keeps its HTTP
        // client (and, on ESP-IDF, the esp_http_client handle with its receive buffer and TLS
        // transport) between playbacks instead of rebuilding it for each one. It views the
        // user agent and CA certificate in this->config instead of copying them, which is
        // safe because config outlives this thread and never changes (see its declaration).
        AudioReader reader(this->config.http_timeout_ms, this->config.http_read_timeout_ms,
                           this->config.reader_write_timeout_ms, this->config.http_rx_buffer_size,
                           this->config.http_user_agent, this->config.http_ca_certificate);
        reader.set_sink(&this->ring_buffer);
        // Connecting blocks for far longer than a body read, so let it be abandoned too
        reader.set_cancel_check(&Impl::reader_cancelled, this);

        do {
            uint32_t bits = this->event_flags.wait(FLAG_READER_START | FLAG_SHUTDOWN, false, false,
                                                   WAIT_FOREVER_MS);
            if (bits & FLAG_SHUTDOWN) {
                break;
            }
            this->event_flags.clear(FLAG_READER_START);
            this->reader_thread_func(reader);
            // Hang up now rather than at the next playback, so an idle reader holds no socket
            reader.finish_stream();
            this->event_flags.set(FLAG_READER_EXITED);
        } while (this->config.persistent_threads);
    }

    /// @brief Polled by the HTTP client while it blocks connecting
    /// @param arg Pointer to the owning Impl
    /// @return true once a stop has been requested
    static bool reader_cancelled(void* arg) {
        auto* impl = static_cast<Impl*>(arg);
        return (impl->event_flags.get() & (FLAG_COMMAND_STOP | FLAG_DECODER_DONE)) != 0;
    }

    /// @brief Streams one playback from the URL in this->url
    /// @param reader The thread's reader, reused across playbacks when threads persist
    void reader_thread_func(AudioReader& reader) {
        if (!reader.start_url(this->url)) {
            MD_LOGE(TAG, "Reader failed to open URL");
            this->event_flags.set(FLAG_READER_ERROR);
            return;
        }

        // Signal the file type to the decoder
        this->detected_file_type.store(reader.file_type(), std::memory_order_release);
        this->event_flags.set(FLAG_READER_READY);

        while (true) {
            // Stop when commanded, or when the decoder thread has exited (e.g. after a
            // decode failure): nothing drains the ring buffer once the decoder is gone,
            // so continuing would download the rest of the stream for nothing.
            if (this->event_flags.get() & (FLAG_COMMAND_STOP | FLAG_DECODER_DONE)) {
                break;
            }

            AudioReaderState rs = reader.run();
            if (rs == AudioReaderState::FINISHED) {
                MD_LOGD(TAG, "Reader finished");
                this->event_flags.set(FLAG_READER_FINISHED);
                break;
            }
            if (rs == AudioReaderState::FAILED) {
                MD_LOGE(TAG, "Reader error");
                this->event_flags.set(FLAG_READER_ERROR);
                break;
            }

            if (rs == AudioReaderState::IDLE) {
                // No data available from HTTP; yield to avoid a tight spin.
                // Wakes immediately on a stop command or decoder exit. Nothing signals
                // that the network has data, so this wait is always bounded, even when
                // the wait for ring buffer space is not.
                this->event_flags.wait(
                    FLAG_COMMAND_STOP | FLAG_DECODER_DONE, false, false,
                    std::min(this->config.reader_write_timeout_ms, MAX_HTTP_IDLE_BACKOFF_MS));
            }
        }
    }

    // ========================================
    // Decoder thread body
    // ========================================

    /// @brief pthread trampoline for the decoder thread
    /// @param arg Pointer to the owning Impl
    /// @return Always nullptr; the result is unused
    static void* decoder_entry(void* arg) {
        set_current_thread_name(DECODER_THREAD_NAME);
        static_cast<Impl*>(arg)->decoder_thread_main();
        return nullptr;
    }

    /// @brief Decoder thread outer loop: one playback per start request
    /// @see reader_thread_main for the one-shot versus persistent behaviour
    void decoder_thread_main() {
        do {
            uint32_t bits = this->event_flags.wait(FLAG_DECODER_START | FLAG_SHUTDOWN, false, false,
                                                   WAIT_FOREVER_MS);
            if (bits & FLAG_SHUTDOWN) {
                break;
            }
            this->event_flags.clear(FLAG_DECODER_START);
            if (this->source_is_url_) {
                this->decode_url_stream();
            } else {
                this->run_decoder_buffer(this->buffer_data, this->buffer_length,
                                         this->detected_file_type.load(std::memory_order_acquire));
            }
            // Tell the reader the decoder is gone, whatever the exit reason, then cut short
            // any wait it is in for ring buffer space, which nothing will free now. The
            // flag is posted before the wake so the reader sees it once its wait returns.
            this->event_flags.set(FLAG_DECODER_DONE);
            if (this->source_is_url_) {
                this->ring_buffer.wake_writer();
            }
            // Only now tell stop() the playback is over: it may release or reset the ring
            // buffer as soon as it sees this, and wake_writer() must not overlap either
            this->event_flags.set(FLAG_DECODER_EXITED);
        } while (this->config.persistent_threads);
    }

    /// @brief Waits for the reader, then runs the decode loop for URL-based playback
    void decode_url_stream() {
        // Wait for the reader to report a file type or an error. No timeout here: the reader
        // keeps its own time (connect attempts, the content sniff's deadline) and always
        // reports one or the other before it exits, and stop() wakes this wait through
        // FLAG_COMMAND_STOP. A second clock here could only fail a stream the reader is
        // still making progress on, such as a slow server trickling in its first bytes.
        // FLAG_READER_EXITED is a backstop in case the reader ever exits without reporting.
        uint32_t bits = this->event_flags.wait(
            FLAG_READER_READY | FLAG_READER_ERROR | FLAG_COMMAND_STOP | FLAG_READER_EXITED, false,
            false, WAIT_FOREVER_MS);

        if (bits & FLAG_COMMAND_STOP) {
            return;
        }
        if (bits & FLAG_READER_ERROR) {
            this->event_flags.set(FLAG_DECODER_FAILED);
            return;
        }
        if ((bits & FLAG_READER_READY) == 0) {
            // Falling through would decode with whatever file type was left over from an
            // earlier playback
            MD_LOGE(TAG, "Reader exited without reporting a file type");
            this->event_flags.set(FLAG_DECODER_FAILED);
            return;
        }

        AudioFileType file_type = this->detected_file_type.load(std::memory_order_acquire);

        this->run_decoder(file_type);
    }

    // ========================================
    // Common decoder logic - HTTP streaming source
    // ========================================

    /// @brief Runs the decode loop for URL-sourced audio
    void run_decoder(AudioFileType file_type) {
        AudioDecoder decoder(this->config.transfer_buffer_size);
        decoder.set_source(&this->ring_buffer);

        if (!decoder.start(file_type)) {
            MD_LOGE(TAG, "Decoder start failed for %s", audio_file_type_to_string(file_type));
            this->event_flags.set(FLAG_DECODER_FAILED);
            return;
        }

        this->event_flags.set(FLAG_DECODER_STARTED);

        while (true) {
            uint32_t flags = this->event_flags.get();

            if (flags & FLAG_COMMAND_STOP) {
                break;
            }

            bool reader_done = (flags & (FLAG_READER_FINISHED | FLAG_READER_ERROR)) != 0;

            AudioDecoderState ds =
                decoder.decode(reader_done, this->listener.load(std::memory_order_acquire),
                               this->config.audio_write_timeout_ms);

            if (ds == AudioDecoderState::FINISHED) {
                if (flags & FLAG_READER_ERROR) {
                    MD_LOGE(TAG, "Decode drained after reader error");
                    this->event_flags.set(FLAG_DECODER_FAILED);
                } else {
                    MD_LOGD(TAG, "Decode finished");
                    this->event_flags.set(FLAG_DECODER_FINISHED);
                }
                return;
            }
            if (ds == AudioDecoderState::FAILED) {
                MD_LOGE(TAG, "Decode failed");
                this->event_flags.set(FLAG_DECODER_FAILED);
                return;
            }
        }
        // Stopped by command; stop() handles the IDLE transition
    }

    // ========================================
    // Common decoder logic - in-memory source
    // ========================================

    /// @brief Runs the decode loop for buffer-sourced audio
    void run_decoder_buffer(const uint8_t* data, size_t length, AudioFileType file_type) {
        AudioDecoder decoder(this->config.transfer_buffer_size);
        decoder.set_source(data, length);

        if (!decoder.start(file_type)) {
            MD_LOGE(TAG, "Decoder start failed for %s", audio_file_type_to_string(file_type));
            this->event_flags.set(FLAG_DECODER_FAILED);
            return;
        }

        this->event_flags.set(FLAG_DECODER_STARTED);

        while (true) {
            if (this->event_flags.get() & FLAG_COMMAND_STOP) {
                break;
            }

            AudioDecoderState ds =
                decoder.decode(true, this->listener.load(std::memory_order_acquire),
                               this->config.audio_write_timeout_ms);

            if (ds == AudioDecoderState::FINISHED) {
                MD_LOGD(TAG, "Decode finished");
                this->event_flags.set(FLAG_DECODER_FINISHED);
                return;
            }
            if (ds == AudioDecoderState::FAILED) {
                MD_LOGE(TAG, "Decode failed");
                this->event_flags.set(FLAG_DECODER_FAILED);
                return;
            }
        }
        // Stopped by command; stop() handles the IDLE transition
    }
};

// ============================================================================
// DecoderSource
// ============================================================================

DecoderSource::DecoderSource(const DecoderConfig& config)
    : impl_(std::make_unique<DecoderSource::Impl>(config)) {}

DecoderSource::~DecoderSource() {
    this->stop();
    this->impl_->shutdown_threads();
}

bool DecoderSource::prepare() {
    return this->impl_->prepare();
}

void DecoderSource::set_listener(DecoderListener* listener) {
    this->impl_->listener.store(listener, std::memory_order_release);
}

bool DecoderSource::play_url(const std::string& url) {
    if (!this->impl_->initialized_) {
        MD_LOGE(TAG, "Not initialized (event flags allocation failed)");
        this->impl_->store_state(DecoderState::FAILED);
        return false;
    }

    this->stop();

    // Checked after stop() so an active playback is still torn down when the listener is gone
    if (this->impl_->listener.load(std::memory_order_acquire) == nullptr) {
        MD_LOGE(TAG, "No listener set; call set_listener() before play_url()");
        return false;
    }

    if (!this->impl_->ensure_ring_buffer()) {
        MD_LOGE(TAG, "Failed to allocate ring buffer");
        this->impl_->store_state(DecoderState::FAILED);
        return false;
    }

    // Clear event flags and pending notifications from any previous run
    this->impl_->event_flags.clear(ALL_FLAGS);
    this->impl_->pending_state_notification_.store(false, std::memory_order_release);

    // Drop any type left over from a previous playback; the reader publishes the real one
    this->impl_->detected_file_type.store(AudioFileType::NONE, std::memory_order_release);

    // Publish the source before handing it to the workers; they read it from the Impl
    this->impl_->url = url;
    this->impl_->source_is_url_ = true;

    if (!this->impl_->launch_reader()) {
        MD_LOGE(TAG, "Failed to start the reader thread");
        this->impl_->release_ring_buffer();
        this->impl_->store_state(DecoderState::FAILED);
        return false;
    }

    if (!this->impl_->launch_decoder()) {
        MD_LOGE(TAG, "Failed to start the decoder thread");
        // Unwind the reader that is already running this playback
        this->impl_->request_stop();
        this->impl_->wait_reader_finished();
        this->impl_->event_flags.clear(ALL_FLAGS);
        this->impl_->release_ring_buffer();
        this->impl_->store_state(DecoderState::FAILED);
        return false;
    }

    return true;
}

bool DecoderSource::play_buffer(const uint8_t* data, size_t length) {
    if (data == nullptr || length == 0) {
        MD_LOGE(TAG, "Null or empty buffer");
        return false;
    }

    AudioFileType type = detect_audio_file_type_from_content(data, length);
    if (type == AudioFileType::NONE) {
        MD_LOGE(TAG, "Could not detect audio file type from buffer contents");
        return false;
    }

    MD_LOGD(TAG, "Detected %s from buffer contents", audio_file_type_to_string(type));
    return this->play_buffer(data, length, type);
}

bool DecoderSource::play_buffer(const uint8_t* data, size_t length, AudioFileType type) {
    if (data == nullptr || length == 0) {
        MD_LOGE(TAG, "Null or empty buffer");
        return false;
    }

    if (type == AudioFileType::NONE) {
        MD_LOGE(TAG, "Unsupported audio file type");
        return false;
    }

    if (!this->impl_->initialized_) {
        MD_LOGE(TAG, "Not initialized (event flags allocation failed)");
        this->impl_->store_state(DecoderState::FAILED);
        return false;
    }

    this->stop();

    // Checked after stop() so an active playback is still torn down when the listener is gone
    if (this->impl_->listener.load(std::memory_order_acquire) == nullptr) {
        MD_LOGE(TAG, "No listener set; call set_listener() before play_buffer()");
        return false;
    }

    // Clear event flags and pending notifications from any previous run
    this->impl_->event_flags.clear(ALL_FLAGS);
    this->impl_->pending_state_notification_.store(false, std::memory_order_release);

    // Publish the source before handing it to the decoder; the thread reads it from the Impl
    this->impl_->buffer_data = data;
    this->impl_->buffer_length = length;
    this->impl_->detected_file_type.store(type, std::memory_order_release);
    this->impl_->source_is_url_ = false;

    // Decoder only: no reader is needed. A persistent reader left over from an earlier
    // play_url() simply stays parked waiting for its next start.
    if (!this->impl_->launch_decoder()) {
        MD_LOGE(TAG, "Failed to start the decoder thread");
        this->impl_->store_state(DecoderState::FAILED);
        return false;
    }

    return true;
}

void DecoderSource::stop() {
    // Nothing was ever started without event flags, and touching them would dereference a
    // null handle
    if (!this->impl_->initialized_) {
        return;
    }

    DecoderState current = this->impl_->decoder_state.load(std::memory_order_acquire);

    // Signal all threads to stop
    this->impl_->request_stop();

    this->impl_->wait_reader_finished();
    this->impl_->wait_decoder_finished();

    // Clear all pending events; the playback is over, no more will arrive. Persistent
    // workers are parked waiting for a start bit that is cleared here too, so they stay put.
    this->impl_->event_flags.clear(ALL_FLAGS);

    // Safe now that both workers have reported done; nothing else touches the ring buffer
    this->impl_->release_ring_buffer();

    if (current == DecoderState::PLAYING || current == DecoderState::FAILED) {
        this->impl_->store_state(DecoderState::IDLE);
    }
}

void DecoderSource::loop() {
    // Deferred notifications do not depend on the event flags, so they still have to be
    // delivered when initialization failed -- that is exactly when a FAILED state is waiting
    this->impl_->drain_pending_notification();

    // pump_events() reads the event flags, whose handle was never created
    if (!this->impl_->initialized_) {
        return;
    }
    this->impl_->pump_events();
}

DecoderState DecoderSource::state() const {
    return this->impl_->decoder_state.load(std::memory_order_acquire);
}

}  // namespace micro_decoder
