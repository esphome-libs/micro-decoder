cmake_minimum_required(VERSION 3.16)
project(micro_decoder_tests CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Compile DB for editor/LSP integration. script/clang-tidy.sh does not use it: that script
# hardcodes the root build/ directory and only lints src/ and host_examples/.
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Option to enable sanitizers for debugging
option(ENABLE_SANITIZERS "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)

# Option to enable ThreadSanitizer. The reader, decoder, and caller threads hand off through
# the ring buffer and event flags, which is exactly the kind of cross-thread path ASan and
# UBSan cannot see.
option(ENABLE_TSAN "Enable ThreadSanitizer" OFF)

# Treat warnings as errors (also picked up by the micro_decoder library build below)
option(ENABLE_WERROR "Treat warnings as errors" OFF)

if(ENABLE_SANITIZERS AND ENABLE_TSAN)
    message(FATAL_ERROR "ENABLE_SANITIZERS and ENABLE_TSAN cannot be combined")
endif()

if(ENABLE_SANITIZERS)
    message(STATUS "Building with AddressSanitizer and UndefinedBehaviorSanitizer")
    # -fno-sanitize-recover=undefined makes UBSan abort instead of printing and continuing,
    # so a UB finding fails the test's exit code rather than being reported as a pass
    set(SANITIZER_FLAGS
        "-fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer -g")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} ${SANITIZER_FLAGS}")
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} ${SANITIZER_FLAGS}")
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} ${SANITIZER_FLAGS}")
endif()

if(ENABLE_TSAN)
    message(STATUS "Building with ThreadSanitizer")
    set(TSAN_FLAGS "-fsanitize=thread -fno-omit-frame-pointer -g")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} ${TSAN_FLAGS}")
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} ${TSAN_FLAGS}")
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} ${TSAN_FLAGS}")
endif()

# The tests drive the library directly; skip the host examples so a PortAudio
# install isn't required to run the test suite.
set(MICRO_DECODER_BUILD_EXAMPLES OFF CACHE BOOL "Tests do not need the host examples")

# micro-mp3's optional Layer I and II decoding (micro-mp3 >= 0.5.0; older releases ignore it),
# so the tests can switch layers at the same format. Layer III output is byte-identical.
set(MICRO_MP3_LAYER12 ON CACHE BOOL "Tests switch MP3 layers mid-stream")

# Build micro-decoder as a standard host library
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/.. micro-decoder-build)

add_executable(test_micro_decoder test_micro_decoder.cpp)
target_link_libraries(test_micro_decoder PRIVATE micro_decoder)
# The tests exercise internal pieces (TransferBuffer, RingBuffer, EventFlags)
# alongside the public API
target_include_directories(test_micro_decoder PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src)
# audio_decoder.h, which the FLAC error tests drive directly, includes each enabled codec's
# header. The library links its codecs privately, so take their headers and definitions
# from the codec targets; they are in the link already.
foreach(codec_target IN ITEMS micro_flac micro_mp3 micro_opus micro_vorbis micro_wav)
    if(TARGET ${codec_target})
        target_link_libraries(test_micro_decoder PRIVATE ${codec_target})
    endif()
endforeach()
# micro-mp3 left-shifts negative samples while dequantizing (pvmp3_dequantize_sample.cpp),
# undefined before C++20 though every compiler shifts the two's complement bits. The
# sanitizer build aborts on it with the first real MP3, so leave that one check out there.
if(ENABLE_SANITIZERS AND TARGET micro_mp3)
    target_compile_options(micro_mp3 PRIVATE -fno-sanitize=shift-base)
endif()
# Codec behaviour only the newer releases have, for the tests that need it. CI also builds
# against the oldest releases idf_component.yml allows (see cmake/host.cmake).
string(REGEX REPLACE "^v" "" md_flac_version "${MICRO_DECODER_FLAC_TAG}")
string(REGEX REPLACE "^v" "" md_mp3_version "${MICRO_DECODER_MP3_TAG}")
string(REGEX REPLACE "^v" "" md_opus_version "${MICRO_DECODER_OPUS_TAG}")
if(md_flac_version VERSION_GREATER_EQUAL 0.4.0)
    # Streams with no STREAMINFO; holds a frame back at HEADER_READY
    target_compile_definitions(test_micro_decoder PRIVATE MD_TEST_FLAC_NO_STREAMINFO=1)
endif()
if(md_mp3_version VERSION_GREATER_EQUAL 0.5.0 AND MICRO_MP3_LAYER12)
    # Layer I and II decoding (turned on above)
    target_compile_definitions(test_micro_decoder PRIVATE MD_TEST_MP3_LAYER12=1)
