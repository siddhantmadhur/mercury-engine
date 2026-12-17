# Helper for compiling Mercury BGFX shaders (.sc -> .<backend>.shbin) using shaderc.

function(mercury_compile_bgfx_shaders)
    cmake_parse_arguments(
        ARG
        ""
        "OUTPUT_DIR;PROFILE;PLATFORM;SUFFIX;VARYING_DEF;OUT_FILES_VAR"
        "SHADERS;INCLUDE_DIRS;DEPENDS"
        ${ARGN}
    )

    if (NOT ARG_OUTPUT_DIR OR NOT ARG_PROFILE OR NOT ARG_PLATFORM OR NOT ARG_SUFFIX OR NOT ARG_OUT_FILES_VAR)
        message(FATAL_ERROR "mercury_compile_bgfx_shaders: missing required arguments")
    endif ()

    set(_INC_FLAGS "")
    foreach (_DIR ${ARG_INCLUDE_DIRS})
        list(APPEND _INC_FLAGS "-i" "${_DIR}")
    endforeach ()

    set(_OUT_FILES "")
    foreach (_SHADER ${ARG_SHADERS})
        get_filename_component(_NAME "${_SHADER}" NAME_WE)
        if (_NAME MATCHES "^vs_")
            set(_TYPE "vertex")
            set(_VARYING_FLAGS "--varyingdef" "${ARG_VARYING_DEF}")
        elseif (_NAME MATCHES "^fs_")
            set(_TYPE "fragment")
            set(_VARYING_FLAGS "--varyingdef" "${ARG_VARYING_DEF}")
        elseif (_NAME MATCHES "^cs_")
            set(_TYPE "compute")
            set(_VARYING_FLAGS "")
        else ()
            message(FATAL_ERROR "Shader '${_SHADER}' must start with vs_, fs_, or cs_")
        endif ()

        set(_OUT_FILE "${ARG_OUTPUT_DIR}/${_NAME}.${ARG_SUFFIX}.shbin")
        add_custom_command(
            OUTPUT "${_OUT_FILE}"
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${ARG_OUTPUT_DIR}"
            COMMAND "${BGFX_SHADERC}"
                    -f "${_SHADER}"
                    -o "${_OUT_FILE}"
                    --platform "${ARG_PLATFORM}"
                    --type "${_TYPE}"
                    --profile "${ARG_PROFILE}"
                    ${_VARYING_FLAGS}
                    ${_INC_FLAGS}
                    -O 3
            DEPENDS "${_SHADER}" ${ARG_VARYING_DEF} ${ARG_DEPENDS} "${BGFX_SHADERC_TARGET}"
            COMMENT "SHADERC (${ARG_PROFILE}) ${_NAME}"
            VERBATIM
        )
        list(APPEND _OUT_FILES "${_OUT_FILE}")
    endforeach ()

    set(${ARG_OUT_FILES_VAR} "${_OUT_FILES}" PARENT_SCOPE)
endfunction()
