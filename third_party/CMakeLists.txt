# Third-party dependencies.
#
# Everything is built by this CMake project so Ninja sees every translation
# unit and can rebuild incrementally. The only dependency with a nested build
# tree is Filament: its CMake project defines an `assimp` target of its own,
# which collides with the full Assimp used by the engine.

# --------------------------------------------------------------------------
# Header-only dependencies
#
# They keep their checkout layout, so engine sources use the same includes:
#   #include "stb/stb_image.h", <glm/glm.hpp>, <entt/entt.hpp>, ...
# --------------------------------------------------------------------------

if (EMSCRIPTEN)
    add_compile_options($<$<COMPILE_LANGUAGE:CXX>:-fwasm-exceptions>)
endif ()

add_library(mercury_glm INTERFACE)
target_include_directories(mercury_glm INTERFACE
        "${CMAKE_CURRENT_SOURCE_DIR}/glm")

add_library(mercury_stb INTERFACE)
target_include_directories(mercury_stb INTERFACE
        "${CMAKE_CURRENT_SOURCE_DIR}")

add_library(mercury_nanosvg INTERFACE)
target_include_directories(mercury_nanosvg INTERFACE
        "${CMAKE_CURRENT_SOURCE_DIR}")

add_library(mercury_entt INTERFACE)
target_include_directories(mercury_entt SYSTEM INTERFACE
        "${CMAKE_CURRENT_SOURCE_DIR}/entt/src")

# TOML parsing for Mercury's text formats (.mproj/.mmap/.masset/...). Kept out
# of the public include surface: engine code includes <toml++/toml.hpp> from
# implementation files only. TOML_EXCEPTIONS=0 makes toml::parse return a
# parse_result instead of throwing, which maps onto mtext::ParseError.
add_library(mercury_tomlplusplus INTERFACE)
target_include_directories(mercury_tomlplusplus INTERFACE
        "${CMAKE_CURRENT_SOURCE_DIR}/tomlplusplus/include")
target_compile_definitions(mercury_tomlplusplus INTERFACE TOML_EXCEPTIONS=0)

