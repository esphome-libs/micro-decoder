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

#include "micro_decoder/types.h"

#include "platform/logging.h"

#include <cctype>
#include <cstring>

namespace micro_decoder {

// ============================================================================
// Log level control (host only; no-op on ESP)
// ============================================================================

#ifndef ESP_PLATFORM
static_assert(LOG_LEVEL_ERROR == MD_LOG_ERROR);
static_assert(LOG_LEVEL_WARN == MD_LOG_WARN);
static_assert(LOG_LEVEL_INFO == MD_LOG_INFO);
static_assert(LOG_LEVEL_DEBUG == MD_LOG_DEBUG);
#endif

void set_log_level(int level) {
    platform_set_log_level(level);
}

// ============================================================================
// AudioFileType
// ============================================================================

static AudioFileType type_from_content_type(const char* content_type) {
    if (content_type == nullptr || content_type[0] == '\0') {
        return AudioFileType::NONE;
    }
    // Case-insensitive substring match for MIME type detection
    [[maybe_unused]] auto contains = [&](const char* needle) -> bool {
        return strcasestr(content_type, needle) != nullptr;
    };
    // Case-insensitive whole-token match (bounded by non-alphanumeric characters).
    // Used for bare codec tokens like "opus" so codecs=notopus / opusenc don't match.
    [[maybe_unused]] auto contains_token = [&](const char* needle) -> bool {
        size_t needle_len = strlen(needle);
        const char* pos = content_type;
        while ((pos = strcasestr(pos, needle)) != nullptr) {
            bool left_ok =
                (pos == content_type) || (isalnum(static_cast<unsigned char>(pos[-1])) == 0);
            bool right_ok = isalnum(static_cast<unsigned char>(pos[needle_len])) == 0;
            if (left_ok && right_ok) {
                return true;
            }
            pos += 1;
        }
        return false;
    };
    // Case-insensitive substring match that skips a match followed by "url" or "ts", the two
    // suffixes that name a different format rather than raw MPEG audio: the M3U playlists
    // audio/mpegurl and audio/x-mpegurl, and the MPEG-TS container audio/mpegts. Only those
    // suffixes are rejected, so legacy aliases such as audio/mpeg3 still match.
    [[maybe_unused]] auto contains_mpeg_audio_type = [&](const char* needle) -> bool {
        size_t needle_len = strlen(needle);
        const char* pos = content_type;
        while ((pos = strcasestr(pos, needle)) != nullptr) {
            if (strncasecmp(pos + needle_len, "url", 3) != 0 &&
                strncasecmp(pos + needle_len, "ts", 2) != 0) {
                return true;
            }
            pos += 1;
        }
        return false;
    };

#ifdef MICRO_DECODER_CODEC_FLAC
    if (contains("audio/flac") || contains("audio/x-flac")) {
        return AudioFileType::FLAC;
    }
#endif
#ifdef MICRO_DECODER_CODEC_MP3
    // Suffix-aware so the M3U playlist and MPEG-TS types do not match as MP3
    if (contains_mpeg_audio_type("audio/mpeg") || contains_mpeg_audio_type("audio/mp3") ||
        contains_mpeg_audio_type("audio/x-mpeg")) {
        return AudioFileType::MP3;
    }
#endif
    // Ogg can carry Opus or Vorbis. The classification is the same in every build:
    // an explicit opus signal ("audio/opus" or an Ogg type naming opus, e.g.
    // audio/ogg;codecs=opus) is Opus; any other Ogg type is Vorbis. A type whose codec
    // is compiled out returns NONE rather than being reclassified as the other codec.
    if (contains("audio/opus") ||
        ((contains("audio/ogg") || contains("application/ogg")) && contains_token("opus"))) {
#ifdef MICRO_DECODER_CODEC_OPUS
        return AudioFileType::OPUS;
#else
        return AudioFileType::NONE;
#endif
    }
    if (contains("audio/vorbis") || contains("audio/ogg") || contains("application/ogg")) {
#ifdef MICRO_DECODER_CODEC_VORBIS
        return AudioFileType::VORBIS;
#else
        return AudioFileType::NONE;
#endif
    }
#ifdef MICRO_DECODER_CODEC_WAV
    if (contains("audio/wav") || contains("audio/x-wav") || contains("audio/wave") ||
        contains("audio/vnd.wave")) {
        return AudioFileType::WAV;
    }
#endif
    return AudioFileType::NONE;
}

static AudioFileType type_from_url_extension(const char* url) {
    if (url == nullptr || url[0] == '\0') {
        return AudioFileType::NONE;
    }
    // Find the last '.' in the URL path (before any '?' query string)
    const char* query = strchr(url, '?');
    size_t url_len = query != nullptr ? static_cast<size_t>(query - url) : strlen(url);

    const char* last_dot = nullptr;
    for (size_t i = 0; i < url_len; ++i) {
        if (url[i] == '.') {
            last_dot = url + i;
        }
    }

    if (last_dot == nullptr) {
        return AudioFileType::NONE;
    }

    [[maybe_unused]] const char* ext = last_dot + 1;
    [[maybe_unused]] size_t ext_len = url_len - static_cast<size_t>(ext - url);
#ifdef MICRO_DECODER_CODEC_FLAC
    if (ext_len == 4 && strncasecmp(ext, "flac", 4) == 0) {
        return AudioFileType::FLAC;
    }
#endif
#ifdef MICRO_DECODER_CODEC_MP3
    if (ext_len == 3 && strncasecmp(ext, "mp3", 3) == 0) {
        return AudioFileType::MP3;
    }
#endif
#ifdef MICRO_DECODER_CODEC_OPUS
    if (ext_len == 4 && strncasecmp(ext, "opus", 4) == 0) {
        return AudioFileType::OPUS;
    }
#endif
#ifdef MICRO_DECODER_CODEC_VORBIS
    if (ext_len == 3 && strncasecmp(ext, "ogg", 3) == 0) {
        return AudioFileType::VORBIS;
    }
#endif
#ifdef MICRO_DECODER_CODEC_WAV
    if (ext_len == 3 && strncasecmp(ext, "wav", 3) == 0) {
        return AudioFileType::WAV;
    }
#endif

    return AudioFileType::NONE;
}

const char* audio_file_type_to_string(AudioFileType file_type) {
    switch (file_type) {
#ifdef MICRO_DECODER_CODEC_FLAC
        case AudioFileType::FLAC:
            return "FLAC";
#endif
#ifdef MICRO_DECODER_CODEC_MP3
        case AudioFileType::MP3:
            return "MP3";
#endif
#ifdef MICRO_DECODER_CODEC_OPUS
        case AudioFileType::OPUS:
            return "OPUS";
#endif
#ifdef MICRO_DECODER_CODEC_VORBIS
        case AudioFileType::VORBIS:
            return "VORBIS";
#endif
#ifdef MICRO_DECODER_CODEC_WAV
        case AudioFileType::WAV:
            return "WAV";
#endif
        case AudioFileType::NONE:
        default:
            return "NONE";
    }
}

AudioFileType detect_audio_file_type(const char* content_type, const char* url) {
    AudioFileType type = type_from_content_type(content_type);
    // cppcheck-suppress knownConditionTrueFalse  // only NONE when no codec is compiled in
    if (type != AudioFileType::NONE) {
        return type;
    }
    return type_from_url_extension(url);
}

// An Ogg page starts with a 27-byte header; byte 26 holds the segment count and
// the segment table follows, so the first packet begins at 27 + segment count.
static constexpr size_t OGG_PAGE_HEADER_SIZE = 27;
static constexpr size_t OGG_SEGMENT_COUNT_OFFSET = 26;

/// @brief Classifies an Ogg stream by the codec magic of the first packet
/// Requires the buffer to reach far enough into the first packet to read the
/// magic; returns NONE otherwise (never reads past data + length).
static AudioFileType type_from_ogg_first_packet(const uint8_t* data, size_t length) {
    if (length < OGG_PAGE_HEADER_SIZE) {
        return AudioFileType::NONE;
    }
    size_t packet_offset = OGG_PAGE_HEADER_SIZE + data[OGG_SEGMENT_COUNT_OFFSET];

    [[maybe_unused]] auto packet_is = [&](const char* magic, size_t magic_length) -> bool {
        return length >= packet_offset + magic_length &&
               memcmp(data + packet_offset, magic, magic_length) == 0;
    };

    // First-packet magics per codec: FLAC ("\x7fFLAC"), Opus ("OpusHead"),
    // Vorbis ("\x01vorbis"). micro-flac decodes the Ogg container natively,
    // so Ogg-encapsulated FLAC maps to FLAC.
#ifdef MICRO_DECODER_CODEC_FLAC
    if (packet_is("\x7f"
                  "FLAC",
                  5)) {
        return AudioFileType::FLAC;
    }
#endif
#ifdef MICRO_DECODER_CODEC_OPUS
    if (packet_is("OpusHead", 8)) {
        return AudioFileType::OPUS;
    }
#endif
#ifdef MICRO_DECODER_CODEC_VORBIS
    if (packet_is("\x01vorbis", 7)) {
        return AudioFileType::VORBIS;
    }
#endif
    return AudioFileType::NONE;
}

/// @brief Returns true if the first bytes form a plausible MP3 frame header
/// The 11-bit frame sync alone is false-positive-prone, so the header fields are
/// validated: the layer must be Layer III (the only one micro-mp3 decodes), and the
/// version, bitrate index, and sample-rate index must be non-reserved values.
static bool is_mpeg_frame_header(const uint8_t* data, size_t length) {
    static constexpr size_t MPEG_HEADER_MIN_LENGTH = 3;
    static constexpr uint8_t SYNC_BYTE0 = 0xFF;
    static constexpr uint8_t SYNC_BYTE1_MASK = 0xE0;  // top 3 bits complete the 11-bit sync
    static constexpr uint8_t FIELD_MASK_2BIT = 0x03;
    static constexpr uint8_t VERSION_RESERVED = 0x01;
    static constexpr uint8_t LAYER_III = 0x01;
    static constexpr uint8_t BITRATE_INDEX_INVALID = 0x0F;
    static constexpr uint8_t SAMPLE_RATE_INDEX_RESERVED = 0x03;

    if (length < MPEG_HEADER_MIN_LENGTH) {
        return false;
    }
    if (data[0] != SYNC_BYTE0 || (data[1] & SYNC_BYTE1_MASK) != SYNC_BYTE1_MASK) {
        return false;
    }
    uint8_t version = (data[1] >> 3) & FIELD_MASK_2BIT;
    uint8_t layer = (data[1] >> 1) & FIELD_MASK_2BIT;
    uint8_t bitrate_index = (data[2] >> 4);
    uint8_t sample_rate_index = (data[2] >> 2) & FIELD_MASK_2BIT;
    return version != VERSION_RESERVED && layer == LAYER_III &&
           bitrate_index != BITRATE_INDEX_INVALID &&
           sample_rate_index != SAMPLE_RATE_INDEX_RESERVED;
}

AudioFileType detect_audio_file_type_from_content(const uint8_t* data, size_t length) {
    if (data == nullptr || length == 0) {
        return AudioFileType::NONE;
    }

    // FLAC: native stream marker
    if (length >= 4 && memcmp(data, "fLaC", 4) == 0) {
#ifdef MICRO_DECODER_CODEC_FLAC
        return AudioFileType::FLAC;
#else
        return AudioFileType::NONE;
#endif
    }

    // Ogg container: FLAC, Opus, or Vorbis depending on the first packet.
    // An "OggS" match is definitive for the container, so an unrecognized or
    // truncated first packet is NONE rather than falling through to MP3.
    if (length >= 4 && memcmp(data, "OggS", 4) == 0) {
        return type_from_ogg_first_packet(data, length);
    }

    // WAV: RIFF container with a WAVE form type at offset 8
    static constexpr size_t RIFF_WAVE_MIN_LENGTH = 12;
    static constexpr size_t WAVE_FORM_TYPE_OFFSET = 8;
    if (length >= RIFF_WAVE_MIN_LENGTH && memcmp(data, "RIFF", 4) == 0 &&
        memcmp(data + WAVE_FORM_TYPE_OFFSET, "WAVE", 4) == 0) {
#ifdef MICRO_DECODER_CODEC_WAV
        return AudioFileType::WAV;
#else
        return AudioFileType::NONE;
#endif
    }

    // MP3 is checked after every other signature: even validated, a bare frame
    // sync is the weakest magic here
    if ((length >= 3 && memcmp(data, "ID3", 3) == 0) || is_mpeg_frame_header(data, length)) {
#ifdef MICRO_DECODER_CODEC_MP3
        return AudioFileType::MP3;
#else
        return AudioFileType::NONE;
#endif
    }

    return AudioFileType::NONE;
}

// ============================================================================
// AudioStreamInfo
// ============================================================================

AudioStreamInfo::AudioStreamInfo(uint8_t bits_per_sample, uint8_t channels, uint32_t sample_rate)
    : sample_rate_(sample_rate),
      bits_per_sample_(bits_per_sample),
      bytes_per_sample_(static_cast<uint8_t>((bits_per_sample + 7) / 8)),
      channels_(channels) {}

bool AudioStreamInfo::operator==(const AudioStreamInfo& rhs) const {
    return this->bits_per_sample_ == rhs.bits_per_sample_ && this->channels_ == rhs.channels_ &&
           this->sample_rate_ == rhs.sample_rate_;
}

}  // namespace micro_decoder
