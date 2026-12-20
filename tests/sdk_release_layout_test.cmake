# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.
#
# Verifies release SDK installation invariants, standalone game builds against
# the installed SDK, and sibling sdk / sdk-web header sharing.

cmake_minimum_required(VERSION 3.25)

foreach (VAR MERCURY_SOURCE_DIR MERCURY_BINARY_DIR MERCURY_GENERATOR MERCURY_EXPECTED_SDK_LIBS)
    if (NOT DEFINED ${VAR} OR "${${VAR}}" STREQUAL "")
        message(FATAL_ERROR "${VAR} is required")
    endif ()
endforeach ()

function(run_checked MSG)
    execute_process(COMMAND ${ARGN}
            RESULT_VARIABLE RC
            OUTPUT_VARIABLE OUT
            ERROR_VARIABLE ERR)
    if (NOT RC EQUAL 0)
        message(FATAL_ERROR "${MSG} (exit ${RC}):\n${OUT}\n${ERR}")
    endif ()
endfunction()

set(WORK "${MERCURY_BINARY_DIR}/_sdk_release_layout_test")
file(REMOVE_RECURSE "${WORK}")
file(MAKE_DIRECTORY "${WORK}" "${WORK}/Resources")

set(STAGE "${WORK}/stage")
set(RESOURCES "${WORK}/Resources")
set(SDK_DIR "${RESOURCES}/sdk")

# ---------------------------------------------------------------------------
# 1. Install SDK component and verify exact archives, headers, and exclusions.
# ---------------------------------------------------------------------------
run_checked("cmake --install sdk"
        "${CMAKE_COMMAND}" --install "${MERCURY_BINARY_DIR}" --prefix "${STAGE}" --component sdk)
if (NOT IS_DIRECTORY "${STAGE}/sdk")
    message(FATAL_ERROR "staged sdk/ directory missing at ${STAGE}/sdk")
endif ()
file(RENAME "${STAGE}/sdk" "${SDK_DIR}")

if (EXISTS "${SDK_DIR}/examples")
    message(FATAL_ERROR "sdk/examples must not be installed")
endif ()

file(GLOB SDK_SHBINS "${SDK_DIR}/materials/*.shbin")
if (NOT SDK_SHBINS)
    message(FATAL_ERROR "sdk/materials must contain compiled .shbin files")
endif ()
if (NOT IS_DIRECTORY "${SDK_DIR}/ui")
    message(FATAL_ERROR "sdk/ui directory missing")
endif ()

file(GLOB ACTUAL_ARCHIVES "${SDK_DIR}/lib/*.a" "${SDK_DIR}/lib/*.lib")
set(ACTUAL_NAMES "")
foreach (ARCHIVE ${ACTUAL_ARCHIVES})
    get_filename_component(NAME "${ARCHIVE}" NAME)
    list(APPEND ACTUAL_NAMES "${NAME}")
endforeach ()
list(SORT ACTUAL_NAMES)

string(REPLACE "," ";" EXPECTED_NAMES "${MERCURY_EXPECTED_SDK_LIBS}")
list(REMOVE_DUPLICATES EXPECTED_NAMES)
list(SORT EXPECTED_NAMES)

string(JOIN ";" ACTUAL_STR ${ACTUAL_NAMES})
string(JOIN ";" EXPECTED_STR ${EXPECTED_NAMES})
if (NOT "${ACTUAL_STR}" STREQUAL "${EXPECTED_STR}")
    message(FATAL_ERROR
            "sdk/lib archive set mismatch!\nExpected: ${EXPECTED_STR}\nActual:   ${ACTUAL_STR}")
endif ()