endif()
if(md_opus_version VERSION_GREATER_EQUAL 0.5.0)
    # Outputs a packet larger than the output buffer over several calls
    target_compile_definitions(test_micro_decoder PRIVATE MD_TEST_OPUS_SPLITS_PACKETS=1)
endif()
# Encoded clips the codec tests decode: the decode benchmark's, so they aren't stored twice
target_compile_definitions(test_micro_decoder PRIVATE
    MD_TEST_CLIPS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../examples/decode_benchmark/main")
# Clips only the tests use
target_compile_definitions(test_micro_decoder PRIVATE
    MD_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data")
target_compile_options(test_micro_decoder PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Wshadow
    -Wnon-virtual-dtor
    -Wconversion
    -Wsign-conversion
    -Wdouble-promotion
    -Wformat=2
    -Wimplicit-fallthrough
    # Any function not declared in a header must be static; keeps
    # -Wunused-function able to see dead internal functions. Clang and GCC
    # spell the C++ variant of this check differently.
    $<$<CXX_COMPILER_ID:Clang,AppleClang>:-Wmissing-prototypes>
    $<$<CXX_COMPILER_ID:GNU>:-Wmissing-declarations>
    # Require static_cast/reinterpret_cast over C-style casts
    -Wold-style-cast
    $<$<BOOL:${ENABLE_WERROR}>:-Werror>
)

find_package(Threads REQUIRED)
target_link_libraries(test_micro_decoder PRIVATE Threads::Threads)

enable_testing()

set(DECODER_TESTS
    detect_content_type
    detect_url_extension
    detect_content_signatures
    detect_content_short_buffers
    detect_content_false_positives
    stream_info
    transfer_buffer
    ring_buffer_write_acquire
    ring_buffer_threaded_zero_copy
    ring_buffer_ping_pong
    ring_buffer_one_byte_stream
    ring_buffer_wake_writer
    event_flags
    play_buffer_validation
    play_buffer_passthrough
    play_buffer_autodetect
    play_buffer_backpressure
    play_buffer_stop_deferred
    stop_from_callback
    play_buffer_failure_and_reuse
    destructor_while_playing
    play_url_stream
    flac_round_trip
    flac_header_error_fails_at_once
    flac_recovers_after_corrupt_frame
    flac_corrupt_tail
    flac_format_change_fails
    wav_tiny_transfer_buffer
    mp3_clip
    opus_clip
    vorbis_clip
    vorbis_chained
    vorbis_chained_format_change_fails
    vorbis_failed_next_link_fails
    vorbis_trailing_data_limit
    mp3_format_change_fails
    mp3_false_sync_takes_real_format
    mp3_layer_switch_continues
    mp3_input_pause_keeps_layer3
    play_url_small_ring_buffer
    play_url_persistent_ring_buffer_reuse
    play_url_extension_fallback
    play_url_content_sniff
    play_url_slow_sniff
    play_url_sniff_stops_at_match
    reader_sniff_cancel
    play_url_sniff_timeout
    play_url_error_states
    play_url_stop_mid_stream
    play_url_stop_with_full_ring_buffer
    play_url_pausing_server_with_unbounded_space_wait
    play_url_reader_stops_on_decoder_exit
    thread_token_detects_one_shot_threads
    persistent_threads_reuse
    persistent_threads_reuse_persistent_ring_buffer
    persistent_threads_restart_after_stop
    persistent_threads_stop_and_destroy
    persistent_threads_reader_recovers_after_failure
    persistent_threads_reader_reuses_connection
    prepare_allocates_only_what_config_keeps
    prepare_reuses_threads_and_ring_buffer
    prepare_twice_and_after_play
    prepare_during_url_playback
    prepare_then_destroy
    prepare_then_stop
    reader_views_request_text
    play_url_user_agent
)

foreach(test_name IN LISTS DECODER_TESTS)
    add_test(NAME ${test_name} COMMAND test_micro_decoder ${test_name})
    # Every wait in the tests is individually bounded; this is a backstop so a
    # regression that hangs a thread join can never wedge CI.
    set_tests_properties(${test_name} PROPERTIES TIMEOUT 120)
endforeach()

# Fails if a test in the binary's table is missing from DECODER_TESTS (or the other way
# round), since CI runs only what is registered here
add_test(NAME tests_registered COMMAND test_micro_decoder --check-registered ${DECODER_TESTS})
