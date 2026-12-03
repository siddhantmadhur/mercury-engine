# A project whose gameplay is C++. Run it with:
#   ./build/release/bin/breakout
# or from the editor: Play opens the target named in breakout.mproj.
if (CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    cmake_minimum_required(VERSION 3.25)
    project(breakout LANGUAGES C CXX)
endif ()

if (NOT TARGET mercury)
    find_package(Mercury CONFIG REQUIRED)
endif ()

mercury_add_game(breakout
        PROJECT "${CMAKE_CURRENT_SOURCE_DIR}")

if (TARGET mercury_wx_headers OR NOT TARGET mercury)
    mercury_add_editor_system(breakout_systems
            PROJECT "${CMAKE_CURRENT_SOURCE_DIR}")
endif ()
