# Decode Benchmark for ESP32

Measures decoding performance for all five supported audio formats (FLAC, MP3, Opus, Vorbis, WAV) using `DecoderSource::play_buffer()`. Decodes ~10-second audio clips embedded in flash and reports timing statistics. No audio output.

## Features

- Embedded test audio in all five formats (no filesystem or network required)
- Per-codec timing with Real-Time Factor (RTF)
- Runs in a continuous loop for repeated measurements
- Pre-configured for maximum performance (240 MHz, PSRAM, `-O2`)

## Audio Source

Audio source: Beethoven Symphony No. 3 "Eroica", Op. 55, Movement I, Czech National Symphony Orchestra, from the [Musopen Collection](https://musopen.org/) (public domain). 10-second excerpt starting at 1:00, downmixed to 48 kHz mono.

The same source recording is used by the microFLAC, microMP3, microOpus, and microVorbis decode benchmarks.

| Format | Bitrate | File Size |
|--------|---------|-----------|
| FLAC   | lossless | ~779 KB |
| MP3    | 128 kbps | ~157 KB |
| Opus   | 64 kbps  | ~84 KB |
| Vorbis | q4 VBR (~71 kbps) | ~86 KB |
| WAV    | PCM 16-bit | ~938 KB |

## Building and Running

### Prerequisites

- ESP-IDF (CI builds with v5.5)
- ESP32 or ESP32-S3 development board with PSRAM

### Build and Flash

The project takes the library from this repository through `EXTRA_COMPONENT_DIRS` in `CMakeLists.txt`. ESP-IDF names a component after its directory, so the repository checkout must be named micro-decoder, the default git clone name. From this directory, with one build directory per target:

```bash
# ESP32 or ESP32-S3
idf.py -B build/esp32s3 -DSDKCONFIG=build/esp32s3/sdkconfig set-target esp32s3 build
idf.py -B build/esp32s3 -p /dev/ttyUSB0 flash monitor
```

ESP-IDF adds the target's `sdkconfig.defaults.<target>` on its own. Each build keeps its `sdkconfig` in its build directory, so targets build side by side; after the first build, `-B` alone finds the right one.

To customize the configuration, edit `sdkconfig.defaults` (all targets) or `sdkconfig.defaults.<target>`, then delete that target's `build/<target>/sdkconfig` so the next build picks up the change. For the full ESP-IDF configuration:

```bash
idf.py -B build/esp32s3 menuconfig
```

## Expected Output

ESP32-S3 @ 240 MHz:

```api
=== microDecoder Decode Benchmark ===
Decoding ~10s clips, 48 kHz mono, no audio output

--- Iteration 1 ---
  Codec   File size     Decode time  Duration   RTF
  FLAC    798147 bytes     311.1 ms  10.00 s audio  RTF 0.0311
  MP3     161256 bytes     479.3 ms  10.00 s audio  RTF 0.0479
  OPUS     85663 bytes     809.5 ms  10.00 s audio  RTF 0.0810
  VORBIS   88350 bytes     559.2 ms  10.00 s audio  RTF 0.0559
  WAV     960264 bytes      59.1 ms  10.00 s audio  RTF 0.0059
```

RTF (Real-Time Factor) = decode_time / audio_duration. Lower is better:

- RTF < 1.0: decoding is faster than real-time
- RTF = 1.0: decoding keeps up with real-time playback
- RTF > 1.0: decoding is slower than real-time

## Regenerating Test Audio

The benchmark links its clips, `main/clip.{flac,mp3,opus,ogg,wav}`, into flash with ESP-IDF's `EMBED_FILES` (see `main/CMakeLists.txt`). The repository includes them; to regenerate them from a different source file:

1. Download the source FLAC from [Musopen](https://musopen.org/) or [Archive.org](https://archive.org/)
2. Run the conversion script:

```bash
python3 convert_audio.py -i path/to/eroica.flac -s 60 -d 10
```

This extracts a 10-second clip starting at 1:00, encodes to all five formats (48 kHz mono), and writes the clips to `main/`, replacing the ones in the repository.

## File Structure

```api
decode_benchmark/
├── main/
│   ├── CMakeLists.txt          # ESP-IDF component file
│   ├── main.cpp                # Benchmark code
│   ├── clip.flac               # FLAC clip, embedded in flash
│   ├── clip.mp3                # MP3 clip, embedded in flash
│   ├── clip.opus               # Opus clip, embedded in flash
│   ├── clip.ogg                # Vorbis clip, embedded in flash
│   └── clip.wav                # WAV clip, embedded in flash
├── CMakeLists.txt              # ESP-IDF project file
├── convert_audio.py            # Clip encoding script
├── partitions_4mb.csv          # Custom partition table
├── sdkconfig.defaults          # Shared ESP-IDF configuration
├── sdkconfig.defaults.esp32    # ESP32 PSRAM and flash settings
├── sdkconfig.defaults.esp32s3  # ESP32-S3 PSRAM, flash, and cache settings
└── README.md
```
