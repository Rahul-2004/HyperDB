cmake_minimum_required(VERSION 3.16)

project(HyperDB VERSION 0.2.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(Threads REQUIRED)

add_library(
    hyperdb_core
    src/client_handler.cpp
    src/durable_store.cpp
    src/logger.cpp
    src/protocol.cpp
    src/server.cpp
    src/storage.cpp
    src/wal_manager.cpp
    src/wal_record.cpp
)

target_include_directories(
    hyperdb_core
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src"
)
target_link_libraries(hyperdb_core PUBLIC Threads::Threads)

add_executable(hyperdb_server src/main.cpp)
target_link_libraries(hyperdb_server PRIVATE hyperdb_core)

add_executable(hyperdb_client client/client.cpp)
target_link_libraries(hyperdb_client PRIVATE Threads::Threads)

add_executable(hyperdb_bench benchmarks/hyperdb_bench.cpp)
target_link_libraries(hyperdb_bench PRIVATE hyperdb_core)

include(CTest)
if(BUILD_TESTING)
    add_executable(hyperdb_tests tests/hyperdb_tests.cpp)
    target_link_libraries(hyperdb_tests PRIVATE hyperdb_core)
    add_test(NAME hyperdb_tests COMMAND hyperdb_tests)
endif()

if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    foreach(target hyperdb_core hyperdb_server hyperdb_client hyperdb_bench)
        target_compile_options(
            ${target}
            PRIVATE -Wall -Wextra -Wpedantic -Wconversion
        )
    endforeach()

    if(BUILD_TESTING)
        target_compile_options(
            hyperdb_tests
            PRIVATE -Wall -Wextra -Wpedantic -Wconversion
        )
    endif()
endif()
