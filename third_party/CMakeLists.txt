# Third-party dependencies.
#
# Everything is built by this CMake project so Ninja sees every translation
# unit and can rebuild incrementally. Under Emscripten, a small host tools
# ExternalProject builds BGFX's `shaderc` compiler for the host machine.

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
# BGFX (cross-platform rendering: Metal / Vulkan / WebGL2)
# --------------------------------------------------------------------------

set(BX_AMALGAMATED ON CACHE BOOL "" FORCE)
set(BGFX_AMALGAMATED OFF CACHE BOOL "" FORCE)
set(BGFX_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(BGFX_BUILD_EXAMPLE_COMMON OFF CACHE BOOL "" FORCE)
set(BGFX_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(BGFX_INSTALL OFF CACHE BOOL "" FORCE)
set(BGFX_CUSTOM_TARGETS OFF CACHE BOOL "" FORCE)
set(BGFX_CONFIG_VIDEO OFF CACHE BOOL "" FORCE)
# Only bgfx's OpenGL renderer needs wayland-egl; Vulkan opens Wayland windows
# without it.
set(BGFX_WITH_WAYLAND OFF CACHE BOOL "" FORCE)
set(BGFX_BUILD_TOOLS_GEOMETRY OFF CACHE BOOL "" FORCE)
set(BGFX_BUILD_TOOLS_TEXTURE OFF CACHE BOOL "" FORCE)
set(BGFX_BUILD_TOOLS_BIN2C OFF CACHE BOOL "" FORCE)

if (EMSCRIPTEN)
    set(BGFX_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
    set(BGFX_BUILD_TOOLS_SHADER OFF CACHE BOOL "" FORCE)
    set(BGFX_CONFIG_MULTITHREADED OFF CACHE BOOL "" FORCE)
else ()
    set(BGFX_BUILD_TOOLS ON CACHE BOOL "" FORCE)
    set(BGFX_BUILD_TOOLS_SHADER ON CACHE BOOL "" FORCE)
    set(BGFX_CONFIG_MULTITHREADED ON CACHE BOOL "" FORCE)
endif ()

# Match bx/bgfx debug config with the engine's Debug vs Release build type.
if (CMAKE_BUILD_TYPE STREQUAL "Debug")
    set(BX_CONFIG_DEBUG ON CACHE BOOL "" FORCE)
    set(BGFX_CONFIG_DEBUG_ANNOTATION ON CACHE BOOL "" FORCE)
else ()
    set(BX_CONFIG_DEBUG OFF CACHE BOOL "" FORCE)
    set(BGFX_CONFIG_DEBUG_ANNOTATION OFF CACHE BOOL "" FORCE)
endif ()

add_subdirectory(bgfx.cmake EXCLUDE_FROM_ALL)
# Large scenes have more meshes than bgfx's default of 4096 buffers.
target_compile_definitions(bgfx PRIVATE
        BGFX_CONFIG_MAX_VERTEX_BUFFERS=32768
        BGFX_CONFIG_MAX_INDEX_BUFFERS=32768)

# One graphics API per platform. Naming one turns off the others, which bgfx
# would otherwise build too (Direct3D 11/12, OpenGL and WebGPU).
if (EMSCRIPTEN)
    target_compile_definitions(bgfx PRIVATE BGFX_CONFIG_RENDERER_OPENGLES=30)
elseif (APPLE)
    target_compile_definitions(bgfx PRIVATE BGFX_CONFIG_RENDERER_METAL=1)
else ()
    target_compile_definitions(bgfx PRIVATE BGFX_CONFIG_RENDERER_VULKAN=1)
endif ()

# bgfx.cmake links OpenGL on Linux whichever renderer is built.
foreach (_PROPERTY LINK_LIBRARIES INTERFACE_LINK_LIBRARIES)
    get_target_property(_BGFX_LIBRARIES bgfx ${_PROPERTY})
    if (_BGFX_LIBRARIES)
        list(REMOVE_ITEM _BGFX_LIBRARIES OpenGL::GL)
        set_target_properties(bgfx PROPERTIES ${_PROPERTY} "${_BGFX_LIBRARIES}")
    endif ()
endforeach ()

# No Direct3D bytecode either, so shaderc needs no Microsoft compilers.
if (TARGET shaderc)
    target_compile_definitions(shaderc PRIVATE
            SHADERC_CONFIG_HAS_D3DCOMPILER=0
            SHADERC_CONFIG_HAS_DXC=0)
endif ()

# Resolve the fetched bx/bimg/bgfx source directories for shader includes and SDK headers.
# Note: bgfx.cmake's own project(bgfx) sets bgfx_SOURCE_DIR to third_party/bgfx.cmake,
# so check the FetchContent _deps paths or in-tree checkouts explicitly.
if (EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/bgfx.cmake/bx/include/bx/bx.h")
    set(_MERCURY_BX_DIR "${CMAKE_CURRENT_SOURCE_DIR}/bgfx.cmake/bx")
elseif (EXISTS "${CMAKE_BINARY_DIR}/_deps/bx-src/include/bx/bx.h")
    set(_MERCURY_BX_DIR "${CMAKE_BINARY_DIR}/_deps/bx-src")
endif ()
if (EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/bgfx.cmake/bimg/include/bimg/bimg.h")
    set(_MERCURY_BIMG_DIR "${CMAKE_CURRENT_SOURCE_DIR}/bgfx.cmake/bimg")
elseif (EXISTS "${CMAKE_BINARY_DIR}/_deps/bimg-src/include/bimg/bimg.h")
    set(_MERCURY_BIMG_DIR "${CMAKE_BINARY_DIR}/_deps/bimg-src")
endif ()
if (EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/bgfx.cmake/bgfx/include/bgfx/bgfx.h")
    set(_MERCURY_BGFX_DIR "${CMAKE_CURRENT_SOURCE_DIR}/bgfx.cmake/bgfx")
elseif (EXISTS "${CMAKE_BINARY_DIR}/_deps/bgfx-src/include/bgfx/bgfx.h")
    set(_MERCURY_BGFX_DIR "${CMAKE_BINARY_DIR}/_deps/bgfx-src")
endif ()
set(MERCURY_BX_DIR "${_MERCURY_BX_DIR}" PARENT_SCOPE)
set(MERCURY_BIMG_DIR "${_MERCURY_BIMG_DIR}" PARENT_SCOPE)
set(MERCURY_BGFX_DIR "${_MERCURY_BGFX_DIR}" PARENT_SCOPE)

if (EMSCRIPTEN)
    include(ExternalProject)
    set(BGFX_HOST_TOOLS_PREFIX "${CMAKE_BINARY_DIR}/_deps/bgfx-host-tools")
    set(BGFX_HOST_TOOLS_BUILD "${BGFX_HOST_TOOLS_PREFIX}/build")
    set(BGFX_HOST_TOOLS_OUT "${BGFX_HOST_TOOLS_PREFIX}/out")
    if (CMAKE_HOST_WIN32)
        set(BGFX_SHADERC_EXE "${BGFX_HOST_TOOLS_OUT}/bin/shaderc.exe")
    else ()
        set(BGFX_SHADERC_EXE "${BGFX_HOST_TOOLS_OUT}/bin/shaderc")
    endif ()

    if (CMAKE_HOST_APPLE)
        set(HOST_C_COMPILER "/usr/bin/cc")
        set(HOST_CXX_COMPILER "/usr/bin/c++")
    else ()
        find_program(HOST_C_COMPILER NAMES clang gcc cc REQUIRED)
        find_program(HOST_CXX_COMPILER NAMES clang++ g++ c++ REQUIRED)
    endif ()

    set(BGFX_HOST_TOOLS_ARGS "")
    if (CMAKE_HOST_APPLE)
        list(APPEND BGFX_HOST_TOOLS_ARGS
                "-DCMAKE_OSX_DEPLOYMENT_TARGET=11.0")
    endif ()
    if (CCACHE_PROGRAM)
        list(APPEND BGFX_HOST_TOOLS_ARGS
                "-DCMAKE_C_COMPILER_LAUNCHER=${CCACHE_PROGRAM}"
                "-DCMAKE_CXX_COMPILER_LAUNCHER=${CCACHE_PROGRAM}")
    endif ()

    ExternalProject_Add(bgfx_host_tools
            PREFIX "${BGFX_HOST_TOOLS_PREFIX}"
            SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/bgfx.cmake"
            BINARY_DIR "${BGFX_HOST_TOOLS_BUILD}"
            CMAKE_GENERATOR Ninja
            CMAKE_ARGS
            "-DCMAKE_BUILD_TYPE=Release"
            "-DCMAKE_C_COMPILER=${HOST_C_COMPILER}"
            "-DCMAKE_CXX_COMPILER=${HOST_CXX_COMPILER}"
            "-DCMAKE_MAKE_PROGRAM=${CMAKE_MAKE_PROGRAM}"
            "-DCMAKE_ARCHIVE_OUTPUT_DIRECTORY=${BGFX_HOST_TOOLS_OUT}/lib"
            "-DCMAKE_LIBRARY_OUTPUT_DIRECTORY=${BGFX_HOST_TOOLS_OUT}/lib"
            "-DCMAKE_RUNTIME_OUTPUT_DIRECTORY=${BGFX_HOST_TOOLS_OUT}/bin"
            "-DBX_DIR=${_MERCURY_BX_DIR}"
            "-DBIMG_DIR=${_MERCURY_BIMG_DIR}"
            "-DBGFX_DIR=${_MERCURY_BGFX_DIR}"
            "-DBX_AMALGAMATED=ON"
            "-DBGFX_BUILD_EXAMPLES=OFF"
            "-DBGFX_BUILD_EXAMPLE_COMMON=OFF"
            "-DBGFX_BUILD_TESTS=OFF"
            "-DBGFX_INSTALL=OFF"
            "-DBGFX_CUSTOM_TARGETS=OFF"
            "-DBGFX_CONFIG_VIDEO=OFF"
            "-DBGFX_BUILD_TOOLS=ON"
            "-DBGFX_BUILD_TOOLS_SHADER=ON"
            "-DBGFX_BUILD_TOOLS_GEOMETRY=OFF"
            "-DBGFX_BUILD_TOOLS_TEXTURE=OFF"
            "-DBGFX_BUILD_TOOLS_BIN2C=OFF"
            ${BGFX_HOST_TOOLS_ARGS}
            BUILD_COMMAND "${CMAKE_COMMAND}" --build "${BGFX_HOST_TOOLS_BUILD}"
            --parallel --target shaderc
            BUILD_BYPRODUCTS "${BGFX_SHADERC_EXE}"
            INSTALL_COMMAND ""
            UPDATE_COMMAND ""
            DOWNLOAD_COMMAND "")

    add_executable(mercury_shaderc IMPORTED GLOBAL)
    set_target_properties(mercury_shaderc PROPERTIES
            IMPORTED_LOCATION "${BGFX_SHADERC_EXE}")
    add_dependencies(mercury_shaderc bgfx_host_tools)
    set(BGFX_SHADERC "${BGFX_SHADERC_EXE}" PARENT_SCOPE)
    set(BGFX_SHADERC_TARGET "mercury_shaderc" PARENT_SCOPE)
else ()
    set(BGFX_SHADERC "$<TARGET_FILE:shaderc>" PARENT_SCOPE)
    set(BGFX_SHADERC_TARGET "shaderc" PARENT_SCOPE)
endif ()

add_library(mercury_bgfx INTERFACE)
target_link_libraries(mercury_bgfx INTERFACE bgfx bimg bx)
target_include_directories(mercury_bgfx INTERFACE
        "${_MERCURY_BGFX_DIR}/include"
        "${_MERCURY_BIMG_DIR}/include"
        "${_MERCURY_BX_DIR}/include")
if (WIN32)
    target_include_directories(mercury_bgfx INTERFACE "${_MERCURY_BX_DIR}/include/compat/msvc")
elseif (APPLE)
    target_include_directories(mercury_bgfx INTERFACE "${_MERCURY_BX_DIR}/include/compat/osx")
elseif (UNIX AND NOT EMSCRIPTEN)
    target_include_directories(mercury_bgfx INTERFACE "${_MERCURY_BX_DIR}/include/compat/linux")
endif ()
add_library(mercury::bgfx ALIAS mercury_bgfx)

# --------------------------------------------------------------------------
# Zstandard (zstd) for .mpack archive & solid block compression
# --------------------------------------------------------------------------

set(ZSTD_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
set(ZSTD_BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(ZSTD_BUILD_STATIC ON CACHE BOOL "" FORCE)
set(ZSTD_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(ZSTD_LEGACY_SUPPORT OFF CACHE BOOL "" FORCE)
if (EMSCRIPTEN)
    set(ZSTD_MULTITHREAD_SUPPORT OFF CACHE BOOL "" FORCE)
else ()
    set(ZSTD_MULTITHREAD_SUPPORT ON CACHE BOOL "" FORCE)
endif ()
add_subdirectory(zstd/build/cmake EXCLUDE_FROM_ALL)
if (TARGET libzstd_static)
    set_target_properties(libzstd_static PROPERTIES
            OUTPUT_NAME mercury_zstd
            POSITION_INDEPENDENT_CODE ON)
endif ()
add_library(mercury_zstd INTERFACE)
target_link_libraries(mercury_zstd INTERFACE libzstd_static)
target_include_directories(mercury_zstd INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/zstd/lib")
