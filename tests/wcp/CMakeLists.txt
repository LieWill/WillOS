cmake_minimum_required(VERSION 3.16)
project(willos_wcp_tests C)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
include("${CMAKE_CURRENT_LIST_DIR}/../../config/project.cmake")
will_host_test_options()
find_package(OpenSSL REQUIRED)
find_package(Threads REQUIRED)
set(parts "../../firmware/components")
set(core_sources)
foreach(component will_telemetry will_mm will_mmu will_net will_protocol will_rpc will_member will_txn will_gaddr)
    file(GLOB sources CONFIGURE_DEPENDS "${parts}/${component}/src/*.c")
    list(APPEND core_sources ${sources})
endforeach()
list(FILTER core_sources EXCLUDE REGEX "/(wifi|nvs|pma|regions|sparse)[.]c$")
add_executable(test_wcp test_wcp.c radio_cases.c ack_cases.c ../../tests/pma/main/transport.c esp32c61/main/selftest.c esp32c61/main/cluster.c ${core_sources}
    "${parts}/will_wdsm/src/ownership.c"
    "${parts}/will_wdsm/src/wcp_adapter.c"
    sched_fake.c "${parts}/will_sched/src/placement.c" "${parts}/will_dthread/src/service.c"
    "${parts}/will_runtime/src/runtime.c" "${parts}/will_runtime/src/access.c" "${parts}/will_wcode/src/pages.c" "${parts}/will_wcode/src/integrity.c"
    "${parts}/will_wcode/src/catalog.c"
    "${parts}/will_wdsm/src/memory.c"
    "${parts}/will_wcode/src/wcp_adapter.c" "${parts}/will_dthread/src/wcp_adapter.c")
target_include_directories(test_wcp PRIVATE "${parts}/will_telemetry/include" "${parts}/will_kernel/include" "${parts}/will_mmu/include" "${parts}/will_mm/include" esp32c61/main "${parts}/will_common/include" "${parts}/will_gaddr/include" "${parts}/will_member/include" "${parts}/will_txn/include" "${parts}/will_net/include"
    "${parts}/will_protocol/include" "${parts}/will_rpc/include"
    "${parts}/will_wdsm/include" "${parts}/will_wcode/include" "${parts}/will_dthread/include" "${parts}/will_sched/include" "${parts}/will_runtime/include")
target_link_options(test_wcp PRIVATE -Wl,--wrap=will_mmu_sync,--wrap=will_mmu_access)
target_link_libraries(test_wcp PRIVATE OpenSSL::Crypto Threads::Threads)
target_compile_options(test_wcp PRIVATE -Wall -Wextra -Werror -UNDEBUG)
if(WCP_SANITIZE)
    target_compile_options(test_wcp PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -fno-pie)
    target_link_options(test_wcp PRIVATE -fsanitize=address,undefined -no-pie)
endif()
enable_testing()
foreach(scenario
        distributed_alloc staged_move direct_reorder direct_vote direct_fence direct_batch_gate
        profile radio_drain ack_batch txn_batch txn_batch_fault fetch_batch rpc_rounds
        serial_single_fetch serial_single_move serial_pressure serial_runtime_pressure network_guard_on network_guard_off
        phy_policy_mixed phy_policy_fixed6 phy_policy_fixed24 phy_policy_lease phy_policy_peer_fixed
        peer_pressure_guard_off peer_pressure_guard_on adaptive_peer_baseline adaptive_peer_combo
        time_sync_idle_legacy time_sync_idle_consumer time_sync_clock time_sync_runtime_legacy time_sync_runtime_consumer wcode_plan wcp_trace lane_preflight feedback_grace_off feedback_grace_on multi_rto_off multi_rto_on credit_event feedback_observed feedback_priority feedback_window_schedule feedback_loss
        wdsm_parallel wdsm_pressure wdsm_runtime_pressure fetch_pressure fetch_backpressure txn_fanout gaddr_pressure
        quorum quorum_view_confirmation quorum_majority_four term view_diff runtime_replay_ready access_intent txn_store txn_store_fault txn_store_bootstrap txn_store_group directory256 directory256_wide8 pool256
        first_alloc v2_queue v2_expiry v2_sync v2_poison v2_early v2_duplicate v2_corrupt
        v2_first v2_middle v2_last v2_bounds v2_handles v2_fetch_race
        v2_fetch v2_pin v2_offline v2_frames v2_pool v2_big v2_medium v2_tail v2_full
        codec wide wide_loss wide_contention wide_runtime wide8 mixed wide_rpc pair four mesh rpc rpc_clock late_rpc security
        board2 board4 board8 board_bad_key cluster cluster8
        addresses address_clock txn_clock queued_release late_release

        dthread reap_race
        fragment_timeout lost_cancel cross_priority replay_order
        move_chain move_direct move_retry move_ready_loss move_transfer_loss move_master move_loss move_rollback move_recover move_race move_reboot move_before move_after
        local_heap vmem_group vmem_fault vmem_abort vmem_scoped runtime star2 star4 star8)
    add_test(NAME wcp_${scenario} COMMAND test_wcp ${scenario})
