# Fails if a Tremor object in the library defines an external symbol without the
# mvorbis_ prefix (see src/tremor/symbol_prefix.h).
#
# Usage: cmake -DNM=<nm> -DLIBRARY=<libmicro_vorbis.a> -P check_symbol_prefix.cmake

execute_process(COMMAND ${NM} -g ${LIBRARY}
                OUTPUT_VARIABLE nm_output
                RESULT_VARIABLE nm_result)
if(NOT nm_result EQUAL 0)
    message(FATAL_ERROR "${NM} failed on ${LIBRARY}")
endif()

string(REPLACE "\n" ";" lines "${nm_output}")
set(in_c_object FALSE)
set(prefixed 0)
set(unprefixed "")
foreach(line IN LISTS lines)
    if(line MATCHES ":$")
        # Member header. Tremor is the only C in the library; the wrapper is C++.
        if(line MATCHES "\\.c\\.o(bj)?\\)?:$")
            set(in_c_object TRUE)
        else()
            set(in_c_object FALSE)
        endif()
    elseif(in_c_object AND line MATCHES " [A-TV-Z] ([^ ]+)$")
        # Defined symbols only ("U" is left out). Mach-O adds a leading underscore.
        set(name "${CMAKE_MATCH_1}")
        if(name MATCHES "^_?mvorbis_")
            math(EXPR prefixed "${prefixed} + 1")
        elseif(NOT name MATCHES "asan")
            # Report the source name, which is what the header needs
            if(CMAKE_HOST_APPLE AND name MATCHES "^_(.*)$")
                set(name "${CMAKE_MATCH_1}")
            endif()
            list(APPEND unprefixed "${name}")
        endif()
    endif()
endforeach()

if(unprefixed)
    message(FATAL_ERROR "Add to src/tremor/symbol_prefix.h: ${unprefixed}")
endif()
if(prefixed EQUAL 0)
    message(FATAL_ERROR "Found no Tremor symbols in ${LIBRARY}; the check is not reading it")
endif()
message(STATUS "${prefixed} Tremor symbols, all prefixed")
