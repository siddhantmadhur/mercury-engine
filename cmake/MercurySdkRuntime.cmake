# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.
#
# Install-time script (install(SCRIPT ... COMPONENT sdk)) that copies the
# shared libraries libmercury.a needs at link and run time (Embree and its
# non-system dependencies such as TBB) into <prefix>/sdk/lib, so a game builds
# and runs against the SDK on a Mac without Homebrew's embree.
#
# Inputs (set with install(CODE) before this script runs):
#   MERCURY_SDK_RUNTIME_LIBRARIES  absolute paths of the libraries to ship
#
# Each copy gets an @rpath install name, @rpath references to its siblings and
# an @loader_path run path, and is ad-hoc re-signed (install_name_tool
# invalidates the signature and arm64 refuses unsigned code).

if (NOT APPLE)
    return()
endif ()
if (NOT MERCURY_SDK_RUNTIME_LIBRARIES)
    return()
endif ()

set(_dest "$ENV{DESTDIR}${CMAKE_INSTALL_PREFIX}/sdk/lib")
file(MAKE_DIRECTORY "${_dest}")

file(GET_RUNTIME_DEPENDENCIES
        LIBRARIES ${MERCURY_SDK_RUNTIME_LIBRARIES}
        RESOLVED_DEPENDENCIES_VAR _deps
        UNRESOLVED_DEPENDENCIES_VAR _unresolved
        POST_EXCLUDE_REGEXES "^/usr/lib/" "^/System/")
if (_unresolved)
    message(FATAL_ERROR "Cannot resolve SDK runtime dependencies: ${_unresolved}")
endif ()

# Name every copy by its install name (what dependents record), not by the
# file it resolves to: libtbb.12.dylib, not libtbb.12.20.dylib.
function(_mercury_install_name LIB OUT)
    execute_process(COMMAND otool -D "${LIB}"
            OUTPUT_VARIABLE _out RESULT_VARIABLE _rc)
    if (NOT _rc EQUAL 0)
        message(FATAL_ERROR "otool -D failed on ${LIB}")
    endif ()
    string(STRIP "${_out}" _out)
    string(REPLACE "\n" ";" _lines "${_out}")
    list(GET _lines -1 _id)
    get_filename_component(_name "${_id}" NAME)
    set(${OUT} "${_name}" PARENT_SCOPE)
endfunction()

set(_names "")
set(_copies "")
foreach (_lib IN LISTS MERCURY_SDK_RUNTIME_LIBRARIES _deps)
    file(REAL_PATH "${_lib}" _real)
    _mercury_install_name("${_real}" _name)
    if (_name IN_LIST _names)
        continue()
    endif ()
    set(_copy "${_dest}/${_name}")
    message(STATUS "Installing: ${_copy}")
    file(COPY_FILE "${_real}" "${_copy}")
    file(CHMOD "${_copy}" PERMISSIONS
            OWNER_READ OWNER_WRITE GROUP_READ WORLD_READ)
    list(APPEND _names "${_name}")
    list(APPEND _copies "${_copy}")
    list(APPEND CMAKE_INSTALL_MANIFEST_FILES "${_copy}")
endforeach ()

foreach (_copy IN LISTS _copies)
    get_filename_component(_name "${_copy}" NAME)
    set(_args -id "@rpath/${_name}")
    execute_process(COMMAND otool -L "${_copy}" OUTPUT_VARIABLE _otool)
    string(REPLACE "\n" ";" _lines "${_otool}")
    foreach (_line IN LISTS _lines)
        if (NOT _line MATCHES "^[ \t]+([^ \t].*) \\(compatibility version")
            continue()
        endif ()
        set(_dep "${CMAKE_MATCH_1}")
        get_filename_component(_dep_name "${_dep}" NAME)
        if (_dep_name IN_LIST _names AND NOT _dep STREQUAL "@rpath/${_dep_name}")
            list(APPEND _args -change "${_dep}" "@rpath/${_dep_name}")
        endif ()
    endforeach ()
    execute_process(COMMAND install_name_tool ${_args} "${_copy}"
            RESULT_VARIABLE _rc ERROR_QUIET)
    if (NOT _rc EQUAL 0)
        message(FATAL_ERROR "install_name_tool failed on ${_copy}")
    endif ()
    execute_process(COMMAND otool -l "${_copy}" OUTPUT_VARIABLE _load)
    if (NOT _load MATCHES "path @loader_path ")
        execute_process(COMMAND install_name_tool -add_rpath @loader_path "${_copy}"
                RESULT_VARIABLE _rc ERROR_QUIET)
        if (NOT _rc EQUAL 0)
            message(FATAL_ERROR "install_name_tool -add_rpath failed on ${_copy}")
        endif ()
    endif ()
    execute_process(COMMAND codesign -f -s - "${_copy}"
            RESULT_VARIABLE _rc OUTPUT_QUIET ERROR_QUIET)
    if (NOT _rc EQUAL 0)
        message(FATAL_ERROR "codesign failed on ${_copy}")
    endif ()
endforeach ()
