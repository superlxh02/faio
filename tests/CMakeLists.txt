add_executable(faio_unit_tests
        test_coroutine.cpp
        test_coroutine_awaiter.cpp
        test_stop_boundary.cpp
        test_runtime.cpp
        test_sync.cpp
        test_io.cpp
        test_shared_task.cpp
        test_early_race.cpp
        test_coroutine_on.cpp
        test_stream.cpp
        test_serial_domain.cpp
        test_async_sequence.cpp
        test_match.cpp
        test_stdio.cpp
        test_stdio_format.cpp
        test_log.cpp
        test_net.cpp)
target_link_libraries(faio_unit_tests PRIVATE faio::faio GTest::gtest_main)
add_test(NAME faio_unit_tests COMMAND faio_unit_tests)
set_tests_properties(faio_unit_tests PROPERTIES TIMEOUT 60 LABELS unit)

add_test(NAME faio_public_header_layout
        COMMAND ${CMAKE_COMMAND} "-DFAIO_HEADERS=${PROJECT_SOURCE_DIR}/include/faio"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/check_public_header_layout.cmake")
set_tests_properties(faio_public_header_layout PROPERTIES LABELS unit)

set(_faio_compile_cases
        endpoint_valid endpoint_invalid_ipv4 endpoint_invalid_ipv6 endpoint_invalid_port endpoint_embedded_nul
        match_stdio_valid expected_not_exhaustive guard_not_exhaustive scalar_not_exhaustive
        variant_not_exhaustive mismatched_returns invalid_format missing_format_argument)
set(_faio_compile_case 0)
foreach (_case IN LISTS _faio_compile_cases)
    add_library(faio_compile_${_case} OBJECT EXCLUDE_FROM_ALL test_compile_contracts.cpp)
    target_link_libraries(faio_compile_${_case} PRIVATE faio::faio)
    target_compile_definitions(faio_compile_${_case} PRIVATE FAIO_COMPILE_CASE=${_faio_compile_case})
    math(EXPR _faio_compile_case "${_faio_compile_case} + 1")
endforeach ()
add_test(NAME faio_compile_contracts
        COMMAND ${CMAKE_COMMAND} "-DFAIO_BINARY_DIR=${CMAKE_BINARY_DIR}"
        "-DFAIO_CONFIG=$<CONFIG>" "-DFAIO_COMPILE_CASES=${_faio_compile_cases}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/check_compile_contracts.cmake")
set_tests_properties(faio_compile_contracts PROPERTIES TIMEOUT 180 LABELS unit)

if (FAIO_ENABLE_TLS)
    add_executable(faio_tls_tests test_tls.cpp)
    target_link_libraries(faio_tls_tests PRIVATE faio::tls GTest::gtest_main)
    target_compile_definitions(faio_tls_tests PRIVATE
            FAIO_TLS_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
    add_test(NAME faio_tls_tests COMMAND faio_tls_tests)
    set_tests_properties(faio_tls_tests PROPERTIES TIMEOUT 30 LABELS unit)
endif ()

if (FAIO_ENABLE_PROCESS)
    add_executable(faio_process_test_child process_child.cpp)
    target_compile_features(faio_process_test_child PRIVATE cxx_std_23)
    if (WIN32)
        target_link_libraries(faio_process_test_child PRIVATE shell32)
    endif ()
    add_executable(faio_process_tests test_process.cpp)
    target_link_libraries(faio_process_tests PRIVATE faio::process GTest::gtest_main)
    target_compile_definitions(faio_process_tests PRIVATE
            FAIO_PROCESS_TEST_CHILD="$<TARGET_FILE:faio_process_test_child>")
    add_dependencies(faio_process_tests faio_process_test_child)
    add_test(NAME faio_process_tests COMMAND faio_process_tests)
    set_tests_properties(faio_process_tests PROPERTIES TIMEOUT 30 LABELS unit)
endif ()
