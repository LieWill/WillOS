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
project(will_threeboard_bench)


foreach(name will_net will_wdsm main)
  idf_component_get_property(lib ${name} COMPONENT_LIB)
  target_compile_definitions(${lib} PRIVATE WILL_SHORT_TRACE=1)
  if(name STREQUAL "will_wdsm")
    target_compile_definitions(${lib} PRIVATE WILL_FLOW_TRACE=1)
  endif()
endforeach()
# Feature switches control only experimental API availability. Every same-image
# cohort uses identical compiled code; the OPT command selects runtime policy.
idf_component_get_property(app main COMPONENT_LIB)
if(WCP_NEXT_MULTIFRAG)
  target_compile_definitions(${app} PRIVATE WCP_NEXT_MULTIFRAG=1)
endif()
if(WCP_NEXT_MUX)
  target_compile_definitions(${app} PRIVATE WCP_NEXT_MUX=1)
endif()
