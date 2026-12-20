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

#include "audio_decoder.h"

#include "platform/logging.h"

#include <algorithm>
#include <cinttypes>
#include <cstring>

namespace micro_decoder {

static constexpr const char* TAG = "micro_decoder.audio_decoder";

static constexpr uint32_t MAX_POTENTIALLY_FAILED_COUNT = 10;
static constexpr uint32_t READ_TIMEOUT_MS = 20;

#ifdef MICRO_DECODER_CODEC_OPUS
// Output room micro-opus (>= 0.6.0) needs for each call on a mono or stereo stream
static constexpr uint32_t OPUS_MIN_OUTPUT_MS = 20;
#endif

#ifdef MICRO_DECODER_CODEC_VORBIS
// Data after a Vorbis stream that isn't another chained link: skipped up to this much (more
// than any file's trailing tags), then the playback fails
static constexpr size_t MAX_VORBIS_TRAILING_BYTES = static_cast<size_t>(64) * 1024;
#endif

// ============================================================================
// Construction / destruction
// ============================================================================

AudioDecoder::AudioDecoder(size_t output_buffer_size)
    : max_acquire_size_(output_buffer_size),
      allocation_ok_(this->output_buffer_.allocate(output_buffer_size)) {}

AudioDecoder::~AudioDecoder() {
    this->release_acquired();
}

// ============================================================================
// Source configuration: call exactly one before start()
// ============================================================================

void AudioDecoder::set_source(RingBuffer* ring_buffer) {
    this->source_mode_ = SourceMode::RING_BUFFER;
    this->source_ring_buffer_ = ring_buffer;
}

void AudioDecoder::set_source(const uint8_t* data, size_t length) {
    this->source_mode_ = SourceMode::CONST_BUFFER;
    this->const_data_ = data;
    this->const_data_length_ = length;
    this->const_data_pos_ = 0;
}

// ============================================================================
// Lifecycle
// ============================================================================

bool AudioDecoder::start(AudioFileType file_type) {
    if (!this->allocation_ok_) {
        MD_LOGE(TAG, "Output buffer allocation failed");
        return false;
    }
    this->file_type_ = file_type;
    this->stream_info_.reset();
    this->stream_info_sent_ = false;
    this->end_of_file_ = false;
    this->output_may_be_pending_ = false;
    this->potentially_failed_count_ = 0;
#ifdef MICRO_DECODER_CODEC_VORBIS
    this->vorbis_bytes_after_link_ = 0;
    this->vorbis_next_link_head_len_ = 0;
    this->vorbis_between_links_ = false;
    this->vorbis_skipping_trailing_data_ = false;
#endif
    this->acquired_data_ = nullptr;
    this->acquired_available_ = 0;
    switch (file_type) {
#ifdef MICRO_DECODER_CODEC_FLAC
        case AudioFileType::FLAC:
            this->flac_decoder_ = std::make_unique<micro_flac::FLACDecoder>();
            this->flac_decoder_->set_crc_check_enabled(false);
            break;
#endif

#ifdef MICRO_DECODER_CODEC_MP3
        case AudioFileType::MP3:
            this->mp3_decoder_ = std::make_unique<micro_mp3::Mp3Decoder>();
            if (!this->ensure_output_capacity(micro_mp3::MP3_MIN_OUTPUT_BUFFER_BYTES)) {
                return false;
            }
            break;
#endif

#ifdef MICRO_DECODER_CODEC_OPUS
        case AudioFileType::OPUS:
            this->opus_decoder_ = std::make_unique<micro_opus::OggOpusDecoder>();
            break;
#endif

#ifdef MICRO_DECODER_CODEC_VORBIS
        case AudioFileType::VORBIS:
            this->vorbis_decoder_ = std::make_unique<micro_vorbis::OggVorbisDecoder>();
            break;
#endif

#ifdef MICRO_DECODER_CODEC_WAV
        case AudioFileType::WAV:
            this->wav_decoder_ = std::make_unique<micro_wav::WAVDecoder>();
            // micro-wav (>= 0.2.1) needs room for one whole frame per call and returns
            // WAV_DECODER_WARNING_OUTPUT_TOO_SMALL otherwise; older releases need one sample. Its
            // largest frame is 32 channels of 4 bytes, 128 bytes, so this floor always holds one.
            if (!this->ensure_output_capacity(1024)) {
                return false;
            }
            break;
#endif

        case AudioFileType::NONE:
        default:
            MD_LOGE(TAG, "Unsupported audio file type");
            return false;
    }

    return true;
}

AudioDecoderState AudioDecoder::decode(bool stop_gracefully, DecoderListener* listener,
                                       uint32_t timeout_ms) {
    if (this->source_mode_ == SourceMode::NONE) {
        return AudioDecoderState::FAILED;
    }

    // Graceful stop: if output and input are both empty and EOF was signalled, we're done
    if (stop_gracefully) {
        if (this->output_buffer_.available() == 0 && this->end_of_file_) {
            this->release_acquired();
            return AudioDecoderState::FINISHED;
        }
        bool input_empty = false;
        if (this->source_mode_ == SourceMode::CONST_BUFFER) {
            input_empty = (this->const_data_pos_ >= this->const_data_length_);
        } else {
            input_empty =
                (this->acquired_available_ == 0) && (this->source_ring_buffer_->available() == 0);
        }
        if (this->output_buffer_.available() == 0 && input_empty && !this->output_may_be_pending_) {
            this->release_acquired();
            return AudioDecoderState::FINISHED;
        }
    }

    if (this->potentially_failed_count_ > MAX_POTENTIALLY_FAILED_COUNT) {
        this->release_acquired();
        return AudioDecoderState::FAILED;
    }

    FileDecoderState state = FileDecoderState::MORE_TO_PROCESS;
    bool first_iteration = true;
    size_t bytes_consumed = 0;
    size_t prev_bytes_consumed = 0;

    while (state == FileDecoderState::MORE_TO_PROCESS) {
        // Decode only into an empty buffer, flushing what's left first. A codec call that fails
        // then never leaves audio queued behind it, so every failure path delivers all the
        // audio decoded before it. Each codec grows the buffer to its minimum for one call.
        if (this->output_buffer_.available() > 0) {
            this->flush_output(listener, timeout_ms);
            if (this->output_buffer_.available() > 0) {
                break;
            }
        }

        // Obtain a pointer to the next chunk of input
        const uint8_t* input_data = nullptr;
        size_t input_len = 0;

        if (this->source_mode_ == SourceMode::RING_BUFFER) {
            // Use existing acquired data, or acquire new data from the ring buffer. When an
            // empty ring would go straight to the drain below, don't wait for input: the drain
            // would otherwise pay the full timeout for every buffer it fills.
            if (this->acquired_available_ == 0) {
                this->release_acquired();
                this->source_ring_buffer_->receive_acquire(
                    &input_data, &input_len, this->max_acquire_size_,
                    this->drain_ready(stop_gracefully) ? 0 : READ_TIMEOUT_MS);
                if (input_len > 0) {
                    this->acquired_data_ = input_data;
                    this->acquired_available_ = input_len;
                }
            }
            input_data = this->acquired_data_;
            input_len = this->acquired_available_;
        } else {
            size_t remaining = this->const_data_length_ - this->const_data_pos_;
            if (remaining > 0) {
                input_data = this->const_data_ + this->const_data_pos_;
                input_len = remaining;
            }
        }

        if (this->source_mode_ == SourceMode::RING_BUFFER && !first_iteration &&
            input_len < prev_bytes_consumed) {
            // Ring buffer yielded a smaller chunk than what was consumed last iteration;
            // break to let more data accumulate before retrying
            break;
        }

        // With the input empty, a codec that may still hold part of a frame is called with no
        // input to output it. Otherwise there is nothing to do until more input arrives.
        const bool draining = (input_len == 0);
        if (draining && !this->drain_ready(stop_gracefully)) {
            state = FileDecoderState::IDLE;
        } else {
            if (draining) {
                // Older codec releases (micro-flac < 0.4.0, micro-mp3 and micro-opus < 0.5.0)
                // reject a null input even with length 0. They never hold output back, so they
                // answer with nothing.
                static const uint8_t NO_INPUT = 0;
                input_data = &NO_INPUT;
            }
            bytes_consumed = 0;
            this->output_may_be_pending_ = false;
            state = this->decode_codec(input_data, input_len, bytes_consumed);

            if (draining && !this->output_may_be_pending_ && state != FileDecoderState::FAILED) {
                // Nothing was held back, whatever the codec returned: micro-opus, for one,
                // returns OGG_OPUS_INPUT_INVALID once it has seen the end-of-stream page
                state = FileDecoderState::IDLE;
            }

            // A codec that reports consuming more than it was given would push the input
            // cursor past the end. micro-flac before 0.3.0 does this after some frame header
            // errors, reporting the previous frame's length.
            if (bytes_consumed > input_len) {
                // %lu: newlib-nano's printf on ESP-IDF may not support %zu
                MD_LOGE(TAG, "Codec consumed %lu bytes of %lu",
                        static_cast<unsigned long>(bytes_consumed),
                        static_cast<unsigned long>(input_len));
                this->release_acquired();
                return AudioDecoderState::FAILED;
            }

            // Advance the input source
            if (this->source_mode_ == SourceMode::RING_BUFFER) {
                this->acquired_data_ += bytes_consumed;
                this->acquired_available_ -= bytes_consumed;
                if (this->acquired_available_ == 0) {
                    this->release_acquired();
                }
            } else {
                this->const_data_pos_ += bytes_consumed;
            }

            prev_bytes_consumed = bytes_consumed;
        }

        first_iteration = false;

        if (state == FileDecoderState::POTENTIALLY_FAILED) {
            if (bytes_consumed > 0) {
                this->potentially_failed_count_ = 0;
            } else {
                ++this->potentially_failed_count_;
            }
        } else if (state == FileDecoderState::END_OF_FILE) {
            this->end_of_file_ = true;
        } else if (state == FileDecoderState::FAILED) {
            this->release_acquired();
            return AudioDecoderState::FAILED;
        } else if (bytes_consumed > 0) {
            // Reset only on genuine forward progress (data was actually consumed)
            this->potentially_failed_count_ = 0;
        }
    }

    return AudioDecoderState::DECODING;
}

// ============================================================================
// Codec dispatch
// ============================================================================

// [[maybe_unused]]: only MP3 reads it
bool AudioDecoder::drain_ready([[maybe_unused]] bool stop_gracefully) const {
    if (!this->output_may_be_pending_) {
        return false;
    }
#ifdef MICRO_DECODER_CODEC_MP3
    // micro-mp3 takes a call with no input as the end of the stream: given one while a frame
    // that would start a Layer I/II stream is still unconfirmed, it accepts that frame. A pause
    // in the input would then lock onto a false header. So MP3 drains only once no more input
    // is coming. It loses nothing by waiting: it always has room for a whole frame, so its
    // output is never pending mid-stream.
    if (this->file_type_ == AudioFileType::MP3) {
        return stop_gracefully || this->source_mode_ == SourceMode::CONST_BUFFER;
    }
#endif
    return true;
}

// [[maybe_unused]]: with no codec compiled in, the switch has only its default case
AudioDecoder::FileDecoderState AudioDecoder::decode_codec(
    [[maybe_unused]] const uint8_t* data, [[maybe_unused]] size_t len,
    // cppcheck-suppress constParameterReference  // written by every codec; unused with none
    [[maybe_unused]] size_t& bytes_consumed) {
    switch (this->file_type_) {
#ifdef MICRO_DECODER_CODEC_FLAC
        case AudioFileType::FLAC:
            return this->decode_flac(data, len, bytes_consumed);
#endif
#ifdef MICRO_DECODER_CODEC_MP3
        case AudioFileType::MP3:
            return this->decode_mp3(data, len, bytes_consumed);
#endif
#ifdef MICRO_DECODER_CODEC_OPUS
        case AudioFileType::OPUS:
            return this->decode_opus(data, len, bytes_consumed);
#endif
#ifdef MICRO_DECODER_CODEC_VORBIS
        case AudioFileType::VORBIS:
            return this->decode_vorbis(data, len, bytes_consumed);
#endif
#ifdef MICRO_DECODER_CODEC_WAV
        case AudioFileType::WAV:
            return this->decode_wav(data, len, bytes_consumed);
#endif
        case AudioFileType::NONE:
        default:
            return FileDecoderState::IDLE;
    }
}

// ============================================================================
// FLAC decode
// ============================================================================

#ifdef MICRO_DECODER_CODEC_FLAC
AudioDecoder::FileDecoderState AudioDecoder::decode_flac(const uint8_t* data, size_t len,
                                                         size_t& bytes_consumed) {
    size_t codec_consumed = 0;
    size_t samples_decoded = 0;

    micro_flac::FLACDecoderResult result =
        this->flac_decoder_->decode(data, len, this->output_buffer_.get_buffer_end(),
                                    this->output_buffer_.free(), codec_consumed, samples_decoded);

    bytes_consumed = codec_consumed;

    if (result == micro_flac::FLAC_DECODER_SUCCESS) {
        if (samples_decoded > 0 && this->stream_info_.has_value()) {
            this->output_buffer_.increase_length(this->stream_info_.value().samples_to_bytes(
                static_cast<uint32_t>(samples_decoded)));
            this->output_may_be_pending_ = true;
        }
    } else if (result == micro_flac::FLAC_DECODER_HEADER_READY) {
        // micro-flac (>= 0.4.0) holds the first frame of a stream with no STREAMINFO here
        this->output_may_be_pending_ = true;
        const auto& info = this->flac_decoder_->get_stream_info();
        this->stream_info_ =
            AudioStreamInfo(static_cast<uint8_t>(info.bits_per_sample()),
                            static_cast<uint8_t>(info.num_channels()), info.sample_rate());

        if (!this->ensure_output_capacity(
                static_cast<size_t>(this->flac_decoder_->get_output_buffer_size_samples()) *
                info.bytes_per_sample())) {
            return FileDecoderState::FAILED;
        }
    } else if (result == micro_flac::FLAC_DECODER_END_OF_STREAM) {
        return FileDecoderState::END_OF_FILE;
    } else if (result == micro_flac::FLAC_DECODER_NEED_MORE_DATA) {
        return FileDecoderState::MORE_TO_PROCESS;
    } else if (result == micro_flac::FLAC_DECODER_ERROR_OUTPUT_TOO_SMALL) {
        const auto& info = this->flac_decoder_->get_stream_info();
        if (!this->ensure_output_capacity(
                static_cast<size_t>(this->flac_decoder_->get_output_buffer_size_samples()) *
                info.bytes_per_sample())) {
            return FileDecoderState::FAILED;
        }
    } else if (!this->stream_info_.has_value()) {
        // Errors before HEADER_READY (container detection, metadata, the first-frame search of
        // a stream with no STREAMINFO) latch: every later call returns the same code
        MD_LOGE(TAG, "FLAC decoder failed reading the header: %d", static_cast<int>(result));
        return FileDecoderState::FAILED;
    } else {
        switch (result) {
            // Corrupt frame data. The decoder drops the frame, reports the bytes it read as
            // consumed, and parses the next frame header from there, so skipping past the bad
            // bytes resyncs on the next valid frame.
            case micro_flac::FLAC_DECODER_ERROR_BAD_BLOCK_SIZE:
            case micro_flac::FLAC_DECODER_ERROR_BAD_HEADER:
            case micro_flac::FLAC_DECODER_ERROR_BAD_LPC_PARAMS:
            case micro_flac::FLAC_DECODER_ERROR_BAD_RICE_PARTITION:
            case micro_flac::FLAC_DECODER_ERROR_BAD_SAMPLE_DEPTH:
            case micro_flac::FLAC_DECODER_ERROR_BAD_SAMPLE_RATE:
            case micro_flac::FLAC_DECODER_ERROR_BLOCK_SIZE_NOT_DIVISIBLE_RICE:
            case micro_flac::FLAC_DECODER_ERROR_CRC_MISMATCH:
            case micro_flac::FLAC_DECODER_ERROR_RESERVED_CHANNEL_ASSIGNMENT:
            case micro_flac::FLAC_DECODER_ERROR_RESERVED_RESIDUAL_CODING_METHOD:
            case micro_flac::FLAC_DECODER_ERROR_RESERVED_SUBFRAME_TYPE:
            case micro_flac::FLAC_DECODER_ERROR_SYNC_NOT_FOUND:
                // Debug only: a resync through garbage hits this every few bytes
                MD_LOGD(TAG, "FLAC frame error, resyncing: %d", static_cast<int>(result));
                return FileDecoderState::POTENTIALLY_FAILED;
            // A frame header in a format other than the stream's. The listener can't be
            // reconfigured mid-stream, so stop at the first one: as a resync, every frame in
            // the new format is dropped and the stream can end as though it had finished.
            // From micro-flac 0.5.0 the header has passed its CRC-8, so it is almost always a
            // real change (or a STREAMINFO stating the wrong format). Before 0.4.0 there is no
            // such check, so a damaged header or a false sync met while resyncing through
            // corrupt data ends the stream too. micro-flac 0.4.x returns STREAM_INFO_CHANGED
            // instead, handled below (older releases lack the code).
            case micro_flac::FLAC_DECODER_ERROR_FRAME_MISMATCH:
                MD_LOGE(TAG, "FLAC frame format differs from the stream's");
                return FileDecoderState::FAILED;
            default:
                // Not recoverable here: Ogg demux errors latch, a failed allocation fails again
                // on every frame, the rest are caller or internal errors. That includes a
                // mid-stream format change from micro-flac 0.4.x (STREAM_INFO_CHANGED).
                MD_LOGE(TAG, "FLAC decoder failed: %d", static_cast<int>(result));
                return FileDecoderState::FAILED;
        }
    }

    return FileDecoderState::MORE_TO_PROCESS;
}
#endif  // MICRO_DECODER_CODEC_FLAC

// ============================================================================
// MP3 decode
// ============================================================================

#ifdef MICRO_DECODER_CODEC_MP3
AudioDecoder::FileDecoderState AudioDecoder::decode_mp3(const uint8_t* data, size_t len,
                                                        size_t& bytes_consumed) {
    size_t codec_consumed = 0;
    size_t samples_decoded = 0;

    micro_mp3::Mp3Result result =
        this->mp3_decoder_->decode(data, len, this->output_buffer_.get_buffer_end(),
                                   this->output_buffer_.free(), codec_consumed, samples_decoded);

    bytes_consumed = codec_consumed;

    if (result == micro_mp3::MP3_OK) {
        if (samples_decoded > 0 && this->stream_info_.has_value()) {
            this->output_buffer_.increase_length(
                this->stream_info_.value().frames_to_bytes(static_cast<uint32_t>(samples_decoded)));
            this->output_may_be_pending_ = true;
        }
    } else if (result == micro_mp3::MP3_STREAM_INFO_READY) {
        // The frame whose header this is waits, undecoded, for the next call
        this->output_may_be_pending_ = true;
        this->stream_info_ =
            AudioStreamInfo(this->mp3_decoder_->get_bit_depth(), this->mp3_decoder_->get_channels(),
                            this->mp3_decoder_->get_sample_rate());
    } else if (result == micro_mp3::MP3_STREAM_INFO_CHANGED) {
        // A mid-stream change of sample rate, channel count, MPEG version or (with micro-mp3's
        // optional Layer I/II decoding) layer. The listener can't be reconfigured mid-stream, so
        // only a change it can't hear goes on, such as a layer switch at the same rate.
        const AudioStreamInfo info(this->mp3_decoder_->get_bit_depth(),
                                   this->mp3_decoder_->get_channels(),
                                   this->mp3_decoder_->get_sample_rate());
        if (!this->stream_info_sent_) {
            // Nothing has reached the listener yet, so it can still take the new format: any
            // audio decoded earlier was flushed, which sends the stream info first. A
            // stream joined mid-frame can start with junk that micro-mp3 accepts as a Layer III
            // header (it doesn't confirm those); when that false frame fails to decode, the real
            // stream's first header reports a change from a format nobody heard.
            this->stream_info_ = info;
        } else if (!this->stream_info_.has_value() || info != this->stream_info_.value()) {
            MD_LOGE(TAG, "MP3 stream format changed mid-stream: %u Hz, %u channels",
                    static_cast<unsigned>(info.get_sample_rate()),
                    static_cast<unsigned>(info.get_channels()));
            return FileDecoderState::FAILED;
        }
        // The frame whose header this is waits, undecoded, for the next call
        this->output_may_be_pending_ = true;
    } else if (result == micro_mp3::MP3_NEED_MORE_DATA) {
        if (codec_consumed > 0) {
            // The bytes went into micro-mp3's own buffer, which may now hold a whole frame it
            // can't decode yet. With Layer I/II decoding built in, a frame that starts a Layer
            // I/II stream waits for the next header to confirm it; in a one-frame stream only a
            // call with no input releases it.
            this->output_may_be_pending_ = true;
        }
        return FileDecoderState::MORE_TO_PROCESS;
    } else if (result == micro_mp3::MP3_OUTPUT_BUFFER_TOO_SMALL) {
        if (!this->ensure_output_capacity(micro_mp3::MP3_MIN_OUTPUT_BUFFER_BYTES)) {
            return FileDecoderState::FAILED;
        }
    } else if (result == micro_mp3::MP3_DECODE_ERROR) {
        // A corrupt frame: the decoder skips it and resyncs on the next frame header
        return FileDecoderState::POTENTIALLY_FAILED;
    } else {
        // Not recoverable: a failed allocation fails again on every call, and
        // MP3_INPUT_INVALID is a caller error (a null pointer), so retrying changes nothing
        MD_LOGE(TAG, "MP3 decoder failed: %d", static_cast<int>(result));
        return FileDecoderState::FAILED;
    }

    return FileDecoderState::MORE_TO_PROCESS;
}
#endif  // MICRO_DECODER_CODEC_MP3

// ============================================================================
// Opus decode
// ============================================================================

#ifdef MICRO_DECODER_CODEC_OPUS
AudioDecoder::FileDecoderState AudioDecoder::decode_opus(const uint8_t* data, size_t len,
                                                         size_t& bytes_consumed) {
    bool was_initialized = this->opus_decoder_->is_initialized();

    size_t codec_consumed = 0;
    size_t samples_decoded = 0;

    micro_opus::OggOpusResult result =
        this->opus_decoder_->decode(data, len, this->output_buffer_.get_buffer_end(),
                                    this->output_buffer_.free(), codec_consumed, samples_decoded);

    bytes_consumed = codec_consumed;

    if (result == micro_opus::OGG_OPUS_OK) {
        if (!was_initialized && this->opus_decoder_->is_initialized()) {
            this->stream_info_ = AudioStreamInfo(this->opus_decoder_->get_bit_depth(),
                                                 this->opus_decoder_->get_channels(),
                                                 this->opus_decoder_->get_sample_rate());
        }
        if (samples_decoded > 0 && this->stream_info_.has_value()) {
            this->output_buffer_.increase_length(
                this->stream_info_.value().frames_to_bytes(static_cast<uint32_t>(samples_decoded)));
            this->output_may_be_pending_ = true;
        }
    } else if (result == micro_opus::OGG_OPUS_OUTPUT_BUFFER_TOO_SMALL) {
        // Mono and stereo need 20 ms (one sample per channel in 0.5.x) and consume nothing
        // until they get it; multistream, and every stream before 0.5.0, needs the whole
        // packet. The required size is 0 before the first audio packet.
        const size_t min_output_bytes = static_cast<size_t>(this->opus_decoder_->get_sample_rate() /
                                                            1000 * OPUS_MIN_OUTPUT_MS) *
                                        this->opus_decoder_->get_channels() * sizeof(int16_t);
        const size_t target =
            std::max(this->opus_decoder_->get_required_output_buffer_size(), min_output_bytes);
        if (this->output_buffer_.capacity() >= target) {
            // Growing can't help, so calling again would never end
            MD_LOGE(TAG, "Opus output buffer too small at %lu bytes",
                    static_cast<unsigned long>(this->output_buffer_.capacity()));
            return FileDecoderState::FAILED;
        }
        if (!this->output_buffer_.reallocate(target)) {
            return FileDecoderState::FAILED;
        }
    } else {
        // A call with no input after the end-of-stream page returns OGG_OPUS_INPUT_INVALID; it
        // only checks for held-back output, and decode() takes it as finding none. Any other
        // error is real, such as a corrupt frame later in a packet being drained.
        if (len > 0 || result != micro_opus::OGG_OPUS_INPUT_INVALID) {
            MD_LOGE(TAG, "Opus decoder error: %" PRId8, result);
        }
        return FileDecoderState::POTENTIALLY_FAILED;
    }

    return FileDecoderState::MORE_TO_PROCESS;
}
#endif  // MICRO_DECODER_CODEC_OPUS

// ============================================================================
// Vorbis decode
// ============================================================================

#ifdef MICRO_DECODER_CODEC_VORBIS
AudioDecoder::FileDecoderState AudioDecoder::decode_vorbis(const uint8_t* data, size_t len,
                                                           size_t& bytes_consumed) {
    if (this->vorbis_skipping_trailing_data_) {
        // Data after the last link: drop it. Consuming it keeps a stream's input moving, so
        // the decoder waits on the ring buffer for more instead of calling the codec again on
        // the same bytes, and the playback ends when the input does. It is all read, never cut
        // short by the input ending, so how much there was decides the outcome, not timing. A
        // file's trailing tag is short; a stream that keeps sending data that isn't Vorbis,
        // such as an internet radio station whose next track doesn't parse, fails instead so
        // the caller can reconnect.
        bytes_consumed = len;
        this->vorbis_bytes_after_link_ += len;
        // When the codec failed, the start of the data may have been too short to say whether
        // it is another Vorbis link. Keep looking as more arrives, so how the input was split
        // never decides that.
        if (this->vorbis_next_link_head_len_ < sizeof(this->vorbis_next_link_head_)) {
            this->keep_vorbis_next_link_head(data, len);
            if (this->vorbis_next_link_is_vorbis()) {
                MD_LOGE(TAG, "Vorbis decoder failed starting the next chained stream");
                return FileDecoderState::FAILED;
            }
        }
        return this->check_vorbis_trailing_limit();
    }

    size_t codec_consumed = 0;
    size_t bytes_decoded = 0;

    micro_vorbis::OggVorbisResult result =
        this->vorbis_decoder_->decode(data, len, this->output_buffer_.get_buffer_end(),
                                      this->output_buffer_.free(), codec_consumed, bytes_decoded);

    bytes_consumed = codec_consumed;

    if (this->vorbis_between_links_) {
        // Count every byte after a link's end, however the input arrives, so the trailing-data
        // limit doesn't depend on how it was split: micro-vorbis may take some before it
        // reports an error. Keep the first ones to tell another Vorbis link from other data.
        this->vorbis_bytes_after_link_ += codec_consumed;
        this->keep_vorbis_next_link_head(data, codec_consumed);
    }

    if (result == micro_vorbis::OGG_VORBIS_DECODER_SUCCESS) {
        // microVorbis reports bytes_decoded in bytes (all channels), not samples.
        if (bytes_decoded > 0 && this->stream_info_.has_value()) {
            this->output_buffer_.increase_length(bytes_decoded);
            this->output_may_be_pending_ = true;
        }
    } else if (result == micro_vorbis::OGG_VORBIS_DECODER_STREAM_INFO_READY) {
        this->vorbis_between_links_ = false;
        this->vorbis_bytes_after_link_ = 0;
        this->vorbis_next_link_head_len_ = 0;
        const auto& pcm_format = this->vorbis_decoder_->get_pcm_format();
        const AudioStreamInfo info(static_cast<uint8_t>(pcm_format.bits_per_sample()),
                                   static_cast<uint8_t>(pcm_format.num_channels()),
                                   pcm_format.sample_rate());
        if (this->stream_info_sent_ && this->stream_info_.has_value() &&
            info != this->stream_info_.value()) {
            // A chained stream whose next link is in another format. The listener can't be
            // reconfigured mid-stream, so it ends here; every earlier link's audio is out.
            MD_LOGE(TAG, "Vorbis chained stream changed format: %u Hz, %u channels",
                    static_cast<unsigned>(info.get_sample_rate()),
                    static_cast<unsigned>(info.get_channels()));
            return FileDecoderState::FAILED;
        }
        this->stream_info_ = info;

        // micro-vorbis outputs a packet that doesn't fit over several calls, so the buffer only
        // needs one frame. Growing it to max_output_bytes() instead would take 16 KB for stereo
        // with 4096-sample long blocks, and 64 KB for 7.1.
        if (!this->ensure_vorbis_frame_fits()) {
            return FileDecoderState::FAILED;
        }
    } else if (result == micro_vorbis::OGG_VORBIS_DECODER_END_OF_STREAM) {
        // The end of one logical stream, not necessarily of the input: a chained stream (an
        // Ogg Vorbis radio stream starts a new one at each track change) carries another
        // right after it. micro-vorbis reports this only once all of the stream's audio is
        // out, and it stops reading input at the end of the end-of-stream page, so the next
        // byte is the first of the next link's first page. A reset decoder takes that link
        // from there. With no more input, the playback ends as for MP3, when the input runs out.
        this->vorbis_decoder_->reset();
        this->vorbis_between_links_ = true;
        this->vorbis_bytes_after_link_ = 0;
        this->vorbis_next_link_head_len_ = 0;
        return FileDecoderState::MORE_TO_PROCESS;
    } else if (result == micro_vorbis::OGG_VORBIS_DECODER_NEED_MORE_DATA) {
        return FileDecoderState::MORE_TO_PROCESS;
    } else if (result == micro_vorbis::OGG_VORBIS_DECODER_ERROR_OUTPUT_BUFFER_TOO_SMALL) {
        // Less room than one frame; not reachable once STREAM_INFO_READY has sized the buffer
        if (!this->ensure_vorbis_frame_fits()) {
            return FileDecoderState::FAILED;
        }
    } else if (this->vorbis_between_links_) {
        if (result == micro_vorbis::OGG_VORBIS_DECODER_ERROR_ALLOCATION_FAILED) {
            // Out of memory setting up the next link. Retrying would only fail on the next
            // packet, which micro-vorbis then rejects as invalid input: taken for trailing
            // data, the playback would end as though the stream had finished.
            MD_LOGE(TAG, "Vorbis decoder out of memory starting the next chained stream");
            return FileDecoderState::FAILED;
        }
        this->vorbis_between_links_ = false;
        // micro-vorbis's error latches, so it isn't called again: the rest of this input is
        // skipped now, and any later input above.
        bytes_consumed = len;
        this->vorbis_bytes_after_link_ += len - codec_consumed;
        this->keep_vorbis_next_link_head(data + codec_consumed, len - codec_consumed);
        // Another Vorbis link that micro-vorbis can't set up fails, as it would at the start
        // of the playback; skipping it would drop it silently. micro-vorbis reports some
        // allocation failures while unpacking a setup header as invalid input, so this is
        // also how running out of memory there ends. The link's first page holds its
        // identification header, so the bytes kept since the last link ended say what it is.
        if (this->vorbis_next_link_is_vorbis()) {
            MD_LOGE(TAG, "Vorbis decoder failed starting the next chained stream: %d",
                    static_cast<int>(result));
            return FileDecoderState::FAILED;
        }
        // Whatever follows a finished link isn't another Vorbis stream, as far as its start
        // shows: a tag, junk, or another codec. Every link before it played in full, so skip
        // the rest of the input (see above) and end with it, rather than fail.
        MD_LOGW(TAG, "Data after the Vorbis stream isn't another stream: %d",
                static_cast<int>(result));
        this->vorbis_skipping_trailing_data_ = true;
        return this->check_vorbis_trailing_limit();
    } else {
        MD_LOGE(TAG, "Vorbis decoder error: %d", static_cast<int>(result));
        return FileDecoderState::POTENTIALLY_FAILED;
    }

    return FileDecoderState::MORE_TO_PROCESS;
}

AudioDecoder::FileDecoderState AudioDecoder::check_vorbis_trailing_limit() const {
    if (this->vorbis_bytes_after_link_ > MAX_VORBIS_TRAILING_BYTES) {
        MD_LOGE(TAG, "More than %lu bytes after the Vorbis stream",
                static_cast<unsigned long>(MAX_VORBIS_TRAILING_BYTES));
        return FileDecoderState::FAILED;
    }
    return FileDecoderState::MORE_TO_PROCESS;
}

bool AudioDecoder::vorbis_next_link_is_vorbis() const {
    return detect_audio_file_type_from_content(this->vorbis_next_link_head_,
                                               this->vorbis_next_link_head_len_) ==
           AudioFileType::VORBIS;
}

void AudioDecoder::keep_vorbis_next_link_head(const uint8_t* data, size_t len) {
    const size_t n =
        std::min(len, sizeof(this->vorbis_next_link_head_) - this->vorbis_next_link_head_len_);
    if (n > 0) {
        std::memcpy(this->vorbis_next_link_head_ + this->vorbis_next_link_head_len_, data, n);
        this->vorbis_next_link_head_len_ += n;
    }
}

bool AudioDecoder::ensure_vorbis_frame_fits() {
    const auto& info = this->vorbis_decoder_->get_pcm_format();
    return this->ensure_output_capacity(static_cast<size_t>(info.num_channels()) *
                                        info.bytes_per_sample());
}
#endif  // MICRO_DECODER_CODEC_VORBIS

// ============================================================================
// WAV decode
// ============================================================================

#ifdef MICRO_DECODER_CODEC_WAV
AudioDecoder::FileDecoderState AudioDecoder::decode_wav(const uint8_t* data, size_t len,
                                                        size_t& bytes_consumed) {
    size_t codec_consumed = 0;
    size_t samples_decoded = 0;

    micro_wav::WAVDecoderResult result =
        this->wav_decoder_->decode(data, len, this->output_buffer_.get_buffer_end(),
                                   this->output_buffer_.free(), codec_consumed, samples_decoded);

    bytes_consumed = codec_consumed;

    if (result == micro_wav::WAV_DECODER_SUCCESS) {
        if (samples_decoded > 0 && this->stream_info_.has_value()) {
            this->output_buffer_.increase_length(this->stream_info_.value().samples_to_bytes(
                static_cast<uint32_t>(samples_decoded)));
        }
    } else if (result == micro_wav::WAV_DECODER_HEADER_READY) {
        this->stream_info_ =
            AudioStreamInfo(static_cast<uint8_t>(this->wav_decoder_->get_bits_per_sample()),
                            static_cast<uint8_t>(this->wav_decoder_->get_channels()),
                            this->wav_decoder_->get_sample_rate());
    } else if (result == micro_wav::WAV_DECODER_END_OF_STREAM) {
        return FileDecoderState::END_OF_FILE;
    } else if (result == micro_wav::WAV_DECODER_NEED_MORE_DATA) {
        // WAV just copies raw PCM. It can't partially decode a frame, so return IDLE.
        return FileDecoderState::IDLE;
    } else {
        MD_LOGE(TAG, "WAV decoder failed: %d", static_cast<int>(result));
        return FileDecoderState::POTENTIALLY_FAILED;
    }

    return FileDecoderState::MORE_TO_PROCESS;
}
#endif  // MICRO_DECODER_CODEC_WAV

// ============================================================================
// Output flushing
// ============================================================================

bool AudioDecoder::ensure_output_capacity(size_t bytes) {
    return this->output_buffer_.capacity() >= bytes || this->output_buffer_.reallocate(bytes);
}

void AudioDecoder::flush_output(DecoderListener* listener, uint32_t timeout_ms) {
    if (listener == nullptr || this->output_buffer_.available() == 0) {
        return;
    }

    if (!this->stream_info_.has_value()) {
        return;
    }

    // Notify listener of stream info before sending any audio data
    if (!this->stream_info_sent_) {
        listener->on_stream_info(this->stream_info_.value());
        this->stream_info_sent_ = true;
    }

    const uint8_t* data = this->output_buffer_.get_buffer_start();
    size_t length = this->output_buffer_.available();

    size_t consumed = listener->on_audio_write(data, length, timeout_ms);
    if (consumed > 0) {
        this->output_buffer_.decrease_length(consumed);
    }
}

// ============================================================================
// Ring buffer acquisition helper
// ============================================================================

void AudioDecoder::release_acquired() {
    if (this->source_mode_ == SourceMode::RING_BUFFER && this->acquired_data_ != nullptr) {
        this->source_ring_buffer_->receive_release();
        this->acquired_data_ = nullptr;
        this->acquired_available_ = 0;
    }
}

}  // namespace micro_decoder
