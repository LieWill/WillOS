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
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(will_full20_code16)



if(NOT BENCH_NODE MATCHES "^[12]$" OR NOT EXISTS "${BENCH_PAIR_DIR}/pair.h")
 message(FATAL_ERROR "Set BENCH_NODE and private BENCH_PAIR_DIR")
endif()
idf_build_get_property(BENCH_SDKCONFIG SDKCONFIG)
idf_build_get_property(BENCH_PYTHON PYTHON)
set(BENCH_IDENTITY_DIR "${CMAKE_BINARY_DIR}/bench_identity")
add_custom_target(bench_identity ALL
 COMMAND "${BENCH_PYTHON}" "${CMAKE_CURRENT_SOURCE_DIR}/identity.py"
 --source "${CMAKE_CURRENT_SOURCE_DIR}/../.." --suite "${CMAKE_CURRENT_SOURCE_DIR}"
 --sdk "$ENV{IDF_PATH}" --sdkconfig "${BENCH_SDKCONFIG}" --out "${BENCH_IDENTITY_DIR}/bench_identity.h"
 BYPRODUCTS "${BENCH_IDENTITY_DIR}/bench_identity.h" VERBATIM)
idf_component_get_property(BENCH_MAIN_LIB main COMPONENT_LIB)
add_dependencies(${BENCH_MAIN_LIB} bench_identity)
target_include_directories(${BENCH_MAIN_LIB} PRIVATE "${BENCH_IDENTITY_DIR}" "${BENCH_PAIR_DIR}")
target_compile_definitions(${BENCH_MAIN_LIB} PRIVATE BENCH_NODE=${BENCH_NODE})
