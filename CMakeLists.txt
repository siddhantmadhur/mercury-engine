# Mercury Engine
#
# One build system: CMake + Ninja. The engine, the editor, the tests and the
# third-party dependencies all build from this tree. Run
#
#   cmake --preset release
#   cmake --build --preset release
#
# from the repository root. Build outputs stay in build/<preset>/, which is
# ignored by git. See cmake/MercuryGame.cmake for building a game whose
# gameplay is C++.

cmake_minimum_required(VERSION 3.25)

# The engine's runtime floor is macOS 26.0: std::from_chars for floating point
# is only available from 26.0 in Apple's libc++.
# Set this before project() so every compiler invocation is stamped with it.
if (APPLE AND NOT DEFINED CMAKE_OSX_DEPLOYMENT_TARGET)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "26.0" CACHE STRING
            "Minimum supported macOS version")
endif ()

project(MercuryEngine VERSION 1.0.0 LANGUAGES C CXX ASM)

# Use lld on Linux when available: linking ~15+ static test/editor/example
# binaries against BGFX, Jolt, Assimp and Go is 5-10x faster than
# single-threaded GNU BFD ld.
if (UNIX AND NOT APPLE AND NOT EMSCRIPTEN)
    find_program(MERCURY_LLD_LINKER NAMES ld.lld lld)
    if (MERCURY_LLD_LINKER)
        add_link_options(-fuse-ld=lld)
        message(STATUS "Using lld linker: ${MERCURY_LLD_LINKER}")
    endif ()
endif ()

option(MERCURY_ENABLE_PCH "Enable precompiled headers for faster C++ builds" ON)
option(MERCURY_ENABLE_COVERAGE
        "Enable LLVM source-based code coverage for Mercury targets" OFF)
set(MERCURY_HAS_COVERAGE_FLAG OFF)
if (MERCURY_ENABLE_COVERAGE)
    if (NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        message(FATAL_ERROR
                "MERCURY_ENABLE_COVERAGE requires Clang (detected: ${CMAKE_CXX_COMPILER_ID})")
    endif ()
    set(MERCURY_HAS_COVERAGE_FLAG ON)
endif ()

# One version source. The generated version.h is what every engine component,
# the extension ABI check and the SDK's package version use. A non-release
# build carries a -dev suffix; Release builds pick up the release tag when
# present (e.g. release/1.0 or 1.0-rc.1). Extension compatibility compares
# major.minor, so pre-release/tag suffixes never reject a module.
set(MERCURY_RELEASE_TAG "" CACHE STRING
        "Optional release tag override (stamps version on any build type)")
include(cmake/MercuryVersion.cmake)
mercury_resolve_version("${CMAKE_CURRENT_SOURCE_DIR}" "${PROJECT_VERSION}"
        "${CMAKE_BUILD_TYPE}" MERCURY_VERSION_STRING MERCURY_VERSION_TAG
        MERCURY_GIT_COMMIT)
if (CMAKE_BUILD_TYPE)
    set(MERCURY_BUILD_TYPE_STRING "${CMAKE_BUILD_TYPE}")
else ()
    set(MERCURY_BUILD_TYPE_STRING "Default")
endif ()
if (EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/.git/HEAD")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
            "${CMAKE_CURRENT_SOURCE_DIR}/.git/HEAD")
endif ()
set(MERCURY_GENERATED_DIR "${CMAKE_BINARY_DIR}/generated")
file(MAKE_DIRECTORY "${MERCURY_GENERATED_DIR}/mercury")
configure_file("${CMAKE_CURRENT_SOURCE_DIR}/cmake/version.h.in"
        "${MERCURY_GENERATED_DIR}/mercury/version.h" @ONLY)

# The engine may be built as the top-level project or added to a game with
# add_subdirectory(); this stays the engine checkout either way.
set(MERCURY_ENGINE_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")

option(MERCURY_BUILD_EXAMPLES "Build the example games" ${PROJECT_IS_TOP_LEVEL})
option(MERCURY_BUILD_TESTS "Build the unit tests" ${PROJECT_IS_TOP_LEVEL})
option(MERCURY_BUILD_EDITOR "Build mercury_editor" ${PROJECT_IS_TOP_LEVEL})

if (EMSCRIPTEN)
    # Web builds target games only (no desktop editor or GTest host suite).
    set(MERCURY_BUILD_EDITOR OFF CACHE BOOL "Build mercury_editor" FORCE)
    set(MERCURY_BUILD_TESTS OFF CACHE BOOL "Build the unit tests" FORCE)
endif ()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")

# Everything lands in a few predictable folders, which keeps the editor's
# Build/Play and `mercury editor package` independent of the generator.
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")
foreach (CONFIG Debug Release RelWithDebInfo MinSizeRel)
    string(TOUPPER "${CONFIG}" CONFIG_UPPER)
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_${CONFIG_UPPER} "${CMAKE_BINARY_DIR}/bin")
    set(CMAKE_LIBRARY_OUTPUT_DIRECTORY_${CONFIG_UPPER} "${CMAKE_BINARY_DIR}/lib")
    set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY_${CONFIG_UPPER} "${CMAKE_BINARY_DIR}/lib")
endforeach ()

set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
if (MERCURY_BUILD_EDITOR AND NOT EMSCRIPTEN)
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)
endif ()

# Keep library names stable between configurations. Assimp otherwise injects a
# "d" suffix into Debug builds, which would change the archives the editor and
# package script look for.
set(CMAKE_DEBUG_POSTFIX "" CACHE STRING "Suffix for Debug libraries" FORCE)

# ccache makes recompiling the engine, the editor and the dependencies cheap
# across build directories and branches. It is optional: without it CMake
# simply invokes the compiler directly.
find_program(CCACHE_PROGRAM ccache HINTS "/opt/homebrew/bin" "/usr/local/bin")
if (CCACHE_PROGRAM AND NOT DEFINED CMAKE_C_COMPILER_LAUNCHER)
    set(CMAKE_C_COMPILER_LAUNCHER "${CCACHE_PROGRAM}" CACHE STRING
            "C compiler launcher")
endif ()
if (CCACHE_PROGRAM AND NOT DEFINED CMAKE_CXX_COMPILER_LAUNCHER)
    set(CMAKE_CXX_COMPILER_LAUNCHER "${CCACHE_PROGRAM}" CACHE STRING
            "C++ compiler launcher")
endif ()

if (APPLE AND NOT EMSCRIPTEN)
    list(APPEND CMAKE_PREFIX_PATH "/opt/homebrew" "/usr/local")
endif ()

if (NOT EMSCRIPTEN)
    find_package(Threads REQUIRED)
    # Optional Intel Embree 4 for fast SIMD/NEON multi-bounce GI probe baking.
    # When absent (e.g. minimal CI or Web), Mercury falls back to Jolt's BVH.
    find_package(embree 4 QUIET)
endif ()

# --------------------------------------------------------------------------
# Third-party dependencies
#
# Everything is compiled inside this CMake project so Ninja gets one
# incremental target per file.
# --------------------------------------------------------------------------

add_subdirectory(third_party)

