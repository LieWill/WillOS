cmake_minimum_required(VERSION 3.22.1)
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
    "../../firmware/components/will_dthread"
    "../../firmware/components/will_wcode"
    "../../firmware/components/will_wdsm"
    "../../firmware/components/will_telemetry")
set(BENCH_MODE "network" CACHE STRING "Benchmark workload: network (no WCODE Flash data writes) or full")
set_property(CACHE BENCH_MODE PROPERTY STRINGS network full)
if(NOT BENCH_MODE MATCHES "^(network|full)$")
    message(FATAL_ERROR "Set -DBENCH_MODE=network or full")
endif()
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
if(NOT BENCH_NODE MATCHES "^[12]$")
    message(FATAL_ERROR "Set -DBENCH_NODE=1 or 2")
endif()
project(will_benchmark)
# The benchmark is intentionally independent of the production app target.
# Hash the final generated sdkconfig and actual source/SDK state on each build,
# rather than a possibly stale caller-provided revision string.
idf_build_get_property(BENCH_SDKCONFIG SDKCONFIG)
idf_build_get_property(BENCH_PYTHON PYTHON)
set(BENCH_IDENTITY_DIR "${CMAKE_BINARY_DIR}/bench_identity")
add_custom_target(bench_identity ALL
    COMMAND "${BENCH_PYTHON}" "${CMAKE_CURRENT_SOURCE_DIR}/../build_identity.py"
        --source "${CMAKE_CURRENT_SOURCE_DIR}/../.."
        --suite "${CMAKE_CURRENT_SOURCE_DIR}/.."
        --sdk "$ENV{IDF_PATH}"
        --sdkconfig "${BENCH_SDKCONFIG}"
        --out "${BENCH_IDENTITY_DIR}/bench_identity.h"
        --mode "${BENCH_MODE}"
    BYPRODUCTS "${BENCH_IDENTITY_DIR}/bench_identity.h"
    VERBATIM)
idf_component_get_property(BENCH_MAIN_LIB main COMPONENT_LIB)
add_dependencies(${BENCH_MAIN_LIB} bench_identity)
target_include_directories(${BENCH_MAIN_LIB} PRIVATE "${BENCH_IDENTITY_DIR}")
