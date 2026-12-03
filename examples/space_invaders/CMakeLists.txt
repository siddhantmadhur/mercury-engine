# A project whose gameplay is C++. Run it with:
#   ./build/release/bin/space_invaders
# or from the editor: Play opens the target named in space_invaders.mproj.
if (CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    cmake_minimum_required(VERSION 3.25)
    project(space_invaders LANGUAGES C CXX)
endif ()

if (NOT TARGET mercury)
    find_package(Mercury CONFIG REQUIRED)
endif ()

mercury_add_game(space_invaders
        PROJECT "${CMAKE_CURRENT_SOURCE_DIR}")

if (TARGET mercury_wx_headers OR NOT TARGET mercury)
    mercury_add_editor_system(space_invaders_systems
            PROJECT "${CMAKE_CURRENT_SOURCE_DIR}")
endif ()