# libmercury.a calls Embree; a macOS SDK must ship it so games link without
# Homebrew (see cmake/MercurySdkRuntime.cmake).
if (MERCURY_SDK_SHIPS_EMBREE)
    file(GLOB SDK_EMBREE "${SDK_DIR}/lib/libembree4.*.dylib")
    if (NOT SDK_EMBREE)
        message(FATAL_ERROR "sdk/lib must ship libembree4.*.dylib")
    endif ()
    foreach (DYLIB ${SDK_EMBREE})
        execute_process(COMMAND otool -D "${DYLIB}" OUTPUT_VARIABLE DYLIB_ID)
        if (NOT DYLIB_ID MATCHES "@rpath/")
            message(FATAL_ERROR "${DYLIB} must have an @rpath install name:\n${DYLIB_ID}")
        endif ()
    endforeach ()
endif ()

foreach (FORBIDDEN_PATH
        "${SDK_DIR}/include/mercury/rpc"
        "${SDK_DIR}/include/mercury/mcp"
        "${SDK_DIR}/include/mcp"
        "${SDK_DIR}/include/editor"
        "${SDK_DIR}/include/GLFW"
        "${SDK_DIR}/include/assimp"
        "${SDK_DIR}/include/stb"
        "${SDK_DIR}/include/toml++"
        "${SDK_DIR}/include/tinyxml2.h"
        "${SDK_DIR}/lib/libassimp.a"
        "${SDK_DIR}/lib/assimp.lib"
        "${SDK_DIR}/lib/libtinyxml2.a"
        "${SDK_DIR}/lib/tinyxml2.lib")
    if (EXISTS "${FORBIDDEN_PATH}")
        message(FATAL_ERROR "forbidden/internal path leaked into SDK: ${FORBIDDEN_PATH}")
    endif ()
endforeach ()

set(_EXE_SUF "")
if (CMAKE_HOST_WIN32)
    set(_EXE_SUF ".exe")
endif ()
foreach (TOOL_BIN mercury_runtime_host mercury_model_cook mercury-cook)
    if (NOT EXISTS "${SDK_DIR}/bin/${TOOL_BIN}${_EXE_SUF}")
        message(FATAL_ERROR "expected SDK tool missing: ${SDK_DIR}/bin/${TOOL_BIN}${_EXE_SUF}")
    endif ()
endforeach ()

if (NOT EXISTS "${SDK_DIR}/include-glfw/GLFW/glfw3.h")
    message(FATAL_ERROR "native GLFW headers missing from sdk/include-glfw")
endif ()

file(READ "${SDK_DIR}/cmake/MercuryGame.cmake" GAME_CMAKE_CONTENT)
string(FIND "${GAME_CMAKE_CONTENT}" "-fwasm-exceptions" WASM_EXC_POS)
if (WASM_EXC_POS EQUAL -1)
    message(FATAL_ERROR "sdk/cmake/MercuryGame.cmake must set -fwasm-exceptions for EMSCRIPTEN builds")
endif ()

# ---------------------------------------------------------------------------
# 2. Configure, compile, and link a standalone native game against the SDK.
# ---------------------------------------------------------------------------
set(TINY_GAME "${WORK}/tiny_game")
set(TINY_GAME_CMAKE "${TINY_GAME}/.mercury/cmake")
file(MAKE_DIRECTORY "${TINY_GAME}/src" "${TINY_GAME_CMAKE}")
file(WRITE "${TINY_GAME}/tiny_game.mproj" [=[
[project]
format = 2
editor_version = "1.0.0"

[project.props]
name = "Tiny Game"

[[build]]
[build.props]
target = "tiny_game"
]=])
file(WRITE "${TINY_GAME}/src/spin.cc" [=[
#include "scripting/behaviour.h"

class TinySpin : public Mercury::Behaviour {
 public:
  void OnFrame(double) override {}
};

MERCURY_SCRIPT(TinySpin);
]=])
file(WRITE "${TINY_GAME_CMAKE}/CMakeLists.txt" [=[
cmake_minimum_required(VERSION 3.25)
project(tiny_game LANGUAGES C CXX)
find_package(Mercury CONFIG REQUIRED)
set(_FOUND_MERCURY_BEHAVIOUR FALSE)
foreach (_INC_DIR ${Mercury_INCLUDE_DIRS})
    if (EXISTS "${_INC_DIR}/scripting/behaviour.h")
        set(_FOUND_MERCURY_BEHAVIOUR TRUE)
        break ()
    endif ()
endforeach ()
if (NOT _FOUND_MERCURY_BEHAVIOUR)
    message(FATAL_ERROR "Mercury_INCLUDE_DIRS missing scripting/behaviour.h: ${Mercury_INCLUDE_DIRS}")
endif ()
if (NOT Mercury_LIBRARIES)
    message(FATAL_ERROR "Mercury_LIBRARIES is empty")
endif ()
mercury_add_game(tiny_game PROJECT "@TINY_GAME@")
]=])
configure_file("${TINY_GAME_CMAKE}/CMakeLists.txt" "${TINY_GAME_CMAKE}/CMakeLists.txt" @ONLY)
if (EXISTS "${TINY_GAME}/CMakeLists.txt")
    message(FATAL_ERROR "tiny_game root must not contain CMakeLists.txt")