endforeach()
set_tests_properties(wcp_v2_pin PROPERTIES TIMEOUT 30)

set_tests_properties(wcp_vmem_fault PROPERTIES TIMEOUT 15)

add_executable(test_placement test_placement.c "${parts}/will_sched/src/placement.c")
target_include_directories(test_placement PRIVATE
    "${parts}/will_common/include" "${parts}/will_sched/include" "${parts}/will_runtime/include")
target_compile_options(test_placement PRIVATE -Wall -Wextra -Werror -UNDEBUG)
if(WCP_SANITIZE)
    target_compile_options(test_placement PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -fno-pie)
    target_link_options(test_placement PRIVATE -fsanitize=address,undefined -no-pie)
endif()
add_test(NAME sched_placement COMMAND test_placement)

find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_test(NAME will_config_layout COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_LIST_DIR}/../../config/sync_legacy.py")
add_test(NAME will_config_privacy COMMAND "${CMAKE_COMMAND}" -E env PYTHONDONTWRITEBYTECODE=1 "WILL_TEST_CMAKE=${CMAKE_COMMAND}"
    "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_LIST_DIR}/../../config/test_config.py")
set(wcode_work "${CMAKE_CURRENT_BINARY_DIR}/wcode")
file(MAKE_DIRECTORY "${wcode_work}")
configure_file(wcode/manifest.json "${wcode_work}/manifest.json" COPYONLY)
add_custom_command(OUTPUT "${wcode_work}/catalog.c"
    COMMAND "${CMAKE_C_COMPILER}" -c "${CMAKE_CURRENT_SOURCE_DIR}/wcode/entry.c" -o "${wcode_work}/entry.o"
    COMMAND "${CMAKE_C_COMPILER}" -c "${CMAKE_CURRENT_SOURCE_DIR}/wcode/helper.c" -o "${wcode_work}/helper.o"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/../../tools/willpack/catalog.py"
        --nm "${CMAKE_NM}" "${wcode_work}/manifest.json" "${wcode_work}/catalog.c"
    DEPENDS wcode/entry.c wcode/helper.c "${wcode_work}/manifest.json" ../../tools/willpack/catalog.py
    VERBATIM)
add_executable(test_catalog wcode/test_catalog.c "${wcode_work}/catalog.c"
    "${parts}/will_wcode/src/catalog.c")
target_include_directories(test_catalog PRIVATE
    "${parts}/will_common/include" "${parts}/will_wcode/include")
target_compile_options(test_catalog PRIVATE -Wall -Wextra -Werror -UNDEBUG)
if(WCP_SANITIZE)
    target_compile_options(test_catalog PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -fno-pie)
    target_link_options(test_catalog PRIVATE -fsanitize=address,undefined -no-pie)
endif()
add_test(NAME wcode_catalog COMMAND test_catalog)

find_program(WCODE_RISCV_CC riscv32-esp-elf-gcc)
if(WCODE_RISCV_CC)
    add_custom_command(OUTPUT "${wcode_work}/entry-rv32.o"
        COMMAND "${WCODE_RISCV_CC}" -c -Os -fno-pic -mno-relax
            -mabi=ilp32 -march=rv32imac_zicsr_zifencei
            "${CMAKE_CURRENT_SOURCE_DIR}/wcode/entry.c" -o "${wcode_work}/entry-rv32.o"
        DEPENDS wcode/entry.c VERBATIM)
    add_custom_target(wcode_rv32_fixture DEPENDS "${wcode_work}/entry-rv32.o")
    add_executable(test_elf wcode/test_elf.c "${parts}/will_wcode/src/elf.c"
        "${parts}/will_wcode/src/integrity.c" "${parts}/will_wcode/src/relocation.c")
    add_dependencies(test_elf wcode_rv32_fixture)
    target_include_directories(test_elf PRIVATE
        "${parts}/will_common/include" "${parts}/will_wcode/include")
    target_compile_options(test_elf PRIVATE -Wall -Wextra -Werror -UNDEBUG)
    target_link_libraries(test_elf PRIVATE OpenSSL::Crypto)
    if(WCP_SANITIZE)
        target_compile_options(test_elf PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -fno-pie)
        target_link_options(test_elf PRIVATE -fsanitize=address,undefined -no-pie)
    endif()
    add_test(NAME wcode_elf COMMAND test_elf "${wcode_work}/entry-rv32.o")
