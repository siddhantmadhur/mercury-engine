# Shared Emscripten/WebAssembly link configuration for Mercury player and games.

function(mercury_apply_emscripten_link_options TARGET)
    target_link_options(${TARGET} PRIVATE
            "--use-port=contrib.glfw3"
            "-fwasm-exceptions"
            "-sUSE_WEBGL2=1"
            "-sFULL_ES3=1"
            "-sMIN_WEBGL_VERSION=2"
            "-sMAX_WEBGL_VERSION=2"
            "-sALLOW_MEMORY_GROWTH=1"
            "-sINITIAL_MEMORY=134217728"
            "-sSTACK_SIZE=1048576"
            "-sFORCE_FILESYSTEM=1"
            "-lidbfs.js"
            "-sEXPORTED_RUNTIME_METHODS=['FS','IDBFS','callMain']"
            "-sMODULARIZE=1"
            "-sEXPORT_NAME=MercuryModule"
            "-Wno-limited-postlink-optimizations"
            $<$<OR:$<CONFIG:Release>,$<CONFIG:MinSizeRel>>:-Oz>)
    set_target_properties(${TARGET} PROPERTIES SUFFIX ".js")
endfunction()