endif ()

set(NATIVE_BUILD "${WORK}/build-native")
set(NATIVE_EXTRA "")
if (CMAKE_HOST_APPLE)
    list(APPEND NATIVE_EXTRA "-DCMAKE_OSX_DEPLOYMENT_TARGET=26.0")
endif ()
run_checked("configure tiny_game against installed native SDK"
        "${CMAKE_COMMAND}" -S "${TINY_GAME_CMAKE}" -B "${NATIVE_BUILD}"
        -G "${MERCURY_GENERATOR}"
        -DCMAKE_BUILD_TYPE=Release
        "-DMercury_DIR=${SDK_DIR}/cmake"
        ${NATIVE_EXTRA})
run_checked("build tiny_game against installed native SDK"
        "${CMAKE_COMMAND}" --build "${NATIVE_BUILD}" --target tiny_game)
set(NATIVE_EXE "${NATIVE_BUILD}/bin/tiny_game")
if (CMAKE_HOST_WIN32)
    set(NATIVE_EXE "${NATIVE_BUILD}/bin/tiny_game.exe")
endif ()
if (NOT EXISTS "${NATIVE_EXE}")
    message(FATAL_ERROR "tiny_game executable missing at ${NATIVE_EXE}")
endif ()
file(GLOB NATIVE_MATS "${NATIVE_BUILD}/bin/materials/*.shbin")
if (NOT NATIVE_MATS)
    message(FATAL_ERROR "tiny_game build missing copied materials in ${NATIVE_BUILD}/bin/materials")
endif ()
if (NOT IS_DIRECTORY "${NATIVE_BUILD}/bin/ui")
    message(FATAL_ERROR "tiny_game build missing copied ui directory in ${NATIVE_BUILD}/bin/ui")
endif ()

# ---------------------------------------------------------------------------
# 2b. Configure, compile, and link a layout v2 (Source/) game against the SDK,
#     and verify paths containing glob brackets ('[' / ']') configure cleanly.
# ---------------------------------------------------------------------------
set(TINY_GAME_V2 "${WORK}/tiny_game_v2")
set(TINY_GAME_V2_CMAKE "${TINY_GAME_V2}/.mercury/cmake")
file(MAKE_DIRECTORY "${TINY_GAME_V2}/Source" "${TINY_GAME_V2_CMAKE}")
file(WRITE "${TINY_GAME_V2}/tiny_game_v2.mproj" [=[
[project]
format = 2
editor_version = "1.0.1"

[project.props]
name = "Tiny Game V2"
layout_version = 2

[[build]]
[build.props]
target = "tiny_game_v2"
]=])
file(WRITE "${TINY_GAME_V2}/Source/spin.cc" [=[
#include "scripting/behaviour.h"

class TinySpinV2 : public Mercury::Behaviour {
 public:
  void OnFrame(double) override {}
};

MERCURY_SCRIPT(TinySpinV2);
]=])
file(WRITE "${TINY_GAME_V2_CMAKE}/CMakeLists.txt" [=[
cmake_minimum_required(VERSION 3.25)
project(tiny_game_v2 LANGUAGES C CXX)
find_package(Mercury CONFIG REQUIRED)
mercury_add_game(tiny_game_v2 PROJECT "@TINY_GAME_V2@")
]=])
configure_file("${TINY_GAME_V2_CMAKE}/CMakeLists.txt"
        "${TINY_GAME_V2_CMAKE}/CMakeLists.txt" @ONLY)

