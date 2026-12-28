cmake_minimum_required(VERSION 3.22.1)
include("${CMAKE_CURRENT_LIST_DIR}/../../../config/project.cmake")
will_project_config()
set(EXTRA_COMPONENT_DIRS "../../../firmware/components/will_port"
    "../../../firmware/components/will_common" "../../../firmware/components/will_sched")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(will_port_probe)
