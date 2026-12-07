include(FetchContent)

function(lanremote_add_quic_dependencies)
    # Picoquic 1.1.54.0 and the Picotls revision it selects upstream.
    FetchContent_Declare(picoquic
        URL https://codeload.github.com/private-octopus/picoquic/tar.gz/b13fcc0d663391de80934c2388e6c3e44f885b12
        URL_HASH SHA256=8e65edc13cfb637f54c39419d90d1170cd1d35569ef08351a9938edb183145c0
        SOURCE_SUBDIR unused)
    FetchContent_Declare(picotls
        URL https://codeload.github.com/h2o/picotls/tar.gz/e446233b4100ebcdec60901c05bfb7f4cd369c5d
        URL_HASH SHA256=e59194fb970484377ac5c7e39522bbb4103b1e0721d6c409d7b45bb34f8a6f49
        SOURCE_SUBDIR unused)
    FetchContent_MakeAvailable(picoquic picotls)

    # Build only the Picotls libraries consumed by Picoquic. Its test-only
    # picotest submodule and compression/back-end plugins are unnecessary.
    set(ptls "${picotls_SOURCE_DIR}")
    add_library(picotls-core STATIC "${ptls}/lib/hpke.c" "${ptls}/lib/picotls.c" "${ptls}/lib/pembase64.c")
    add_library(picotls-openssl STATIC "${ptls}/lib/openssl.c")
    set(ptls_mini
        deps/micro-ecc/uECC.c
        deps/cifra/src/aes.c
        deps/cifra/src/blockwise.c
        deps/cifra/src/chacha20.c
        deps/cifra/src/chash.c
        deps/cifra/src/curve25519.c
        deps/cifra/src/drbg.c
        deps/cifra/src/hmac.c
        deps/cifra/src/gcm.c
        deps/cifra/src/gf128.c
        deps/cifra/src/modes.c
        deps/cifra/src/poly1305.c
        deps/cifra/src/sha256.c
        deps/cifra/src/sha512.c
        lib/cifra.c
        lib/cifra/x25519.c
        lib/cifra/chacha20.c
        lib/cifra/aes128.c
        lib/cifra/aes256.c
        lib/cifra/random.c
        lib/minicrypto-pem.c
        lib/uecc.c
        lib/asn1.c
        lib/ffx.c)
    list(TRANSFORM ptls_mini PREPEND "${ptls}/")
    add_library(picotls-minicrypto STATIC ${ptls_mini})
    foreach(t picotls-core picotls-openssl picotls-minicrypto)
        target_compile_features(${t} PRIVATE c_std_99)
        target_include_directories(${t} SYSTEM PRIVATE "${ptls}/include")
    endforeach()
    target_include_directories(picotls-minicrypto SYSTEM PRIVATE
        "${ptls}/deps/cifra/src/ext" "${ptls}/deps/cifra/src" "${ptls}/deps/micro-ecc")
    target_link_libraries(picotls-openssl PRIVATE picotls-core OpenSSL::Crypto ${CMAKE_DL_LIBS})
    target_link_libraries(picotls-minicrypto PRIVATE picotls-core)

    set(BUILD_SHARED_LIBS OFF)
    set(BUILD_TESTING OFF)
    set(picoquic_BUILD_TESTS OFF)
    set(BUILD_PICO_SIM OFF)
    set(BUILD_DEMO OFF)
    set(BUILD_HTTP OFF)
    set(BUILD_PQBENCH OFF)
    set(BUILD_LOGLIB OFF)
    set(BUILD_LOGREADER OFF)
    set(WITH_AEGIS OFF)
    set(WITH_OPENSSL ON)
    set(PICOQUIC_FETCH_PTLS ON)
    set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
    add_subdirectory("${picoquic_SOURCE_DIR}" "${picoquic_BINARY_DIR}" EXCLUDE_FROM_ALL)

    get_target_property(kind picoquic-core TYPE)
    if(NOT kind STREQUAL "STATIC_LIBRARY")
        message(FATAL_ERROR "Picoquic must be built as a static library")
    endif()
    # The only consumer includes these headers explicitly as SYSTEM PRIVATE.
    set_property(TARGET picoquic-core PROPERTY INTERFACE_INCLUDE_DIRECTORIES "")
    set(LANREMOTE_PICOQUIC_INCLUDE "${picoquic_SOURCE_DIR}/picoquic" PARENT_SCOPE)
    set(LANREMOTE_PICOTLS_INCLUDE "${ptls}/include" PARENT_SCOPE)
endfunction()

lanremote_add_quic_dependencies()
