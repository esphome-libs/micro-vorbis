# cmake/functions.cmake
# Helper functions for microVorbis build system

# Guard against multiple inclusion
if(__tremor_functions_defined)
    return()
endif()
set(__tremor_functions_defined TRUE)

# ==============================================================================
# tremor_set_optimization_flags
# ==============================================================================
# Sets common optimization compiler flags.
#
# Arguments:
#   TARGET - The target to apply flags to
# ==============================================================================
function(tremor_set_optimization_flags TARGET)
    target_compile_options(${TARGET} PRIVATE
        -ffunction-sections
        -fdata-sections
    )
    # Drop to -O1 under sanitizers so ASan/UBSan reports map cleanly back to
    # source lines; -O3 inlining/reordering otherwise muddies the diagnostics.
    # ENABLE_SANITIZERS is unset on the ESP-IDF path, so it stays at -O3 there.
    if(ENABLE_SANITIZERS)
        target_compile_options(${TARGET} PRIVATE -O1)
    else()
        target_compile_options(${TARGET} PRIVATE -O3)
    endif()
endfunction()

# ==============================================================================
# tremor_use_symbol_prefix
# ==============================================================================
# Force-include src/tremor/symbol_prefix.h. Needed by the library and by anything
# else that calls Tremor's C API directly.
#
# Arguments:
#   TARGET            - The target whose sources include Tremor headers
#   COMPONENT_DIR     - Root directory of the microVorbis component
# ==============================================================================
function(tremor_use_symbol_prefix TARGET COMPONENT_DIR)
    # SHELL: keeps CMake from de-duplicating the flag away from its argument
    target_compile_options(${TARGET} PRIVATE
        "SHELL:-include \"${COMPONENT_DIR}/src/tremor/symbol_prefix.h\"")
endfunction()
