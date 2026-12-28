# Per-checkout setup, included by the root CMakeLists.txt before project.cmake.

get_filename_component(PROJECT_ROOT "${CMAKE_CURRENT_LIST_DIR}/.." REALPATH)

# 0. Component manager version
#
# Older releases compute a different manifest hash, treat dependencies.lock as
# outdated and solve again: 2.4.6 (in the espressif/idf:v5.5.3 image) then fails
# with "Missing required kconfig option after retry", 2.4.11 to 2.5.2 silently
# upgrade unrelated components.
set(_cm_min 2.5.3)
if(DEFINED PYTHON)
    set(_python "${PYTHON}")    # passed by idf.py
else()
    set(_python python)
endif()
execute_process(
    COMMAND "${_python}" -c "from importlib.metadata import version; print(version('idf-component-manager'))"
    OUTPUT_VARIABLE _cm_version OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
if(_cm_version AND _cm_version VERSION_LESS _cm_min)
    message(FATAL_ERROR
        "idf-component-manager ${_cm_version} is too old, this project needs ${_cm_min} or later. "
        "Run this in the ESP-IDF environment, then build again:\n"
        "  python -m pip install \"idf-component-manager==${_cm_min}\"\n")
endif()

# 1. dependencies.lock
#
# The component manager only accepts absolute paths for the components in
# components/ that replace registry ones. With a lock file from another folder it
# solves again and silently upgrades unrelated components. So the pinned versions
# are tracked in dependencies.lock.in and the real lock file (git-ignored) is
# generated for this folder.
#
# After changing main/idf_component.yml, build once, then store the new versions:
#   sed "s#$(pwd -P)#@PROJECT_ROOT@#" dependencies.lock > dependencies.lock.in
set(_lock "${PROJECT_ROOT}/dependencies.lock")
set(_lock_in "${PROJECT_ROOT}/dependencies.lock.in")
set(_lock_text "")
if(EXISTS "${_lock}")
    file(READ "${_lock}" _lock_text)
endif()
string(FIND "${_lock_text}" "path: ${PROJECT_ROOT}/components/" _lock_pos)
if(_lock_pos EQUAL -1 OR "${_lock_in}" IS_NEWER_THAN "${_lock}")
    configure_file("${_lock_in}" "${_lock}" @ONLY)
endif()

# 2. sdkconfig.secrets
#
# API keys live in sdkconfig.secrets (git-ignored). The first configure creates it
# from sdkconfig.secrets.example, and the build stops until it is filled in. The
# keys are used when sdkconfig is generated and copied into an existing sdkconfig
# whenever they differ. Placeholders never overwrite a key set with menuconfig.
set(_secrets "${PROJECT_ROOT}/sdkconfig.secrets")
set(_sdkconfig "${PROJECT_ROOT}/sdkconfig")
if(NOT EXISTS "${_secrets}")
    configure_file("${PROJECT_ROOT}/sdkconfig.secrets.example" "${_secrets}" COPYONLY)
    message(STATUS "Created sdkconfig.secrets, put your API keys there")
endif()
# Only works for files that exist already, hence the copy above
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_secrets}")

if(NOT DEFINED SDKCONFIG_DEFAULTS AND NOT DEFINED ENV{SDKCONFIG_DEFAULTS})
    set(SDKCONFIG_DEFAULTS "${PROJECT_ROOT}/sdkconfig.defaults;${_secrets}")
endif()
if(EXISTS "${_sdkconfig}")
    file(READ "${_sdkconfig}" _old)
    set(_new "${_old}")
    file(STRINGS "${_secrets}" _lines REGEX "^CONFIG_[A-Z0-9_]+=")
    foreach(_line IN LISTS _lines)
        if(NOT _line MATCHES "=\"(your-api-key)?\"")
            string(REGEX MATCH "^CONFIG_[A-Z0-9_]+" _name "${_line}")
            string(REGEX REPLACE "\n${_name}=[^\n]*" "\n${_line}" _new "${_new}")
        endif()
    endforeach()
    if(NOT _new STREQUAL _old)
        file(WRITE "${_sdkconfig}" "${_new}")
        message(STATUS "sdkconfig updated from sdkconfig.secrets")
    endif()
endif()