# JSON support for tooling (the introspection API and MCP infrastructure).
# nlohmann/json is header-only and is linked only PRIVATE into the engine
# target — no public engine header includes it. Its own CMake
# project provides the nlohmann_json::nlohmann_json target; keep that same
# target available when the submodule is not checked out (CI sets
# GIT_SUBMODULE_STRATEGY: none for jobs that do not need dependencies).
if (EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/nlohmann_json/CMakeLists.txt")
    set(JSON_BuildTests OFF CACHE INTERNAL "")
    set(JSON_Install OFF CACHE INTERNAL "")
    add_subdirectory(nlohmann_json EXCLUDE_FROM_ALL)
else ()
    add_library(nlohmann_json INTERFACE)
    add_library(nlohmann_json::nlohmann_json ALIAS nlohmann_json)
    target_include_directories(nlohmann_json INTERFACE
            "${CMAKE_CURRENT_SOURCE_DIR}/nlohmann_json/include")
endif ()

# --------------------------------------------------------------------------
# Jolt Physics
# --------------------------------------------------------------------------

file(GLOB_RECURSE JOLT_SOURCES CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/JoltPhysics/Jolt/*.cpp")
add_library(mercury_jolt STATIC ${JOLT_SOURCES})
target_include_directories(mercury_jolt PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/JoltPhysics")
# Jolt's version check aborts if the client disagrees about the object layer
# width, so publish the same value its CMake build uses.
target_compile_definitions(mercury_jolt PUBLIC JPH_OBJECT_LAYER_BITS=16)
if (NOT EMSCRIPTEN)
    target_link_libraries(mercury_jolt PUBLIC Threads::Threads)
endif ()

# --------------------------------------------------------------------------
# Yoga (flexbox layout for the UI Toolkit)
# --------------------------------------------------------------------------

file(GLOB_RECURSE YOGA_SOURCES CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/yoga/yoga/*.cpp")
add_library(mercury_yoga STATIC ${YOGA_SOURCES})
target_include_directories(mercury_yoga PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/yoga")

# --------------------------------------------------------------------------
# Small C/C++ libraries
# --------------------------------------------------------------------------

file(GLOB MESHOPTIMIZER_SOURCES CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/meshoptimizer/src/*.cpp")
add_library(mercury_meshoptimizer STATIC ${MESHOPTIMIZER_SOURCES})
target_include_directories(mercury_meshoptimizer PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}")

add_library(mercury_miniaudio STATIC
        "${CMAKE_CURRENT_SOURCE_DIR}/miniaudio/miniaudio.c"
        "${CMAKE_CURRENT_SOURCE_DIR}/miniaudio/extras/nodes/ma_reverb_node/ma_reverb_node.c")
target_compile_definitions(mercury_miniaudio PRIVATE
        MA_NO_ENCODING
        MA_NO_GENERATION)
target_include_directories(mercury_miniaudio PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}")
if (EMSCRIPTEN)
    target_link_libraries(mercury_miniaudio PUBLIC m)
else ()
    target_link_libraries(mercury_miniaudio PUBLIC Threads::Threads)
    if (UNIX)
        target_link_libraries(mercury_miniaudio PUBLIC ${CMAKE_DL_LIBS} m)
    endif ()
endif ()

set(tinyxml2_BUILD_TESTING OFF CACHE BOOL "" FORCE)
add_subdirectory(tinyxml2 EXCLUDE_FROM_ALL)
add_library(mercury_tinyxml2 ALIAS tinyxml2)

# --------------------------------------------------------------------------
# Sentry Native (error & crash reporting for Editor and Player; skipped on Web)
# --------------------------------------------------------------------------

if (NOT EMSCRIPTEN AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/sentry-native/CMakeLists.txt")
    set(SENTRY_BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
    set(SENTRY_BACKEND "inproc" CACHE STRING "" FORCE)
    set(SENTRY_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(SENTRY_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(SENTRY_BUILD_BENCHMARKS OFF CACHE BOOL "" FORCE)
    set(SENTRY_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
    add_subdirectory(sentry-native EXCLUDE_FROM_ALL)
endif ()

# --------------------------------------------------------------------------
# glfw
# --------------------------------------------------------------------------

if (EMSCRIPTEN)
    # Use Emscripten's maintained GLFW 3.5 C++ port for HTML5 canvas, input,
    # pointer lock and Gamepad API support.
    add_library(glfw INTERFACE)
    target_compile_options(glfw INTERFACE "--use-port=contrib.glfw3")
    target_link_options(glfw INTERFACE "--use-port=contrib.glfw3")
else ()
    set(GLFW_BUILD_DOCS OFF CACHE BOOL "" FORCE)
    set(GLFW_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(GLFW_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(GLFW_INSTALL OFF CACHE BOOL "" FORCE)
    add_subdirectory(glfw EXCLUDE_FROM_ALL)
endif ()

# --------------------------------------------------------------------------
# Assimp
# --------------------------------------------------------------------------

set(ASSIMP_BUILD_ASSIMP_TOOLS OFF CACHE BOOL "" FORCE)
set(ASSIMP_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(ASSIMP_BUILD_ZLIB ON CACHE BOOL "" FORCE)
set(ASSIMP_INJECT_DEBUG_POSTFIX OFF CACHE BOOL "" FORCE)
set(ASSIMP_INSTALL_PDB OFF CACHE BOOL "" FORCE)
set(ASSIMP_WARNINGS_AS_ERRORS OFF CACHE BOOL "" FORCE)
set(ASSIMP_NO_EXPORT ON CACHE BOOL "" FORCE)
# Only compile the 3D model importers Mercury's AssetImporterRegistry exposes
# (.obj, .fbx, .gltf/.glb, .dae). Skipping the remaining ~40 legacy importers
# (IFC, Blend, X, COB, etc.) removes several megabytes from shipped binaries.
set(ASSIMP_BUILD_ALL_IMPORTERS_BY_DEFAULT OFF CACHE BOOL "" FORCE)
set(ASSIMP_BUILD_ALL_EXPORTERS_BY_DEFAULT OFF CACHE BOOL "" FORCE)
set(ASSIMP_BUILD_OBJ_IMPORTER ON CACHE BOOL "" FORCE)
set(ASSIMP_BUILD_FBX_IMPORTER ON CACHE BOOL "" FORCE)
set(ASSIMP_BUILD_GLTF_IMPORTER ON CACHE BOOL "" FORCE)
set(ASSIMP_BUILD_COLLADA_IMPORTER ON CACHE BOOL "" FORCE)
add_subdirectory(assimp EXCLUDE_FROM_ALL)

if (TARGET assimp AND CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(assimp PRIVATE
            $<$<OR:$<CONFIG:Release>,$<CONFIG:MinSizeRel>>:-Os>)
endif ()

if (EMSCRIPTEN AND TARGET assimp)
    # Emscripten's newer libc++ drops transitive <ostream> includes used by
    # Assimp's bundled poly2tri.
    target_compile_options(assimp PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-include;ostream>)
endif ()

if (APPLE AND TARGET zlibstatic)
    # Assimp's bundled zlib defines fdopen() NULL on macOS, which breaks the
    # SDK declaration.
    target_compile_definitions(zlibstatic PRIVATE fdopen=fdopen)
endif ()

# --------------------------------------------------------------------------
# Filament
#
# Built with its own CMake project in a nested Ninja tree. The build tree is
# part of the outer build directory, so incremental rebuilds work like any
# other target, and ccache is used for both trees. Only the targets the engine
# needs are built: the tools, samples and filamentapp (and its minimal copy of
# assimp) are skipped.
# --------------------------------------------------------------------------

include(ExternalProject)

set(FILAMENT_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/filament")
set(FILAMENT_PREFIX "${CMAKE_BINARY_DIR}/_deps/filament")
set(FILAMENT_BUILD_DIR "${FILAMENT_PREFIX}/build")
set(FILAMENT_OUTPUT_DIR "${FILAMENT_PREFIX}/out")

if (EMSCRIPTEN)
    set(FILAMENT_HOST_TOOLS_PREFIX "${CMAKE_BINARY_DIR}/_deps/filament-host-tools")
    set(FILAMENT_HOST_TOOLS_BUILD "${FILAMENT_HOST_TOOLS_PREFIX}/build")
    set(FILAMENT_HOST_TOOLS_OUT "${FILAMENT_HOST_TOOLS_PREFIX}/out")
    set(FILAMENT_HOST_TOOLS_EXPORT "${FILAMENT_HOST_TOOLS_PREFIX}/export")
    file(MAKE_DIRECTORY "${FILAMENT_HOST_TOOLS_EXPORT}")
    file(RELATIVE_PATH FILAMENT_HOST_TOOLS_REL
            "${FILAMENT_SOURCE_DIR}" "${FILAMENT_HOST_TOOLS_EXPORT}")
    set(FILAMENT_MATC "${FILAMENT_HOST_TOOLS_OUT}/bin/matc")
    set(FILAMENT_RESGEN "${FILAMENT_HOST_TOOLS_OUT}/bin/resgen")

    # Find host C/C++ compilers (not emcc/em++) to build Filament's host tools
    # (matc, resgen) needed during the WASM cross-compile.
    if (CMAKE_HOST_APPLE)
        set(HOST_C_COMPILER "/usr/bin/cc")
        set(HOST_CXX_COMPILER "/usr/bin/c++")
    else ()
        find_program(HOST_C_COMPILER NAMES clang gcc cc REQUIRED)
        find_program(HOST_CXX_COMPILER NAMES clang++ g++ c++ REQUIRED)
    endif ()

    set(FILAMENT_HOST_TOOLS_ARGS "")
    if (CMAKE_HOST_APPLE)
        list(APPEND FILAMENT_HOST_TOOLS_ARGS
                "-DCMAKE_OSX_DEPLOYMENT_TARGET=11.0")
    endif ()
    if (CCACHE_PROGRAM)
        list(APPEND FILAMENT_HOST_TOOLS_ARGS
                "-DCMAKE_C_COMPILER_LAUNCHER=${CCACHE_PROGRAM}"
                "-DCMAKE_CXX_COMPILER_LAUNCHER=${CCACHE_PROGRAM}")
    endif ()

    ExternalProject_Add(filament_host_tools
            PREFIX "${FILAMENT_HOST_TOOLS_PREFIX}"
            SOURCE_DIR "${FILAMENT_SOURCE_DIR}"
            BINARY_DIR "${FILAMENT_HOST_TOOLS_BUILD}"
            CMAKE_GENERATOR Ninja
            CMAKE_ARGS
            "-DCMAKE_BUILD_TYPE=Release"
            "-DCMAKE_C_COMPILER=${HOST_C_COMPILER}"
            "-DCMAKE_CXX_COMPILER=${HOST_CXX_COMPILER}"
            "-DCMAKE_MAKE_PROGRAM=${CMAKE_MAKE_PROGRAM}"
            "-DCMAKE_ARCHIVE_OUTPUT_DIRECTORY=${FILAMENT_HOST_TOOLS_OUT}/lib"
            "-DCMAKE_LIBRARY_OUTPUT_DIRECTORY=${FILAMENT_HOST_TOOLS_OUT}/lib"
            "-DCMAKE_RUNTIME_OUTPUT_DIRECTORY=${FILAMENT_HOST_TOOLS_OUT}/bin"
            "-DBUILD_SHARED_LIBS=OFF"
            "-DFILAMENT_BUILD_FILAMAT=ON"
            "-DFILAMENT_BUILD_TESTING=OFF"
            "-DFILAMENT_ENABLE_MATDBG=OFF"
            "-DFILAMENT_SKIP_SAMPLES=ON"
            "-DFILAMENT_SKIP_SDL2=ON"
            "-DFILAMENT_SUPPORTS_METAL=OFF"
            "-DFILAMENT_SUPPORTS_OPENGL=OFF"
            "-DFILAMENT_SUPPORTS_VULKAN=OFF"
            "-DFILAMENT_EXPORT_PREBUILT_EXECUTABLES_DIR=${FILAMENT_HOST_TOOLS_REL}"
            ${FILAMENT_HOST_TOOLS_ARGS}
            BUILD_COMMAND "${CMAKE_COMMAND}" --build "${FILAMENT_HOST_TOOLS_BUILD}"
            --parallel --target matc resgen cmgen filamesh mipgen uberz glslminifier
            BUILD_BYPRODUCTS "${FILAMENT_MATC}" "${FILAMENT_RESGEN}"
            "${FILAMENT_HOST_TOOLS_OUT}/bin/cmgen"
            "${FILAMENT_HOST_TOOLS_EXPORT}/ImportExecutables-Prebuilt.cmake"
            INSTALL_COMMAND ""
            UPDATE_COMMAND ""
            DOWNLOAD_COMMAND "")

    set(FILAMENT_LIBRARY_NAMES
            filament
            backend
            filaflat
            filabridge
            filament-iblprefilter
            geometry
            utils
            zstd)
    set(FILAMENT_BUILD_BYPRODUCTS
            "${FILAMENT_OUTPUT_DIR}/lib/libfilament.a")
else ()
    set(FILAMENT_MATC "${FILAMENT_OUTPUT_DIR}/bin/matc")
    set(FILAMENT_LIBRARY_NAMES
            filament
            backend
            filaflat
            filabridge
            filament-iblprefilter
            geometry
            ibl
            image
            smol-v
            utils
            zstd)
    if (NOT APPLE)
        list(INSERT FILAMENT_LIBRARY_NAMES 2 bluevk)
    endif ()
    set(FILAMENT_BUILD_BYPRODUCTS
            "${FILAMENT_MATC}"
            "${FILAMENT_OUTPUT_DIR}/lib/libfilament.a")
endif ()

set(FILAMENT_LIBRARIES "")
foreach (LIBRARY ${FILAMENT_LIBRARY_NAMES})
    add_library(mercury_filament_${LIBRARY} STATIC IMPORTED)
    set_target_properties(mercury_filament_${LIBRARY} PROPERTIES
            IMPORTED_LOCATION "${FILAMENT_OUTPUT_DIR}/lib/lib${LIBRARY}.a")
    list(APPEND FILAMENT_LIBRARIES mercury_filament_${LIBRARY})
endforeach ()

foreach (LIBRARY ${FILAMENT_LIBRARY_NAMES})
    if (NOT LIBRARY STREQUAL "filament")
        list(APPEND FILAMENT_BUILD_BYPRODUCTS
                "${FILAMENT_OUTPUT_DIR}/lib/lib${LIBRARY}.a")
    endif ()
endforeach ()

set(FILAMENT_C_COMPILER_LAUNCHER "")
set(FILAMENT_CXX_COMPILER_LAUNCHER "")
if (CCACHE_PROGRAM)
    set(FILAMENT_C_COMPILER_LAUNCHER "-DCMAKE_C_COMPILER_LAUNCHER=${CCACHE_PROGRAM}")
    set(FILAMENT_CXX_COMPILER_LAUNCHER "-DCMAKE_CXX_COMPILER_LAUNCHER=${CCACHE_PROGRAM}")
endif ()

set(FILAMENT_BUILD_TYPE "${CMAKE_BUILD_TYPE}")
if (NOT FILAMENT_BUILD_TYPE)
    set(FILAMENT_BUILD_TYPE "Release")
endif ()
string(TOUPPER "${FILAMENT_BUILD_TYPE}" FILAMENT_BUILD_TYPE_UPPER)

set(FILAMENT_PLATFORM_ARGS "")
if (EMSCRIPTEN)
    list(APPEND FILAMENT_PLATFORM_ARGS
            "-DCMAKE_TOOLCHAIN_FILE=${CMAKE_TOOLCHAIN_FILE}"
            "-DWASM=1"
            "-DFILAMENT_BUILD_FILAMAT=OFF"
            "-DFILAMENT_SUPPORTS_OPENGL=ON"
            "-DFILAMENT_SUPPORTS_VULKAN=OFF"
            "-DFILAMENT_SUPPORTS_METAL=OFF"
            "-DFILAMENT_IMPORT_PREBUILT_EXECUTABLES_DIR=${FILAMENT_HOST_TOOLS_REL}")
elseif (APPLE)
    # Use Filament's own upstream macOS deployment target (11.0) rather than
    # Mercury's 26.0 floor: Filament's Metal backend compiles with -Werror and
    # still handles PVRTC / MTLGPUFamilyMac1 deprecated in macOS 13–15+.
    # Older deployment-target static archives link cleanly into macOS 26.0
    # binaries with zero warnings.
    list(APPEND FILAMENT_PLATFORM_ARGS
            "-DCMAKE_OSX_DEPLOYMENT_TARGET=11.0"
            "-DFILAMENT_BUILD_FILAMAT=ON"
            "-DFILAMENT_SUPPORTS_METAL=ON"
            "-DFILAMENT_SUPPORTS_OPENGL=OFF"
            "-DFILAMENT_SUPPORTS_VULKAN=OFF")
    if (CMAKE_OSX_ARCHITECTURES)
        list(APPEND FILAMENT_PLATFORM_ARGS
                "-DCMAKE_OSX_ARCHITECTURES=${CMAKE_OSX_ARCHITECTURES}")
    endif ()
else ()
    list(APPEND FILAMENT_PLATFORM_ARGS
            "-DFILAMENT_BUILD_FILAMAT=ON"
            "-DFILAMENT_SUPPORTS_METAL=OFF"
            "-DFILAMENT_SUPPORTS_OPENGL=OFF"
            "-DFILAMENT_SUPPORTS_VULKAN=ON")
endif ()

set(FILAMENT_C_COMPILER "${CMAKE_C_COMPILER}")
set(FILAMENT_CXX_COMPILER "${CMAKE_CXX_COMPILER}")
set(FILAMENT_LINUX_ARGS "")
if (UNIX AND NOT APPLE AND NOT EMSCRIPTEN)
    if (NOT CMAKE_C_COMPILER_ID MATCHES "Clang" OR NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        find_program(FILAMENT_CLANG_C clang REQUIRED)
        find_program(FILAMENT_CLANG_CXX clang++ REQUIRED)
        set(FILAMENT_C_COMPILER "${FILAMENT_CLANG_C}")
        set(FILAMENT_CXX_COMPILER "${FILAMENT_CLANG_CXX}")
    endif ()

    include(CheckCXXSourceCompiles)
    check_cxx_source_compiles("
        #include <version>
        #ifndef _LIBCPP_VERSION
        #error not libc++
        #endif
        int main() { return 0; }
    " MERCURY_USING_LIBCXX)

    # Filament adds -fPIC to CMAKE_CXX_FLAGS on Linux, but not CMAKE_C_FLAGS,
    # causing C targets like libzstd.a to fail when linked into shared library
    # targets such as libmercury_editor_ffi.so on x86_64.
    list(APPEND FILAMENT_LINUX_ARGS "-DCMAKE_POSITION_INDEPENDENT_CODE=ON")
    string(STRIP "${CMAKE_C_FLAGS} -fPIC" FILAMENT_C_FLAGS)
    list(APPEND FILAMENT_LINUX_ARGS "-DCMAKE_C_FLAGS=${FILAMENT_C_FLAGS}")

    if (NOT MERCURY_USING_LIBCXX)
        # Filament defaults to -stdlib=libc++ and static libc++.a on Linux,
        # which breaks when libc++ is not installed or when Mercury and system
        # libraries link against libstdc++.
        list(APPEND FILAMENT_LINUX_ARGS "-DUSE_STATIC_LIBCXX=OFF")

        # libstdc++ 13+ no longer pulls <cstdint> transitively in Filament's
        # filamat headers, and Filament's -D_LIBCPP_ENABLE_THREAD_SAFETY_ANNOTATIONS
        # fails -Werror,-Wthread-safety-attributes against libstdc++'s std::mutex.
        # Undefining it in the per-config flags places -U after CMAKE_CXX_FLAGS.
        string(STRIP "${CMAKE_CXX_FLAGS} -include cstdint" FILAMENT_CXX_FLAGS)
        list(APPEND FILAMENT_LINUX_ARGS "-DCMAKE_CXX_FLAGS=${FILAMENT_CXX_FLAGS}")

        string(TOUPPER "${FILAMENT_BUILD_TYPE}" FILAMENT_BUILD_TYPE_UPPER)
        string(STRIP
                "${CMAKE_CXX_FLAGS_${FILAMENT_BUILD_TYPE_UPPER}} -U_LIBCPP_ENABLE_THREAD_SAFETY_ANNOTATIONS"
                FILAMENT_CONFIG_CXX_FLAGS)
        list(APPEND FILAMENT_LINUX_ARGS
                "-DCMAKE_CXX_FLAGS_${FILAMENT_BUILD_TYPE_UPPER}=${FILAMENT_CONFIG_CXX_FLAGS}")
    endif ()
endif ()

set(FILAMENT_EXT_DEPENDS "")
set(FILAMENT_BUILD_TARGETS filament filament-iblprefilter geometry)
if (EMSCRIPTEN)
    list(APPEND FILAMENT_EXT_DEPENDS filament_host_tools)
else ()
    list(PREPEND FILAMENT_BUILD_TARGETS matc)
endif ()

set(FILAMENT_COMPILER_ARGS "")
if (NOT EMSCRIPTEN)
    list(APPEND FILAMENT_COMPILER_ARGS
            "-DCMAKE_C_COMPILER=${FILAMENT_C_COMPILER}"
            "-DCMAKE_CXX_COMPILER=${FILAMENT_CXX_COMPILER}")
endif ()

ExternalProject_Add(filament_ext
        PREFIX "${FILAMENT_PREFIX}"
        SOURCE_DIR "${FILAMENT_SOURCE_DIR}"
        BINARY_DIR "${FILAMENT_BUILD_DIR}"
        DEPENDS ${FILAMENT_EXT_DEPENDS}
        CMAKE_GENERATOR Ninja
        CMAKE_ARGS
        "-DCMAKE_BUILD_TYPE=${FILAMENT_BUILD_TYPE}"
        "-DCMAKE_INSTALL_PREFIX=${FILAMENT_PREFIX}/install"
        "-DCMAKE_MAKE_PROGRAM=${CMAKE_MAKE_PROGRAM}"
        "-DCMAKE_ARCHIVE_OUTPUT_DIRECTORY=${FILAMENT_OUTPUT_DIR}/lib"
        "-DCMAKE_LIBRARY_OUTPUT_DIRECTORY=${FILAMENT_OUTPUT_DIR}/lib"
        "-DCMAKE_RUNTIME_OUTPUT_DIRECTORY=${FILAMENT_OUTPUT_DIR}/bin"
        "-DBUILD_SHARED_LIBS=OFF"
        "-DFILAMENT_BUILD_TESTING=OFF"
        "-DFILAMENT_ENABLE_MATDBG=OFF"
        "-DFILAMENT_SKIP_SAMPLES=ON"
        "-DFILAMENT_SKIP_SDL2=ON"
        ${FILAMENT_COMPILER_ARGS}
        ${FILAMENT_PLATFORM_ARGS}
        ${FILAMENT_LINUX_ARGS}
        ${FILAMENT_C_COMPILER_LAUNCHER}
        ${FILAMENT_CXX_COMPILER_LAUNCHER}
        BUILD_COMMAND "${CMAKE_COMMAND}" --build "${FILAMENT_BUILD_DIR}"
        --parallel --target ${FILAMENT_BUILD_TARGETS}
        BUILD_BYPRODUCTS ${FILAMENT_BUILD_BYPRODUCTS}
        INSTALL_COMMAND ""
        UPDATE_COMMAND ""
        DOWNLOAD_COMMAND "")

# Filament's public headers live in its source tree. The engine only includes
# filament/, backend/, utils/, geometry/ and filament-iblprefilter/, but the
# others are cheap to expose and keep upgrades painless.
set(FILAMENT_INCLUDE_DIRS
        "${FILAMENT_SOURCE_DIR}/filament/include"
        "${FILAMENT_SOURCE_DIR}/filament/backend/include"
        "${FILAMENT_SOURCE_DIR}/libs/utils/include"
        "${FILAMENT_SOURCE_DIR}/libs/filabridge/include"
        "${FILAMENT_SOURCE_DIR}/libs/filaflat/include"
        "${FILAMENT_SOURCE_DIR}/libs/geometry/include"
        "${FILAMENT_SOURCE_DIR}/libs/ibl/include"
        "${FILAMENT_SOURCE_DIR}/libs/image/include"
        "${FILAMENT_SOURCE_DIR}/libs/iblprefilter/include"
        "${FILAMENT_SOURCE_DIR}/libs/math/include"
        "${FILAMENT_SOURCE_DIR}/third_party/robin-map/include")

add_library(mercury_filament INTERFACE)
target_include_directories(mercury_filament INTERFACE ${FILAMENT_INCLUDE_DIRS})
target_link_libraries(mercury_filament INTERFACE ${FILAMENT_LIBRARIES})
if (APPLE)
    target_link_libraries(mercury_filament INTERFACE
            "-framework CoreFoundation"
            "-framework CoreVideo"
            "-framework Foundation"
            "-framework Metal"
            "-framework QuartzCore")
elseif (UNIX AND NOT EMSCRIPTEN)
    target_link_libraries(mercury_filament INTERFACE
            ${CMAKE_DL_LIBS} Threads::Threads)
endif ()
add_library(mercury::filament ALIAS mercury_filament)

# The material compiler is used by the top-level build.
set(FILAMENT_MATC "${FILAMENT_MATC}" PARENT_SCOPE)
