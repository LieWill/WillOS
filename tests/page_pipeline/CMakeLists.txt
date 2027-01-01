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
project(will_page_pipeline_bench)


foreach(name will_net will_wdsm main)
  idf_component_get_property(lib ${name} COMPONENT_LIB)
  target_compile_definitions(${lib} PRIVATE WILL_SHORT_TRACE=1)
endforeach()
# In the old cohort, leave PAGE_PIPELINE_NEW off; same candidate image uses OPT.
if(PAGE_PIPELINE_NEW)
  idf_component_get_property(app main COMPONENT_LIB)
  target_compile_definitions(${app} PRIVATE PAGE_PIPELINE_NEW=1)
endif()
