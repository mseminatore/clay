cmake_minimum_required(VERSION 3.10)
project(clay C)

# compile_commands.json for clangd / editor tooling
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(CMAKE_C_STANDARD 99)

# Optimized by default (with debug info): an unset build type means no -O at
# all, and the VM runs 3-4x slower. Multi-config generators (Visual Studio,
# Xcode) pick the configuration at build time instead.
get_property(CLAY_MULTI_CONFIG GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
if(NOT CLAY_MULTI_CONFIG AND NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING
        "Build type: Debug, Release, RelWithDebInfo or MinSizeRel" FORCE)
endif()

# Thread-safety option (off by default — zero overhead when disabled)
option(CLAY_THREAD_SAFE "Enable thread-safe refcounting and TLS for multi-threaded use" OFF)

# Suppress MSVC deprecation warnings
if(MSVC)
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
endif()

if(CLAY_THREAD_SAFE)
    add_compile_definitions(CLAY_THREAD_SAFE)
    if(NOT WIN32)
        find_package(Threads REQUIRED)
    endif()
endif()

# Suppress typedef redefinition warning (generated VM code uses C11 pattern)
if(CMAKE_C_COMPILER_ID MATCHES "Clang|AppleClang")
    add_compile_options(-Wno-typedef-redefinition)
endif()

# Crossline for cross-platform REPL line editing
add_library(crossline STATIC deps/crossline/crossline.c)
target_include_directories(crossline PUBLIC deps/crossline)
if(MSVC)
    target_compile_definitions(crossline PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()

# cJSON for DAP debug adapter protocol
add_library(cjson STATIC deps/cjson/cJSON.c)
target_include_directories(cjson PUBLIC deps/cjson)
if(MSVC)
    target_compile_definitions(cjson PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()

# Link math library on Unix (via clay_runtime, which needs it)
if(UNIX)
    # Optional OpenSSL for HTTPS support
    find_package(OpenSSL QUIET)
    if(OPENSSL_FOUND)
        message(STATUS "OpenSSL found — HTTPS enabled on Unix")
    else()
        message(STATUS "OpenSSL not found — HTTPS disabled on Unix (HTTP only)")
    endif()
endif()

# Build hash library directly (avoid its CMakeLists which has subdirectory conflicts),
# through clay_hash.c: hash.c with Clay's settings (src/runtime/clay_hash_config.h)
add_library(ht STATIC src/runtime/clay_hash.c)
target_include_directories(ht PUBLIC deps/hash)
# The runtime frees slot keys/values itself and then frees non-empty tables on
# purpose, so hash's debug-build "freed with N entries" warning (on by default
# when _DEBUG is defined, i.e. MSVC Debug) is a false positive here.
target_compile_definitions(ht PRIVATE HT_WARN_FREE_NONEMPTY=0)
if(UNIX)
    target_compile_definitions(ht PRIVATE _POSIX_C_SOURCE=200809L)
endif()
if(CLAY_THREAD_SAFE)
    target_compile_definitions(ht PRIVATE HT_THREAD_SAFE)
endif()

# Build testy library directly
add_library(testy STATIC deps/testy/test_main.c)
target_include_directories(testy PUBLIC deps/testy)

# Runtime library
set(RUNTIME_SOURCES
    src/runtime/object.c
    src/runtime/vm_bridge.c
    src/runtime/memory.c
    src/runtime/dispatch.c
    src/runtime/tagged.c
    src/runtime/string.c
    src/runtime/number.c
    src/runtime/block.c
    src/runtime/array.c
    src/runtime/error.c
    src/runtime/clay_dict.c
    src/runtime/range.c
    src/runtime/math.c
    src/runtime/file.c
    src/runtime/ffi.c
    src/runtime/date.c
    src/runtime/http.c
    src/runtime/regex.c
    src/runtime/crypto.c
    src/runtime/process.c
    src/runtime/db.c
    src/runtime/socket.c
    src/runtime/bootstrap.c
    src/runtime/intern.c
    src/runtime/graphics.c
    src/runtime/vec3.c
    src/runtime/thread.c
    src/runtime/sync.c
    src/runtime/plugin.c
    src/runtime/fiber.c
)

# SQLite amalgamation
add_library(sqlite3 STATIC deps/sqlite/sqlite3.c)
target_include_directories(sqlite3 PUBLIC deps/sqlite)
if(MSVC)
    target_compile_definitions(sqlite3 PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()

# Optional SDL2 for Graphics prototype
find_package(SDL2 CONFIG QUIET)
if(SDL2_FOUND)
    message(STATUS "SDL2 found — Graphics prototype enabled")
else()
    message(STATUS "SDL2 not found — Graphics prototype disabled (install via vcpkg)")
endif()

# Fiber context switching (assembly on Unix) is part of the runtime so natively
# compiled programs (`clay --compile`) get it too
if(NOT WIN32)
    enable_language(ASM)
    list(APPEND RUNTIME_SOURCES
        src/runtime/fiber_ctx.c
        src/runtime/fiber_amd64.S
        src/runtime/fiber_arm64.S
    )
endif()

add_library(clay_runtime STATIC ${RUNTIME_SOURCES})
target_include_directories(clay_runtime PUBLIC src/runtime deps/sqlite src/vm/generated)
# The VM bridge (vm_bridge.c) runs bytecode in the VM; Console readLine edits
# lines with crossline
target_link_libraries(clay_runtime PUBLIC ht sqlite3 clayvm crossline)

if(SDL2_FOUND)
    target_compile_definitions(clay_runtime PRIVATE CLAY_HAS_SDL2)
    target_link_libraries(clay_runtime PUBLIC
        $<TARGET_NAME_IF_EXISTS:SDL2::SDL2main>
        $<IF:$<TARGET_EXISTS:SDL2::SDL2>,SDL2::SDL2,SDL2::SDL2-static>
    )
endif()
if(WIN32)
    target_link_libraries(clay_runtime PUBLIC winhttp ws2_32 bcrypt)
endif()
if(UNIX)
    target_compile_definitions(clay_runtime PRIVATE _POSIX_C_SOURCE=200809L)
    target_link_libraries(clay_runtime PUBLIC m dl)
    if(CLAY_THREAD_SAFE)
        target_link_libraries(clay_runtime PUBLIC Threads::Threads)
    endif()
    if(OPENSSL_FOUND)
        target_compile_definitions(clay_runtime PRIVATE CLAY_HAS_SSL)
        target_include_directories(clay_runtime PRIVATE ${OPENSSL_INCLUDE_DIR})
        target_link_libraries(clay_runtime PUBLIC OpenSSL::SSL OpenSSL::Crypto)
        if(APPLE)
            # http.c reads the trusted roots from the Keychain
            target_link_libraries(clay_runtime PUBLIC "-framework Security" "-framework CoreFoundation")
        endif()
    endif()
endif()

# VM library (generated by vmgen from src/vm/clay.yaml — see cmake/regen_vm.cmake)
# Regenerate after editing clay.yaml:  cmake --build build --target regen_vm
add_custom_target(regen_vm
    COMMAND ${CMAKE_COMMAND} -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/regen_vm.cmake
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    COMMENT "Regenerating src/vm/generated from src/vm/clay.yaml"
    VERBATIM)

set(VM_SOURCES
    src/vm/generated/vm.c
    src/vm/generated/native.c
    src/vm/generated/assembler.c
    src/vm/generated/disasm.c
    src/vm/generated/strings.c
    src/vm/generated/bytecode.c
    src/vm/generated/verify.c
    src/vm/generated/optimizer.c
)

add_library(clayvm STATIC ${VM_SOURCES})
target_include_directories(clayvm PUBLIC src/vm/generated)
if(UNIX)
    target_compile_definitions(clayvm PRIVATE _POSIX_C_SOURCE=200809L)
endif()

# Compiler library (for testing — everything except main.c)
set(COMPILER_LIB_SOURCES
    src/compiler/lexer.c
    src/compiler/parser.c
    src/compiler/ast.c
    src/compiler/codegen.c
    src/compiler/bc_compiler.c
    src/compiler/bricks.c
    src/compiler/semver.c
    src/compiler/check.c
    src/compiler/native_bricks.c
    src/compiler/dap.c
    src/compiler/profile.c
)

add_library(clay_compiler_lib STATIC ${COMPILER_LIB_SOURCES})
target_include_directories(clay_compiler_lib PUBLIC src/compiler src/vm/generated src/runtime deps/cjson)
target_compile_definitions(clay_compiler_lib PRIVATE _CRT_SECURE_NO_WARNINGS)
if(UNIX)
    target_compile_definitions(clay_compiler_lib PRIVATE _POSIX_C_SOURCE=200809L)
endif()
target_link_libraries(clay_compiler_lib clayvm clay_runtime cjson)
if(NOT WIN32)
    find_package(Threads REQUIRED)      # profile.c's timer
    target_link_libraries(clay_compiler_lib Threads::Threads)
endif()

# Compiler binary
add_executable(clay_compiler
    src/compiler/main.c
)
target_include_directories(clay_compiler PRIVATE src/compiler src/vm/generated src/runtime deps/crossline deps/cjson)
target_compile_definitions(clay_compiler PRIVATE _CRT_SECURE_NO_WARNINGS)
target_link_libraries(clay_compiler clay_compiler_lib)
if(UNIX)
    target_compile_definitions(clay_compiler PRIVATE _POSIX_C_SOURCE=200809L)
endif()
set_target_properties(clay_compiler PROPERTIES OUTPUT_NAME clay)

# --- Link-time optimization for the clay binary ---
# LTO makes the VM ~14% faster (calls between runtime files get inlined).
# Native programs (clay --compile) link the runtime libraries above with the
# system C compiler, which can't always read LTO objects, so clay links
# LTO-built copies of them instead and the originals stay plain.
option(CLAY_LTO "Build the clay binary with link-time optimization (not in Debug builds)" ON)
if(CLAY_LTO AND (CLAY_MULTI_CONFIG OR NOT CMAKE_BUILD_TYPE STREQUAL "Debug"))
    include(CheckIPOSupported)
    check_ipo_supported(RESULT CLAY_IPO_SUPPORTED OUTPUT CLAY_IPO_ERROR LANGUAGES C)
    if(NOT CLAY_IPO_SUPPORTED)
        message(STATUS "LTO not supported by this compiler — clay built without it")
    endif()
endif()
if(CLAY_IPO_SUPPORTED)
    message(STATUS "LTO enabled for the clay binary")
    set(CLAY_LTO_TARGETS ht clayvm clay_runtime clay_compiler_lib)
    # <target>_lto: same sources and settings as <target>, linking the other
    # copies, built with LTO (except a multi-config generator's Debug)
    foreach(lib ${CLAY_LTO_TARGETS})
        get_target_property(srcs ${lib} SOURCES)
        add_library(${lib}_lto STATIC EXCLUDE_FROM_ALL ${srcs})
        foreach(prop INCLUDE_DIRECTORIES COMPILE_DEFINITIONS COMPILE_OPTIONS
                     INTERFACE_INCLUDE_DIRECTORIES INTERFACE_COMPILE_DEFINITIONS)
            get_target_property(val ${lib} ${prop})
            if(val)
                set_property(TARGET ${lib}_lto PROPERTY ${prop} "${val}")
            endif()
        endforeach()
        foreach(prop LINK_LIBRARIES INTERFACE_LINK_LIBRARIES)
            get_target_property(val ${lib} ${prop})
            if(val)
                set(mapped "")
                foreach(dep ${val})
                    list(FIND CLAY_LTO_TARGETS "${dep}" idx)
                    if(idx GREATER -1)
                        list(APPEND mapped "${dep}_lto")
                    else()
                        list(APPEND mapped "${dep}")
                    endif()
                endforeach()
                set_property(TARGET ${lib}_lto PROPERTY ${prop} "${mapped}")
            endif()
        endforeach()
        set_target_properties(${lib}_lto PROPERTIES
            INTERPROCEDURAL_OPTIMIZATION ON INTERPROCEDURAL_OPTIMIZATION_DEBUG OFF)
    endforeach()
    set_property(TARGET clay_compiler PROPERTY LINK_LIBRARIES clay_compiler_lib_lto)
    set_target_properties(clay_compiler PROPERTIES
        INTERPROCEDURAL_OPTIMIZATION ON INTERPROCEDURAL_OPTIMIZATION_DEBUG OFF)
endif()

# --- Native compile configuration (clay --compile) ---
# Written next to the clay binary: how to compile generated C and link it
# against the prebuilt runtime, with the same options/features as this build.
set(CLAY_NATIVE_DEFS "")
if(CLAY_THREAD_SAFE)
    set(CLAY_NATIVE_DEFS "-DCLAY_THREAD_SAFE")
endif()
set(CLAY_NATIVE_LIBS
    "\"$<TARGET_FILE:clay_runtime>\" \"$<TARGET_FILE:clayvm>\" \"$<TARGET_FILE:crossline>\" \"$<TARGET_FILE:ht>\" \"$<TARGET_FILE:sqlite3>\"")
if(SDL2_FOUND)
    string(APPEND CLAY_NATIVE_LIBS
        " \"$<TARGET_LINKER_FILE:$<IF:$<TARGET_EXISTS:SDL2::SDL2>,SDL2::SDL2,SDL2::SDL2-static>>\"")
endif()
if(MSVC)
    set(CLAY_NATIVE_KIND "msvc")
    # Match the C runtime the libraries were built with (CMake's default:
    # dynamic, debug in Debug) — mixing /MT and /MDd fails to link
    if(CMAKE_MSVC_RUNTIME_LIBRARY MATCHES "DLL$" OR NOT CMAKE_MSVC_RUNTIME_LIBRARY)
        set(CLAY_NATIVE_CRT "$<IF:$<CONFIG:Debug>,/MDd,/MD>")
    else()
        set(CLAY_NATIVE_CRT "$<IF:$<CONFIG:Debug>,/MTd,/MT>")
    endif()
    set(CLAY_NATIVE_CFLAGS "/nologo /O2 ${CLAY_NATIVE_CRT} ${CMAKE_C_FLAGS} /D_CRT_SECURE_NO_WARNINGS ${CLAY_NATIVE_DEFS} /I\"${CMAKE_CURRENT_SOURCE_DIR}/src/runtime\" /I\"${CMAKE_CURRENT_SOURCE_DIR}/deps/hash\"")
    # user32: crossline (Console readLine) reads key states
    string(APPEND CLAY_NATIVE_LIBS " winhttp.lib ws2_32.lib user32.lib bcrypt.lib")
else()
    set(CLAY_NATIVE_KIND "cc")
    set(CLAY_NATIVE_CFLAGS "-std=c99 -O2 ${CMAKE_C_FLAGS} ${CLAY_NATIVE_DEFS} -I\"${CMAKE_CURRENT_SOURCE_DIR}/src/runtime\" -I\"${CMAKE_CURRENT_SOURCE_DIR}/deps/hash\"")
    if(APPLE)
        # The raw toolchain compiler needs the SDK passed explicitly
        set(CLAY_NATIVE_SYSROOT "${CMAKE_OSX_SYSROOT}")
        if(NOT CLAY_NATIVE_SYSROOT)
            execute_process(COMMAND xcrun --show-sdk-path
                OUTPUT_VARIABLE CLAY_NATIVE_SYSROOT OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
        endif()
        if(CLAY_NATIVE_SYSROOT)
            string(APPEND CLAY_NATIVE_CFLAGS " -isysroot \"${CLAY_NATIVE_SYSROOT}\"")
        endif()
    endif()
    if(OPENSSL_FOUND)
        string(APPEND CLAY_NATIVE_LIBS " \"$<TARGET_LINKER_FILE:OpenSSL::SSL>\" \"$<TARGET_LINKER_FILE:OpenSSL::Crypto>\"")
        if(APPLE)
            string(APPEND CLAY_NATIVE_LIBS " -framework Security -framework CoreFoundation")
        endif()
    endif()
    string(APPEND CLAY_NATIVE_LIBS " -lm -ldl")
    if(CLAY_THREAD_SAFE OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
        string(APPEND CLAY_NATIVE_LIBS " -lpthread")
    endif()
endif()
file(GENERATE OUTPUT "$<TARGET_FILE_DIR:clay_compiler>/clay-native.cfg" CONTENT
"# Generated by CMake — used by `clay --compile` to build native binaries
kind=${CLAY_NATIVE_KIND}
cc=${CMAKE_C_COMPILER}
cflags=${CLAY_NATIVE_CFLAGS}
libs=${CLAY_NATIVE_LIBS}
")

# Copy SDL2 DLL to output directory (Windows only)
if(WIN32 AND SDL2_FOUND AND TARGET SDL2::SDL2)
    add_custom_command(TARGET clay_compiler POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            $<TARGET_FILE:SDL2::SDL2>
            $<TARGET_FILE_DIR:clay_compiler>
        COMMENT "Copying SDL2 DLL")
endif()

# --- Install / package (cmake --install build --prefix <dir>; cpack) ---
# Layout: bin/clay and lib/clay/{stdlib,web}, which clay finds next to its
# executable (resolve_lib_dir in main.c). The paths are fixed rather than
# GNUInstallDirs' so a lib64 platform can't break that lookup.
# lib/clay/native/ holds what `clay --compile` and native bricks build
# against: the runtime headers, the prebuilt static libraries and a
# clay-native.cfg whose paths are relative to it (${CLAY_NATIVE}, filled in by
# load_native_cfg in main.c). The C compiler is the user's own (cc, or MSVC).
install(TARGETS clay_compiler RUNTIME DESTINATION bin)
if(WIN32 AND SDL2_FOUND AND TARGET SDL2::SDL2)
    install(FILES $<TARGET_FILE:SDL2::SDL2> DESTINATION bin)
endif()
foreach(brick stdlib web)
    install(DIRECTORY lib/${brick} DESTINATION lib/clay
            PATTERN ".git" EXCLUDE
            PATTERN ".github" EXCLUDE
            PATTERN ".gitignore" EXCLUDE
            PATTERN "bricks" EXCLUDE)
endforeach()
install(FILES LICENSE README.md THIRD_PARTY_NOTICES.md DESTINATION share/doc/clay)

set(CLAY_NATIVE_DEST lib/clay/native)
file(GLOB CLAY_RUNTIME_HEADERS src/runtime/*.h)
install(FILES ${CLAY_RUNTIME_HEADERS} deps/hash/hash.h DESTINATION ${CLAY_NATIVE_DEST}/include)
install(TARGETS clay_runtime clayvm crossline ht sqlite3 ARCHIVE DESTINATION ${CLAY_NATIVE_DEST})
set(CLAY_INSTALL_LIBS "")
foreach(lib clay_runtime clayvm crossline ht sqlite3)
    string(APPEND CLAY_INSTALL_LIBS " \"\${CLAY_NATIVE}/$<TARGET_FILE_NAME:${lib}>\"")
endforeach()
if(SDL2_FOUND)    # not in release builds; a local install links this machine's SDL2
    string(APPEND CLAY_INSTALL_LIBS
        " \"$<TARGET_LINKER_FILE:$<IF:$<TARGET_EXISTS:SDL2::SDL2>,SDL2::SDL2,SDL2::SDL2-static>>\"")
endif()
if(MSVC)
    set(CLAY_INSTALL_CC cl)
    set(CLAY_INSTALL_CFLAGS "/nologo /O2 ${CLAY_NATIVE_CRT} ${CMAKE_C_FLAGS} /D_CRT_SECURE_NO_WARNINGS ${CLAY_NATIVE_DEFS} /I\"\${CLAY_NATIVE}/include\"")
    string(APPEND CLAY_INSTALL_LIBS " winhttp.lib ws2_32.lib user32.lib bcrypt.lib")
else()
    set(CLAY_INSTALL_CC cc)
    # CMAKE_C_FLAGS as in the build-tree cfg: the libraries were built with
    # them (e.g. -fsanitize=address), so programs linking them need them too
    set(CLAY_INSTALL_CFLAGS "-std=c99 -O2 ${CMAKE_C_FLAGS} ${CLAY_NATIVE_DEFS} -I\"\${CLAY_NATIVE}/include\"")
    if(OPENSSL_FOUND)
        if(OPENSSL_SSL_LIBRARY MATCHES "\\.a$")
            # static OpenSSL (macOS releases): ship it so programs link it too
            # (the real files: Homebrew's lib/libssl.a is a symlink, which
            #  install(FILES) would copy as a link that dangles in the archive)
            get_filename_component(ssl_name "${OPENSSL_SSL_LIBRARY}" NAME)
            get_filename_component(crypto_name "${OPENSSL_CRYPTO_LIBRARY}" NAME)
            get_filename_component(ssl_real "${OPENSSL_SSL_LIBRARY}" REALPATH)
            get_filename_component(crypto_real "${OPENSSL_CRYPTO_LIBRARY}" REALPATH)
            install(FILES "${ssl_real}" DESTINATION ${CLAY_NATIVE_DEST} RENAME ${ssl_name})
            install(FILES "${crypto_real}" DESTINATION ${CLAY_NATIVE_DEST} RENAME ${crypto_name})
            # clay itself links it in too: its license goes with the binaries
            # (found from the real location: Homebrew's shared lib/ and include/
            #  sit next to Homebrew's own LICENSE.txt)
            get_filename_component(ssl_root "${ssl_real}" DIRECTORY)
            get_filename_component(ssl_root "${ssl_root}" DIRECTORY)
            if(EXISTS "${ssl_root}/LICENSE.txt")
                install(FILES "${ssl_root}/LICENSE.txt" DESTINATION share/doc/clay RENAME OPENSSL-LICENSE.txt)
            endif()
            string(APPEND CLAY_INSTALL_LIBS " \"\${CLAY_NATIVE}/${ssl_name}\" \"\${CLAY_NATIVE}/${crypto_name}\"")
        elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
            # the distro's runtime library by soname: no OpenSSL dev package needed
            string(REGEX MATCH "^[0-9]+" ssl_major "${OPENSSL_VERSION}")
            string(APPEND CLAY_INSTALL_LIBS " -l:libssl.so.${ssl_major} -l:libcrypto.so.${ssl_major}")
        else()
            string(APPEND CLAY_INSTALL_LIBS " \"$<TARGET_LINKER_FILE:OpenSSL::SSL>\" \"$<TARGET_LINKER_FILE:OpenSSL::Crypto>\"")
        endif()
        if(APPLE)
            string(APPEND CLAY_INSTALL_LIBS " -framework Security -framework CoreFoundation")
        endif()
    endif()
    string(APPEND CLAY_INSTALL_LIBS " -lm -ldl")
    if(CLAY_THREAD_SAFE OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
        string(APPEND CLAY_INSTALL_LIBS " -lpthread")
    endif()
endif()
string(STRIP "${CLAY_INSTALL_LIBS}" CLAY_INSTALL_LIBS)
file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/install/$<CONFIG>/clay-native.cfg" CONTENT
"# Generated by CMake for an installed clay; \${CLAY_NATIVE} is this directory
kind=${CLAY_NATIVE_KIND}
cc=${CLAY_INSTALL_CC}
cflags=${CLAY_INSTALL_CFLAGS}
libs=${CLAY_INSTALL_LIBS}
")
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/install/$<CONFIG>/clay-native.cfg" DESTINATION ${CLAY_NATIVE_DEST})

file(STRINGS src/runtime/version.h CLAY_VERSION_LINE REGEX "#define CLAY_VERSION ")
string(REGEX REPLACE ".*\"(.*)\".*" "\\1" CLAY_VERSION_STR "${CLAY_VERSION_LINE}")
if(APPLE)
    set(CLAY_PKG_OS macos)
elseif(WIN32)
    set(CLAY_PKG_OS windows)
else()
    string(TOLOWER "${CMAKE_SYSTEM_NAME}" CLAY_PKG_OS)
endif()
string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" CLAY_PKG_ARCH)
if(CLAY_PKG_ARCH MATCHES "^(amd64|x64)$")
    set(CLAY_PKG_ARCH x86_64)
elseif(CLAY_PKG_ARCH STREQUAL "aarch64")
    set(CLAY_PKG_ARCH arm64)
endif()
set(CPACK_PACKAGE_NAME clay)
set(CPACK_PACKAGE_VERSION "${CLAY_VERSION_STR}")
set(CPACK_PACKAGE_FILE_NAME "clay-${CLAY_VERSION_STR}-${CLAY_PKG_OS}-${CLAY_PKG_ARCH}")
set(CPACK_RESOURCE_FILE_LICENSE "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE")
if(WIN32)
    set(CPACK_GENERATOR ZIP)
else()
    set(CPACK_GENERATOR TGZ)
endif()
include(CPack)

# Test runner
add_executable(test_runner test/test_runtime.c test/test_lexer.c test/test_parser.c)
target_link_libraries(test_runner clay_compiler_lib testy)
# Increase stack size — vm_eval allocates ~400KB per call (BcCompiler + VM stack)
if(MSVC)
    target_link_options(test_runner PRIVATE /STACK:4194304)
else()
    if(APPLE)
        target_link_options(test_runner PRIVATE -Wl,-stack_size,0x400000)
    else()
        target_link_options(test_runner PRIVATE -Wl,-z,stacksize=4194304)
    endif()
endif()

# Copy SDL2 DLL for test runner
if(WIN32 AND SDL2_FOUND AND TARGET SDL2::SDL2)
    add_custom_command(TARGET test_runner POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            $<TARGET_FILE:SDL2::SDL2>
            $<TARGET_FILE_DIR:test_runner>
        COMMENT "Copying SDL2 DLL for tests")
endif()

enable_testing()
add_test(NAME clay_tests COMMAND test_runner)

# Clay language integration tests (run via bytecode VM)
add_test(NAME clay_test_numbers  COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_numbers.clay)
add_test(NAME clay_test_bitops  COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_bitops.clay)
add_test(NAME clay_test_floats  COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_floats.clay)
add_test(NAME clay_test_strings  COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_strings.clay)
add_test(NAME clay_test_arrays   COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_arrays.clay)
add_test(NAME clay_test_blocks   COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_blocks.clay)
add_test(NAME clay_test_objects  COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_objects.clay)
add_test(NAME clay_test_control  COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_control.clay)
add_test(NAME clay_test_errors   COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_errors.clay)
add_test(NAME clay_test_super   COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_super.clay)
add_test(NAME clay_test_clone_syntax COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_clone_syntax.clay)
add_test(NAME clay_test_assign_return COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_assign_return.clay)
add_test(NAME clay_test_reflection COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_reflection.clay)
add_test(NAME clay_test_array_utils COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_array_utils.clay)
add_test(NAME clay_test_monorepo_import COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/mock_monorepo/test_monorepo.clay)
set_tests_properties(clay_test_monorepo_import PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/test/mock_monorepo)
add_test(NAME clay_test_memory COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_memory.clay)
add_test(NAME clay_test_file_ops COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_file_ops.clay)
add_test(NAME clay_test_system COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_system.clay)
add_test(NAME clay_test_date COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_date.clay)
add_test(NAME clay_test_http COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_http.clay)
add_test(NAME clay_test_regex COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_regex.clay)
add_test(NAME clay_test_crypto COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_crypto.clay)
add_test(NAME clay_test_toml COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_toml.clay)
add_test(NAME clay_test_semver_diff COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_semver_diff.clay)
add_test(NAME clay_test_slot_globals COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_slot_globals.clay)
add_test(NAME clay_test_dict_order COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_dict_order.clay)
add_test(NAME clay_test_console_capture COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_console_capture.clay)
add_test(NAME clay_test_fs COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_fs.clay)
add_test(NAME clay_test_process COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_process.clay)
add_test(NAME clay_test_fiber COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_fiber.clay)
add_test(NAME clay_test_interp_nested COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_interp_nested.clay)
add_test(NAME clay_test_inline_if_chain COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_inline_if_chain.clay)
add_test(NAME clay_test_stdlib_test COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_stdlib_test.clay)
add_test(NAME clay_test_new_methods COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_new_methods.clay)
add_test(NAME clay_test_trailing_blocks COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_trailing_blocks.clay)
add_test(NAME clay_test_return COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_return.clay)
add_test(NAME clay_test_string_nul COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_string_nul.clay)
add_test(NAME clay_test_init_globals COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_init_globals.clay)
add_test(NAME clay_test_c_names COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_c_names.clay)
add_test(NAME clay_test_call_syntax COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_call_syntax.clay)
add_test(NAME clay_test_slot_shadowing COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_slot_shadowing.clay)
add_test(NAME clay_test_scoping COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_scoping.clay)
add_test(NAME clay_test_break_continue COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_break_continue.clay)
add_test(NAME clay_test_dict_literal COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_dict_literal.clay)
add_test(NAME clay_test_null_coalesce COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_null_coalesce.clay)
add_test(NAME clay_test_default_params COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_default_params.clay)
add_test(NAME clay_test_slot_assign COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_slot_assign.clay)
add_test(NAME clay_test_refcount COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_refcount.clay)
# Short soak run (tools/soak.clay): live objects and resident memory must stay
# steady while objects, strings, arrays, closures and dicts churn, VM and
# native. Under ASan freed memory sits in quarantine instead of being reused,
# so there only the live object counts are checked.
if(CMAKE_C_FLAGS MATCHES "fsanitize=address")
    set(CLAY_SOAK_MODE leaks)
else()
    set(CLAY_SOAK_MODE check)
endif()
add_test(NAME clay_test_soak COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/tools/soak.clay 20 5000 ${CLAY_SOAK_MODE})
add_test(NAME clay_native_soak
         COMMAND ${CMAKE_COMMAND}
             -DCLAY=$<TARGET_FILE:clay_compiler>
             -DSRC=${CMAKE_CURRENT_SOURCE_DIR}/tools/soak.clay
             -DOUT=${CMAKE_CURRENT_BINARY_DIR}/native_tests/soak${CMAKE_EXECUTABLE_SUFFIX}
             "-DARGS=20 5000 ${CLAY_SOAK_MODE}"
             -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/native_test.cmake)
set_tests_properties(clay_native_soak PROPERTIES LABELS "native")
# Threads: real ones in a -DCLAY_THREAD_SAFE=ON build (CI's thread-safe job),
# the fallbacks otherwise
add_test(NAME clay_test_threads COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_threads.clay)
add_test(NAME clay_test_multiline_string COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_multiline_string.clay)
add_test(NAME clay_test_range COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_range.clay)
add_test(NAME clay_test_shared_capture COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_shared_capture.clay)
add_test(NAME clay_test_capture_contexts COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_capture_contexts.clay)
add_test(NAME clay_test_block_self COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_block_self.clay)
add_test(NAME clay_test_sort COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_sort.clay)
add_test(NAME clay_test_range_slice COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_range_slice.clay)
add_test(NAME clay_test_enum COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_enum.clay)
add_test(NAME clay_test_op_overload COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_op_overload.clay)
add_test(NAME clay_test_ns_import COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_ns_import.clay)
add_test(NAME clay_test_file_scope COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_file_scope.clay)
add_test(NAME clay_test_stack_overflow COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_stack_overflow.clay)
add_test(NAME clay_test_fiber_errors COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_fiber_errors.clay)
add_test(NAME clay_test_recursion_depth COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_recursion_depth.clay)
add_test(NAME clay_test_fiber_alignment COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_fiber_alignment.clay)
add_test(NAME clay_test_string_bytes COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_string_bytes.clay)
add_test(NAME clay_test_socket COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_socket.clay)
add_test(NAME clay_test_db_errors COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_db_errors.clay)
# CLAY_STACK_MB sets the size of the program's stack: with 1 MB the same recursion overflows
add_test(NAME clay_stack_size_env COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_recursion_depth.clay)
set_tests_properties(clay_stack_size_env PROPERTIES
    ENVIRONMENT "CLAY_STACK_MB=1"
    PASS_REGULAR_EXPRESSION "stack overflow: recursion is too deep")
# clay --disasm: every instruction decoded, with its operands' constants,
# natives and jump targets
add_test(NAME clay_disasm COMMAND clay_compiler --disasm ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_slot_shadowing.clay)
set_tests_properties(clay_disasm PROPERTIES
    PASS_REGULAR_EXPRESSION "== top level ==.*PUSH_CONST +[0-9]+ +; \"[^\"]+\".*CALL_NATIVE +0 [0-9]+ +; send.*== chunk [0-9]+: method init \\(k p\\) ==.*JUMP_IF_FALSE +-?[0-9]+ +; -> [0-9][0-9][0-9][0-9]"
    FAIL_REGULAR_EXPRESSION "cannot decode")
add_test(NAME clay_test_destructure COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_destructure.clay)
add_test(NAME clay_test_base64 COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_base64.clay)
add_test(NAME clay_test_url COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_url.clay)
add_test(NAME clay_test_config COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_config.clay)
add_test(NAME clay_test_env COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_env.clay)
add_test(NAME clay_test_markdown COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_markdown.clay)
add_test(NAME clay_test_csv COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_csv.clay)
add_test(NAME clay_test_json COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_json.clay)
add_test(NAME clay_test_iter COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_iter.clay)
add_test(NAME clay_test_collections COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_collections.clay)
add_test(NAME clay_test_format COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_format.clay)
add_test(NAME clay_test_queue COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_queue.clay)
add_test(NAME clay_test_orm COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_orm.clay)
add_test(NAME clay_test_functional COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_functional.clay)
add_test(NAME clay_test_path COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_path.clay)
add_test(NAME clay_test_validate COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_validate.clay)
add_test(NAME clay_test_uuid COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_uuid.clay)
add_test(NAME clay_test_router COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_router.clay)
add_test(NAME clay_test_cache COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_cache.clay)
add_test(NAME clay_test_event COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_event.clay)
add_test(NAME clay_test_enum_brick COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_enum_brick.clay)
add_test(NAME clay_test_protocol COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_protocol.clay)
add_test(NAME clay_test_args COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_args.clay)
add_test(NAME clay_test_http_server COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_http_server.clay)
add_test(NAME clay_test_banner COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_banner.clay)
add_test(NAME clay_test_web_template COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_web_template.clay)
add_test(NAME clay_test_overflow COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_overflow.clay)
add_test(NAME clay_test_counting_loops COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_counting_loops.clay)
add_test(NAME clay_test_extra_args COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_extra_args.clay)
add_test(NAME clay_test_core_methods COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_core_methods.clay)
set_tests_properties(clay_test_base64 clay_test_url clay_test_config clay_test_env clay_test_markdown clay_test_csv
    clay_test_json clay_test_iter clay_test_collections clay_test_format clay_test_queue clay_test_orm
    clay_test_functional clay_test_path clay_test_validate clay_test_uuid clay_test_router clay_test_cache clay_test_event clay_test_enum_brick clay_test_protocol clay_test_args clay_test_http_server clay_test_banner clay_test_web_template
    PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
               LABELS "bricks")

# The brick registry: `clay bricks search` / `info` against a local index.json
# (CLAY_REGISTRY), which holds entries that must be shown and ones that must not
add_test(NAME clay_bricks_search COMMAND clay_compiler bricks search neural)
set_tests_properties(clay_bricks_search PROPERTIES
    ENVIRONMENT "CLAY_REGISTRY=${CMAKE_CURRENT_SOURCE_DIR}/test/registry/index.json"
    PASS_REGULAR_EXPRESSION "ann  0.2.0  \\(native.*Neural networks over libann.*https://github.com/mseminatore/clay-ann.*1 brick\\."
    FAIL_REGULAR_EXPRESSION "plain;evil;sneaky" LABELS "bricks")
add_test(NAME clay_bricks_search_all COMMAND clay_compiler bricks search)
set_tests_properties(clay_bricks_search_all PROPERTIES
    ENVIRONMENT "CLAY_REGISTRY=${CMAKE_CURRENT_SOURCE_DIR}/test/registry/index.json"
    PASS_REGULAR_EXPRESSION "ann.*plain.*codeberg.org/someone/clay-plain.*control \\[31mchars"
    FAIL_REGULAR_EXPRESSION "evil.example;Bad Name;unsafe name;\\x1b" LABELS "bricks")
add_test(NAME clay_bricks_info COMMAND clay_compiler bricks info ann)
set_tests_properties(clay_bricks_info PROPERTIES
    ENVIRONMENT "CLAY_REGISTRY=${CMAKE_CURRENT_SOURCE_DIR}/test/registry/index.json"
    PASS_REGULAR_EXPRESSION "ann  0.2.0\n  Neural networks over libann.*license:    MIT.*tags:       machine-learning, native.*native:     yes.*Install with: clay bricks add ann"
    LABELS "bricks")
add_test(NAME clay_bricks_info_deprecated COMMAND clay_compiler bricks info plain)
set_tests_properties(clay_bricks_info_deprecated PROPERTIES
    ENVIRONMENT "CLAY_REGISTRY=${CMAKE_CURRENT_SOURCE_DIR}/test/registry/index.json"
    PASS_REGULAR_EXPRESSION "deprecated: +use ann instead\\[31m"
    FAIL_REGULAR_EXPRESSION "\\x1b" LABELS "bricks")
add_test(NAME clay_bricks_info_hidden COMMAND clay_compiler bricks info evil)
set_tests_properties(clay_bricks_info_hidden PROPERTIES
    ENVIRONMENT "CLAY_REGISTRY=${CMAKE_CURRENT_SOURCE_DIR}/test/registry/index.json"
    PASS_REGULAR_EXPRESSION "'evil' is not in the brick index" LABELS "bricks")

# Native-backend tests: every program above also compiled with `clay --compile`
# and run (label "native"). Programs that read files relative to the repo root
# run from there; the rest from test/programs (for relative imports).
file(GLOB CLAY_NATIVE_TEST_PROGRAMS RELATIVE ${CMAKE_CURRENT_SOURCE_DIR}/test/programs
     ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/test_*.clay)
list(APPEND CLAY_NATIVE_TEST_PROGRAMS
     blocks.clay closures.clay compound_ops.clay dict.clay errors.clay hello.clay implicit_self.clay
     import_test.clay interp.clay logic.clay point.clay proto_chain.clay self.clay
     stack_trace.clay stack_trace2.clay)
set(CLAY_ROOT_CWD_TESTS test_base64 test_url test_config test_env test_markdown test_csv test_json
    test_iter test_collections test_format test_queue test_orm
    test_functional test_path test_validate test_uuid test_router test_cache test_event test_enum_brick test_protocol test_args test_http_server test_banner test_web_template)
foreach(prog ${CLAY_NATIVE_TEST_PROGRAMS})
    get_filename_component(name ${prog} NAME_WE)
    # golden-output programs build from a relative path (they run in
    # test/programs), so file names in their output match the VM run's
    set(golden "")
    set(src ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/${prog})
    if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/expected/${name}.out)
        set(golden -DEXPECTED=${CMAKE_CURRENT_SOURCE_DIR}/test/programs/expected/${name}.out)
        set(src ${prog})
    endif()
    add_test(NAME clay_native_${name}
             COMMAND ${CMAKE_COMMAND}
                 -DCLAY=$<TARGET_FILE:clay_compiler>
                 -DSRC=${src}
                 -DOUT=${CMAKE_CURRENT_BINARY_DIR}/native_tests/${name}${CMAKE_EXECUTABLE_SUFFIX}
                 ${golden}
                 -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/native_test.cmake)
    if(name IN_LIST CLAY_ROOT_CWD_TESTS)
        set_tests_properties(clay_native_${name} PROPERTIES
            WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR} LABELS "native;bricks")
    else()
        set_tests_properties(clay_native_${name} PROPERTIES
            WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/test/programs LABELS "native")
    endif()
endforeach()
file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/native_tests)
# ASan holds freed memory back (its quarantine), so test_threads' check of
# the process's memory after 800 threads is skipped there
if(CMAKE_C_FLAGS MATCHES "fsanitize=address")
    set_tests_properties(clay_test_threads clay_native_test_threads PROPERTIES
        ENVIRONMENT "CLAY_SANITIZED=1")
endif()

# Self-hosting: the compiler pieces written in Clay (selfhost/) must agree
# exactly with the C implementation on every .clay file — the lexer with
# `clay --tokens`, the parser with `clay --ast`, the code generator with
# `clay -c`, the bytecode compiler with `clay --bytecode` — in the VM and
# compiled natively. Run from the source root so brick imports resolve.
# clayc reads the clay-native.cfg of the configuration under test: found on its
# own it would take the first of build/, build/Debug/, build/Release/, and a
# native brick built by the other configuration's clay would look stale.
set(CLAY_SELFHOST_ENV "CLAY_NATIVE_CFG=$<TARGET_FILE_DIR:clay_compiler>/clay-native.cfg")
foreach(check lexer parser codegen bytecode)
    add_test(NAME clay_selfhost_${check}
             COMMAND ${CMAKE_COMMAND}
                 -DCLAY=$<TARGET_FILE:clay_compiler>
                 -DROOT=${CMAKE_CURRENT_SOURCE_DIR} -DCHECK=${check}
                 -DWORK=${CMAKE_CURRENT_BINARY_DIR}/selfhost_${check}
                 -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/selfhost_compare.cmake)
    add_test(NAME clay_selfhost_${check}_native
             COMMAND ${CMAKE_COMMAND}
                 -DCLAY=$<TARGET_FILE:clay_compiler>
                 -DROOT=${CMAKE_CURRENT_SOURCE_DIR} -DCHECK=${check}
                 -DWORK=${CMAKE_CURRENT_BINARY_DIR}/selfhost_${check}_native
                 -DNATIVE=${CMAKE_CURRENT_BINARY_DIR}/native_tests/clay_selfhost_${check}${CMAKE_EXECUTABLE_SUFFIX}
                 -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/selfhost_compare.cmake)
    set_tests_properties(clay_selfhost_${check} PROPERTIES
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR} LABELS "selfhost"
        ENVIRONMENT "${CLAY_SELFHOST_ENV}")
    set_tests_properties(clay_selfhost_${check}_native PROPERTIES
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR} LABELS "selfhost;native"
        ENVIRONMENT "${CLAY_SELFHOST_ENV}")
endforeach()
# clayc built natively once (clay --compile), for clay_selfhost_run and
# clay_selfhost_bootstrap: ~14 MB of C, the longest compile in the suite
set(CLAYC_NATIVE ${CMAKE_CURRENT_BINARY_DIR}/native_tests/clayc_run${CMAKE_EXECUTABLE_SUFFIX})
add_test(NAME clay_selfhost_clayc
         COMMAND clay_compiler --compile -o ${CLAYC_NATIVE} ${CMAKE_CURRENT_SOURCE_DIR}/selfhost/clayc.clay)
set_tests_properties(clay_selfhost_clayc PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR} LABELS "selfhost;native"
    ENVIRONMENT "${CLAY_SELFHOST_ENV}" FIXTURES_SETUP selfhost_clayc)
# clayc runs every test program on the VM exactly like clay does
add_test(NAME clay_selfhost_run
         COMMAND ${CMAKE_COMMAND}
             -DCLAY=$<TARGET_FILE:clay_compiler>
             -DROOT=${CMAKE_CURRENT_SOURCE_DIR}
             -DCLAYC=${CLAYC_NATIVE}
             -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/selfhost_run.cmake)
set_tests_properties(clay_selfhost_run PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR} LABELS "selfhost;native"
    ENVIRONMENT "${CLAY_SELFHOST_ENV}" FIXTURES_REQUIRED selfhost_clayc)
# clayc bricks (selfhost/clay-bricks) does what clay bricks does, against git
# repositories made by the test (no network)
add_test(NAME clay_selfhost_bricks
         COMMAND ${CMAKE_COMMAND}
             -DCLAY=$<TARGET_FILE:clay_compiler>
             -DROOT=${CMAKE_CURRENT_SOURCE_DIR}
             -DWORK=${CMAKE_CURRENT_BINARY_DIR}/selfhost_bricks
             -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/selfhost_bricks.cmake)
set_tests_properties(clay_selfhost_bricks PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR} LABELS "selfhost")
# Bootstrap: clayc (selfhost/clayc.clay) compiles itself to a fixpoint. Needs
# a cc-style clay-native.cfg (clayc doesn't drive MSVC yet).
if(NOT MSVC)
    add_test(NAME clay_selfhost_bootstrap
             COMMAND ${CMAKE_COMMAND}
                 -DCLAY=$<TARGET_FILE:clay_compiler>
                 -DROOT=${CMAKE_CURRENT_SOURCE_DIR}
                 -DWORK=${CMAKE_CURRENT_BINARY_DIR}/selfhost_bootstrap
                 -DCLAYC1=${CLAYC_NATIVE}
                 -DCFG=$<TARGET_FILE_DIR:clay_compiler>/clay-native.cfg
                 -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/selfhost_bootstrap.cmake)
    set_tests_properties(clay_selfhost_bootstrap PROPERTIES
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR} LABELS "selfhost;native"
        FIXTURES_REQUIRED selfhost_clayc)
endif()

# Documentation tests: every ```clay block in the guide (docs/*.md) and README
# must run without error (blocks marked ```clay norun are skipped)
add_executable(doc_test tools/doc_test.c)
target_compile_definitions(doc_test PRIVATE _CRT_SECURE_NO_WARNINGS)
file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/doc_tests)
foreach(doc getting-started language-tour core-objects native-and-plugins plugin-api bricks debugging limitations)
    add_test(NAME clay_docs_${doc}
             COMMAND doc_test $<TARGET_FILE:clay_compiler>
                     ${CMAKE_CURRENT_SOURCE_DIR}/docs/${doc}.md ${CMAKE_CURRENT_BINARY_DIR}/doc_tests)
    set_tests_properties(clay_docs_${doc} PROPERTIES
        WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/doc_tests LABELS "docs")
endforeach()
add_test(NAME clay_docs_readme
         COMMAND doc_test $<TARGET_FILE:clay_compiler>
                 ${CMAKE_CURRENT_SOURCE_DIR}/README.md ${CMAKE_CURRENT_BINARY_DIR}/doc_tests)
set_tests_properties(clay_docs_readme PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/doc_tests LABELS "docs")

# Golden-output tests: demo programs without assertions; each must print
# exactly test/programs/expected/<name>.out (native builds are checked against
# the same file). Not tests: bench_dispatch (benchmark), dap_test (debugger
# fixture), math/math_lib (libraries imported by import_test).
set(CLAY_GOLDEN_TESTS blocks closures compound_ops dict errors hello implicit_self
    import_test interp logic point proto_chain self stack_trace2 test_db_fix zen)
foreach(smoke ${CLAY_GOLDEN_TESTS})
    add_test(NAME clay_smoke_${smoke}
             COMMAND ${CMAKE_COMMAND}
                 -DCLAY=$<TARGET_FILE:clay_compiler>
                 -DSRC=${smoke}.clay
                 -DEXPECTED=${CMAKE_CURRENT_SOURCE_DIR}/test/programs/expected/${smoke}.out
                 -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/expect_output.cmake)
    set_tests_properties(clay_smoke_${smoke} PROPERTIES
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/test/programs
        LABELS "smoke")
endforeach()
# A native brick (test/native_brick/bricks/stats): its C is built into a
# plugin on first use for the VM, and linked into the --compile executable
add_test(NAME clay_native_brick COMMAND clay_compiler test_native_brick.clay)
add_test(NAME clay_native_brick_compiled
         COMMAND ${CMAKE_COMMAND} -DCLAY=$<TARGET_FILE:clay_compiler>
             -DSRC=test_native_brick.clay
             -DOUT=${CMAKE_CURRENT_BINARY_DIR}/native_tests/native_brick${CMAKE_EXECUTABLE_SUFFIX}
             -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/native_test.cmake)
set_tests_properties(clay_native_brick clay_native_brick_compiled PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/test/native_brick
    RESOURCE_LOCK native_brick_build)

# Compile errors: each test/errors/<name>.clay must fail with exactly
# test/errors/<name>.out, in the VM and with --compile (clayc is checked
# against clay in cmake/selfhost_run.cmake)
foreach(err undefined_variable undefined_in_import break_outside_loop dict_key_nul)
    add_test(NAME clay_error_${err}
             COMMAND ${CMAKE_COMMAND} -DCLAY=$<TARGET_FILE:clay_compiler>
                 -DSRC=test/errors/${err}.clay -DEXPECT_FAIL=1
                 -DEXPECTED=${CMAKE_CURRENT_SOURCE_DIR}/test/errors/${err}.out
                 -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/expect_output.cmake)
    add_test(NAME clay_error_${err}_native
             COMMAND ${CMAKE_COMMAND} -DCLAY=$<TARGET_FILE:clay_compiler>
                 -DSRC=test/errors/${err}.clay -DEXPECT_FAIL=1
                 "-DFLAGS=--compile;-o;${CMAKE_CURRENT_BINARY_DIR}/native_tests/err_${err}"
                 -DEXPECTED=${CMAKE_CURRENT_SOURCE_DIR}/test/errors/${err}.out
                 -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/expect_output.cmake)
    set_tests_properties(clay_error_${err} clay_error_${err}_native PROPERTIES
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
endforeach()

# More than 16 parameters: a compile error in the VM (BC_MAX_PARAMS), while
# native code runs the same program
add_test(NAME clay_error_too_many_params
         COMMAND ${CMAKE_COMMAND} -DCLAY=$<TARGET_FILE:clay_compiler>
             -DSRC=test/errors/too_many_params.clay -DEXPECT_FAIL=1
             -DEXPECTED=${CMAKE_CURRENT_SOURCE_DIR}/test/errors/too_many_params.out
             -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/expect_output.cmake)
add_test(NAME clay_too_many_params_native
         COMMAND ${CMAKE_COMMAND} -DCLAY=$<TARGET_FILE:clay_compiler>
             -DSRC=test/errors/too_many_params.clay
             -DOUT=${CMAKE_CURRENT_BINARY_DIR}/native_tests/too_many_params${CMAKE_EXECUTABLE_SUFFIX}
             -DEXPECTED=${CMAKE_CURRENT_SOURCE_DIR}/test/errors/too_many_params_native.out
             -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/native_test.cmake)
set_tests_properties(clay_error_too_many_params clay_too_many_params_native PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR} LABELS "native")

# stdlib/test with failing tests: the report (no color, since output is not a
# terminal) and a non-zero exit, in the VM and native
add_test(NAME clay_stdlib_test_failing
         COMMAND ${CMAKE_COMMAND} -DCLAY=$<TARGET_FILE:clay_compiler>
             -DSRC=test/stdlib_test/failing.clay -DEXPECT_FAIL=1
             -DEXPECTED=${CMAKE_CURRENT_SOURCE_DIR}/test/stdlib_test/failing.out
             -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/expect_output.cmake)
add_test(NAME clay_stdlib_test_failing_native
         COMMAND ${CMAKE_COMMAND} -DCLAY=$<TARGET_FILE:clay_compiler>
             -DSRC=test/stdlib_test/failing.clay -DEXPECT_FAIL=1
             -DOUT=${CMAKE_CURRENT_BINARY_DIR}/native_tests/stdlib_test_failing${CMAKE_EXECUTABLE_SUFFIX}
             -DEXPECTED=${CMAKE_CURRENT_SOURCE_DIR}/test/stdlib_test/failing.out
             -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/native_test.cmake)
set_tests_properties(clay_stdlib_test_failing clay_stdlib_test_failing_native PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
set_tests_properties(clay_stdlib_test_failing_native PROPERTIES LABELS "native")

# The debugger (clay --dap), driven by a scripted session: a breakpoint in an
# imported file stops there, and the stack frame names that file
add_test(NAME clay_dap_breakpoint_import
         COMMAND ${CMAKE_COMMAND} -DCLAY=$<TARGET_FILE:clay_compiler>
             -DROOT=${CMAKE_CURRENT_SOURCE_DIR} -DWORK=${CMAKE_CURRENT_BINARY_DIR}/dap_test
             -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/dap_test.cmake)

# Stopped in a method, the Variables panel has a Self scope (the slots of self and
# its prototypes) and watch/hover expressions resolve those slot names
add_test(NAME clay_dap_self_slots
         COMMAND ${CMAKE_COMMAND} -DCLAY=$<TARGET_FILE:clay_compiler>
             -DROOT=${CMAKE_CURRENT_SOURCE_DIR} -DWORK=${CMAKE_CURRENT_BINARY_DIR}/dap_self_test
             -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/dap_self_test.cmake)

# The REPL's multi-line detection copes with strings inside a string's ${ ... }
add_test(NAME clay_repl_interp
         COMMAND ${CMAKE_COMMAND} -DCLAY=$<TARGET_FILE:clay_compiler>
             -DWORK=${CMAKE_CURRENT_BINARY_DIR}/repl_test
             -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/repl_test.cmake)

# The Locals scope names the parameters and variables in scope (from the compiler's
# debug table), and watch/hover expressions evaluate them
add_test(NAME clay_dap_locals
         COMMAND ${CMAKE_COMMAND} -DCLAY=$<TARGET_FILE:clay_compiler>
             -DROOT=${CMAKE_CURRENT_SOURCE_DIR} -DWORK=${CMAKE_CURRENT_BINARY_DIR}/dap_locals_test
             -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/dap_locals_test.cmake)

# Every frame of the call stack has its own Locals and Self, and watch expressions
# resolve in the frame they are asked about
add_test(NAME clay_dap_frames
         COMMAND ${CMAKE_COMMAND} -DCLAY=$<TARGET_FILE:clay_compiler>
             -DROOT=${CMAKE_CURRENT_SOURCE_DIR} -DWORK=${CMAKE_CURRENT_BINARY_DIR}/dap_frames_test
             -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/dap_frames_test.cmake)

# Runtime errors: a program that ends with an uncaught error prints exactly
# test/errors/<name>.out (the error and its traceback), in the VM and native
# (clayc is checked against clay in cmake/selfhost_run.cmake)
foreach(err uncaught_trace uncaught_deep uncaught_fiber uncaught_import uncaught_break)
    add_test(NAME clay_error_${err}
             COMMAND ${CMAKE_COMMAND} -DCLAY=$<TARGET_FILE:clay_compiler>
                 -DSRC=test/errors/${err}.clay
                 -DEXPECTED=${CMAKE_CURRENT_SOURCE_DIR}/test/errors/${err}.out
                 -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/runtime_error_test.cmake)
    add_test(NAME clay_error_${err}_native
             COMMAND ${CMAKE_COMMAND} -DCLAY=$<TARGET_FILE:clay_compiler>
                 -DSRC=test/errors/${err}.clay
                 -DNATIVE_OUT=${CMAKE_CURRENT_BINARY_DIR}/native_tests/err_${err}
                 -DEXPECTED=${CMAKE_CURRENT_SOURCE_DIR}/test/errors/${err}.out
                 -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/runtime_error_test.cmake)
    set_tests_properties(clay_error_${err} clay_error_${err}_native PROPERTIES
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
endforeach()

# A runaway recursion ends with a RuntimeError whose traceback shows the repeated
# call once with a count (how deep it got depends on the stack, so no golden file)
add_test(NAME clay_error_uncaught_recursion
         COMMAND clay_compiler test/trace/uncaught_recursion.clay)
add_test(NAME clay_error_uncaught_recursion_native
         COMMAND ${CMAKE_COMMAND} -DCLAY=$<TARGET_FILE:clay_compiler>
             -DSRC=test/trace/uncaught_recursion.clay
             -DOUT=${CMAKE_CURRENT_BINARY_DIR}/native_tests/err_uncaught_recursion
             -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/native_run_fails.cmake)
set_tests_properties(clay_error_uncaught_recursion PROPERTIES
    PASS_REGULAR_EXPRESSION "Error: stack overflow: recursion is too deep.*previous line repeated [0-9]+ more times")
set_tests_properties(clay_error_uncaught_recursion clay_error_uncaught_recursion_native PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})

# --profile writes folded stacks that say where a program's time went
add_test(NAME clay_profile
         COMMAND ${CMAKE_COMMAND} -DCLAY=$<TARGET_FILE:clay_compiler>
             -DROOT=${CMAKE_CURRENT_SOURCE_DIR} -DWORK=${CMAKE_CURRENT_BINARY_DIR}/profile_test
             -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/profile_test.cmake)

# A brick can be imported by its own name from inside itself (its tests, examples)
add_test(NAME clay_brick_self_import COMMAND clay_compiler test/brick_self/tests/use_self.clay)
set_tests_properties(clay_brick_self_import PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    PASS_REGULAR_EXPRESSION "selfdemo imported itself")
# `clay bricks new` makes bricks (Clay and native) whose own tests pass
add_test(NAME clay_bricks_new
         COMMAND ${CMAKE_COMMAND} -DCLAY=$<TARGET_FILE:clay_compiler>
             -DWORK=${CMAKE_CURRENT_BINARY_DIR}/bricks_new
             -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/bricks_new_test.cmake)
set_tests_properties(clay_bricks_new PROPERTIES LABELS "native")

# an unpacked or installed clay finds its lib/ beside the executable (no checkout)
add_test(NAME clay_lib_layout
         COMMAND ${CMAKE_COMMAND} -DCLAY=$<TARGET_FILE:clay_compiler>
             -DROOT=${CMAKE_CURRENT_SOURCE_DIR}
             -DWORK=${CMAKE_CURRENT_BINARY_DIR}/lib_layout
             -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/lib_layout_test.cmake)

# cmake --install gives a working clay: bundled bricks found, nothing stray
add_test(NAME clay_install
         COMMAND ${CMAKE_COMMAND} -DBUILD=${CMAKE_CURRENT_BINARY_DIR} -DSOURCE=${CMAKE_CURRENT_SOURCE_DIR}
             -DCONFIG=$<CONFIG>
             -DVERSION=${CLAY_VERSION_STR}
             -DWORK=${CMAKE_CURRENT_BINARY_DIR}/install_test
             -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/install_test.cmake)

# stack_trace asserts on its own trace (the frames' wording differs by backend)
add_test(NAME clay_smoke_stack_trace COMMAND clay_compiler ${CMAKE_CURRENT_SOURCE_DIR}/test/programs/stack_trace.clay)
set_tests_properties(clay_smoke_stack_trace PROPERTIES
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/test/programs LABELS "smoke")

# Example plugin — mathex
add_library(mathex MODULE examples/plugins/example_plugin.c)
target_include_directories(mathex PRIVATE src/runtime)
set_target_properties(mathex PROPERTIES
    PREFIX ""
    LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/plugins
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/plugins)
# Next to clay: with a multi-config generator (Visual Studio, Xcode) that is
# build/<config>/ (any configuration). On Windows, MODULE produces a .dll in
# RUNTIME_OUTPUT_DIRECTORY.
if(CLAY_MULTI_CONFIG)
    set_target_properties(mathex PROPERTIES
        LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/$<CONFIG>/plugins
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/$<CONFIG>/plugins)
endif()