set(NATIVE_V2_BUILD "${WORK}/build-native-v2")
# Use Debug here (matching editor Play sessions, without -Wl,-dead_strip) so
# any missing system framework or link dependency in MercuryGameSdk.cmake fails.
run_checked("configure layout v2 tiny_game_v2 (Debug) against installed native SDK"
        "${CMAKE_COMMAND}" -S "${TINY_GAME_V2_CMAKE}" -B "${NATIVE_V2_BUILD}"
        -G "${MERCURY_GENERATOR}"
        -DCMAKE_BUILD_TYPE=Debug
        "-DMercury_DIR=${SDK_DIR}/cmake"
        ${NATIVE_EXTRA})
run_checked("build layout v2 tiny_game_v2 (Debug) against installed native SDK"
        "${CMAKE_COMMAND}" --build "${NATIVE_V2_BUILD}" --target tiny_game_v2)
set(NATIVE_V2_EXE "${NATIVE_V2_BUILD}/bin/tiny_game_v2")
if (CMAKE_HOST_WIN32)
    set(NATIVE_V2_EXE "${NATIVE_V2_BUILD}/bin/tiny_game_v2.exe")
endif ()
if (NOT EXISTS "${NATIVE_V2_EXE}")
    message(FATAL_ERROR "tiny_game_v2 executable missing at ${NATIVE_V2_EXE}")
endif ()
# Verify `--dump-schema` writes valid `.mercury/scripts.mschema` even before cooking.
set(TINY_V2_SCHEMA "${TINY_GAME_V2}/.mercury/scripts.mschema")
run_checked("dump script schema from tiny_game_v2"
        "${NATIVE_V2_EXE}" "${TINY_GAME_V2}/tiny_game_v2.mproj"
        --dump-schema "${TINY_V2_SCHEMA}")
if (NOT EXISTS "${TINY_V2_SCHEMA}")
    message(FATAL_ERROR "tiny_game_v2 --dump-schema did not create ${TINY_V2_SCHEMA}")
endif ()
file(READ "${TINY_V2_SCHEMA}" TINY_V2_SCHEMA_TEXT)
string(FIND "${TINY_V2_SCHEMA_TEXT}" "name = \"TinySpinV2\"" TINY_V2_SCRIPT_POS)
if (TINY_V2_SCRIPT_POS EQUAL -1)
    message(FATAL_ERROR
            "tiny_game_v2 --dump-schema output missing TinySpinV2:\n${TINY_V2_SCHEMA_TEXT}")
endif ()
if (NOT EXISTS "${NATIVE_V2_EXE}")
    message(FATAL_ERROR "tiny_game_v2 executable missing at ${NATIVE_V2_EXE}")
endif ()

