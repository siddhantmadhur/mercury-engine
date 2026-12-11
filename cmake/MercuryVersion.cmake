# Resolves Mercury Engine's version strings from build configuration and Git tags.
#
# When MERCURY_RELEASE_TAG is explicitly set (non-empty), it stamps the version
# on any build type (including Debug / RelWithDebInfo, e.g. from `mercury update
# --local` passing "1.0.1-dev.<sha>").
# Otherwise, non-Release builds keep "<PROJECT_VERSION>-dev", and Release builds
# (CMAKE_BUILD_TYPE STREQUAL "Release") inspect:
#   1. CI environment tag (CI_COMMIT_TAG or GITHUB_REF_NAME when GITHUB_REF_TYPE == "tag")
#   2. Exact Git tag on HEAD (`git describe --tags --exact-match HEAD`)
#
# When a tag is present (e.g. "release/1.0", "1.0-rc.1", "v1.0.0", "1.0.1-dev.abc1234"):
#   - MERCURY_VERSION_TAG holds the raw tag string.
#   - MERCURY_VERSION_STRING strips a leading "release/" or "v" (before a digit)
#     if the remainder starts with "<major>.<minor>", preserving extension ABI
#     compatibility checks while reflecting the tagged version. Otherwise it
#     falls back to PROJECT_VERSION.

function(mercury_normalize_release_tag RAW_TAG PROJECT_VERSION OUT_VERSION OUT_TAG)
    string(STRIP "${RAW_TAG}" CLEAN_TAG)
    set(${OUT_TAG} "${CLEAN_TAG}" PARENT_SCOPE)

    if (CLEAN_TAG STREQUAL "")
        set(${OUT_VERSION} "${PROJECT_VERSION}" PARENT_SCOPE)
        return()
    endif ()

    set(CANDIDATE "${CLEAN_TAG}")
    if (CANDIDATE MATCHES "^release/(.+)$")
        set(CANDIDATE "${CMAKE_MATCH_1}")
    elseif (CANDIDATE MATCHES "^v([0-9].*)$")
        set(CANDIDATE "${CMAKE_MATCH_1}")
    endif ()

    if (CANDIDATE MATCHES "^[0-9]+\\.[0-9]+")
        set(${OUT_VERSION} "${CANDIDATE}" PARENT_SCOPE)
    else ()
        set(${OUT_VERSION} "${PROJECT_VERSION}" PARENT_SCOPE)
    endif ()
endfunction()

function(mercury_resolve_version SOURCE_DIR PROJECT_VERSION BUILD_TYPE OUT_VERSION OUT_TAG OUT_COMMIT)
    set(GIT_COMMIT "")
    find_package(Git QUIET)
    if (GIT_FOUND AND EXISTS "${SOURCE_DIR}/.git")
        execute_process(
                COMMAND "${GIT_EXECUTABLE}" -C "${SOURCE_DIR}" rev-parse --short=7 HEAD
                OUTPUT_VARIABLE GIT_COMMIT_RAW
                RESULT_VARIABLE GIT_COMMIT_RES
                ERROR_QUIET
                OUTPUT_STRIP_TRAILING_WHITESPACE)
        if (GIT_COMMIT_RES EQUAL 0)
            set(GIT_COMMIT "${GIT_COMMIT_RAW}")
        endif ()
    endif ()
    set(${OUT_COMMIT} "${GIT_COMMIT}" PARENT_SCOPE)

    set(_EXPLICIT_TAG "")
    if (DEFINED MERCURY_RELEASE_TAG)
        string(STRIP "${MERCURY_RELEASE_TAG}" _EXPLICIT_TAG)
    endif ()
    if (NOT "${_EXPLICIT_TAG}" STREQUAL "")
        mercury_normalize_release_tag("${_EXPLICIT_TAG}" "${PROJECT_VERSION}"
                RESOLVED_VER RESOLVED_TAG)
        set(${OUT_VERSION} "${RESOLVED_VER}" PARENT_SCOPE)
        set(${OUT_TAG} "${RESOLVED_TAG}" PARENT_SCOPE)
        return()
    endif ()

    if (NOT BUILD_TYPE STREQUAL "Release")
        set(${OUT_VERSION} "${PROJECT_VERSION}-dev" PARENT_SCOPE)
        set(${OUT_TAG} "" PARENT_SCOPE)
        return()
    endif ()

    set(RAW_TAG "")
    if (DEFINED ENV{CI_COMMIT_TAG} AND NOT "$ENV{CI_COMMIT_TAG}" STREQUAL "")
        set(RAW_TAG "$ENV{CI_COMMIT_TAG}")
    elseif (DEFINED ENV{GITHUB_REF_TYPE} AND "$ENV{GITHUB_REF_TYPE}" STREQUAL "tag" AND
            DEFINED ENV{GITHUB_REF_NAME} AND NOT "$ENV{GITHUB_REF_NAME}" STREQUAL "")
        set(RAW_TAG "$ENV{GITHUB_REF_NAME}")
    elseif (GIT_FOUND AND EXISTS "${SOURCE_DIR}/.git")
        execute_process(
                COMMAND "${GIT_EXECUTABLE}" -C "${SOURCE_DIR}" describe --tags --exact-match HEAD
                OUTPUT_VARIABLE GIT_TAG_RAW
                RESULT_VARIABLE GIT_TAG_RES
                ERROR_QUIET
                OUTPUT_STRIP_TRAILING_WHITESPACE)
        if (GIT_TAG_RES EQUAL 0 AND NOT "${GIT_TAG_RAW}" STREQUAL "")
            set(RAW_TAG "${GIT_TAG_RAW}")
        endif ()
    endif ()

    mercury_normalize_release_tag("${RAW_TAG}" "${PROJECT_VERSION}" RESOLVED_VER RESOLVED_TAG)
    set(${OUT_VERSION} "${RESOLVED_VER}" PARENT_SCOPE)
    set(${OUT_TAG} "${RESOLVED_TAG}" PARENT_SCOPE)
endfunction()
