# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.

# Standalone headless 3D model cooker (`mercury_model_cook`).
# Links only against Assimp, meshoptimizer, FlatBuffers headers, GLM, stb, and
# nlohmann_json — never against `mercury`, `mercury_editor_core`, or `bgfx`.

cmake_minimum_required(VERSION 3.25)

if (CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    if (APPLE AND NOT DEFINED CMAKE_OSX_DEPLOYMENT_TARGET)
        set(CMAKE_OSX_DEPLOYMENT_TARGET "26.0" CACHE STRING
                "Minimum supported macOS version")
    endif ()
    project(MercuryModelCook LANGUAGES C CXX)
    set(CMAKE_CXX_STANDARD 20)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
    set(CMAKE_CXX_EXTENSIONS OFF)
    set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
    set(CMAKE_DEBUG_POSTFIX "" CACHE STRING "" FORCE)
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")
    set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")

    find_program(_MC_CCACHE ccache HINTS "/opt/homebrew/bin" "/usr/local/bin")
    if (_MC_CCACHE AND NOT DEFINED CMAKE_C_COMPILER_LAUNCHER)
        set(CMAKE_C_COMPILER_LAUNCHER "${_MC_CCACHE}" CACHE STRING "")
    endif ()
    if (_MC_CCACHE AND NOT DEFINED CMAKE_CXX_COMPILER_LAUNCHER)
        set(CMAKE_CXX_COMPILER_LAUNCHER "${_MC_CCACHE}" CACHE STRING "")
    endif ()

    find_package(Threads REQUIRED)
    enable_testing()
endif ()

get_filename_component(_MERCURY_REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
set(_MERCURY_THIRD_PARTY "${_MERCURY_REPO_ROOT}/third_party")

# Reuse existing engine third-party targets when included from root CMakeLists.txt;
# define minimal equivalents only when configuring tools/model_cook standalone.
if (NOT TARGET mercury_fbs_headers)
    add_library(mercury_fbs_headers INTERFACE)
    target_include_directories(mercury_fbs_headers SYSTEM INTERFACE
            "${_MERCURY_THIRD_PARTY}/flatbuffers/include"
            "${_MERCURY_REPO_ROOT}/generated/fbs")
endif ()

if (NOT TARGET mercury_glm)
    add_library(mercury_glm INTERFACE)
    target_include_directories(mercury_glm INTERFACE
            "${_MERCURY_THIRD_PARTY}/glm")
endif ()

if (NOT TARGET mercury_stb)
    add_library(mercury_stb INTERFACE)
    target_include_directories(mercury_stb INTERFACE
            "${_MERCURY_THIRD_PARTY}")
endif ()

if (NOT TARGET nlohmann_json::nlohmann_json)
    add_library(mercury_model_cook_json INTERFACE)
    add_library(nlohmann_json::nlohmann_json ALIAS mercury_model_cook_json)
    target_include_directories(mercury_model_cook_json INTERFACE
            "${_MERCURY_THIRD_PARTY}/nlohmann_json/include")
endif ()

if (NOT TARGET mercury_meshoptimizer)
    file(GLOB _MC_MESHOPT_SOURCES CONFIGURE_DEPENDS
            "${_MERCURY_THIRD_PARTY}/meshoptimizer/src/*.cpp")
    add_library(mercury_meshoptimizer STATIC ${_MC_MESHOPT_SOURCES})
    target_include_directories(mercury_meshoptimizer PUBLIC
            "${_MERCURY_THIRD_PARTY}")
endif ()

if (NOT TARGET assimp)
    set(ASSIMP_BUILD_ASSIMP_TOOLS OFF CACHE BOOL "" FORCE)
    set(ASSIMP_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(ASSIMP_BUILD_ZLIB ON CACHE BOOL "" FORCE)
    set(ASSIMP_INJECT_DEBUG_POSTFIX OFF CACHE BOOL "" FORCE)
    set(ASSIMP_INSTALL_PDB OFF CACHE BOOL "" FORCE)
    set(ASSIMP_WARNINGS_AS_ERRORS OFF CACHE BOOL "" FORCE)
    set(ASSIMP_NO_EXPORT ON CACHE BOOL "" FORCE)
    set(ASSIMP_BUILD_ALL_IMPORTERS_BY_DEFAULT OFF CACHE BOOL "" FORCE)
    set(ASSIMP_BUILD_ALL_EXPORTERS_BY_DEFAULT OFF CACHE BOOL "" FORCE)
    set(ASSIMP_BUILD_OBJ_IMPORTER ON CACHE BOOL "" FORCE)
    set(ASSIMP_BUILD_FBX_IMPORTER ON CACHE BOOL "" FORCE)
    set(ASSIMP_BUILD_GLTF_IMPORTER ON CACHE BOOL "" FORCE)
    set(ASSIMP_BUILD_COLLADA_IMPORTER ON CACHE BOOL "" FORCE)
    add_subdirectory("${_MERCURY_THIRD_PARTY}/assimp"
            "${CMAKE_CURRENT_BINARY_DIR}/assimp" EXCLUDE_FROM_ALL)
    if (APPLE AND TARGET zlibstatic)
        target_compile_definitions(zlibstatic PRIVATE fdopen=fdopen)
    endif ()
endif ()

add_library(mercury_model_cook_lib STATIC
        "${CMAKE_CURRENT_SOURCE_DIR}/model_cook.cc"
        "${CMAKE_CURRENT_SOURCE_DIR}/parallel_obj.cc")
target_compile_features(mercury_model_cook_lib PUBLIC cxx_std_20)
target_include_directories(mercury_model_cook_lib PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}")
target_include_directories(mercury_model_cook_lib PRIVATE
        "${_MERCURY_THIRD_PARTY}/assimp/include")
target_compile_definitions(mercury_model_cook_lib PRIVATE
        GLM_FORCE_DEPTH_ZERO_TO_ONE=1)
target_link_libraries(mercury_model_cook_lib PUBLIC
        mercury_fbs_headers
        mercury_glm
        mercury_meshoptimizer
        mercury_stb
        assimp
        nlohmann_json::nlohmann_json)
if (TARGET zlibstatic)
    target_link_libraries(mercury_model_cook_lib PUBLIC zlibstatic)
endif ()
if (TARGET Threads::Threads)
    target_link_libraries(mercury_model_cook_lib PUBLIC Threads::Threads)
endif ()

add_executable(mercury_model_cook
        "${CMAKE_CURRENT_SOURCE_DIR}/main.cc")
target_compile_features(mercury_model_cook PRIVATE cxx_std_20)
target_link_libraries(mercury_model_cook PRIVATE mercury_model_cook_lib)
set_target_properties(mercury_model_cook PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
foreach (_MC_CONFIG Debug Release RelWithDebInfo MinSizeRel)
    string(TOUPPER "${_MC_CONFIG}" _MC_CONFIG_UPPER)
    set_target_properties(mercury_model_cook PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY_${_MC_CONFIG_UPPER} "${CMAKE_BINARY_DIR}/bin")
endforeach ()
if (APPLE)
    target_link_options(mercury_model_cook PRIVATE
            $<$<OR:$<CONFIG:Release>,$<CONFIG:MinSizeRel>>:-Wl,-dead_strip>)
endif ()

# Standalone verification smoke test (requires no GTest / GPU / bgfx).
if (CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR OR MERCURY_BUILD_TESTS)
    enable_testing()
    add_executable(mercury_model_cook_test
            "${CMAKE_CURRENT_SOURCE_DIR}/model_cook_test.cc")
    target_compile_features(mercury_model_cook_test PRIVATE cxx_std_20)
    target_link_libraries(mercury_model_cook_test PRIVATE
            mercury_model_cook_lib
            nlohmann_json::nlohmann_json)
    set_target_properties(mercury_model_cook_test PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    foreach (_MC_CONFIG Debug Release RelWithDebInfo MinSizeRel)
        string(TOUPPER "${_MC_CONFIG}" _MC_CONFIG_UPPER)
        set_target_properties(mercury_model_cook_test PROPERTIES
                RUNTIME_OUTPUT_DIRECTORY_${_MC_CONFIG_UPPER} "${CMAKE_BINARY_DIR}/bin")
    endforeach ()
    add_test(NAME mercury_model_cook_test COMMAND mercury_model_cook_test)
endif ()
