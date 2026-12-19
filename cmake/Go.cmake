# Go support (the standalone `mercury` CLI binary and examples snippet index).
#
# Both artifacts come from the single Go module at cli/. Neither is built for
# Emscripten targets, and Go is optional (the Rust editor has its own native
# tonic gRPC server and does not require Go).

if (EMSCRIPTEN)
    return()
endif ()

find_program(GO_EXECUTABLE go
        HINTS "/usr/local/go/bin" "/opt/homebrew/bin"
        DOC "Go toolchain for building the standalone mercury CLI")

if (NOT GO_EXECUTABLE)
    message(STATUS "Go toolchain not found; skipping mercury_cli and mercury_examples_index")
    return()
endif ()

set(MERCURY_CLI_SOURCE_DIR "${MERCURY_ENGINE_SOURCE_DIR}/cli")
set(MERCURY_CLI_EXECUTABLE "${CMAKE_BINARY_DIR}/bin/mercury${CMAKE_EXECUTABLE_SUFFIX}")

file(GLOB_RECURSE MERCURY_GO_SOURCES CONFIGURE_DEPENDS
        "${MERCURY_CLI_SOURCE_DIR}/*.go")
set(MERCURY_GO_DEPS
        ${MERCURY_GO_SOURCES}
        "${MERCURY_CLI_SOURCE_DIR}/go.mod"
        "${MERCURY_CLI_SOURCE_DIR}/go.sum")

# 1. Standalone `mercury` CLI binary.
set(MERCURY_CLI_LDFLAGS
        "-X git.smadhur.dev/mercury/cli/internal/version.Version=${MERCURY_VERSION_STRING} -X git.smadhur.dev/mercury/cli/internal/version.Commit=${MERCURY_GIT_COMMIT}")

add_custom_command(
        OUTPUT "${MERCURY_CLI_EXECUTABLE}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_BINARY_DIR}/bin"
        COMMAND "${GO_EXECUTABLE}" build -trimpath -buildvcs=false
                -ldflags "${MERCURY_CLI_LDFLAGS}"
                -o "${MERCURY_CLI_EXECUTABLE}"
                ./cmd/mercury
        WORKING_DIRECTORY "${MERCURY_CLI_SOURCE_DIR}"
        DEPENDS ${MERCURY_GO_DEPS}
        COMMENT "Building the mercury CLI"
        VERBATIM)

add_custom_target(mercury_cli ALL DEPENDS "${MERCURY_CLI_EXECUTABLE}")

# 2. Examples snippet index (`share/examples-index.json`), installed into sdk/share/.
set(MERCURY_EXAMPLES_INDEX_FILE "${CMAKE_BINARY_DIR}/share/examples-index.json")
file(GLOB_RECURSE MERCURY_EXAMPLE_INDEX_INPUTS CONFIGURE_DEPENDS
        "${MERCURY_ENGINE_SOURCE_DIR}/examples/*/Source/*.h"
        "${MERCURY_ENGINE_SOURCE_DIR}/examples/*/Source/*.cc"
        "${MERCURY_ENGINE_SOURCE_DIR}/examples/*/*.mproj"
        "${MERCURY_ENGINE_SOURCE_DIR}/examples/*/Content/Input/*.minput"
        "${MERCURY_ENGINE_SOURCE_DIR}/examples/*/Content/Materials/*.masset"
        "${MERCURY_ENGINE_SOURCE_DIR}/examples/*/Tests/*.mtest")

add_custom_command(
        OUTPUT "${MERCURY_EXAMPLES_INDEX_FILE}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_BINARY_DIR}/share"
        COMMAND "${GO_EXECUTABLE}" run ./cmd/gen-examples-index
                --examples "${MERCURY_ENGINE_SOURCE_DIR}/examples"
                --out "${MERCURY_EXAMPLES_INDEX_FILE}"
        WORKING_DIRECTORY "${MERCURY_CLI_SOURCE_DIR}"
        DEPENDS ${MERCURY_GO_DEPS} ${MERCURY_EXAMPLE_INDEX_INPUTS}
        COMMENT "Generating Mercury examples snippet index"
        VERBATIM)

add_custom_target(mercury_examples_index ALL DEPENDS "${MERCURY_EXAMPLES_INDEX_FILE}")