set(BRACKET_GAME "${WORK}/[Jam] Bracket Game")
set(BRACKET_GAME_CMAKE "${BRACKET_GAME}/.mercury/cmake")
file(MAKE_DIRECTORY "${BRACKET_GAME}/Source" "${BRACKET_GAME_CMAKE}")
file(WRITE "${BRACKET_GAME}/bracket.mproj" [=[
[project]
format = 2
editor_version = "1.0.1"

[project.props]
name = "Bracket Game"
layout_version = 2

[[build]]
[build.props]
target = "bracket_game"
]=])
file(WRITE "${BRACKET_GAME}/Source/spin.cc" [=[
#include "scripting/behaviour.h"
class BracketSpin : public Mercury::Behaviour {
 public:
  void OnFrame(double) override {}
};
MERCURY_SCRIPT(BracketSpin);
]=])
file(WRITE "${BRACKET_GAME_CMAKE}/CMakeLists.txt" [=[
cmake_minimum_required(VERSION 3.25)
project(bracket_game LANGUAGES C CXX)
find_package(Mercury CONFIG REQUIRED)
mercury_add_game(bracket_game PROJECT "@BRACKET_GAME@")
]=])
configure_file("${BRACKET_GAME_CMAKE}/CMakeLists.txt"
        "${BRACKET_GAME_CMAKE}/CMakeLists.txt" @ONLY)
run_checked("configure game in bracketed path against installed native SDK"
        "${CMAKE_COMMAND}" -S "${BRACKET_GAME_CMAKE}" -B "${WORK}/build-bracket"
        -G "${MERCURY_GENERATOR}"
        -DCMAKE_BUILD_TYPE=Release
        "-DMercury_DIR=${SDK_DIR}/cmake"
        ${NATIVE_EXTRA})

# ---------------------------------------------------------------------------
# 3. Verify sibling sdk-web resolves ../sdk/include and omits include-glfw.
# ---------------------------------------------------------------------------
set(WEB_SDK_SIM "${RESOURCES}/sdk-web")
file(MAKE_DIRECTORY "${WEB_SDK_SIM}/lib" "${WEB_SDK_SIM}/cmake")
file(COPY "${SDK_DIR}/cmake/" DESTINATION "${WEB_SDK_SIM}/cmake")
foreach (NAME ${EXPECTED_NAMES})
    file(WRITE "${WEB_SDK_SIM}/lib/${NAME}" "stub\n")
endforeach ()
if (EXISTS "${WEB_SDK_SIM}/include")
    message(FATAL_ERROR "simulated sdk-web must omit include/")
endif ()

set(WEB_CHECK_SRC "${WORK}/web_cfg_check")
file(MAKE_DIRECTORY "${WEB_CHECK_SRC}")
file(WRITE "${WEB_CHECK_SRC}/CMakeLists.txt" [=[
cmake_minimum_required(VERSION 3.25)
project(web_cfg_check NONE)
set(EMSCRIPTEN TRUE)
find_package(Mercury CONFIG REQUIRED)
if (NOT "${Mercury_SDK_DIR}" STREQUAL "@WEB_SDK_SIM@")
    message(FATAL_ERROR "Expected Mercury_SDK_DIR=@WEB_SDK_SIM@, got ${Mercury_SDK_DIR}")
endif ()
list(FIND Mercury_INCLUDE_DIRS "@SDK_DIR@/include" INC_IDX)
if (INC_IDX EQUAL -1)
    message(FATAL_ERROR "Expected shared @SDK_DIR@/include in Mercury_INCLUDE_DIRS: ${Mercury_INCLUDE_DIRS}")
endif ()
foreach (DIR ${Mercury_INCLUDE_DIRS})
    string(FIND "${DIR}" "include-glfw" GLFW_POS)
    if (NOT GLFW_POS EQUAL -1)
        message(FATAL_ERROR "EMSCRIPTEN Mercury_INCLUDE_DIRS must not include GLFW: ${Mercury_INCLUDE_DIRS}")
    endif ()
endforeach ()
foreach (LIB ${Mercury_LIBRARIES})
    string(FIND "${LIB}" "@WEB_SDK_SIM@/lib/" LIB_POS)
    if (NOT LIB_POS EQUAL 0)
        message(FATAL_ERROR "Expected web library under @WEB_SDK_SIM@/lib/, got ${LIB}")
    endif ()
endforeach ()
]=])
configure_file("${WEB_CHECK_SRC}/CMakeLists.txt" "${WEB_CHECK_SRC}/CMakeLists.txt" @ONLY)
run_checked("configure web_cfg_check against header-deduplicated sdk-web"
        "${CMAKE_COMMAND}" -S "${WEB_CHECK_SRC}" -B "${WORK}/build-web-check"
        -G "${MERCURY_GENERATOR}"
        "-DMercury_DIR=${WEB_SDK_SIM}/cmake")

