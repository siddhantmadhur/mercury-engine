# A project whose gameplay is C++. Run it with:
#   ./build/release/bin/monkey_ball
# or from the editor: Play opens the target named in monkey_ball.mproj.
if (CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    cmake_minimum_required(VERSION 3.25)
    project(monkey_ball LANGUAGES C CXX)
endif ()

if (NOT TARGET mercury)
    find_package(Mercury CONFIG REQUIRED)
endif ()

mercury_add_game(monkey_ball
        PROJECT "${CMAKE_CURRENT_SOURCE_DIR}")

if (TARGET mercury_wx_headers OR NOT TARGET mercury)
    mercury_add_editor_system(monkey_ball_systems
            PROJECT "${CMAKE_CURRENT_SOURCE_DIR}")
endif ()