endif()

add_executable(test_resident wcode/test_resident.c "${parts}/will_wcode/src/cache.c")
target_include_directories(test_resident PRIVATE
    "${parts}/will_common/include" "${parts}/will_wcode/include")
target_compile_options(test_resident PRIVATE -Wall -Wextra -Werror -UNDEBUG)
if(WCP_SANITIZE)
    target_compile_options(test_resident PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -fno-pie)
    target_link_options(test_resident PRIVATE -fsanitize=address,undefined -no-pie)
endif()
add_test(NAME wcode_resident COMMAND test_resident)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR STREQUAL "x86_64")
    add_executable(test_pages wcode/test_pages.c "${parts}/will_wcode/src/pages.c")
    target_include_directories(test_pages PRIVATE "${parts}/will_common/include" "${parts}/will_wcode/include")
    target_compile_options(test_pages PRIVATE -Wall -Wextra -Werror -UNDEBUG)
    target_link_libraries(test_pages PRIVATE OpenSSL::Crypto Threads::Threads)
    if(WCP_SANITIZE)
        target_compile_options(test_pages PRIVATE -fsanitize=address,undefined -fno-pie)
        target_link_options(test_pages PRIVATE -fsanitize=address,undefined -no-pie)
    endif()
    add_test(NAME wcode_pages COMMAND test_pages)
    set_tests_properties(wcode_pages PROPERTIES TIMEOUT 15)

    add_executable(test_hot wcode/test_hot.c "${parts}/will_wcode/src/pages.c")
    target_include_directories(test_hot PRIVATE "${parts}/will_common/include" "${parts}/will_wcode/include")
    target_compile_options(test_hot PRIVATE -Wall -Wextra -Werror -UNDEBUG)
    target_link_options(test_hot PRIVATE -Wl,--wrap=clock_gettime)
    target_link_libraries(test_hot PRIVATE OpenSSL::Crypto)
    if(WCP_SANITIZE)
        target_compile_options(test_hot PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -fno-pie)
        target_link_options(test_hot PRIVATE -fsanitize=address,undefined -no-pie)
    endif()
    add_test(NAME wcode_hot COMMAND test_hot)
    add_executable(test_dma wcode/test_dma.c "${parts}/will_wcode/src/pages.c")
    target_include_directories(test_dma PRIVATE "${parts}/will_common/include" "${parts}/will_wcode/include" "${parts}/will_wcode/src")
    target_compile_definitions(test_dma PRIVATE WILL_WCODE_DMA_TEST=1)
    target_compile_options(test_dma PRIVATE -Wall -Wextra -Werror -UNDEBUG)
    target_link_libraries(test_dma PRIVATE OpenSSL::Crypto)
    if(WCP_SANITIZE)
        target_compile_options(test_dma PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -fno-pie)
        target_link_options(test_dma PRIVATE -fsanitize=address,undefined -no-pie)
    endif()
    add_test(NAME wcode_dma COMMAND test_dma)

    add_executable(test_flash_gate wcode/test_flash_gate.c "${parts}/will_port/src/flash_gate.c")
    target_include_directories(test_flash_gate PRIVATE wcode/flash_gate_fake "${parts}/will_port/include")
    target_compile_definitions(test_flash_gate PRIVATE CONFIG_WILL_WCODE_ASYNC_DMA=1)
    target_compile_options(test_flash_gate PRIVATE -Wall -Wextra -Werror -UNDEBUG)
    if(WCP_SANITIZE)
        target_compile_options(test_flash_gate PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -fno-pie)
        target_link_options(test_flash_gate PRIVATE -fsanitize=address,undefined -no-pie)
    endif()
    add_test(NAME will_flash_gate COMMAND test_flash_gate)
endif()

add_executable(test_buddy buddy.c)
target_include_directories(test_buddy PRIVATE "${parts}/will_mmu/include")
target_compile_options(test_buddy PRIVATE -Wall -Wextra -Werror -UNDEBUG)
add_test(NAME buddy COMMAND test_buddy)
