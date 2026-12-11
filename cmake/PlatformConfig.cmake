if(APPLE)
    include(CheckCXXSourceCompiles)
    set(CMAKE_REQUIRED_FLAGS "-std=c++20")
    check_cxx_source_compiles("#include <thread>\n#include <stop_token>\nint main(){ std::jthread t([](std::stop_token){}); return 0; }"
        LANREMOTE_HAS_STD_JTHREAD)
    if(NOT LANREMOTE_HAS_STD_JTHREAD)
        set(CMAKE_REQUIRED_FLAGS "-std=c++20 -fexperimental-library")
        check_cxx_source_compiles("#include <thread>\n#include <stop_token>\nint main(){ std::jthread t([](std::stop_token){}); return 0; }"
            LANREMOTE_HAS_EXPERIMENTAL_JTHREAD)
        if(LANREMOTE_HAS_EXPERIMENTAL_JTHREAD)
            add_compile_options($<$<OR:$<COMPILE_LANGUAGE:CXX>,$<COMPILE_LANGUAGE:OBJCXX>>:-fexperimental-library>)
            add_link_options(-fexperimental-library)
        endif()
    endif()
    unset(CMAKE_REQUIRED_FLAGS)
endif()

if(APPLE AND NOT DEFINED OPENSSL_ROOT_DIR)
    find_program(LANREMOTE_BREW brew)
    if(LANREMOTE_BREW)
        execute_process(COMMAND "${LANREMOTE_BREW}" --prefix openssl@3
            RESULT_VARIABLE brew_result OUTPUT_VARIABLE brew_openssl
            OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
        if(brew_result EQUAL 0 AND EXISTS "${brew_openssl}/include/openssl/ssl.h")
            set(OPENSSL_ROOT_DIR "${brew_openssl}")
        endif()
    endif()
endif()

function(lanremote_warnings target)
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
endfunction()

if(APPLE AND LANREMOTE_BUILD_GUI)
    enable_language(OBJCXX)
endif()

function(lanremote_add_platform target)
    target_sources(${target} PRIVATE src/platform/factory.cpp)
    if(APPLE)
        set_target_properties(${target} PROPERTIES
            OBJCXX_STANDARD 20 OBJCXX_STANDARD_REQUIRED ON OBJCXX_EXTENSIONS OFF)
        target_sources(${target} PRIVATE
            src/ui/metal_video_surface_macos.mm
            src/platform/macos/capture_sck.mm
            src/platform/macos/privacy_macos.mm
            src/platform/macos/clipboard_macos.mm
            src/platform/macos/input_macos.mm
            src/platform/macos/dnd_macos.mm
            src/platform/macos/permission_macos.mm
            src/platform/macos/power_macos.mm)
        target_compile_options(${target} PRIVATE $<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>)
        foreach(framework Metal QuartzCore ScreenCaptureKit CoreFoundation CoreGraphics CoreAudio CoreMedia CoreVideo ApplicationServices AppKit Foundation IOKit UniformTypeIdentifiers)
            find_library(LANREMOTE_${framework}_FRAMEWORK ${framework} REQUIRED)
            target_link_libraries(${target} PRIVATE "${LANREMOTE_${framework}_FRAMEWORK}")
        endforeach()
    elseif(UNIX)
        pkg_check_modules(LANREMOTE_X11 REQUIRED IMPORTED_TARGET x11 xext xdamage xfixes xtst xrandr)
        target_sources(${target} PRIVATE
            src/platform/linux/capture_x11.cpp
            src/platform/linux/input_x11.cpp
            src/platform/linux/dnd_x11.cpp
            src/platform/linux/permission_linux.cpp)
        target_link_libraries(${target} PRIVATE PkgConfig::LANREMOTE_X11)
        if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND LANREMOTE_ENABLE_WAYLAND)
            pkg_check_modules(LANREMOTE_WAYLAND REQUIRED IMPORTED_TARGET libpipewire-0.3 dbus-1)
            target_sources(${target} PRIVATE
                src/platform/linux/wayland_portal.cpp
                src/platform/linux/capture_wayland.cpp
                src/platform/linux/input_wayland.cpp
                src/platform/linux/dnd_wayland.cpp)
            target_compile_definitions(${target} PRIVATE LANREMOTE_HAS_WAYLAND=1)
            target_link_libraries(${target} PRIVATE PkgConfig::LANREMOTE_WAYLAND)
            pkg_check_modules(LANREMOTE_DMABUF QUIET IMPORTED_TARGET libva libva-drm libdrm)
            if(LANREMOTE_DMABUF_FOUND)
                target_compile_definitions(${target} PRIVATE LANREMOTE_HAS_VAAPI_DMABUF=1)
                target_sources(${target} PRIVATE src/platform/linux/vaapi_dmabuf.cpp)
                target_link_libraries(${target} PRIVATE PkgConfig::LANREMOTE_DMABUF PkgConfig::FFMPEG)
            endif()
            pkg_check_modules(LANREMOTE_EIS QUIET IMPORTED_TARGET libei-1.0>=1.2)
            if(LANREMOTE_EIS_FOUND)
                target_compile_definitions(${target} PRIVATE LANREMOTE_HAS_EIS=1)
                target_link_libraries(${target} PRIVATE PkgConfig::LANREMOTE_EIS)
            endif()
        endif()
    else()
        message(FATAL_ERROR "LanRemote native backends require macOS or Linux/X11")
    endif()
endfunction()

function(lanremote_add_privacy_recovery target)
    if(APPLE)
        target_sources(${target} PRIVATE src/platform/macos/privacy_audio.cpp)
        target_link_libraries(${target} PRIVATE "-framework CoreAudio" "-framework CoreFoundation")
    elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        pkg_check_modules(LANREMOTE_PRIVACY_X11 QUIET IMPORTED_TARGET x11 xrandr)
        pkg_check_modules(LANREMOTE_DBUS QUIET IMPORTED_TARGET dbus-1)
        target_sources(${target} PRIVATE src/platform/linux/privacy_linux.cpp)
        if(LANREMOTE_PRIVACY_X11_FOUND)
            target_link_libraries(${target} PRIVATE PkgConfig::LANREMOTE_PRIVACY_X11)
            target_compile_definitions(${target} PRIVATE LANREMOTE_PRIVACY_HAS_XRANDR=1)
        endif()
        if(LANREMOTE_DBUS_FOUND)
            target_link_libraries(${target} PRIVATE PkgConfig::LANREMOTE_DBUS)
            target_compile_definitions(${target} PRIVATE LANREMOTE_HAS_DBUS=1)
        endif()
    endif()
endfunction()
