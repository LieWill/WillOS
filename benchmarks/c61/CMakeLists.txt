cmake_minimum_required(VERSION 3.22.1)
include("${CMAKE_CURRENT_LIST_DIR}/../../config/project.cmake")
will_project_config()
set(EXTRA_COMPONENT_DIRS
    "../../firmware/components/will_kernel"
    "../../firmware/components/will_mmu"
    "../../firmware/components/will_mm"
    "../../firmware/components/will_common"
    "../../firmware/components/will_gaddr"
    "../../firmware/components/will_protocol"
    "../../firmware/components/will_net"
    "../../firmware/components/will_rpc"
    "../../firmware/components/will_member"
    "../../firmware/components/will_txn"
    "../../firmware/components/will_port"
    "../../firmware/components/will_sched"
    "../../firmware/components/will_runtime"
    "../../firmware/components/will_dsync"
    "../../firmware/components/will_dthread"
    "../../firmware/components/will_wcode"
    "../../firmware/components/will_wdsm"
    "../../firmware/components/will_telemetry")
will_benchmark_options()
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(will_benchmark)
# The benchmark is intentionally independent of the production app target.
# Hash the final generated sdkconfig and actual source/SDK state on each build,
# rather than a possibly stale caller-provided revision string.
idf_build_get_property(BENCH_SDKCONFIG SDKCONFIG)
idf_build_get_property(BENCH_PYTHON PYTHON)
set(BENCH_IDENTITY_DIR "${CMAKE_BINARY_DIR}/bench_identity")
if(BENCH_PEER)
    if(BENCH_SNAPSHOT OR BENCH_MIGRATION OR BENCH_PHY OR NOT BENCH_MODE STREQUAL "network")
        message(FATAL_ERROR "Peer probe requires network mode without other probes")
    endif()
    set(probe_option --migration)
elseif(BENCH_MIGRATION)
    if(BENCH_SNAPSHOT OR NOT BENCH_MODE STREQUAL "network")
        message(FATAL_ERROR "Migration requires network mode without snapshot")
    endif()
    set(probe_option --migration)
elseif(BENCH_SNAPSHOT)
    if(NOT BENCH_MODE STREQUAL "network")
        message(FATAL_ERROR "Snapshot probe requires network mode")
    endif()
    set(probe_option --snapshot)
endif()
add_custom_target(bench_identity ALL
    COMMAND "${BENCH_PYTHON}" "${CMAKE_CURRENT_SOURCE_DIR}/../build_identity.py"
        --source "${CMAKE_CURRENT_SOURCE_DIR}/../.."
        --suite "${CMAKE_CURRENT_SOURCE_DIR}/.."
        --sdk "$ENV{IDF_PATH}"
        --sdkconfig "${BENCH_SDKCONFIG}"
        --out "${BENCH_IDENTITY_DIR}/bench_identity.h"
        --mode "${BENCH_MODE}" ${probe_option}
    BYPRODUCTS "${BENCH_IDENTITY_DIR}/bench_identity.h"
    VERBATIM)
idf_component_get_property(BENCH_MAIN_LIB main COMPONENT_LIB)
if(BENCH_PEER)
    target_compile_definitions(${BENCH_MAIN_LIB} PRIVATE BENCH_PEER=1)
endif()
add_dependencies(${BENCH_MAIN_LIB} bench_identity)
target_include_directories(${BENCH_MAIN_LIB} PRIVATE "${BENCH_IDENTITY_DIR}")
