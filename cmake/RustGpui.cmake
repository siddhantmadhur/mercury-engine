# Mercury Editor (Rust GPUI frontend: `editor_gpui/` -> `bin/mercury_editor`).
#
# Mirrors cmake/Go.cmake: Cargo builds the Rust frontend against the C++
# `mercury_editor_ffi` shared library and copies the executable into
# `${CMAKE_BINARY_DIR}/bin/mercury_editor`.

if (EMSCRIPTEN)
    return()
endif ()

find_program(CARGO_EXECUTABLE cargo
        HINTS "$ENV{CARGO_HOME}/bin" "$ENV{HOME}/.cargo/bin" "/opt/homebrew/bin" "/usr/local/bin"
        DOC "Rust Cargo toolchain for building mercury_editor")

if (NOT CARGO_EXECUTABLE)
    message(FATAL_ERROR
            "Rust Cargo toolchain not found; required to build mercury_editor. "
            "Install Rust/Cargo (https://rustup.rs) or run `mercury setup`, "
            "or configure with -DMERCURY_BUILD_EDITOR=OFF.")
endif ()

set(MERCURY_GPUI_SOURCE_DIR "${MERCURY_ENGINE_SOURCE_DIR}/editor_gpui")
set(MERCURY_GPUI_CARGO_TARGET_DIR "${CMAKE_BINARY_DIR}/cargo-target")
set(MERCURY_EDITOR_EXECUTABLE "${CMAKE_BINARY_DIR}/bin/mercury_editor${CMAKE_EXECUTABLE_SUFFIX}")

if (CMAKE_BUILD_TYPE STREQUAL "Debug")
    set(MERCURY_GPUI_CARGO_PROFILE_ARGS "")
    set(MERCURY_GPUI_CARGO_SUBDIR "debug")
else ()
    set(MERCURY_GPUI_CARGO_PROFILE_ARGS "--release")
    set(MERCURY_GPUI_CARGO_SUBDIR "release")
endif ()

set(MERCURY_GPUI_CARGO_OUT
        "${MERCURY_GPUI_CARGO_TARGET_DIR}/${MERCURY_GPUI_CARGO_SUBDIR}/mercury_editor${CMAKE_EXECUTABLE_SUFFIX}")

file(GLOB_RECURSE MERCURY_GPUI_RUST_SOURCES CONFIGURE_DEPENDS
        "${MERCURY_GPUI_SOURCE_DIR}/crates/*.rs"
        "${MERCURY_GPUI_SOURCE_DIR}/crates/*/Cargo.toml"
        "${MERCURY_GPUI_SOURCE_DIR}/crates/*.svg"
        "${MERCURY_GPUI_SOURCE_DIR}/crates/*.ttf")
set(MERCURY_GPUI_DEPS
        ${MERCURY_GPUI_RUST_SOURCES}
        "${MERCURY_GPUI_SOURCE_DIR}/Cargo.toml"
        "${MERCURY_GPUI_SOURCE_DIR}/Cargo.lock")

set(MERCURY_GPUI_ENV
        "CARGO_TARGET_DIR=${MERCURY_GPUI_CARGO_TARGET_DIR}"
        "MERCURY_FFI_LIB_DIR=${CMAKE_BINARY_DIR}/lib")
if (APPLE AND CMAKE_OSX_DEPLOYMENT_TARGET)
    list(APPEND MERCURY_GPUI_ENV
            "MACOSX_DEPLOYMENT_TARGET=${CMAKE_OSX_DEPLOYMENT_TARGET}")
endif ()

set(MERCURY_GPUI_MANIFEST "${MERCURY_GPUI_SOURCE_DIR}/Cargo.toml")
set(MERCURY_GPUI_PREPARE_CMD "")
if (UNIX AND NOT APPLE)
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    set(MERCURY_GPUI_PATCH_SCRIPT "${MERCURY_ENGINE_SOURCE_DIR}/scripts/patch_gpui_wayland_ime.py")
    set(MERCURY_GPUI_PATCH_DIR "${CMAKE_BINARY_DIR}/gpui-build")
    set(MERCURY_GPUI_MANIFEST "${MERCURY_GPUI_PATCH_DIR}/Cargo.toml")
    list(APPEND MERCURY_GPUI_DEPS "${MERCURY_GPUI_PATCH_SCRIPT}")
    set(MERCURY_GPUI_PREPARE_CMD
            COMMAND "${Python3_EXECUTABLE}" "${MERCURY_GPUI_PATCH_SCRIPT}"
                    --cargo "${CARGO_EXECUTABLE}"
                    --editor-dir "${MERCURY_GPUI_SOURCE_DIR}"
                    --out-dir "${MERCURY_GPUI_PATCH_DIR}")
endif ()

add_custom_command(
        OUTPUT "${MERCURY_EDITOR_EXECUTABLE}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_BINARY_DIR}/bin"
        ${MERCURY_GPUI_PREPARE_CMD}
        COMMAND "${CMAKE_COMMAND}" -E env
                ${MERCURY_GPUI_ENV}
                "${CARGO_EXECUTABLE}" build ${MERCURY_GPUI_CARGO_PROFILE_ARGS}
                --manifest-path "${MERCURY_GPUI_MANIFEST}"
                -p mercury_editor
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                "${MERCURY_GPUI_CARGO_OUT}"
                "${MERCURY_EDITOR_EXECUTABLE}"
        DEPENDS mercury_editor_ffi mercury_materials ${MERCURY_GPUI_DEPS}
        COMMENT "Building mercury_editor (Rust GPUI frontend)"
        VERBATIM)

add_custom_target(mercury_editor ALL DEPENDS "${MERCURY_EDITOR_EXECUTABLE}")
add_dependencies(mercury_editor mercury_player)
if (TARGET mercury_materials_web)
    add_dependencies(mercury_editor mercury_materials_web)
endif ()