# Header-only FlatBuffers runtime + generated cross-language binary schemas.
add_library(mercury_fbs_headers INTERFACE)
target_include_directories(mercury_fbs_headers SYSTEM INTERFACE
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/flatbuffers/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/generated/fbs")

include(cmake/MercuryWeb.cmake)
include(cmake/MercuryGame.cmake)

# --------------------------------------------------------------------------
# Engine
# --------------------------------------------------------------------------

file(GLOB_RECURSE MERCURY_ENGINE_SOURCES CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/mercury/*.cc"
        "${CMAKE_CURRENT_SOURCE_DIR}/mercury/*.c")
list(REMOVE_ITEM MERCURY_ENGINE_SOURCES
        "${CMAKE_CURRENT_SOURCE_DIR}/mercury/player/main.cc")

add_library(mercury STATIC ${MERCURY_ENGINE_SOURCES})

if (APPLE AND NOT EMSCRIPTEN)
    set_source_files_properties(
            "${CMAKE_CURRENT_SOURCE_DIR}/mercury/application/bgfx/metal_surface_darwin.cc"
            PROPERTIES COMPILE_OPTIONS "-x;objective-c++;-fobjc-arc" SKIP_PRECOMPILE_HEADERS ON)
endif ()

target_compile_features(mercury PUBLIC cxx_std_20)
target_include_directories(mercury PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/mercury"
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party"
        "${MERCURY_GENERATED_DIR}"
        "${MERCURY_GENERATED_DIR}/mercury")
target_include_directories(mercury PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/assimp/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/assimp"
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/assimp/contrib/zlib"
        "${CMAKE_CURRENT_BINARY_DIR}/third_party/assimp/contrib/zlib")
target_compile_definitions(mercury PUBLIC
        MERCURY_ENGINE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
        MERCURY_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
        MERCURY_BUILD_DIR="${CMAKE_BINARY_DIR}"
        MERCURY_MATERIAL_PATH="${CMAKE_BINARY_DIR}/materials"
        MERCURY_ASSET_PATH="${CMAKE_CURRENT_SOURCE_DIR}/examples/assets"
        MERCURY_UI_RESOURCE_PATH="${CMAKE_CURRENT_SOURCE_DIR}/mercury/ui/resources"
        MERCURY_GRAPHICS_BGFX=1
        # glfw3.h includes the system's OpenGL header unless told not to.
        GLFW_INCLUDE_NONE=1
        GLM_FORCE_DEPTH_ZERO_TO_ONE=1)

if (EMSCRIPTEN)
    target_compile_definitions(mercury PUBLIC
            MERCURY_GRAPHICS_WEBGL=1
            MERCURY_PLATFORM_WEB=1)
    target_compile_options(mercury PUBLIC $<$<COMPILE_LANGUAGE:CXX>:-fwasm-exceptions>)
elseif (APPLE)
    target_compile_definitions(mercury PUBLIC
            MERCURY_GRAPHICS_METAL=1
            MERCURY_PLATFORM_MACOS=1)
elseif (WIN32)
    target_compile_definitions(mercury PUBLIC
            MERCURY_GRAPHICS_VULKAN=1
            MERCURY_PLATFORM_WINDOWS=1)
else ()
    target_compile_definitions(mercury PUBLIC
            MERCURY_GRAPHICS_VULKAN=1
            MERCURY_PLATFORM_LINUX=1)
endif ()

target_link_libraries(mercury PUBLIC
        mercury_entt
        mercury_fbs_headers
        mercury_glm
        mercury_jolt
        mercury_meshoptimizer
        mercury_miniaudio
        mercury_stb
        mercury_nanosvg
        tinyxml2
        mercury_yoga
        assimp
        zlibstatic
        mercury_zstd
        glfw
        mercury_bgfx)

if (NOT EMSCRIPTEN)
    target_link_libraries(mercury PUBLIC Threads::Threads)
endif ()

# toml++ stays private: no public engine header includes it, so SDK installs
# and consumers never see it.
target_link_libraries(mercury PRIVATE mercury_tomlplusplus)

# JSON for the introspection API (mercury/introspection): same arrangement —
# built only inside the engine's implementation files, so the SDK surface
# keeps plain std::string results.
target_link_libraries(mercury PRIVATE nlohmann_json::nlohmann_json)

if (NOT EMSCRIPTEN AND TARGET embree)
    target_link_libraries(mercury PUBLIC embree)
    target_compile_definitions(mercury PRIVATE MERCURY_HAS_EMBREE=1)
    set(MERCURY_HAS_EMBREE_FLAG ON)
else ()
    target_compile_definitions(mercury PRIVATE MERCURY_HAS_EMBREE=0)
    set(MERCURY_HAS_EMBREE_FLAG OFF)
endif ()
if (NOT EMSCRIPTEN AND TARGET sentry)
    target_link_libraries(mercury PRIVATE sentry)
    target_compile_definitions(mercury PRIVATE MERCURY_HAS_SENTRY=1)
    set(MERCURY_HAS_SENTRY_FLAG ON)
else ()
    target_compile_definitions(mercury PRIVATE MERCURY_HAS_SENTRY=0)
    set(MERCURY_HAS_SENTRY_FLAG OFF)
endif ()

if (APPLE AND NOT EMSCRIPTEN)
    target_compile_options(mercury PRIVATE -Wno-deprecated-declarations)
    target_link_libraries(mercury PUBLIC
            "-framework AppKit"
            "-framework Cocoa"
            "-framework CoreFoundation"
            "-framework CoreVideo"
            "-framework IOKit"
            "-framework IOSurface"
            "-framework Metal"
            "-framework QuartzCore"
            "-lobjc")
elseif (UNIX AND NOT EMSCRIPTEN)
    target_link_libraries(mercury PUBLIC ${CMAKE_DL_LIBS})
endif ()

if (MERCURY_ENABLE_COVERAGE)
    target_compile_options(mercury PRIVATE -fprofile-instr-generate -fcoverage-mapping)
    target_link_options(mercury PUBLIC -fprofile-instr-generate)
endif ()

if (MERCURY_ENABLE_PCH AND NOT EMSCRIPTEN)
    target_precompile_headers(mercury PRIVATE
            $<$<COMPILE_LANGUAGE:CXX>:<algorithm>>
            $<$<COMPILE_LANGUAGE:CXX>:<chrono>>
            $<$<COMPILE_LANGUAGE:CXX>:<cstdint>>
            $<$<COMPILE_LANGUAGE:CXX>:<filesystem>>
            $<$<COMPILE_LANGUAGE:CXX>:<format>>
            $<$<COMPILE_LANGUAGE:CXX>:<functional>>
            $<$<COMPILE_LANGUAGE:CXX>:<map>>
            $<$<COMPILE_LANGUAGE:CXX>:<memory>>
            $<$<COMPILE_LANGUAGE:CXX>:<optional>>
            $<$<COMPILE_LANGUAGE:CXX>:<string>>
            $<$<COMPILE_LANGUAGE:CXX>:<string_view>>
            $<$<COMPILE_LANGUAGE:CXX>:<unordered_map>>
            $<$<COMPILE_LANGUAGE:CXX>:<vector>>
            $<$<COMPILE_LANGUAGE:CXX>:<glm/glm.hpp>>
            $<$<COMPILE_LANGUAGE:CXX>:<entt/entt.hpp>>)
endif ()

include(cmake/Go.cmake)
include(cmake/MercuryShaders.cmake)

# BGFX compiled shaders (<name>.<backend>.shbin). Both native and WebGL2
# shaders are build-time products; the player and editor read them from
# ${CMAKE_BINARY_DIR}/materials when running from the build tree.
set(MERCURY_SHADER_DIR "${CMAKE_CURRENT_SOURCE_DIR}/mercury/shaders")
file(GLOB MERCURY_ALL_SHADER_SOURCES CONFIGURE_DEPENDS
        "${MERCURY_SHADER_DIR}/vs_*.sc"
        "${MERCURY_SHADER_DIR}/fs_*.sc"
        "${MERCURY_SHADER_DIR}/cs_*.sc")
file(GLOB MERCURY_SHADER_HEADERS CONFIGURE_DEPENDS
        "${MERCURY_SHADER_DIR}/*.sh")
set(MERCURY_SHADER_VARYING "${MERCURY_SHADER_DIR}/varying.def.sc")
set(MERCURY_SHADER_INCLUDES
        "${MERCURY_SHADER_DIR}"
        "${MERCURY_BGFX_DIR}/src")

# WebGL2 (300_es) uses the Forward+ pipeline and fragment-based IBL, skipping
# compute shaders and deferred-only screen-space passes.
set(MERCURY_WEB_SHADER_SOURCES "")
foreach (_SHADER ${MERCURY_ALL_SHADER_SOURCES})
    get_filename_component(_NAME "${_SHADER}" NAME_WE)
    if (_NAME MATCHES "^cs_")
        continue()
    endif ()
    if (_NAME MATCHES "^fs_(gbuffer|deferred|contact_shadows|ssr)")
        continue()
    endif ()
    list(APPEND MERCURY_WEB_SHADER_SOURCES "${_SHADER}")
endforeach ()

set(MERCURY_MATERIAL_OUTPUT_DIR "${CMAKE_BINARY_DIR}/materials")
set(MERCURY_MATERIAL_OUTPUTS "")
if (EMSCRIPTEN)
    mercury_compile_bgfx_shaders(
            OUTPUT_DIR "${MERCURY_MATERIAL_OUTPUT_DIR}"
            PLATFORM asm.js
            PROFILE 300_es
            SUFFIX essl
            SHADERS ${MERCURY_WEB_SHADER_SOURCES}
            VARYING_DEF "${MERCURY_SHADER_VARYING}"
            INCLUDE_DIRS ${MERCURY_SHADER_INCLUDES}
            DEPENDS ${MERCURY_SHADER_HEADERS}
            OUT_FILES_VAR MERCURY_MATERIAL_OUTPUTS)
elseif (APPLE)
    mercury_compile_bgfx_shaders(
            OUTPUT_DIR "${MERCURY_MATERIAL_OUTPUT_DIR}"
            PLATFORM osx
            PROFILE metal
            SUFFIX mtl
            SHADERS ${MERCURY_ALL_SHADER_SOURCES}
            VARYING_DEF "${MERCURY_SHADER_VARYING}"
            INCLUDE_DIRS ${MERCURY_SHADER_INCLUDES}
            DEPENDS ${MERCURY_SHADER_HEADERS}
            OUT_FILES_VAR MERCURY_MATERIAL_OUTPUTS)
else ()
    if (WIN32)
        set(_MERCURY_SHADER_PLATFORM windows)
    else ()
        set(_MERCURY_SHADER_PLATFORM linux)
    endif ()
    mercury_compile_bgfx_shaders(
            OUTPUT_DIR "${MERCURY_MATERIAL_OUTPUT_DIR}"
            PLATFORM ${_MERCURY_SHADER_PLATFORM}
            PROFILE spirv
            SUFFIX spv
            SHADERS ${MERCURY_ALL_SHADER_SOURCES}
            VARYING_DEF "${MERCURY_SHADER_VARYING}"
            INCLUDE_DIRS ${MERCURY_SHADER_INCLUDES}
            DEPENDS ${MERCURY_SHADER_HEADERS}
            OUT_FILES_VAR MERCURY_MATERIAL_OUTPUTS)
endif ()

add_custom_target(mercury_materials ALL DEPENDS ${MERCURY_MATERIAL_OUTPUTS})
add_dependencies(mercury mercury_materials)

if (NOT EMSCRIPTEN)
    # Also precompile WebGL2 shaders in host builds so the editor can package
    # Web builds even from a desktop checkout/app bundle.
    set(MERCURY_WEB_MATERIAL_OUTPUT_DIR "${CMAKE_BINARY_DIR}/materials_web")
    mercury_compile_bgfx_shaders(
            OUTPUT_DIR "${MERCURY_WEB_MATERIAL_OUTPUT_DIR}"
            PLATFORM asm.js
            PROFILE 300_es
            SUFFIX essl
            SHADERS ${MERCURY_WEB_SHADER_SOURCES}
            VARYING_DEF "${MERCURY_SHADER_VARYING}"
            INCLUDE_DIRS ${MERCURY_SHADER_INCLUDES}
            DEPENDS ${MERCURY_SHADER_HEADERS}
            OUT_FILES_VAR MERCURY_WEB_MATERIAL_OUTPUTS)
    add_custom_target(mercury_materials_web ALL DEPENDS ${MERCURY_WEB_MATERIAL_OUTPUTS})
endif ()

# --------------------------------------------------------------------------
# Player and tools
# --------------------------------------------------------------------------

add_executable(mercury_player mercury/player/main.cc)
target_link_libraries(mercury_player PRIVATE mercury)
if (EMSCRIPTEN)
    mercury_apply_emscripten_link_options(mercury_player)
elseif (APPLE)
    target_link_options(mercury_player PRIVATE
            $<$<OR:$<CONFIG:Release>,$<CONFIG:MinSizeRel>>:-Wl,-dead_strip>)
endif ()

if (NOT EMSCRIPTEN)
    add_executable(mercury_model_info tools/model_info.cc)
    target_link_libraries(mercury_model_info PRIVATE
            mercury nlohmann_json::nlohmann_json)

    add_subdirectory(tools/model_cook)

    set(MERCURY_RUNTIME_HOST_CORE_SOURCES
            runtime_host/host_audio.cc
            runtime_host/host_renderer.cc
            runtime_host/host_scene.cc
            runtime_host/host_ui.cc
            runtime_host/shm_ring.cc
            runtime_host/worker_session.cc)
    if (WIN32)
        list(APPEND MERCURY_RUNTIME_HOST_CORE_SOURCES
                runtime_host/ipc_transport_win.cc)
    else ()
        list(APPEND MERCURY_RUNTIME_HOST_CORE_SOURCES
                runtime_host/ipc_transport_posix.cc)
    endif ()
    add_executable(mercury_runtime_host
            runtime_host/main.cc
            ${MERCURY_RUNTIME_HOST_CORE_SOURCES})
    target_include_directories(mercury_runtime_host PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/runtime_host")
    target_link_libraries(mercury_runtime_host PRIVATE
            mercury
            nlohmann_json::nlohmann_json)
    if (APPLE)
        target_link_libraries(mercury_runtime_host PRIVATE
                "-framework CoreFoundation"
                "-framework CoreVideo"
                "-framework Foundation"
                "-framework IOSurface")
        target_link_options(mercury_runtime_host PRIVATE
                $<$<OR:$<CONFIG:Release>,$<CONFIG:MinSizeRel>>:-Wl,-dead_strip>)
    endif ()
endif ()

# --------------------------------------------------------------------------
# Editor Core (toolkit-independent model, scene controller, VCS, RPC host)
# --------------------------------------------------------------------------

if (MERCURY_BUILD_EDITOR)
    set(MERCURY_EDITOR_CORE_SOURCES
            "${CMAKE_CURRENT_SOURCE_DIR}/editor/animator_window.cc"
            "${CMAKE_CURRENT_SOURCE_DIR}/editor/asset_preview_renderer.cc"
            "${CMAKE_CURRENT_SOURCE_DIR}/editor/console.cc"
            "${CMAKE_CURRENT_SOURCE_DIR}/editor/editor_scene.cc"
            "${CMAKE_CURRENT_SOURCE_DIR}/editor/editor_settings.cc"
            "${CMAKE_CURRENT_SOURCE_DIR}/editor/editor_version.cc"
            "${CMAKE_CURRENT_SOURCE_DIR}/editor/git_vcs.cc"
            "${CMAKE_CURRENT_SOURCE_DIR}/editor/input_actions_codegen_util.cc"
            "${CMAKE_CURRENT_SOURCE_DIR}/editor/input_actions_window.cc"
            "${CMAKE_CURRENT_SOURCE_DIR}/editor/lore_vcs.cc"
            "${CMAKE_CURRENT_SOURCE_DIR}/editor/pack_dependencies.cc"
            "${CMAKE_CURRENT_SOURCE_DIR}/editor/play_session.cc"
            "${CMAKE_CURRENT_SOURCE_DIR}/editor/project_scaffold.cc"
            "${CMAKE_CURRENT_SOURCE_DIR}/editor/project_trust.cc"
            "${CMAKE_CURRENT_SOURCE_DIR}/editor/release_build.cc"
            "${CMAKE_CURRENT_SOURCE_DIR}/editor/scene_view.cc"
            "${CMAKE_CURRENT_SOURCE_DIR}/editor/templates.cc"
            "${CMAKE_CURRENT_SOURCE_DIR}/editor/ui_builder.cc"
            "${CMAKE_CURRENT_SOURCE_DIR}/editor/updater.cc"
            "${CMAKE_CURRENT_SOURCE_DIR}/editor/vcs_backend.cc")
    file(GLOB MERCURY_RPC_HOST_SOURCES CONFIGURE_DEPENDS
            "${CMAKE_CURRENT_SOURCE_DIR}/editor/rpc/*.cc")

    add_library(mercury_editor_core STATIC
            ${MERCURY_EDITOR_CORE_SOURCES}
            ${MERCURY_RPC_HOST_SOURCES})
    target_include_directories(mercury_editor_core PUBLIC
            "${CMAKE_CURRENT_SOURCE_DIR}/editor")
    target_link_libraries(mercury_editor_core PUBLIC mercury)
    add_dependencies(mercury_editor_core mercury_rpc_go_build)
    # lore_vcs.cc parses .lore/config.toml with toml++; the library is internal
    # (not installed), so the PRIVATE link keeps toml++ out of the SDK surface.
    target_link_libraries(mercury_editor_core PRIVATE mercury_tomlplusplus)
    # The RPC host: Go gRPC c-archive, tool registry, settings plumbing, and
    # per-process instance descriptor management.
    target_link_libraries(mercury_editor_core PRIVATE mercury_rpc_go)
    # Tool handlers pass nlohmann::json values around; the library is internal
    # to the editor (not installed as a link dependency), like toml++ above.
    target_link_libraries(mercury_editor_core PRIVATE nlohmann_json::nlohmann_json)
    if (MERCURY_ENABLE_COVERAGE)
        target_compile_options(mercury_editor_core PRIVATE
                -fprofile-instr-generate -fcoverage-mapping)
    endif ()
    if (MERCURY_ENABLE_PCH AND NOT EMSCRIPTEN)
        target_precompile_headers(mercury_editor_core PRIVATE
                $<$<COMPILE_LANGUAGE:CXX>:<algorithm>>
                $<$<COMPILE_LANGUAGE:CXX>:<filesystem>>
                $<$<COMPILE_LANGUAGE:CXX>:<format>>
                $<$<COMPILE_LANGUAGE:CXX>:<functional>>
                $<$<COMPILE_LANGUAGE:CXX>:<memory>>
                $<$<COMPILE_LANGUAGE:CXX>:<optional>>
                $<$<COMPILE_LANGUAGE:CXX>:<string>>
                $<$<COMPILE_LANGUAGE:CXX>:<vector>>
                $<$<COMPILE_LANGUAGE:CXX>:<glm/glm.hpp>>
                $<$<COMPILE_LANGUAGE:CXX>:<entt/entt.hpp>>)
    endif ()
    file(GLOB MERCURY_RPC_TOOL_SOURCES CONFIGURE_DEPENDS
            "${CMAKE_CURRENT_SOURCE_DIR}/editor/rpc/tools/*.cc")
    add_library(mercury_rpc_tools OBJECT ${MERCURY_RPC_TOOL_SOURCES})
    target_include_directories(mercury_rpc_tools PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/editor")
    target_link_libraries(mercury_rpc_tools PRIVATE
            mercury_editor_core nlohmann_json::nlohmann_json)
    if (TARGET mercury_examples_index)
        add_dependencies(mercury_rpc_tools mercury_examples_index)
        target_compile_definitions(mercury_rpc_tools PRIVATE
                MERCURY_EXAMPLES_INDEX_PATH="${MERCURY_EXAMPLES_INDEX_FILE}")
    endif ()
    if (MERCURY_ENABLE_COVERAGE)
        target_compile_options(mercury_rpc_tools PRIVATE
                -fprofile-instr-generate -fcoverage-mapping)
    endif ()
    if (MERCURY_ENABLE_PCH AND NOT EMSCRIPTEN)
        target_precompile_headers(mercury_rpc_tools PRIVATE
                $<$<COMPILE_LANGUAGE:CXX>:<algorithm>>
                $<$<COMPILE_LANGUAGE:CXX>:<filesystem>>
                $<$<COMPILE_LANGUAGE:CXX>:<format>>
                $<$<COMPILE_LANGUAGE:CXX>:<memory>>
                $<$<COMPILE_LANGUAGE:CXX>:<string>>
                $<$<COMPILE_LANGUAGE:CXX>:<vector>>
                $<$<COMPILE_LANGUAGE:CXX>:<glm/glm.hpp>>
                $<$<COMPILE_LANGUAGE:CXX>:<entt/entt.hpp>>
                $<$<COMPILE_LANGUAGE:CXX>:<nlohmann/json.hpp>>)
    endif ()

    file(GLOB MERCURY_RPC_GUIDE_TEMPLATES CONFIGURE_DEPENDS
            "${CMAKE_CURRENT_SOURCE_DIR}/editor/rpc/guides/*.md")
    set(MERCURY_RPC_GUIDES_CC
            "${CMAKE_CURRENT_BINARY_DIR}/generated/rpc_guide_templates.cc")
    add_custom_command(
            OUTPUT "${MERCURY_RPC_GUIDES_CC}"
            COMMAND "${CMAKE_COMMAND}"
                    "-DGUIDES_DIR=${CMAKE_CURRENT_SOURCE_DIR}/editor/rpc/guides"
                    "-DOUTPUT=${MERCURY_RPC_GUIDES_CC}"
                    -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/EmbedRpcGuides.cmake"
            DEPENDS ${MERCURY_RPC_GUIDE_TEMPLATES}
                    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/EmbedRpcGuides.cmake"
            COMMENT "Embedding the RPC guide templates"
            VERBATIM)
    target_sources(mercury_rpc_tools PRIVATE "${MERCURY_RPC_GUIDES_CC}")

    function(mercury_link_rpc_tools TARGET)
        target_sources(${TARGET} PRIVATE $<TARGET_OBJECTS:mercury_rpc_tools>)
    endfunction()
endif ()

# --------------------------------------------------------------------------
# Editor (C ABI FFI bridge + Rust GPUI frontend)
# --------------------------------------------------------------------------

if (MERCURY_BUILD_EDITOR)
    add_library(mercury_editor_ffi SHARED
            "${CMAKE_CURRENT_SOURCE_DIR}/editor/ffi/mercury_editor_ffi.cc")
    mercury_link_rpc_tools(mercury_editor_ffi)
    target_include_directories(mercury_editor_ffi PUBLIC
            "${CMAKE_CURRENT_SOURCE_DIR}/editor/ffi")
    target_link_libraries(mercury_editor_ffi PRIVATE
            mercury_editor_core
            nlohmann_json::nlohmann_json)
    set_target_properties(mercury_editor_ffi PROPERTIES
            C_VISIBILITY_PRESET hidden
            CXX_VISIBILITY_PRESET hidden
            VISIBILITY_INLINES_HIDDEN ON)
    if (APPLE)
        set_target_properties(mercury_editor_ffi PROPERTIES
                INSTALL_RPATH "@loader_path"
                BUILD_WITH_INSTALL_RPATH ON)
    endif ()
    add_dependencies(mercury_editor_ffi mercury_materials)
    include(cmake/RustGpui.cmake)
endif ()

# --------------------------------------------------------------------------
# Examples
# --------------------------------------------------------------------------

if (MERCURY_BUILD_EXAMPLES)
    foreach (_MERCURY_EXAMPLE
            cpp_hello
            roll_a_ball
            pong
            breakout
            space_invaders
            monkey_ball)
        mercury_add_game(${_MERCURY_EXAMPLE}
                PROJECT "${CMAKE_CURRENT_SOURCE_DIR}/examples/${_MERCURY_EXAMPLE}")
    endforeach ()
endif ()

# --------------------------------------------------------------------------
# Tests
# --------------------------------------------------------------------------

if (MERCURY_BUILD_TESTS)
    enable_testing()
    include(GoogleTest)
    set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
    set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)
    add_subdirectory(third_party/googletest EXCLUDE_FROM_ALL)

    set(MERCURY_TEST_CACHE_DIR "${CMAKE_BINARY_DIR}/test_cache")
    # The benchmark project holds the large models some tests import; they skip
    # when it is missing. The MERCURY_BENCHMARK_DIR environment variable
    # overrides this at run time.
    set(MERCURY_BENCHMARK_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../benchmark" CACHE PATH
            "Folder of the benchmark project (models and maps) used by tests")
    set(MERCURY_TEST_TARGETS "")

    # mercury_add_test(<target> [EDITOR] [DISCOVER] <sources...>)
    #
    # EDITOR marks tests that link mercury_editor_core and its RPC tool handlers.
    # DISCOVER registers each GoogleTest case as its own CTest entry so slow
    # integration/GPU tests run in parallel across cores; fast unit binaries
    # omit it and run in a single process to avoid hundreds of process spawns.
    function(mercury_add_test TARGET)
        cmake_parse_arguments(TEST "EDITOR;DISCOVER;CUSTOM_DISCOVER" "" "" ${ARGN})
        add_executable(${TARGET} ${TEST_UNPARSED_ARGUMENTS})
        target_compile_definitions(${TARGET} PRIVATE
                MERCURY_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
                MERCURY_TEST_CACHE_DIR="${MERCURY_TEST_CACHE_DIR}"
                MERCURY_BENCHMARK_DIR="${MERCURY_BENCHMARK_DIR}")
        # Keep the plain build fast: tests are built by the `check` target.
        set_target_properties(${TARGET} PROPERTIES EXCLUDE_FROM_ALL TRUE)
        # Compile test translation units at -O1 in Release builds to roughly
        # halve compile time on header changes without affecting engine speed.
        if (NOT MSVC AND CMAKE_BUILD_TYPE STREQUAL "Release")
            target_compile_options(${TARGET} PRIVATE -O1)
        endif ()
        if (TEST_DISCOVER)
            gtest_discover_tests(${TARGET} DISCOVERY_MODE PRE_TEST)
        elseif (NOT TEST_CUSTOM_DISCOVER)
            add_test(NAME ${TARGET} COMMAND ${TARGET})
        endif ()
        if (TEST_EDITOR)
            target_link_libraries(${TARGET} PRIVATE mercury_editor_core)
            mercury_link_rpc_tools(${TARGET})
        else ()
            target_link_libraries(${TARGET} PRIVATE mercury)
        endif ()
        target_link_libraries(${TARGET} PRIVATE GTest::gtest_main)
        set(MERCURY_TEST_TARGETS ${MERCURY_TEST_TARGETS} ${TARGET} PARENT_SCOPE)
    endfunction()

    mercury_add_test(mercury_test
            tests/animator_controller_test.cc
            tests/audio_system_test.cc
            tests/gameplay_test.cc
            tests/hierarchy_test.cc
            tests/hot_reload_test.cc
            tests/image_load_test.cc
            tests/input_actions_test.cc
            tests/input_action_binding_test.cc
            tests/input_manager_test.cc
            tests/input_script_test.cc
            tests/introspection_test.cc
            tests/map_test.cc
            tests/memory_safety_test.cc
            tests/model_cache_test.cc
            tests/model_preloader_test.cc
            tests/mpack_test.cc
            tests/mtext_test.cc
            tests/obj_material_test.cc
            tests/parallel_load_test.cc
            tests/physics_constraints_test.cc
            tests/player_args_test.cc
            tests/primitives_test.cc
            tests/process_test.cc
            tests/project_layout_test.cc
            tests/project_migration_test.cc
            tests/project_settings_test.cc
            tests/reflection_test.cc
            tests/render_settings_test.cc
            tests/sentry_reporting_test.cc
            tests/sparse_set_test.cc
            tests/test_paths.h
            tests/test_scripts.h
            tests/ui_test.cc
            tests/user_path_test.cc
            tests/user_storage_test.cc
            tests/asset_importer_test.cc
            tests/component_serialization_test.cc
            tests/engine_sdk_dir_test.cc
            tests/event_bus_test.cc
            tests/system_registry_test.cc)
    # The introspection tests read the schema JSON back with nlohmann/json.
    target_link_libraries(mercury_test PRIVATE nlohmann_json::nlohmann_json)
    if (NOT EMSCRIPTEN AND NOT WIN32)
        set_target_properties(mercury_test PROPERTIES ENABLE_EXPORTS ON)
        function(mercury_add_hot_reload_test_mod TARGET VERSION)
            add_library(${TARGET} MODULE
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/hot_reload_module.cc")
            target_compile_features(${TARGET} PRIVATE cxx_std_20)
            target_compile_definitions(${TARGET} PRIVATE
                    HOT_RELOAD_MOD_VERSION=${VERSION}
                    GLFW_INCLUDE_NONE=1
                    GLM_FORCE_DEPTH_ZERO_TO_ONE=1)
            target_include_directories(${TARGET} PRIVATE
                    "${CMAKE_CURRENT_SOURCE_DIR}/mercury"
                    "${CMAKE_CURRENT_SOURCE_DIR}/third_party"
                    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/entt/src"
                    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/glm"
                    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/JoltPhysics"
                    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/glfw/include"
                    "${MERCURY_GENERATED_DIR}"
                    "${MERCURY_GENERATED_DIR}/mercury")
            if (APPLE)
                target_link_options(${TARGET} PRIVATE -Wl,-undefined,dynamic_lookup)
            endif ()
            set_target_properties(${TARGET} PROPERTIES
                    PREFIX ""
                    SUFFIX "${CMAKE_SHARED_LIBRARY_SUFFIX}"
                    EXCLUDE_FROM_ALL TRUE)
        endfunction()
        mercury_add_hot_reload_test_mod(hot_reload_test_mod_v1 1)
        mercury_add_hot_reload_test_mod(hot_reload_test_mod_v2 2)
        mercury_add_hot_reload_test_mod(hot_reload_test_mod_bad_abi 99)
        add_dependencies(mercury_test
                hot_reload_test_mod_v1
                hot_reload_test_mod_v2
                hot_reload_test_mod_bad_abi)
        target_compile_definitions(mercury_test PRIVATE
                MERCURY_HOT_RELOAD_TEST_MOD_V1="$<TARGET_FILE:hot_reload_test_mod_v1>"
                MERCURY_HOT_RELOAD_TEST_MOD_V2="$<TARGET_FILE:hot_reload_test_mod_v2>"
                MERCURY_HOT_RELOAD_TEST_MOD_BAD_ABI="$<TARGET_FILE:hot_reload_test_mod_bad_abi>")
    endif ()

    mercury_add_test(cooked_fbs_readers_test
            tests/cooked_fbs_readers_test.cc)

    if (TARGET mercury_runtime_host)
        mercury_add_test(runtime_host_test
                runtime_host/runtime_host_test.cc
                ${MERCURY_RUNTIME_HOST_CORE_SOURCES})
        target_include_directories(runtime_host_test PRIVATE
                "${CMAKE_CURRENT_SOURCE_DIR}/runtime_host")
        target_link_libraries(runtime_host_test PRIVATE
                nlohmann_json::nlohmann_json)
        if (APPLE)
            target_link_libraries(runtime_host_test PRIVATE
                    "-framework CoreFoundation"
                    "-framework CoreVideo"
                    "-framework Foundation"
                    "-framework IOSurface")
        endif ()
        target_compile_definitions(runtime_host_test PRIVATE
                MERCURY_RUNTIME_HOST_BIN="$<TARGET_FILE:mercury_runtime_host>")
        add_dependencies(runtime_host_test mercury_runtime_host)
    endif ()

    mercury_add_test(example_projects_test
            tests/example_projects_test.cc
            tests/test_paths.h)
    if (MERCURY_BUILD_EXAMPLES)
        add_dependencies(example_projects_test
                cpp_hello
                roll_a_ball
                pong
                breakout
                space_invaders
                monkey_ball)
    endif ()
    if (TARGET mercury_cli)
        target_compile_definitions(example_projects_test PRIVATE
                MERCURY_CLI_PATH="${MERCURY_CLI_EXECUTABLE}")
        add_dependencies(example_projects_test mercury_cli)
    endif ()

    mercury_add_test(renderer_smoke_test CUSTOM_DISCOVER
            tests/renderer_smoke_test.cc
            tests/test_paths.h)
    if (UNIX AND NOT APPLE AND NOT EMSCRIPTEN)
        # Software lavapipe spawns multiple JIT threads per process; cap thread
        # count and give each test a 2-slot cost so parallel CTest does not
        # oversubscribe CPU/RAM on CI runners.
        gtest_discover_tests(renderer_smoke_test
                DISCOVERY_MODE PRE_TEST
                PROPERTIES PROCESSORS 2 ENVIRONMENT "LP_NUM_THREADS=1")
    else ()
        gtest_discover_tests(renderer_smoke_test DISCOVERY_MODE PRE_TEST)
    endif ()

    add_executable(deferred_bench tests/deferred_bench.cc)
    set_target_properties(deferred_bench PROPERTIES EXCLUDE_FROM_ALL TRUE)
    target_link_libraries(deferred_bench PRIVATE mercury)

    # An example running headlessly, the way the RPC tools drive games:
    # load the project, step 30 frames and exit 0 (--headless --frames).
    add_test(NAME mercury_player_headless_frames
            COMMAND roll_a_ball
            ${CMAKE_CURRENT_SOURCE_DIR}/examples/roll_a_ball/roll_a_ball.mproj
            --headless --frames 30)

    if (MERCURY_BUILD_EDITOR)
        mercury_add_test(editor_test EDITOR DISCOVER
                tests/animator_window_test.cc
                tests/editor_settings_test.cc
                tests/editor_templates_test.cc
                tests/editor_version_test.cc
                tests/git_vcs_test.cc
                tests/lore_config_test.cc
                tests/project_scaffold_test.cc
                tests/release_build_test.cc
                tests/ui_builder_test.cc
                tests/test_paths.h)

        add_test(NAME editor_version_cmake_test
                COMMAND "${CMAKE_COMMAND}"
                        "-DMERCURY_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
                        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/version_cmake_test.cmake")

        mercury_add_test(project_trust_test EDITOR
                tests/project_trust_test.cc)

        # The RPC host: registry dispatch, mode re-check, instance descriptor
        # management, disabled-means-no-socket rule, and CLI end-to-end checks.
        mercury_add_test(rpc_host_test EDITOR DISCOVER
                tests/rpc_host_test.cc)
        # The test includes <nlohmann/json.hpp> directly; mercury_editor_core
        # links it PRIVATE, so the usage requirement does not propagate.
        target_link_libraries(rpc_host_test PRIVATE nlohmann_json::nlohmann_json)
        target_compile_definitions(rpc_host_test PRIVATE
                MERCURY_CLI_PATH="${MERCURY_CLI_EXECUTABLE}")
        add_dependencies(rpc_host_test mercury_cli)

        # The RPC tool groups' tests: every tests/rpc_tools_*_test.cc joins one
        # executable, so a new tool group needs no CMake edit. The glob is
        # re-run on every build (CONFIGURE_DEPENDS); with no matching file no
        # target is made (gtest discovery of an empty executable would fail).
        file(GLOB RPC_TOOLS_TESTS CONFIGURE_DEPENDS
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/rpc_tools_*_test.cc")
        if (RPC_TOOLS_TESTS)
            mercury_add_test(rpc_tools_test EDITOR CUSTOM_DISCOVER ${RPC_TOOLS_TESTS}
                    tests/rpc_tools_fixture.h)
            if (UNIX AND NOT APPLE AND NOT EMSCRIPTEN)
                # rpc_tools_test links Go's c-archive (libmercury_rpc_server.a)
                # and also runs headless Vulkan/lavapipe in-process; disable Go's
                # SIGURG async preemption signals so they do not interrupt Mesa
                # LLVM-JIT threads.
                gtest_discover_tests(rpc_tools_test
                        DISCOVERY_MODE PRE_TEST
                        PROPERTIES ENVIRONMENT "GODEBUG=asyncpreemptoff=1")
            else ()
                gtest_discover_tests(rpc_tools_test DISCOVERY_MODE PRE_TEST)
            endif ()
            target_link_libraries(rpc_tools_test PRIVATE
                    nlohmann_json::nlohmann_json)
            add_dependencies(rpc_tools_test mercury_player)
            if (MERCURY_ENABLE_PCH AND NOT EMSCRIPTEN)
                target_precompile_headers(rpc_tools_test PRIVATE
                        $<$<COMPILE_LANGUAGE:CXX>:<algorithm>>
                        $<$<COMPILE_LANGUAGE:CXX>:<filesystem>>
                        $<$<COMPILE_LANGUAGE:CXX>:<memory>>
                        $<$<COMPILE_LANGUAGE:CXX>:<string>>
                        $<$<COMPILE_LANGUAGE:CXX>:<vector>>
                        $<$<COMPILE_LANGUAGE:CXX>:<gtest/gtest.h>>
                        $<$<COMPILE_LANGUAGE:CXX>:<nlohmann/json.hpp>>)
            endif ()
        endif ()

        add_executable(editor_ffi_test tests/editor_ffi_test.cc)
        target_link_libraries(editor_ffi_test PRIVATE
                mercury_editor_ffi
                nlohmann_json::nlohmann_json
                GTest::gtest_main)
        if (APPLE)
            target_link_libraries(editor_ffi_test PRIVATE "-framework CoreFoundation")
        endif ()
        target_compile_definitions(editor_ffi_test PRIVATE
                MERCURY_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
        set_target_properties(editor_ffi_test PROPERTIES EXCLUDE_FROM_ALL TRUE)
        if (UNIX AND NOT APPLE AND NOT EMSCRIPTEN)
            gtest_discover_tests(editor_ffi_test
                    DISCOVERY_MODE PRE_TEST
                    PROPERTIES PROCESSORS 2 ENVIRONMENT "LP_NUM_THREADS=1;GODEBUG=asyncpreemptoff=1")
        else ()
            gtest_discover_tests(editor_ffi_test DISCOVERY_MODE PRE_TEST)
        endif ()
        set(MERCURY_TEST_TARGETS ${MERCURY_TEST_TARGETS} editor_ffi_test)
    endif ()

    include(ProcessorCount)
    ProcessorCount(MERCURY_CTEST_JOBS)
    if (MERCURY_CTEST_JOBS EQUAL 0)
        set(MERCURY_CTEST_JOBS 4)
    endif ()
    if (DEFINED ENV{MERCURY_CTEST_NESTED_BUILD_JOBS}
            AND NOT "$ENV{MERCURY_CTEST_NESTED_BUILD_JOBS}" STREQUAL "")
        set(MERCURY_CHECK_CMD
                "${CMAKE_COMMAND}" -E env
                "CMAKE_BUILD_PARALLEL_LEVEL=$ENV{MERCURY_CTEST_NESTED_BUILD_JOBS}"
                "${CMAKE_CTEST_COMMAND}" --output-on-failure --parallel "${MERCURY_CTEST_JOBS}")
    else ()
        set(MERCURY_CHECK_CMD
                "${CMAKE_CTEST_COMMAND}" --output-on-failure --parallel "${MERCURY_CTEST_JOBS}")
    endif ()
    add_custom_target(check
            COMMAND ${MERCURY_CHECK_CMD}
            DEPENDS ${MERCURY_TEST_TARGETS}
            COMMENT "Running the Mercury tests"
            USES_TERMINAL)
    add_dependencies(check mercury_materials)
    # The headless player CTest runs the whole mercury_player executable.
    add_dependencies(check mercury_player)

    # Run the Go unit & gRPC server tests inside cli/.
    if (NOT EMSCRIPTEN)
        add_test(NAME mercury_go_test
                COMMAND "${GO_EXECUTABLE}" test -v ./...
                WORKING_DIRECTORY "${MERCURY_ENGINE_SOURCE_DIR}/cli")
    endif ()
endif ()

# --------------------------------------------------------------------------
# SDK: headers, static archives and a relocatable CMake package
#
#   cmake --install <build> --prefix <prefix> --component sdk
#
# produces <prefix>/sdk/{include,lib,cmake}. `mercury editor package --target editor`
# copies the same tree into <app>/Contents/Resources/sdk.
# --------------------------------------------------------------------------

install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/mercury/"
        DESTINATION sdk/include/mercury
        COMPONENT sdk
        FILES_MATCHING PATTERN "*.h"
        # Internal: includes nlohmann/json (see the header's comment).
        PATTERN "introspection/variant_json.h" EXCLUDE)
install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/editor/"
        DESTINATION sdk/include/editor
        COMPONENT sdk
        FILES_MATCHING PATTERN "*.h"
        # The RPC registry's headers pass nlohmann::json values around; the
        # SDK installs rpc/rpc_host.h, which stays plain C++ (the pimpl keeps
        # the Go c-archive bridge in rpc_host.cc).
        PATTERN "rpc/tool_registry.h" EXCLUDE
        PATTERN "rpc/json_util.h" EXCLUDE
        PATTERN "rpc/tools" EXCLUDE
        PATTERN "ffi" EXCLUDE)
install(DIRECTORY "${MERCURY_GENERATED_DIR}/"
        DESTINATION sdk/include
        COMPONENT sdk
        FILES_MATCHING PATTERN "*.h"
        # The Go c-archive header for the RPC server is internal to the editor,
        # and mcp/ or rust/ headers are stale remnants if present in an older build dir.
        PATTERN "mercury/rpc" EXCLUDE
        PATTERN "mercury/mcp" EXCLUDE
        PATTERN "mcp" EXCLUDE
        PATTERN "mercury/rust" EXCLUDE
        PATTERN "rust" EXCLUDE
        PATTERN "*.rs.h" EXCLUDE)

# Only the third-party headers reachable from Mercury's public headers.
# Native GLFW headers go into sdk/include-glfw so sdk-web (which shares
# sdk/include) does not pick up native GLFW instead of Emscripten's port.
if (NOT EMSCRIPTEN)
    install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/third_party/glfw/include/"
            DESTINATION sdk/include-glfw COMPONENT sdk)
endif ()
install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/third_party/JoltPhysics/Jolt/"
        DESTINATION sdk/include/Jolt COMPONENT sdk)
install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/third_party/assimp/include/"
        DESTINATION sdk/include COMPONENT sdk)
install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/third_party/entt/src/entt/"
        DESTINATION sdk/include/entt COMPONENT sdk)
install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/third_party/glm/glm/"
        DESTINATION sdk/include/glm COMPONENT sdk)
install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/third_party/stb/"
        DESTINATION sdk/include/stb COMPONENT sdk)
install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/third_party/flatbuffers/include/flatbuffers/"
        DESTINATION sdk/include/flatbuffers COMPONENT sdk)
install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/generated/fbs/"
        DESTINATION sdk/include COMPONENT sdk
        FILES_MATCHING PATTERN "*.h")
# BGFX / BIMG / BX headers.
install(DIRECTORY "${MERCURY_BGFX_DIR}/include/"
        DESTINATION sdk/include COMPONENT sdk)
install(DIRECTORY "${MERCURY_BIMG_DIR}/include/"
        DESTINATION sdk/include COMPONENT sdk)
install(DIRECTORY "${MERCURY_BX_DIR}/include/bx/"
        DESTINATION sdk/include/bx COMPONENT sdk
        PATTERN "compat" EXCLUDE)
if (WIN32)
    set(_MERCURY_BX_COMPAT "msvc")
elseif (APPLE)
    set(_MERCURY_BX_COMPAT "osx")
elseif (UNIX AND NOT EMSCRIPTEN)
    set(_MERCURY_BX_COMPAT "linux")
else ()
    set(_MERCURY_BX_COMPAT "")
endif ()
if (_MERCURY_BX_COMPAT AND EXISTS "${MERCURY_BX_DIR}/include/compat/${_MERCURY_BX_COMPAT}")
    install(DIRECTORY "${MERCURY_BX_DIR}/include/compat/${_MERCURY_BX_COMPAT}/"
            DESTINATION sdk/include/bx/compat COMPONENT sdk)
endif ()

# The in-tree link order; see cmake/MercuryConfig.cmake.in.
if (EMSCRIPTEN)
    set(MERCURY_SDK_LIBRARY_NAMES
            libmercury.a
            libmercury_jolt.a
            libmercury_meshoptimizer.a
            libmercury_miniaudio.a
            libtinyxml2.a
            libmercury_yoga.a
            libassimp.a
            libzlibstatic.a
            libmercury_zstd.a
            libbgfx.a
            libbimg.a
            libbx.a)
else ()
    set(_MERCURY_LIB_PRE "${CMAKE_STATIC_LIBRARY_PREFIX}")
    set(_MERCURY_LIB_SUF "${CMAKE_STATIC_LIBRARY_SUFFIX}")
    set(MERCURY_SDK_SENTRY_ARCHIVE "")
    if (TARGET sentry)
        list(APPEND MERCURY_SDK_SENTRY_ARCHIVE
                "${_MERCURY_LIB_PRE}sentry${_MERCURY_LIB_SUF}")
        if (TARGET unwind)
            list(APPEND MERCURY_SDK_SENTRY_ARCHIVE
                    "${_MERCURY_LIB_PRE}unwind${_MERCURY_LIB_SUF}")
        endif ()
    endif ()
    set(MERCURY_SDK_LIBRARY_NAMES
            "${_MERCURY_LIB_PRE}mercury${_MERCURY_LIB_SUF}"
            ${MERCURY_SDK_SENTRY_ARCHIVE}
            "${_MERCURY_LIB_PRE}mercury_jolt${_MERCURY_LIB_SUF}"
            "${_MERCURY_LIB_PRE}mercury_meshoptimizer${_MERCURY_LIB_SUF}"
            "${_MERCURY_LIB_PRE}mercury_miniaudio${_MERCURY_LIB_SUF}"
            "${_MERCURY_LIB_PRE}tinyxml2${_MERCURY_LIB_SUF}"
            "${_MERCURY_LIB_PRE}mercury_yoga${_MERCURY_LIB_SUF}"
            "${_MERCURY_LIB_PRE}assimp${_MERCURY_LIB_SUF}"
            "${_MERCURY_LIB_PRE}zlibstatic${_MERCURY_LIB_SUF}"
            "${_MERCURY_LIB_PRE}mercury_zstd${_MERCURY_LIB_SUF}"
            "${_MERCURY_LIB_PRE}glfw3${_MERCURY_LIB_SUF}"
            "${_MERCURY_LIB_PRE}bgfx${_MERCURY_LIB_SUF}"
            "${_MERCURY_LIB_PRE}bimg${_MERCURY_LIB_SUF}"
            "${_MERCURY_LIB_PRE}bx${_MERCURY_LIB_SUF}")
endif ()

# Static archives. Install only MERCURY_SDK_LIBRARY_NAMES so editor-only,
# test, and stale archives stay out of the SDK.
set(MERCURY_SDK_INSTALL_NAMES ${MERCURY_SDK_LIBRARY_NAMES})
list(REMOVE_DUPLICATES MERCURY_SDK_INSTALL_NAMES)
set(MERCURY_SDK_INSTALL_ARCHIVES "")
foreach (NAME ${MERCURY_SDK_INSTALL_NAMES})
    list(APPEND MERCURY_SDK_INSTALL_ARCHIVES
            "${CMAKE_BINARY_DIR}/lib/${NAME}")
endforeach ()
install(FILES ${MERCURY_SDK_INSTALL_ARCHIVES}
        DESTINATION sdk/lib
        COMPONENT sdk)
# libmercury.a calls Embree, so a game links its shared library. Ship it (and
# TBB) in sdk/lib so games build without Homebrew; MercuryConfig.cmake prefers
# this copy (or the one in a Mercury.app's Contents/Frameworks).
if (APPLE AND NOT EMSCRIPTEN AND TARGET embree)
    install(CODE "set(MERCURY_SDK_RUNTIME_LIBRARIES \"$<TARGET_FILE:embree>\")"
            COMPONENT sdk)
    install(SCRIPT "${CMAKE_CURRENT_SOURCE_DIR}/cmake/MercurySdkRuntime.cmake"
            COMPONENT sdk)
endif ()
install(DIRECTORY "${CMAKE_BINARY_DIR}/materials/"
        DESTINATION sdk/materials
        COMPONENT sdk
        FILES_MATCHING PATTERN "*.shbin")
install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/mercury/ui/resources/"
        DESTINATION sdk/ui
        COMPONENT sdk)

if (MERCURY_BUILD_TESTS AND NOT EMSCRIPTEN)
    list(JOIN MERCURY_SDK_INSTALL_NAMES "," MERCURY_EXPECTED_SDK_LIBS_CSV)
    add_test(NAME sdk_release_layout_test
            COMMAND "${CMAKE_COMMAND}"
                    "-DMERCURY_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
                    "-DMERCURY_BINARY_DIR=${CMAKE_BINARY_DIR}"
                    "-DMERCURY_GENERATOR=${CMAKE_GENERATOR}"
                    "-DMERCURY_EXPECTED_SDK_LIBS=${MERCURY_EXPECTED_SDK_LIBS_CSV}"
                    "-DMERCURY_SDK_SHIPS_EMBREE=$<AND:$<BOOL:${APPLE}>,$<TARGET_EXISTS:embree>>"
                    -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/sdk_release_layout_test.cmake")
endif ()

include(CMakePackageConfigHelpers)
set(MERCURY_SDK_CONFIG_DIR "${CMAKE_BINARY_DIR}/sdk-config")
configure_package_config_file(
        "${CMAKE_CURRENT_SOURCE_DIR}/cmake/MercuryConfig.cmake.in"
        "${MERCURY_SDK_CONFIG_DIR}/MercuryConfig.cmake"
        INSTALL_DESTINATION sdk/cmake)
write_basic_package_version_file(
        "${MERCURY_SDK_CONFIG_DIR}/MercuryConfigVersion.cmake"
        VERSION ${PROJECT_VERSION}
        COMPATIBILITY SameMajorVersion)
install(FILES
        "${MERCURY_SDK_CONFIG_DIR}/MercuryConfig.cmake"
        "${MERCURY_SDK_CONFIG_DIR}/MercuryConfigVersion.cmake"
        "${CMAKE_CURRENT_SOURCE_DIR}/cmake/MercuryWeb.cmake"
        DESTINATION sdk/cmake COMPONENT sdk)
install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/cmake/MercuryGameSdk.cmake"
        DESTINATION sdk/cmake RENAME MercuryGame.cmake COMPONENT sdk)
if (TARGET mercury_examples_index)
    install(FILES "${MERCURY_EXAMPLES_INDEX_FILE}"
            DESTINATION sdk/share COMPONENT sdk)
endif ()

# A development editor configures and builds each project's own tree the same
# way a packaged one does. Generate the package that points at this build tree
# so `find_package(Mercury CONFIG)` works before anything is installed.
set(MERCURY_DEV_SDK_DIR "${CMAKE_BINARY_DIR}/dev-sdk")
file(MAKE_DIRECTORY "${MERCURY_DEV_SDK_DIR}")
set(MERCURY_DEV_SDK_INCLUDE_DIRS
        "${CMAKE_CURRENT_SOURCE_DIR}/mercury"
        "${CMAKE_CURRENT_SOURCE_DIR}/editor"
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party"
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/JoltPhysics"
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/assimp/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/entt/src"
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/glm"
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/stb"
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/flatbuffers/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/generated/fbs"
        "${MERCURY_GENERATED_DIR}"
        "${MERCURY_GENERATED_DIR}/mercury")
if (NOT EMSCRIPTEN)
    list(APPEND MERCURY_DEV_SDK_INCLUDE_DIRS
            "${CMAKE_CURRENT_SOURCE_DIR}/third_party/glfw/include")
endif ()
list(APPEND MERCURY_DEV_SDK_INCLUDE_DIRS
        "${MERCURY_BGFX_DIR}/include"
        "${MERCURY_BIMG_DIR}/include"
        "${MERCURY_BX_DIR}/include")
if (_MERCURY_BX_COMPAT AND EXISTS "${MERCURY_BX_DIR}/include/compat/${_MERCURY_BX_COMPAT}")
    list(APPEND MERCURY_DEV_SDK_INCLUDE_DIRS
            "${MERCURY_BX_DIR}/include/compat/${_MERCURY_BX_COMPAT}")
endif ()

set(MERCURY_DEV_SDK_LIBRARIES "")
foreach (NAME ${MERCURY_SDK_LIBRARY_NAMES})
    set(ARCHIVE "${CMAKE_BINARY_DIR}/lib/${NAME}")
    list(APPEND MERCURY_DEV_SDK_LIBRARIES "${ARCHIVE}")
endforeach ()

set(_MERCURY_DEV_SDK_CONTENT
        "# Generated for this engine build tree; do not edit.\n# The editor passes -DMercury_DIR=<this folder> to project builds.\nset(Mercury_INCLUDE_DIRS\n")
foreach (DIR ${MERCURY_DEV_SDK_INCLUDE_DIRS})
    file(TO_CMAKE_PATH "${DIR}" _DIR_CMAKE)
    string(REPLACE "\\" "\\\\" _DIR_CMAKE "${_DIR_CMAKE}")
    string(REPLACE "\"" "\\\"" _DIR_CMAKE "${_DIR_CMAKE}")
    string(APPEND _MERCURY_DEV_SDK_CONTENT "  \"${_DIR_CMAKE}\"\n")
endforeach ()
string(APPEND _MERCURY_DEV_SDK_CONTENT ")\nset(Mercury_LIBRARIES\n")
foreach (LIB ${MERCURY_DEV_SDK_LIBRARIES})
    file(TO_CMAKE_PATH "${LIB}" _LIB_CMAKE)
    string(REPLACE "\\" "\\\\" _LIB_CMAKE "${_LIB_CMAKE}")
    string(REPLACE "\"" "\\\"" _LIB_CMAKE "${_LIB_CMAKE}")
    string(APPEND _MERCURY_DEV_SDK_CONTENT "  \"${_LIB_CMAKE}\"\n")
endforeach ()
string(APPEND _MERCURY_DEV_SDK_CONTENT ")\n")
if (NOT EMSCRIPTEN)
    string(APPEND _MERCURY_DEV_SDK_CONTENT
            "include(CMakeFindDependencyMacro)\n"
            "find_dependency(Threads)\n")
    if (UNIX AND NOT APPLE)
        string(APPEND _MERCURY_DEV_SDK_CONTENT
                "find_dependency(X11)\n")
    endif ()
    if (MERCURY_HAS_EMBREE_FLAG)
        string(APPEND _MERCURY_DEV_SDK_CONTENT
                "find_dependency(embree 4)\n"
                "list(APPEND Mercury_LIBRARIES embree)\n")
    endif ()
    if (UNIX AND MERCURY_HAS_SENTRY_FLAG)
        string(APPEND _MERCURY_DEV_SDK_CONTENT
                "find_dependency(CURL)\n")
    endif ()
    if (MERCURY_HAS_COVERAGE_FLAG)
        string(APPEND _MERCURY_DEV_SDK_CONTENT
                "set(Mercury_LINK_OPTIONS -fprofile-instr-generate)\n")
    endif ()
endif ()
file(TO_CMAKE_PATH "${CMAKE_BINARY_DIR}/materials" _MERCURY_DEV_MATERIALS_CMAKE)
string(REPLACE "\\" "\\\\" _MERCURY_DEV_MATERIALS_CMAKE "${_MERCURY_DEV_MATERIALS_CMAKE}")
string(REPLACE "\"" "\\\"" _MERCURY_DEV_MATERIALS_CMAKE "${_MERCURY_DEV_MATERIALS_CMAKE}")
file(TO_CMAKE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/mercury/ui/resources" _MERCURY_DEV_UI_CMAKE)
string(REPLACE "\\" "\\\\" _MERCURY_DEV_UI_CMAKE "${_MERCURY_DEV_UI_CMAKE}")
string(REPLACE "\"" "\\\"" _MERCURY_DEV_UI_CMAKE "${_MERCURY_DEV_UI_CMAKE}")
file(TO_CMAKE_PATH "${CMAKE_CURRENT_SOURCE_DIR}" _MERCURY_SOURCE_DIR_CMAKE)
string(REPLACE "\\" "\\\\" _MERCURY_SOURCE_DIR_CMAKE "${_MERCURY_SOURCE_DIR_CMAKE}")
string(REPLACE "\"" "\\\"" _MERCURY_SOURCE_DIR_CMAKE "${_MERCURY_SOURCE_DIR_CMAKE}")
string(APPEND _MERCURY_DEV_SDK_CONTENT
        "set(Mercury_SDK_MATERIALS_DIR \"${_MERCURY_DEV_MATERIALS_CMAKE}\")\n"
        "set(Mercury_SDK_UI_DIR \"${_MERCURY_DEV_UI_CMAKE}\")\n"
        "include(\"${_MERCURY_SOURCE_DIR_CMAKE}/cmake/MercuryWeb.cmake\")\n"
        "include(\"${_MERCURY_SOURCE_DIR_CMAKE}/cmake/MercuryGameSdk.cmake\")\n")

# Write only when content changes so engine reconfigures do not bump
# MercuryConfig.cmake's mtime and trigger unnecessary project reconfigures.
set(_MERCURY_DEV_SDK_CONFIG "${MERCURY_DEV_SDK_DIR}/MercuryConfig.cmake")
set(_MERCURY_WRITE_DEV_SDK TRUE)
if (EXISTS "${_MERCURY_DEV_SDK_CONFIG}")
    file(READ "${_MERCURY_DEV_SDK_CONFIG}" _MERCURY_EXISTING_DEV_SDK)
    if ("${_MERCURY_EXISTING_DEV_SDK}" STREQUAL "${_MERCURY_DEV_SDK_CONTENT}")
        set(_MERCURY_WRITE_DEV_SDK FALSE)
    endif ()
endif ()
if (_MERCURY_WRITE_DEV_SDK)
    file(WRITE "${_MERCURY_DEV_SDK_CONFIG}" "${_MERCURY_DEV_SDK_CONTENT}")
endif ()

# --------------------------------------------------------------------------
# Developer convenience
# --------------------------------------------------------------------------

# clangd reads compile_commands.json from the repository root. Keep the last
# configured build's database there (it is gitignored).
add_custom_target(compile_commands ALL
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                "${CMAKE_BINARY_DIR}/compile_commands.json"
                "${CMAKE_CURRENT_SOURCE_DIR}/compile_commands.json"
        BYPRODUCTS "${CMAKE_CURRENT_SOURCE_DIR}/compile_commands.json"
        COMMENT "Updating compile_commands.json"
        VERBATIM)
