cmake_minimum_required(VERSION 3.10)
if (APPLE)
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -std=c++11 -Wformat -Wall -Wshadow -Weverything -Wno-c++98-compat -Wno-switch-enum -Wno-switch-default -Wno-c++98-compat-pedantic -Wno-padded -Wno-format-nonliteral -Wno-float-equal -Wno-reserved-id-macro -Wno-sign-conversion -Wno-global-constructors -Wno-exit-time-destructors -Wno-format-pedantic -Wno-old-style-cast -Wno-poison-system-directories")
else ()
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
endif ()
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS}")
set_source_files_properties(Client.cpp PROPERTIES COMPILE_FLAGS -Wno-unused-value)
set(OPENSSL_USE_STATIC_LIBS TRUE)
if (NOT OPENSSL_INCLUDE_DIR OR NOT OPENSSL_CRYPTO_LIBRARY)
    find_package(OpenSSL REQUIRED)
endif ()

# Static libcrypto (linux) typically requires transitive deps such as
# libjitterentropy and libzstd. Use pkg-config to resolve these so the
# resulting fiskc binary is portable across Ubuntu versions.
set(FISKC_OPENSSL_STATIC_EXTRA_LIBS "")
find_package(PkgConfig QUIET)
if (PkgConfig_FOUND)
    pkg_check_modules(PC_LIBCRYPTO QUIET libcrypto)
    if (PC_LIBCRYPTO_FOUND AND PC_LIBCRYPTO_STATIC_LIBRARIES)
        foreach (_lib IN LISTS PC_LIBCRYPTO_STATIC_LIBRARIES)
            if (NOT _lib STREQUAL "crypto")
                list(APPEND FISKC_OPENSSL_STATIC_EXTRA_LIBS ${_lib})
            endif ()
        endforeach ()
        message(STATUS "OpenSSL static extra libs: ${FISKC_OPENSSL_STATIC_EXTRA_LIBS}")
    endif ()
endif ()

if (NOT ZLIB_INCLUDE_DIR OR NOT ZLIB_LIBRARIES)
    find_package(ZLIB REQUIRED)
endif ()

add_custom_target(create-create-fisk-env ALL DEPENDS ${CMAKE_CURRENT_LIST_DIR}/create-fisk-env DEPENDS ${CMAKE_CURRENT_LIST_DIR}/create-create-fisk-env.cmake COMMENT "Generating create-fisk-env.c")
add_custom_command(OUTPUT ${CMAKE_BINARY_DIR}/src/client/create-fisk-env.c
                   DEPENDS ${CMAKE_CURRENT_LIST_DIR}/create-fisk-env
                   DEPENDS ${CMAKE_CURRENT_LIST_DIR}/create-create-fisk-env.cmake
                   COMMAND ${CMAKE_COMMAND} -DINPUT="${CMAKE_CURRENT_LIST_DIR}/create-fisk-env" -DOUTPUT="${CMAKE_BINARY_DIR}/src/client/create-fisk-env.c" -DVARIABLE=create_fisk_env -P ${CMAKE_CURRENT_LIST_DIR}/create-create-fisk-env.cmake)

add_custom_command(OUTPUT ${CMAKE_BINARY_DIR}/src/client/npm-version.c
                   DEPENDS ${CMAKE_CURRENT_LIST_DIR}/../../package.json
                   DEPENDS ${CMAKE_CURRENT_LIST_DIR}/create-npm-version.cmake
                   COMMAND ${CMAKE_COMMAND} -DOUTPUT="${CMAKE_BINARY_DIR}/src/client/npm-version.c" -P ${CMAKE_CURRENT_LIST_DIR}/create-npm-version.cmake)

message(STATUS "Found openssl includes ${OPENSSL_INCLUDE_DIR}")
include_directories(${OPENSSL_INCLUDE_DIR} ${ZLIB_INCLUDE_DIRS})
add_executable(fiskc
    ${CMAKE_BINARY_DIR}/src/client/create-fisk-env.c
    ${CMAKE_BINARY_DIR}/src/client/npm-version.c
    Client.cpp
    CompilerArgs.cpp
    Config.cpp
    DaemonSocket.cpp
    Log.cpp
    Preprocessed.cpp
    SchedulerResponse.cpp
    SchedulerWebSocket.cpp
    Select.cpp
    BuilderWebSocket.cpp
    Watchdog.cpp
    WebSocket.cpp
    main.cpp)
target_compile_features(fiskc PRIVATE cxx_std_17)

# Another directory to read fisk/client.conf from, after ~/.config and /etc/xdg.
# For package managers that keep configuration elsewhere (Homebrew: its etc).
set(FISK_SYSCONFDIR "" CACHE PATH "Extra directory to read fisk/client.conf from")
if (FISK_SYSCONFDIR)
    target_compile_definitions(fiskc PRIVATE FISK_SYSCONFDIR="${FISK_SYSCONFDIR}")
endif ()
target_link_libraries(fiskc nlohmann_json::nlohmann_json pthread wslay ${OPENSSL_CRYPTO_LIBRARY} ${FISKC_OPENSSL_STATIC_EXTRA_LIBS} LUrlParser tiny-process-library dl ${ZLIB_LIBRARIES})

# backtrace_symbols_fd() in the crash handler can only name symbols in the
# dynamic symbol table, which also survives the strip below. Leave out the
# static libcrypto and zlib so their copies can't interpose on the shared
# ones if something we load pulls those in.
if (NOT APPLE)
    set_target_properties(fiskc PROPERTIES ENABLE_EXPORTS ON)
    target_link_libraries(fiskc -Wl,--exclude-libs,libcrypto.a:libz.a)
endif ()

# Strip fiskc when building in Release / MinSizeRel
if (CMAKE_BUILD_TYPE STREQUAL "Release" OR CMAKE_BUILD_TYPE STREQUAL "MinSizeRel")
    if (APPLE)
        set(FISKC_STRIP_ARGS -x)
    else ()
        set(FISKC_STRIP_ARGS --strip-unneeded)
    endif ()
    add_custom_command(TARGET fiskc POST_BUILD
        COMMAND ${CMAKE_STRIP} ${FISKC_STRIP_ARGS} $<TARGET_FILE:fiskc>
        COMMENT "Stripping fiskc")
endif ()

add_custom_target(link_c++ ALL COMMAND ${CMAKE_COMMAND} -E create_symlink fiskc ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/c++)
add_custom_target(link_cc ALL COMMAND ${CMAKE_COMMAND} -E create_symlink fiskc ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/cc)
if (APPLE)
    add_custom_target(link_clang++ ALL COMMAND ${CMAKE_COMMAND} -E create_symlink fiskc ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/clang++)
    add_custom_target(link_clang ALL COMMAND ${CMAKE_COMMAND} -E create_symlink fiskc ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/clang)
else ()
    add_custom_target(link_g++ ALL COMMAND ${CMAKE_COMMAND} -E create_symlink fiskc ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/g++)
    add_custom_target(link_gcc ALL COMMAND ${CMAKE_COMMAND} -E create_symlink fiskc ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/gcc)
endif ()
