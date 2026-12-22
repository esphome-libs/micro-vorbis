cmake_minimum_required(VERSION 3.16)
project(micro_vorbis_tests CXX)

set(CMAKE_CXX_STANDARD 14)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# script/clang-tidy.sh lints the tests against this build's compile DB
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Option to enable sanitizers for debugging
option(ENABLE_SANITIZERS "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)

# Treat warnings as errors (also picked up by the micro_vorbis library build below)
option(ENABLE_WERROR "Treat warnings as errors" OFF)

if(ENABLE_SANITIZERS)
    message(STATUS "Building with AddressSanitizer and UndefinedBehaviorSanitizer")
    # -fno-sanitize-recover makes a UBSan report abort the run. Without it UBSan prints
    # the report and carries on, so the process still exits 0 and CI passes.
    set(SANITIZER_FLAGS "-fsanitize=address,undefined -fno-sanitize-recover=undefined")
    set(SANITIZER_FLAGS "${SANITIZER_FLAGS} -fno-omit-frame-pointer -g")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} ${SANITIZER_FLAGS}")
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} ${SANITIZER_FLAGS}")
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} ${SANITIZER_FLAGS}")
endif()

# Add microOggDemuxer library first
if(NOT TARGET micro_ogg_demuxer)
    add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../lib/micro-ogg-demuxer
                     ${CMAKE_CURRENT_BINARY_DIR}/micro-ogg-demuxer)
endif()

# Add microVorbis as a subdirectory (builds as a standard host library)
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/.. micro-vorbis-build)

# Route Tremor's allocations through counters the test binary defines (see
# src/tremor/custom_allocator.h), so tests can check how often Tremor allocates.
target_compile_definitions(micro_vorbis PRIVATE MICRO_VORBIS_TEST_ALLOC_HOOKS)

add_executable(test_ogg_vorbis_decoder test_ogg_vorbis_decoder.cpp)
target_link_libraries(test_ogg_vorbis_decoder PRIVATE micro_vorbis)
# Tremor's C headers, for tests that call its API directly. SYSTEM keeps their
# C-style casts out of the warnings below.
target_include_directories(test_ogg_vorbis_decoder SYSTEM PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/tremor)
tremor_use_symbol_prefix(test_ogg_vorbis_decoder ${CMAKE_CURRENT_SOURCE_DIR}/..)
target_compile_options(test_ogg_vorbis_decoder PRIVATE
    -Wall
    -Wextra
    # Any function not declared in a header must be static; keeps
    # -Wunused-function able to see dead internal functions. Clang and GCC
    # spell the C++ variant of this check differently.
    $<$<CXX_COMPILER_ID:Clang,AppleClang>:-Wmissing-prototypes>
    $<$<CXX_COMPILER_ID:GNU>:-Wmissing-declarations>
    # Require static_cast/reinterpret_cast over C-style casts
    -Wold-style-cast
    $<$<BOOL:${ENABLE_WERROR}>:-Werror>
)

# Test fixtures are checked in; regenerate with generate_test_data.sh if the
# fixture set needs to change (requires ffmpeg + oggenc). Exception:
# modes3_badmode.ogg is hand-crafted (no encoder emits a non-power-of-two
# mode count); regenerate it with craft_modes3_badmode.py. start_trim_44100.ogg is
# stereo_44100.ogg with a lowered first audio granule; regenerate it with
# craft_start_trim.py after stereo_44100.ogg changes. The zero_*_lookup*.ogg
# streams use codebook lookup values of 0.0 that no encoder writes; regenerate
# them with craft_zero_lookup.py. The wide*_lookup*.ogg streams use residue values
# wider than any encoder writes; regenerate them with craft_wide_lookup.py. The
# wide_vector*.ogg streams have, or stand in for, a book of 40 values per codeword;
# regenerate them with craft_wide_vector.py.
set(TEST_DATA_DIR ${CMAKE_CURRENT_SOURCE_DIR}/data)
foreach(fixture
    mono_44100.ogg
    stereo_44100.ogg
    stereo_8000.ogg
    surround30_44100.ogg
    quad_44100.ogg
    surround50_44100.ogg
    surround51_48000.ogg
    surround51_transients_48000.ogg
    surround61_48000.ogg
    surround71_48000.ogg
    modes3_badmode.ogg
    start_trim_44100.ogg
    transients_44100.ogg
    zero_min_lookup.ogg
    zero_min_lookup_ref.ogg
    zero_delta_lookup.ogg
    zero_delta_lookup_ref.ogg
    wide_lookup.ogg
    wider_lookup.ogg
    wide_lookup_ref.ogg
    wide_vector.ogg
    wide_vector_ref.ogg)
    if(NOT EXISTS ${TEST_DATA_DIR}/${fixture})
        message(FATAL_ERROR "Test fixture missing: ${fixture}; run generate_test_data.sh first")
    endif()
endforeach()

enable_testing()

# Every external symbol Tremor defines must carry the prefix from
# src/tremor/symbol_prefix.h
add_test(NAME symbol_prefix
         COMMAND ${CMAKE_COMMAND} -DNM=${CMAKE_NM} -DLIBRARY=$<TARGET_FILE:micro_vorbis>
                 -P ${CMAKE_CURRENT_SOURCE_DIR}/check_symbol_prefix.cmake)

set(DECODER_TESTS
    pcm_format_contract
    chunked_invariance
    small_output_buffer_recovery
    end_of_stream_sticky
    reset_reuse
    reset_arena_reuse
    reset_arena_allocations
    reset_after_failure_releases
    allocation_failure_sweep
    residue_tables_optional
    kept_tables_give_way
    downmix_mono_from_stereo
    upmix_stereo_from_mono
    downmix_stereo_from_multichannel
    downmix_mono_from_multichannel
    selection_planes_bit_exact
    selection_absent_role_silence
    selection_mono_routing
    selection_invalid_fallback
    error_contract
    crc_validation
    corrupt_audio_packet_survives
    out_of_range_mode_rejected
    packet_blocksize_mode_width
    zero_lookup_values
    wide_lookup_values
    wide_vector
    partial_output_native
    partial_output_varying_buffer
    partial_output_downmix_selection
    partial_output_trimmed_streams
    partial_output_reset_pending
    partial_output_buffer_under_one_frame
)

foreach(test_name IN LISTS DECODER_TESTS)
    add_test(NAME ${test_name}
             COMMAND test_ogg_vorbis_decoder ${TEST_DATA_DIR} ${test_name})
endforeach()
