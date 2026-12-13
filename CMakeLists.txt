cmake_minimum_required(VERSION 3.24)
project(LanRemote VERSION 0.5.10 LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(LANREMOTE_BUILD_SIGNAL_SERVER "Build standalone WAN signaling server" ON)
option(LANREMOTE_BUILD_TESTS "Build GoogleTest suite" ON)
option(LANREMOTE_BUILD_GUI "Build the Qt desktop application and native host backends" ON)
option(LANREMOTE_ENABLE_WAYLAND "Build the Linux Wayland Portal and PipeWire backends" ON)
include(cmake/PlatformConfig.cmake)
include(FetchContent)
if(CMAKE_VERSION VERSION_GREATER_EQUAL 3.25)
    set(lanremote_fetch_system SYSTEM)
endif()
find_package(OpenSSL 3 REQUIRED)
include(cmake/PicoquicDeps.cmake)
find_package(Threads REQUIRED)
add_subdirectory(server)
find_package(PkgConfig REQUIRED)
pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET libavcodec libavutil libswscale)

find_package(spdlog CONFIG QUIET)
if(NOT spdlog_FOUND)
    FetchContent_Declare(spdlog ${lanremote_fetch_system} URL https://codeload.github.com/gabime/spdlog/tar.gz/refs/tags/v1.15.3)
    FetchContent_MakeAvailable(spdlog)
endif()
if(APPLE AND LANREMOTE_BUILD_GUI)
    find_program(LANREMOTE_DEPENDENCY_BREW brew)
    if(LANREMOTE_DEPENDENCY_BREW)
        execute_process(COMMAND "${LANREMOTE_DEPENDENCY_BREW}" --prefix
            OUTPUT_VARIABLE brew_prefix OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
        set(brew_json_dir "${brew_prefix}/opt/nlohmann-json/share/cmake/nlohmann_json")
        # Keep the umbrella Homebrew include directory (which can contain Qt 5)
        # out of the Qt 6 app's header search path.
        if(EXISTS "${brew_json_dir}/nlohmann_jsonConfig.cmake" AND
           (NOT nlohmann_json_DIR OR nlohmann_json_DIR STREQUAL "${brew_prefix}/share/cmake/nlohmann_json"))
            set(nlohmann_json_DIR "${brew_json_dir}")
        endif()
    endif()
endif()
find_package(nlohmann_json CONFIG QUIET)
if(NOT nlohmann_json_FOUND)
    FetchContent_Declare(nlohmann_json ${lanremote_fetch_system} URL https://codeload.github.com/nlohmann/json/tar.gz/refs/tags/v3.12.0)
    FetchContent_MakeAvailable(nlohmann_json)
endif()
find_path(ASIO_INCLUDE_DIR asio.hpp)
if(NOT ASIO_INCLUDE_DIR)
    FetchContent_Declare(asio ${lanremote_fetch_system} URL https://codeload.github.com/chriskohlhoff/asio/tar.gz/refs/tags/asio-1-32-0 SOURCE_SUBDIR unused)
    FetchContent_MakeAvailable(asio)
    set(ASIO_INCLUDE_DIR "${asio_SOURCE_DIR}/asio/include")
endif()
find_path(MDNS_INCLUDE_DIR mdns.h PATH_SUFFIXES mdns)
if(NOT MDNS_INCLUDE_DIR)
    FetchContent_Declare(mdns ${lanremote_fetch_system} URL https://codeload.github.com/mjansson/mdns/tar.gz/refs/tags/1.4.3 SOURCE_SUBDIR unused)
    FetchContent_MakeAvailable(mdns)
    set(MDNS_INCLUDE_DIR "${mdns_SOURCE_DIR}")
endif()

add_library(lanremote_core STATIC
    src/core/protocol.cpp src/core/keycode_map.cpp
    src/core/privacy_watchdog.cpp
    src/core/session_host.cpp src/core/session_viewer.cpp
    src/core/ssh_tunnel_stream.cpp src/core/ssh_tunnel_host.cpp
    src/core/ssh_tunnel_client.cpp src/core/ssh_config_writer.cpp
    src/core/clipboard_sync.cpp src/core/file_transfer.cpp src/core/office_channels.cpp
    src/core/staging_store.cpp src/core/drag_drop_controller.cpp
    src/core/host_idle.cpp src/core/office_keys.cpp
    src/core/wayland_support.cpp src/core/wayland_portal_store.cpp
    src/net/wan_udp_mux.cpp src/net/signal_client.cpp src/net/nat_puncher.cpp src/net/quic_transport.cpp src/net/connection_arbiter.cpp
    src/net/wan_config.cpp src/net/wan_runtime.cpp src/net/saved_devices.cpp
    src/net/tls_context.cpp src/net/transport.cpp src/net/discovery.cpp src/net/trust_store.cpp src/net/network_utils.cpp
    src/codec/encoder.cpp src/codec/decoder.cpp)
target_include_directories(lanremote_core PUBLIC src)
target_include_directories(lanremote_core SYSTEM PUBLIC "${ASIO_INCLUDE_DIR}")
target_include_directories(lanremote_core SYSTEM PRIVATE "${MDNS_INCLUDE_DIR}")
target_compile_definitions(lanremote_core PUBLIC ASIO_STANDALONE PRIVATE LANREMOTE_VERSION="${PROJECT_VERSION}")
target_link_libraries(lanremote_core PUBLIC OpenSSL::SSL OpenSSL::Crypto Threads::Threads nlohmann_json::nlohmann_json
    PRIVATE PkgConfig::FFMPEG spdlog::spdlog PUBLIC lanremote_signal_protocol)
target_include_directories(lanremote_core SYSTEM PRIVATE "${LANREMOTE_PICOQUIC_INCLUDE}" "${LANREMOTE_PICOTLS_INCLUDE}")
target_link_libraries(lanremote_core PRIVATE picoquic-core picotls-core picotls-openssl)
if(APPLE)
    target_link_libraries(lanremote_core PRIVATE "-framework CoreVideo" "-framework CoreFoundation")
endif()
lanremote_add_privacy_recovery(lanremote_core)
lanremote_warnings(lanremote_core)

if(LANREMOTE_BUILD_GUI)
    if(APPLE)
        find_program(LANREMOTE_QT_BREW brew)
        if(LANREMOTE_QT_BREW)
            foreach(formula qt qtbase)
                execute_process(COMMAND "${LANREMOTE_QT_BREW}" --prefix "${formula}"
                    OUTPUT_VARIABLE qt_prefix OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
                if(EXISTS "${qt_prefix}/lib/cmake/Qt6/Qt6Config.cmake")
                    list(APPEND CMAKE_PREFIX_PATH "${qt_prefix}")
                endif()
            endforeach()
        endif()
    endif()
    find_package(Qt6 6.2 REQUIRED COMPONENTS Widgets OpenGLWidgets OpenGL)
    if(APPLE)
        get_filename_component(qt_prefix "${Qt6_DIR}/../../.." ABSOLUTE)
        set(lanremote_qt_plugins "${qt_prefix}/share/qt/plugins")
        if(EXISTS "${lanremote_qt_plugins}/platforms/libqcocoa.dylib")
            file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/qt.conf"
                CONTENT "[Paths]\nPlugins = @lanremote_qt_plugins@\n" @ONLY)
        endif()
    endif()
    set(CMAKE_AUTOMOC ON)
    add_library(lanremote_app STATIC
        src/ui/ui_theme.cpp src/ui/device_card.cpp
        src/ui/main_window.cpp src/ui/viewer_window.cpp src/ui/video_widget.cpp
        src/ui/clipboard_qt.cpp src/ui/file_transfer_ui.cpp src/ui/remote_files_dialog.cpp src/ui/outbound_drag_qt.cpp)
    if(APPLE)
        target_sources(lanremote_app PRIVATE src/ui/outbound_drag_macos.mm)
    endif()
    target_link_libraries(lanremote_app PUBLIC lanremote_core spdlog::spdlog Qt6::Widgets Qt6::OpenGLWidgets Qt6::OpenGL)
    target_compile_definitions(lanremote_app PRIVATE LANREMOTE_VERSION="${PROJECT_VERSION}")
    lanremote_add_platform(lanremote_app)
    lanremote_warnings(lanremote_app)
    set(CMAKE_AUTOMOC OFF)
endif()

add_executable(lanremote src/main.cpp)
if(LANREMOTE_BUILD_GUI)
    target_link_libraries(lanremote PRIVATE lanremote_app)
    target_compile_definitions(lanremote PRIVATE LANREMOTE_HAS_GUI=1)
endif()
target_compile_definitions(lanremote PRIVATE LANREMOTE_VERSION="${PROJECT_VERSION}")
target_link_libraries(lanremote PRIVATE lanremote_core spdlog::spdlog)
# Keep the T014 core transport in the shipped executable before the T015
# desktop entry points start referencing it.
set_property(TARGET lanremote PROPERTY LINK_LIBRARY_OVERRIDE_lanremote_core WHOLE_ARCHIVE)
lanremote_warnings(lanremote)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND LANREMOTE_BUILD_GUI)
    include(GNUInstallDirs)
    configure_file(packaging/linux/lanremote.desktop.in lanremote.desktop @ONLY)
    install(TARGETS lanremote RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
    install(FILES "${CMAKE_CURRENT_BINARY_DIR}/lanremote.desktop"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/applications")
    install(FILES packaging/assets/lanremote.svg
        DESTINATION "${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps")
endif()

if(LANREMOTE_BUILD_TESTS)
    enable_testing()
    find_package(GTest QUIET)
    if(NOT GTest_FOUND)
        FetchContent_Declare(googletest ${lanremote_fetch_system} URL https://codeload.github.com/google/googletest/tar.gz/refs/tags/v1.16.0)
        FetchContent_MakeAvailable(googletest)
    endif()
    add_executable(lanremote_tests tests/test_protocol.cpp tests/test_keycode_map.cpp
        tests/test_frame_queue.cpp tests/test_tls_loopback.cpp tests/test_codec_loopback.cpp
        tests/test_session_loopback.cpp tests/test_office_features.cpp
        tests/test_dnd_protocol.cpp tests/test_staging_store.cpp tests/test_dnd_controller.cpp
        tests/test_dnd_session_loopback.cpp
        tests/test_office_policy.cpp tests/test_file_transfer_reliability.cpp
        tests/test_wayland_support.cpp tests/test_wan_foundation.cpp
        tests/test_quic_session_loopback.cpp tests/test_wan_abr_and_reconnect.cpp
        tests/test_saved_devices.cpp tests/test_ssh_tunnel.cpp tests/test_privacy_mode.cpp)
    add_executable(lanremote_privacy_watchdog_fixture tests/privacy_watchdog_fixture.cpp)
    target_link_libraries(lanremote_privacy_watchdog_fixture PRIVATE lanremote_core)
    lanremote_warnings(lanremote_privacy_watchdog_fixture)
    add_dependencies(lanremote_tests lanremote_privacy_watchdog_fixture)
    target_compile_definitions(lanremote_tests PRIVATE
        LANREMOTE_TEST_WATCHDOG="$<TARGET_FILE:lanremote_privacy_watchdog_fixture>")
    target_link_libraries(lanremote_tests PRIVATE lanremote_core GTest::gtest_main)
    lanremote_warnings(lanremote_tests)
    include(GoogleTest)
    gtest_discover_tests(lanremote_tests TEST_FILTER "-SshTunnel.WanQuicTunnelTransfersBinaryAndSurvivesKeepalive"
        PROPERTIES TIMEOUT 20)
    gtest_discover_tests(lanremote_tests TEST_FILTER "SshTunnel.WanQuicTunnelTransfersBinaryAndSurvivesKeepalive"
        PROPERTIES TIMEOUT 30)

    if(LANREMOTE_BUILD_SIGNAL_SERVER)
        target_sources(lanremote_tests PRIVATE tests/test_signal_and_punch.cpp)
        target_link_libraries(lanremote_tests PRIVATE lanremote_signal_server)
        target_compile_definitions(lanremote_tests PRIVATE LANREMOTE_TEST_SIGNAL_SERVER)
        add_test(NAME PackagingSyntax.lanremote-signal.service COMMAND "${CMAKE_COMMAND}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/packaging/server/verify_signal_service.cmake")
    endif()

    find_program(LANREMOTE_BASH_EXECUTABLE bash REQUIRED)
    foreach(script macos/package_macos.sh linux/build_ubuntu.sh linux/package_deb.sh)
        get_filename_component(name "${script}" NAME_WE)
        add_test(NAME "PackagingSyntax.${name}" COMMAND "${LANREMOTE_BASH_EXECUTABLE}"
            -n "${CMAKE_CURRENT_SOURCE_DIR}/packaging/${script}")
    endforeach()
    add_test(NAME PackagingSyntax.update_lanremote COMMAND "${LANREMOTE_BASH_EXECUTABLE}"
        -n "${CMAKE_CURRENT_SOURCE_DIR}/scripts/update_lanremote.sh")
endif()
