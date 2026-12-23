add_executable(memory_observatory_tests
    test_main.cpp
    test_core.cpp
    test_trace.cpp
    test_providers.cpp
    test_stress.cpp
    test_compare.cpp
    test_push_provider.cpp
    test_regressions.cpp)

target_link_libraries(memory_observatory_tests PRIVATE MemoryObservatory::memory_observatory)

if(NOT TARGET memory-observatory)   # the tests run the command line program
    add_subdirectory(${PROJECT_SOURCE_DIR}/cli ${PROJECT_BINARY_DIR}/cli EXCLUDE_FROM_ALL)
endif()
add_dependencies(memory_observatory_tests memory-observatory)
target_compile_definitions(memory_observatory_tests PRIVATE
    MEMORY_OBSERVATORY_TEST_CLI="$<TARGET_FILE:memory-observatory>")

add_test(NAME memory_observatory_tests COMMAND memory_observatory_tests)

add_executable(memory_observatory_multiproc multiproc.cpp)
target_link_libraries(memory_observatory_multiproc PRIVATE MemoryObservatory::memory_observatory)
add_test(NAME multiproc COMMAND memory_observatory_multiproc driver
         ${CMAKE_CURRENT_BINARY_DIR}/multiproc.bin)
