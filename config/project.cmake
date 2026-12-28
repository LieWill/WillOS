# Select the centrally maintained ESP-IDF sdkconfig defaults. Historical
# project-relative sdkconfig.* paths are recognized aliases; arbitrary
# absolute/relative user override fragments remain supported verbatim.
function(will_project_config)
    get_filename_component(will_root "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/.." ABSOLUTE)
    if(DEFINED SDKCONFIG_DEFAULTS AND NOT "${SDKCONFIG_DEFAULTS}" STREQUAL "")
        set(will_defaults ${SDKCONFIG_DEFAULTS})
    elseif(NOT "$ENV{SDKCONFIG_DEFAULTS}" STREQUAL "")
        set(will_defaults "$ENV{SDKCONFIG_DEFAULTS}")
    else()
        set(will_defaults sdkconfig.defaults)
    endif()
    set(will_resolved)
    foreach(entry IN LISTS will_defaults)
        get_filename_component(abs "${entry}" ABSOLUTE BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
        file(RELATIVE_PATH relative "${will_root}" "${abs}")
        if(NOT relative MATCHES "^\\.\\.(/|$)" AND
           EXISTS "${will_root}/config/profiles/${relative}")
            list(APPEND will_resolved "${will_root}/config/profiles/${relative}")
        else()
            list(APPEND will_resolved "${entry}")
        endif()
    endforeach()
    set(SDKCONFIG_DEFAULTS "${will_resolved}" PARENT_SCOPE)
endfunction()

# Benchmark selection is an explicit CMake option, independent of sdkconfig.
# Network is safe-by-default; full may modify the dedicated code partition
# only after explicit dual-board RUN authorization.
function(will_benchmark_options)
    set(BENCH_MODE "network" CACHE STRING "Benchmark workload: network (no WCODE Flash data writes) or full")
    set_property(CACHE BENCH_MODE PROPERTY STRINGS network full)
    if(NOT BENCH_MODE MATCHES "^(network|full)$")
        message(FATAL_ERROR "Set -DBENCH_MODE=network or full")
    endif()
    if(NOT BENCH_NODE MATCHES "^[12]$")
        message(FATAL_ERROR "Set -DBENCH_NODE=1 or 2")
    endif()
endfunction()

function(will_host_test_options)
    option(WCP_SANITIZE "Enable address and undefined behavior sanitizers" ON)
endfunction()
