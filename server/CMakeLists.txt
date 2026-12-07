cmake_minimum_required(VERSION 3.24)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(LanRemoteSignal LANGUAGES CXX)
endif()

find_package(OpenSSL 3 REQUIRED COMPONENTS Crypto)
find_package(Threads REQUIRED)

add_library(lanremote_signal_protocol STATIC signal_protocol.cpp)
target_compile_features(lanremote_signal_protocol PUBLIC cxx_std_20)
target_include_directories(lanremote_signal_protocol PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(lanremote_signal_protocol PUBLIC OpenSSL::Crypto)

target_compile_options(lanremote_signal_protocol PRIVATE -Wall -Wextra -Wpedantic)
set_target_properties(lanremote_signal_protocol PROPERTIES CXX_EXTENSIONS OFF)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR OR LANREMOTE_BUILD_SIGNAL_SERVER)
    add_library(lanremote_signal_server STATIC signal_server.cpp)
    target_link_libraries(lanremote_signal_server PUBLIC lanremote_signal_protocol Threads::Threads)
    add_executable(lanremote-signal signal_main.cpp)
    target_link_libraries(lanremote-signal PRIVATE lanremote_signal_server)
    foreach(target lanremote_signal_server lanremote-signal)
        set_target_properties(${target} PROPERTIES CXX_EXTENSIONS OFF)
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -fno-exceptions)
    endforeach()
endif()

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    enable_testing()
    add_test(NAME PackagingSyntax.lanremote-signal.service COMMAND "${CMAKE_COMMAND}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/../packaging/server/verify_signal_service.cmake")
endif()
