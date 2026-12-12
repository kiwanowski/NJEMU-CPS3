# NJEMU CPS3 build identity.
#
# The release number is the project version set in CMakeLists.txt
# (project(... VERSION x.y.z)). Git only identifies the build: the artifact
# version becomes "x.y.z+g<sha>" (".dirty" with uncommitted changes) and the
# runtime build ID "x.y.z (<sha>)".

function(_njemu_git source_dir output_var)
    set(_args ${ARGN})
    execute_process(
        COMMAND "${_NJEMU_GIT_EXECUTABLE}" -C "${source_dir}" ${_args}
        RESULT_VARIABLE _result
        OUTPUT_VARIABLE _output
        ERROR_QUIET
        OUTPUT_STRIP_TRAILING_WHITESPACE
    )
    if(_result EQUAL 0)
        set(${output_var} "${_output}" PARENT_SCOPE)
    else()
        set(${output_var} "" PARENT_SCOPE)
    endif()
endfunction()

function(_njemu_short_sha value output_var)
    string(TOLOWER "${value}" _value)
    string(LENGTH "${_value}" _length)
    if(_length LESS 7 OR _length GREATER 40 OR NOT "${_value}" MATCHES "^[0-9a-f]+$")
        set(${output_var} "" PARENT_SCOPE)
        return()
    endif()
    if(_length GREATER 8)
        string(SUBSTRING "${_value}" 0 8 _value)
    endif()
    set(${output_var} "${_value}" PARENT_SCOPE)
endfunction()

function(njemu_derive_version source_dir release_version)
    if(NOT "${release_version}" MATCHES "^(0|[1-9][0-9]*)\\.(0|[1-9][0-9]*)\\.(0|[1-9][0-9]*)$")
        message(FATAL_ERROR "not a release version (x.y.z): '${release_version}'")
    endif()
    set(_major "${CMAKE_MATCH_1}")
    set(_minor "${CMAKE_MATCH_2}")
    set(_patch "${CMAKE_MATCH_3}")
    get_filename_component(_source_dir "${source_dir}" ABSOLUTE)

    set(_sha "")
    set(_dirty FALSE)
    unset(_NJEMU_GIT_EXECUTABLE CACHE)
    find_program(_NJEMU_GIT_EXECUTABLE NAMES git)
    if(_NJEMU_GIT_EXECUTABLE)
        _njemu_git("${_source_dir}" _inside rev-parse --is-inside-work-tree)
        if("${_inside}" STREQUAL "true")
            _njemu_git("${_source_dir}" _head rev-parse HEAD)
            _njemu_short_sha("${_head}" _sha)
            _njemu_git("${_source_dir}" _status status --porcelain --untracked-files=no)
            if(NOT "${_status}" STREQUAL "")
                set(_dirty TRUE)
            endif()
        endif()
    endif()
    # CI containers may refuse to run git on the checkout; use the commit the
    # workflow reports instead.
    if("${_sha}" STREQUAL "" AND DEFINED ENV{GITHUB_SHA})
        _njemu_short_sha("$ENV{GITHUB_SHA}" _sha)
    endif()

    if("${_sha}" STREQUAL "")
        set(_version "${release_version}+source")
        set(_build_number "unknown")
        set(_source "source")
    else()
        set(_version "${release_version}+g${_sha}")
        if(_dirty)
            string(APPEND _version ".dirty")
        endif()
        set(_build_number "${_sha}")
        set(_source "git")
    endif()

    foreach(_pair IN ITEMS
            "NJEMU_VERSION;${_version}"
            "NJEMU_DISPLAY_VERSION;${release_version} (${_build_number})"
            "NJEMU_RELEASE_VERSION;${release_version}"
            "NJEMU_VERSION_MAJOR;${_major}"
            "NJEMU_VERSION_MINOR;${_minor}"
            "NJEMU_VERSION_PATCH;${_patch}"
            "NJEMU_GIT_SHA;${_build_number}"
            "NJEMU_VERSION_DIRTY;${_dirty}"
            "NJEMU_VERSION_SOURCE;${_source}")
        list(GET _pair 0 _name)
        list(GET _pair 1 _value)
        set(${_name} "${_value}" PARENT_SCOPE)
    endforeach()
endfunction()
