# Verifies MercuryVersion.cmake tag resolution and normalization across
# Release (tagged, untagged, explicit override) and Debug builds.

cmake_minimum_required(VERSION 3.25)

if (NOT DEFINED MERCURY_SOURCE_DIR)
    message(FATAL_ERROR "MERCURY_SOURCE_DIR is required")
endif ()

include("${MERCURY_SOURCE_DIR}/cmake/MercuryVersion.cmake")

function(assert_eq ACTUAL EXPECTED LABEL)
    if (NOT "${ACTUAL}" STREQUAL "${EXPECTED}")
        message(FATAL_ERROR "${LABEL}: expected '${EXPECTED}', got '${ACTUAL}'")
    endif ()
endfunction()

# 1. Normalization unit checks
mercury_normalize_release_tag("release/1.0" "1.0.0" VER TAG)
assert_eq("${VER}" "1.0" "release/1.0 version")
assert_eq("${TAG}" "release/1.0" "release/1.0 tag")

mercury_normalize_release_tag("release/1.2.3" "1.0.0" VER TAG)
assert_eq("${VER}" "1.2.3" "release/1.2.3 version")
assert_eq("${TAG}" "release/1.2.3" "release/1.2.3 tag")

mercury_normalize_release_tag("1.0-rc.1" "1.0.0" VER TAG)
assert_eq("${VER}" "1.0-rc.1" "1.0-rc.1 version")
assert_eq("${TAG}" "1.0-rc.1" "1.0-rc.1 tag")

mercury_normalize_release_tag("v2.1.0" "1.0.0" VER TAG)
assert_eq("${VER}" "2.1.0" "v2.1.0 version")
assert_eq("${TAG}" "v2.1.0" "v2.1.0 tag")

mercury_normalize_release_tag("nightly" "1.0.0" VER TAG)
assert_eq("${VER}" "1.0.0" "non-semver tag falls back to PROJECT_VERSION")
assert_eq("${TAG}" "nightly" "non-semver tag keeps raw tag")

# 2. Git repo end-to-end checks
find_package(Git REQUIRED)
set(TEMP_REPO "${CMAKE_CURRENT_BINARY_DIR}/mercury_version_test_repo")
file(REMOVE_RECURSE "${TEMP_REPO}")
file(MAKE_DIRECTORY "${TEMP_REPO}")

execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${TEMP_REPO}" init -q RESULT_VARIABLE RC)
if (NOT RC EQUAL 0)
    message(FATAL_ERROR "git init failed")
endif ()
execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${TEMP_REPO}" config user.email "test@mercury.local")
execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${TEMP_REPO}" config user.name "Test")
file(WRITE "${TEMP_REPO}/README.md" "hello\n")
execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${TEMP_REPO}" add README.md)
execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${TEMP_REPO}" commit -q -m "init")

# Untagged commit: Debug gets -dev, Release gets PROJECT_VERSION and empty tag.
mercury_resolve_version("${TEMP_REPO}" "1.0.0" "Debug" VER TAG COMMIT)
assert_eq("${VER}" "1.0.0-dev" "untagged debug version")
assert_eq("${TAG}" "" "untagged debug tag")
if ("${COMMIT}" STREQUAL "")
    message(FATAL_ERROR "expected non-empty commit sha")
endif ()

set(MERCURY_RELEASE_TAG "")
set(ENV{CI_COMMIT_TAG} "")
set(ENV{GITHUB_REF_TYPE} "")
set(ENV{GITHUB_REF_NAME} "")
mercury_resolve_version("${TEMP_REPO}" "1.0.0" "Release" VER TAG COMMIT)
assert_eq("${VER}" "1.0.0" "untagged release version")
assert_eq("${TAG}" "" "untagged release tag")

# Tag HEAD with release/1.0
execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${TEMP_REPO}" tag "release/1.0")
mercury_resolve_version("${TEMP_REPO}" "1.0.0" "Release" VER TAG COMMIT)
assert_eq("${VER}" "1.0" "tagged release/1.0 version")
assert_eq("${TAG}" "release/1.0" "tagged release/1.0 tag")

# Debug build ignores release tag and keeps -dev
mercury_resolve_version("${TEMP_REPO}" "1.0.0" "Debug" VER TAG COMMIT)
assert_eq("${VER}" "1.0.0-dev" "tagged debug version")
assert_eq("${TAG}" "" "tagged debug tag")

# CI_COMMIT_TAG overrides git describe on Release
set(ENV{CI_COMMIT_TAG} "1.0-rc.2")
mercury_resolve_version("${TEMP_REPO}" "1.0.0" "Release" VER TAG COMMIT)
assert_eq("${VER}" "1.0-rc.2" "CI_COMMIT_TAG version")
assert_eq("${TAG}" "1.0-rc.2" "CI_COMMIT_TAG tag")
set(ENV{CI_COMMIT_TAG} "")

# Explicit MERCURY_RELEASE_TAG overrides everything on Release
set(MERCURY_RELEASE_TAG "v1.4.0")
mercury_resolve_version("${TEMP_REPO}" "1.0.0" "Release" VER TAG COMMIT)
assert_eq("${VER}" "1.4.0" "MERCURY_RELEASE_TAG version")
assert_eq("${TAG}" "v1.4.0" "MERCURY_RELEASE_TAG tag")

file(REMOVE_RECURSE "${TEMP_REPO}")
message(STATUS "EditorVersionCmakeTest passed")
