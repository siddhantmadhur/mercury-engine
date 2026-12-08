# Go support (the editor's gRPC c-archive + the `mercury` CLI binary).
#
# Both artifacts come from the single Go module rooted at the repository root
# (module mercury.smadhur.dev/mercury, packages under cli/). Neither is built
# for Emscripten targets, and neither is linked into mercury_player or SDK games.

if (EMSCRIPTEN)
    return()
endif ()

find_program(GO_EXECUTABLE go
        HINTS "/usr/local/go/bin" "/opt/homebrew/bin"
        REQUIRED
        DOC "Go toolchain for building the editor gRPC server and mercury CLI")

set(MERCURY_CLI_SOURCE_DIR "${MERCURY_ENGINE_SOURCE_DIR}/cli")
set(MERCURY_RPC_STATICLIB "${CMAKE_BINARY_DIR}/lib/libmercury_rpc.a")
set(MERCURY_RPC_STAGED_HEADER "${CMAKE_BINARY_DIR}/lib/libmercury_rpc.h")
set(MERCURY_RPC_GENERATED_HEADER "${MERCURY_GENERATED_DIR}/mercury/rpc/libmercury_rpc.h")
set(MERCURY_CLI_EXECUTABLE "${CMAKE_BINARY_DIR}/bin/mercury${CMAKE_EXECUTABLE_SUFFIX}")

file(GLOB_RECURSE MERCURY_GO_SOURCES CONFIGURE_DEPENDS
        "${MERCURY_CLI_SOURCE_DIR}/*.go")
set(MERCURY_GO_DEPS
        "${MERCURY_ENGINE_SOURCE_DIR}/main.go"
        ${MERCURY_GO_SOURCES}
        "${MERCURY_ENGINE_SOURCE_DIR}/go.mod"
        "${MERCURY_ENGINE_SOURCE_DIR}/go.sum")

set(MERCURY_GO_CGO_ENV "CGO_ENABLED=1" "CC=${CMAKE_C_COMPILER}")
if (APPLE AND CMAKE_OSX_DEPLOYMENT_TARGET)
    list(APPEND MERCURY_GO_CGO_ENV
            "CGO_CFLAGS=-mmacosx-version-min=${CMAKE_OSX_DEPLOYMENT_TARGET}"
            "CGO_LDFLAGS=-mmacosx-version-min=${CMAKE_OSX_DEPLOYMENT_TARGET}")
endif ()

# 1. C static archive for mercury_editor (libmercury_rpc.a + libmercury_rpc.h).
add_custom_command(
        OUTPUT "${MERCURY_RPC_STATICLIB}" "${MERCURY_RPC_GENERATED_HEADER}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory
                "${CMAKE_BINARY_DIR}/lib"
                "${MERCURY_GENERATED_DIR}/mercury/rpc"
        COMMAND "${CMAKE_COMMAND}" -E env
                ${MERCURY_GO_CGO_ENV}
                "${GO_EXECUTABLE}" build -buildvcs=false -buildmode=c-archive
                -o "${MERCURY_RPC_STATICLIB}"
                ./cli/internal/cbridge
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                "${MERCURY_RPC_STAGED_HEADER}"
                "${MERCURY_RPC_GENERATED_HEADER}"
        WORKING_DIRECTORY "${MERCURY_ENGINE_SOURCE_DIR}"
        DEPENDS ${MERCURY_GO_DEPS}
        COMMENT "Building the Mercury Go gRPC server archive"
        VERBATIM)

add_custom_target(mercury_rpc_go_build
        DEPENDS "${MERCURY_RPC_STATICLIB}" "${MERCURY_RPC_GENERATED_HEADER}")

add_library(mercury_rpc_go STATIC IMPORTED)
set_target_properties(mercury_rpc_go PROPERTIES
        IMPORTED_LOCATION "${MERCURY_RPC_STATICLIB}")
if (APPLE)
    set_property(TARGET mercury_rpc_go APPEND PROPERTY
            INTERFACE_LINK_LIBRARIES "-framework CoreFoundation" "-framework Security" "resolv")
elseif (UNIX)
    set_property(TARGET mercury_rpc_go APPEND PROPERTY
            INTERFACE_LINK_LIBRARIES Threads::Threads "${CMAKE_DL_LIBS}")
endif ()

# 2. Standalone `mercury` CLI binary.
set(MERCURY_CLI_LDFLAGS
        "-X mercury.smadhur.dev/mercury/cli/internal/version.Version=${MERCURY_VERSION_STRING} -X mercury.smadhur.dev/mercury/cli/internal/version.Commit=${MERCURY_GIT_COMMIT}")

add_custom_command(
        OUTPUT "${MERCURY_CLI_EXECUTABLE}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_BINARY_DIR}/bin"
        COMMAND "${GO_EXECUTABLE}" build -buildvcs=false
                -ldflags "${MERCURY_CLI_LDFLAGS}"
                -o "${MERCURY_CLI_EXECUTABLE}"
                .
        WORKING_DIRECTORY "${MERCURY_ENGINE_SOURCE_DIR}"
        DEPENDS ${MERCURY_GO_DEPS}
        COMMENT "Building the mercury CLI"
        VERBATIM)

add_custom_target(mercury_cli ALL DEPENDS "${MERCURY_CLI_EXECUTABLE}")
