# Locates Emscripten.cmake from EMSDK, Homebrew, or emcc on PATH so
# `cmake --preset web-release` works with or without `emcmake`.

if (DEFINED ENV{EMSDK} AND EXISTS "$ENV{EMSDK}/upstream/emscripten/cmake/Modules/Platform/Emscripten.cmake")
    set(_MERCURY_EMSCRIPTEN_TOOLCHAIN "$ENV{EMSDK}/upstream/emscripten/cmake/Modules/Platform/Emscripten.cmake")
else ()
    set(_MERCURY_EMSCRIPTEN_HINTS
            "/opt/homebrew/opt/emscripten/libexec"
            "/usr/local/opt/emscripten/libexec"
            "/usr/share/emscripten")
    find_program(_MERCURY_EMCC emcc)
    if (_MERCURY_EMCC)
        get_filename_component(_MERCURY_EMCC_REAL "${_MERCURY_EMCC}" REALPATH)
        get_filename_component(_MERCURY_EMCC_DIR "${_MERCURY_EMCC_REAL}" DIRECTORY)
        list(PREPEND _MERCURY_EMSCRIPTEN_HINTS "${_MERCURY_EMCC_DIR}")
    endif ()
    foreach (_HINT ${_MERCURY_EMSCRIPTEN_HINTS})
        if (EXISTS "${_HINT}/cmake/Modules/Platform/Emscripten.cmake")
            set(_MERCURY_EMSCRIPTEN_TOOLCHAIN "${_HINT}/cmake/Modules/Platform/Emscripten.cmake")
            break ()
        endif ()
    endforeach ()
endif ()

if (NOT _MERCURY_EMSCRIPTEN_TOOLCHAIN)
    message(FATAL_ERROR
            "Could not find Emscripten.cmake. Install Emscripten (e.g. `brew install emscripten` or emsdk) or configure via `emcmake cmake`.")
endif ()

include("${_MERCURY_EMSCRIPTEN_TOOLCHAIN}")

string(APPEND CMAKE_CXX_FLAGS_INIT " -fwasm-exceptions")
string(APPEND CMAKE_EXE_LINKER_FLAGS_INIT " -fwasm-exceptions")