# ---------------------------------------------------------------------------
# 4. If build/web-release + Emscripten exist, verify a real WASM game build.
# ---------------------------------------------------------------------------
set(WEB_ENGINE_BUILD "${MERCURY_SOURCE_DIR}/build/web-release")
set(EM_TOOLCHAIN "")
if (DEFINED ENV{EMSDK} AND EXISTS "$ENV{EMSDK}/upstream/emscripten/cmake/Modules/Platform/Emscripten.cmake")
    set(EM_TOOLCHAIN "$ENV{EMSDK}/upstream/emscripten/cmake/Modules/Platform/Emscripten.cmake")
else ()
    foreach (CAND
            "/opt/homebrew/opt/emscripten/libexec/cmake/Modules/Platform/Emscripten.cmake"
            "/usr/local/opt/emscripten/libexec/cmake/Modules/Platform/Emscripten.cmake"
            "/usr/share/emscripten/cmake/Modules/Platform/Emscripten.cmake")
        if (EXISTS "${CAND}")
            set(EM_TOOLCHAIN "${CAND}")
            break ()
        endif ()
    endforeach ()
endif ()

if (EXISTS "${WEB_ENGINE_BUILD}/CMakeCache.txt" AND NOT "${EM_TOOLCHAIN}" STREQUAL "")
    set(WEB_STAGE "${WORK}/web-stage")
    set(WEB_SDK_REAL "${RESOURCES}/sdk-web-real")
    run_checked("cmake --install web-release sdk"
            "${CMAKE_COMMAND}" --install "${WEB_ENGINE_BUILD}" --prefix "${WEB_STAGE}" --component sdk)
    if (EXISTS "${WEB_STAGE}/sdk/examples")
        message(FATAL_ERROR "web-release sdk/examples must not be installed")
    endif ()
    file(MAKE_DIRECTORY "${WEB_SDK_REAL}")
    file(COPY "${WEB_STAGE}/sdk/lib" DESTINATION "${WEB_SDK_REAL}")
    file(COPY "${WEB_STAGE}/sdk/cmake" DESTINATION "${WEB_SDK_REAL}")
    if (EXISTS "${WEB_SDK_REAL}/include")
        message(FATAL_ERROR "real sdk-web bundle must omit include/")
    endif ()

    set(WEB_BUILD "${WORK}/build-web-real")
    run_checked("configure tiny_game against deduplicated sdk-web"
            "${CMAKE_COMMAND}" -S "${TINY_GAME_CMAKE}" -B "${WEB_BUILD}"
            -G "${MERCURY_GENERATOR}"
            -DCMAKE_BUILD_TYPE=Release
            "-DCMAKE_TOOLCHAIN_FILE=${EM_TOOLCHAIN}"
            "-DMercury_DIR=${WEB_SDK_REAL}/cmake")
    run_checked("build tiny_game against deduplicated sdk-web"
            "${CMAKE_COMMAND}" --build "${WEB_BUILD}" --target tiny_game)
    if (NOT EXISTS "${WEB_BUILD}/bin/tiny_game.js")
        message(FATAL_ERROR "tiny_game.js missing after Emscripten SDK build")
    endif ()
    if (NOT EXISTS "${WEB_BUILD}/bin/tiny_game.wasm")
        message(FATAL_ERROR "tiny_game.wasm missing after Emscripten SDK build")
    endif ()
else ()
    message(STATUS "Skipping real Emscripten SDK build check (web-release build or Emscripten toolchain not present)")
endif ()

file(REMOVE_RECURSE "${WORK}")
message(STATUS "sdk_release_layout_test passed")
