cmake_minimum_required(VERSION 3.20)

if(NOT FAIO_COMPILE_CASES)
    message(FATAL_ERROR "FAIO_COMPILE_CASES must list the registered compile contracts")
endif()

set(build_command "${CMAKE_COMMAND}" --build "${FAIO_BINARY_DIR}" --parallel 1)
if(NOT "${FAIO_CONFIG}" STREQUAL "")
    list(APPEND build_command --config "${FAIO_CONFIG}")
endif()

foreach(case IN LISTS FAIO_COMPILE_CASES)
    execute_process(
            COMMAND ${build_command} --target "faio_compile_${case}"
            RESULT_VARIABLE result
            OUTPUT_VARIABLE output
            ERROR_VARIABLE errors)
    if(case MATCHES "_valid$")
        if(NOT result STREQUAL "0")
            message(FATAL_ERROR "Valid compile contract ${case} failed:\n${output}\n${errors}")
        endif()
    else()
        if(result STREQUAL "0")
            message(FATAL_ERROR "Invalid compile contract ${case} compiled successfully")
        endif()
        if(case MATCHES "not_exhaustive$")
            set(expected_diagnostic "faio::match must cover every state")
        elseif(case STREQUAL "mismatched_returns")
            set(expected_diagnostic "faio::match handlers must return exactly the same type")
        else()
            set(expected_diagnostic "consteval|constant expression|constant-expression|C7595|C2131")
        endif()
        if(NOT "${output}\n${errors}" MATCHES "${expected_diagnostic}")
            message(FATAL_ERROR "Expected the public contract diagnostic for ${case}:\n${output}\n${errors}")
        endif()
    endif()
endforeach()
