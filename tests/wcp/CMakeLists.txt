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
foreach(component will_telemetry will_mm will_mmu will_net will_protocol will_rpc will_member will_txn will_gaddr will_dsync)
    file(GLOB sources CONFIGURE_DEPENDS "${parts}/${component}/src/*.c")
    list(APPEND core_sources ${sources})
endforeach()
list(FILTER core_sources EXCLUDE REGEX "/(wifi|nvs|pma|regions|sparse)[.]c$")
add_executable(test_wcp test_wcp.c radio_cases.c ack_cases.c ../../tests/pma/main/transport.c esp32c61/main/selftest.c esp32c61/main/cluster.c ${core_sources}
    "${parts}/will_wdsm/src/ownership.c"
    "${parts}/will_wdsm/src/wcp_adapter.c"
    sched_fake.c "${parts}/will_sched/src/placement.c" "${parts}/will_dthread/src/service.c"
    "${parts}/will_dthread/src/offload.c" "${parts}/will_dthread/src/offload_wire.c"
    "${parts}/will_runtime/src/pthread.c" "${parts}/will_runtime/src/sync.c" "${parts}/will_wcode/src/stub.c"
    "${parts}/will_runtime/src/runtime.c" "${parts}/will_runtime/src/access.c" "${parts}/will_wcode/src/pages.c" "${parts}/will_wcode/src/footer.c" "${parts}/will_wcode/src/integrity.c"
    "${parts}/will_wcode/src/catalog.c"
    "${parts}/will_wdsm/src/memory.c"
    "${parts}/will_wcode/src/wcp_adapter.c" "${parts}/will_dthread/src/wcp_adapter.c")
target_include_directories(test_wcp PRIVATE "${parts}/will_telemetry/include" "${parts}/will_kernel/include" "${parts}/will_mmu/include" "${parts}/will_mm/include" esp32c61/main "${parts}/will_common/include" "${parts}/will_gaddr/include" "${parts}/will_member/include" "${parts}/will_txn/include" "${parts}/will_net/include"
    "${parts}/will_protocol/include" "${parts}/will_rpc/include"
    "${parts}/will_wdsm/include" "${parts}/will_wcode/include" "${parts}/will_dthread/include" "${parts}/will_dsync/include" "${parts}/will_sched/include" "${parts}/will_runtime/include")
target_link_options(test_wcp PRIVATE -Wl,--wrap=will_mmu_sync,--wrap=will_mmu_access)
option(WILL_TEST_NINE "Build the coordinated 9-member WCP cluster profile" OFF)

target_link_libraries(test_wcp PRIVATE OpenSSL::Crypto Threads::Threads)
target_compile_options(test_wcp PRIVATE -Wall -Wextra -Werror -UNDEBUG)
if(WCP_SANITIZE)
    target_compile_options(test_wcp PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -fno-pie)
    target_link_options(test_wcp PRIVATE -fsanitize=address,undefined -no-pie)
endif()
enable_testing()
if(WILL_TEST_NINE)
    get_target_property(wcp9_sources test_wcp SOURCES)
    add_executable(test_wcp9 ${wcp9_sources})
    foreach(p IN ITEMS INCLUDE_DIRECTORIES COMPILE_OPTIONS LINK_LIBRARIES LINK_OPTIONS COMPILE_DEFINITIONS)
        get_target_property(v test_wcp ${p})
        if(v)
            set_property(TARGET test_wcp9 PROPERTY ${p} "${v}")
        endif()
    endforeach()
    target_compile_definitions(test_wcp9 PRIVATE CONFIG_WILL_CLUSTER_NINE=1)
    add_test(NAME wcp9_broadcast_capacity COMMAND test_wcp9 broadcast_capacity)
    add_test(NAME wcp9_peer_guarded COMMAND test_wcp9 peer_guarded)
    add_test(NAME wcp9_receipt_rotating_off COMMAND test_wcp9 nine_receipt_rotating_off)
    add_test(NAME wcp9_receipt_rotating_on COMMAND test_wcp9 nine_receipt_rotating_on)
    set_tests_properties(wcp9_peer_guarded PROPERTIES TIMEOUT 30)
    foreach(scenario IN ITEMS idle_traffic traffic_idle traffic_half traffic_move traffic_loss offline_bitmap roster quorum before frozen fragment publish dual contention lease aba reboot chain recovered contradiction term digest hints)
        add_test(NAME wcp9_${scenario} COMMAND test_wcp9 nine_${scenario})
    endforeach()
    foreach(scenario IN ITEMS frozen dual contention lease aba reboot)
        add_test(NAME wcp9_candidate_${scenario} COMMAND test_wcp9 nine_candidate_${scenario})
    endforeach()
    foreach(seed IN ITEMS 1 20261229)
        add_test(NAME wcp9_candidate_seed_${seed} COMMAND test_wcp9 nine_candidate_random ${seed})
    endforeach()
    foreach(scenario IN ITEMS frozen dual contention lease aba reboot bidi_pair)
        add_test(NAME wcp9_bidi_candidate_${scenario} COMMAND test_wcp9 nine_bidi_candidate_${scenario})
    endforeach()
    foreach(seed IN ITEMS 1 20261229)
        add_test(NAME wcp9_bidi_candidate_seed_${seed} COMMAND test_wcp9 nine_bidi_candidate_random ${seed})
    endforeach()
    foreach(scenario IN ITEMS frozen dual contention reboot)
        add_test(NAME wcp9_qos_candidate_${scenario} COMMAND test_wcp9 nine_qos_candidate_${scenario})
    endforeach()
    foreach(seed IN ITEMS 1 20261229)
        add_test(NAME wcp9_qos_candidate_seed_${seed} COMMAND test_wcp9 nine_qos_candidate_random ${seed})
    endforeach()
    foreach(seed IN ITEMS 1 7 61 197 513 20261229 2654435761 314159265)
        add_test(NAME wcp9_seed_${seed} COMMAND test_wcp9 nine_random ${seed})
    endforeach()
endif()
foreach(scenario
        peer_guarded peer_pages_fast peer_pages_serial peer_serial_order peer_small_page peer_pages_ack peer_pages_query_retry peer_pages_offline peer_taken_clean peer_taken_disabled peer_taken_unilateral peer_taken_busy peer_taken_loss peer_taken_reboot peer_taken_crc
        peer_pages_runtime peer_pages_free peer_pages_lock peer_pages_chain peer_pages_reboot peer_pages_reorder
        peer_pages_bench legacy_pages_bench
        peer_pipeline_1 peer_pipeline_2 peer_pipeline_4 peer_pipeline_4_on peer_pipeline_fault
        peer_fifo_off peer_fifo_on peer_fifo_stall receipt_wake_off receipt_wake_on receipt_wake_timeout receipt_wake_clean_off receipt_wake_clean_on receipt_wake_unpressured receipt_drain_off receipt_drain_on receipt_drain_credit receipt_drain_short receipt_drain_loss receipt_drain_offline
        receipt_proof_off receipt_proof_on receipt_proof_fixed receipt_proof_delayed receipt_proof_reboot receipt_proof_frozen receipt_proof_wake receipt_proof_generation
        singlefast_off singlefast_on
        multifrag_headroom_sync_op multifrag_headroom_sync_result
        multifrag_headroom_acquire multifrag_headroom_taken multifrag_headroom_feedback multifrag_headroom_legacy
        multifrag_qos_off multifrag_qos_on multifrag_qos_mixed_off multifrag_qos_mixed_on
        multifrag_baseline multifrag_clean multifrag_legacy multifrag_fault multifrag_cancel multifrag_reboot multifrag_contention
        multifrag_paced_burst multifrag_paced_adaptive multifrag_paced_loss multifrag_paced_window multifrag_bidi multifrag_bidi_clean
        piggyback wcode_piggyback
        distributed_alloc staged_move direct_reorder direct_vote direct_fence direct_batch_gate
        profile radio_drain ack_batch txn_batch txn_batch_fault fetch_batch rpc_rounds
        serial_single_fetch serial_single_move serial_pressure serial_runtime_pressure network_guard_on network_guard_off
        phy_policy_mixed phy_policy_fixed6 phy_policy_fixed24 phy_policy_lease phy_policy_peer_fixed
        peer_pressure_guard_off peer_pressure_guard_on adaptive_peer_baseline adaptive_peer_combo
        time_sync_idle_legacy time_sync_idle_consumer time_sync_clock time_sync_runtime_legacy time_sync_runtime_consumer wcode_plan wcp_trace lane_preflight feedback_grace_off feedback_grace_on multi_rto_off multi_rto_on credit_event feedback_observed feedback_priority feedback_window_schedule feedback_loss
        wdsm_parallel wdsm_pressure wdsm_runtime_pressure fetch_pressure fetch_backpressure txn_fanout gaddr_pressure
        quorum quorum_view_confirmation quorum_majority_four term view_diff runtime_replay_ready access_intent txn_store txn_store_fault txn_store_bootstrap txn_store_group txn_transparent_layout directory256 directory256_wide8 pool256
        first_alloc v2_queue v2_expiry v2_sync v2_poison v2_early v2_duplicate v2_corrupt
        v2_first v2_middle v2_last v2_bounds v2_handles v2_fetch_race
        v2_fetch v2_pin v2_offline v2_frames v2_pool v2_big v2_medium v2_tail v2_full
        codec wide wide_loss wide_contention wide_runtime wide8 mixed wide_rpc pair four mesh rpc rpc_clock late_rpc security broadcast_security
        board2 board4 board8 board_bad_key cluster cluster8
        addresses address_clock txn_clock queued_release late_release

        dthread reap_race offload_app offload_timeout offload_cancel offload_reference
        offload_notify_event offload_notify_loss
        offload_replay offload_wire offload_offline offload_paged offload_shutdown offload_loss offload_reboot
        fragment_timeout lost_cancel cross_priority replay_order
        move_chain move_direct move_retry move_ready_loss move_transfer_loss move_master move_loss move_rollback move_recover move_race move_reboot move_before move_after
        local_heap vmem_group vmem_fault vmem_abort vmem_scoped runtime star2 star4 star8)
    add_test(NAME wcp_${scenario} COMMAND test_wcp ${scenario})
endforeach()
set_tests_properties(wcp_v2_pin wcp_peer_guarded PROPERTIES TIMEOUT 30)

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
    add_test(NAME wcode_offload_pack COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_LIST_DIR}/wcode/test_offload_pack.py"
        "${CMAKE_CURRENT_LIST_DIR}/../.." "${WCODE_RISCV_CC}" "${CMAKE_C_COMPILER}")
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
    add_executable(test_pages wcode/test_pages.c "${parts}/will_wcode/src/pages.c" "${parts}/will_wcode/src/footer.c")
    target_include_directories(test_pages PRIVATE "${parts}/will_common/include" "${parts}/will_wcode/include")
    target_compile_options(test_pages PRIVATE -Wall -Wextra -Werror -UNDEBUG)
    target_link_libraries(test_pages PRIVATE OpenSSL::Crypto Threads::Threads)
    if(WCP_SANITIZE)
        target_compile_options(test_pages PRIVATE -fsanitize=address,undefined -fno-pie)
        target_link_options(test_pages PRIVATE -fsanitize=address,undefined -no-pie)
    endif()
    add_test(NAME wcode_pages COMMAND test_pages)
    set_tests_properties(wcode_pages PROPERTIES TIMEOUT 15)

    add_executable(test_hot wcode/test_hot.c "${parts}/will_wcode/src/pages.c" "${parts}/will_wcode/src/footer.c")
    target_include_directories(test_hot PRIVATE "${parts}/will_common/include" "${parts}/will_wcode/include")
    target_compile_options(test_hot PRIVATE -Wall -Wextra -Werror -UNDEBUG)
    target_link_options(test_hot PRIVATE -Wl,--wrap=clock_gettime)
    target_link_libraries(test_hot PRIVATE OpenSSL::Crypto)
    if(WCP_SANITIZE)
        target_compile_options(test_hot PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -fno-pie)
        target_link_options(test_hot PRIVATE -fsanitize=address,undefined -no-pie)
    endif()
    add_test(NAME wcode_hot COMMAND test_hot)
    add_executable(test_dma wcode/test_dma.c "${parts}/will_wcode/src/pages.c" "${parts}/will_wcode/src/footer.c")
    target_include_directories(test_dma PRIVATE "${parts}/will_common/include" "${parts}/will_wcode/include" "${parts}/will_wcode/src")
    target_compile_definitions(test_dma PRIVATE WILL_WCODE_DMA_TEST=1)
    target_compile_options(test_dma PRIVATE -Wall -Wextra -Werror -UNDEBUG)
    target_link_libraries(test_dma PRIVATE OpenSSL::Crypto)
    if(WCP_SANITIZE)
        target_compile_options(test_dma PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -fno-pie)
        target_link_options(test_dma PRIVATE -fsanitize=address,undefined -no-pie)
    endif()
    add_test(NAME wcode_dma COMMAND test_dma)

    foreach(geometry 64 16)
        add_executable(test_local_xip_${geometry} wcode/test_local_xip.c "${parts}/will_wcode/src/pages.c" "${parts}/will_wcode/src/footer.c")
        target_include_directories(test_local_xip_${geometry} PRIVATE "${parts}/will_common/include" "${parts}/will_wcode/include")
        target_compile_options(test_local_xip_${geometry} PRIVATE -Wall -Wextra -Werror -UNDEBUG)
        target_link_libraries(test_local_xip_${geometry} PRIVATE OpenSSL::Crypto)
        if(geometry EQUAL 16)
            target_compile_definitions(test_local_xip_${geometry} PRIVATE WILL_WCODE_MMU16_TEST=1)
        endif()
        if(WCP_SANITIZE)
            target_compile_options(test_local_xip_${geometry} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -fno-pie)
            target_link_options(test_local_xip_${geometry} PRIVATE -fsanitize=address,undefined -no-pie)
        endif()
        add_test(NAME wcode_local_xip_${geometry} COMMAND test_local_xip_${geometry})
    endforeach()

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

if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR STREQUAL "x86_64")
    add_executable(test_footer16 wcode/test_footer.c "${parts}/will_wcode/src/footer.c" "${parts}/will_wcode/src/pages.c")
    target_include_directories(test_footer16 PRIVATE "${parts}/will_common/include" "${parts}/will_wcode/include")
    target_compile_definitions(test_footer16 PRIVATE WILL_WCODE_MMU16_TEST=1)
    target_compile_options(test_footer16 PRIVATE -Wall -Wextra -Werror -UNDEBUG)
    target_link_libraries(test_footer16 PRIVATE OpenSSL::Crypto Threads::Threads)
    if(WCP_SANITIZE)
        target_compile_options(test_footer16 PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -fno-pie)
        target_link_options(test_footer16 PRIVATE -fsanitize=address,undefined -no-pie)
    endif()
    add_test(NAME wcode_footer16 COMMAND test_footer16)
    add_executable(test_footer_backend16 wcode/test_footer_backend.c "${parts}/will_wcode/src/footer.c" "${parts}/will_wcode/src/pages.c")
    target_include_directories(test_footer_backend16 PRIVATE "${parts}/will_common/include" "${parts}/will_wcode/include")
    target_compile_definitions(test_footer_backend16 PRIVATE WILL_WCODE_MMU16_TEST=1)
    target_compile_options(test_footer_backend16 PRIVATE -Wall -Wextra -Werror -UNDEBUG)
    target_link_libraries(test_footer_backend16 PRIVATE OpenSSL::Crypto Threads::Threads)
    if(WCP_SANITIZE)
        target_compile_options(test_footer_backend16 PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -fno-pie)
        target_link_options(test_footer_backend16 PRIVATE -fsanitize=address,undefined -no-pie)
    endif()
    add_test(NAME wcode_footer_backend16 COMMAND test_footer_backend16)
    add_executable(test_index_region16 wcode/test_index_region.c "${parts}/will_wcode/src/footer.c" "${parts}/will_wcode/src/pages.c")
    target_include_directories(test_index_region16 PRIVATE "${parts}/will_common/include" "${parts}/will_wcode/include")
    target_compile_definitions(test_index_region16 PRIVATE WILL_WCODE_MMU16_TEST=1)
    target_compile_options(test_index_region16 PRIVATE -Wall -Wextra -Werror -UNDEBUG)
    target_link_libraries(test_index_region16 PRIVATE OpenSSL::Crypto Threads::Threads)
    if(WCP_SANITIZE)
        target_compile_options(test_index_region16 PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -fno-pie)
        target_link_options(test_index_region16 PRIVATE -fsanitize=address,undefined -no-pie)
    endif()
    add_test(NAME wcode_index_region16 COMMAND test_index_region16)
    add_executable(test_footer_lru16 wcode/test_footer_lru.c "${parts}/will_wcode/src/footer.c" "${parts}/will_wcode/src/pages.c")
    target_include_directories(test_footer_lru16 PRIVATE "${parts}/will_common/include" "${parts}/will_wcode/include")
    target_compile_definitions(test_footer_lru16 PRIVATE WILL_WCODE_MMU16_TEST=1)
    target_compile_options(test_footer_lru16 PRIVATE -Wall -Wextra -Werror -UNDEBUG)
    target_link_libraries(test_footer_lru16 PRIVATE OpenSSL::Crypto Threads::Threads)
    if(WCP_SANITIZE)
        target_compile_options(test_footer_lru16 PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -fno-pie)
        target_link_options(test_footer_lru16 PRIVATE -fsanitize=address,undefined -no-pie)
    endif()
    add_test(NAME wcode_footer_lru16 COMMAND test_footer_lru16)
endif()

# Blocking application wrapper lifetime test, real wrapper with controlled
# owner adapter (no RF or transport performance claim).
add_executable(test_runtime_sync ../dsync_host/test_runtime_sync.c "${parts}/will_runtime/src/sync.c")
target_include_directories(test_runtime_sync PRIVATE
    $<TARGET_PROPERTY:test_wcp,INCLUDE_DIRECTORIES>)
target_link_libraries(test_runtime_sync PRIVATE Threads::Threads)
target_compile_options(test_runtime_sync PRIVATE -Wall -Wextra -Werror -UNDEBUG)
if(WCP_SANITIZE)
    target_compile_options(test_runtime_sync PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -fno-pie)
    target_link_options(test_runtime_sync PRIVATE -fsanitize=address,undefined -no-pie)
endif()
add_test(NAME dsync_runtime_wrapper COMMAND test_runtime_sync)

# Actual home authority and network adapter; the latter uses a deterministic
# fake WCP peer transport for duplicate/loss/session tests.
add_executable(test_dsync_core ../dsync_host/test_core.c "${parts}/will_dsync/src/core.c")
add_executable(test_dsync_transport ../dsync_host/test_transport.c
    "${parts}/will_dsync/src/core.c" "${parts}/will_dsync/src/transport.c")
foreach(sync_case test_dsync_core test_dsync_transport)
    target_include_directories(${sync_case} PRIVATE $<TARGET_PROPERTY:test_wcp,INCLUDE_DIRECTORIES>)
    target_compile_options(${sync_case} PRIVATE -Wall -Wextra -Werror -UNDEBUG)
    if(WCP_SANITIZE)
        target_compile_options(${sync_case} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -fno-pie)
        target_link_options(${sync_case} PRIVATE -fsanitize=address,undefined -no-pie)
    endif()
endforeach()
add_test(NAME dsync_core COMMAND test_dsync_core)
add_test(NAME dsync_transport COMMAND test_dsync_transport)

# PMA isolation, revocation, aperture and bounded waiter coalescing.
add_executable(test_multi_fault_model ../multi_fault_model/test.c)
target_include_directories(test_multi_fault_model PRIVATE "${parts}/will_mm/include" "${parts}/will_wdsm/include")
target_compile_options(test_multi_fault_model PRIVATE -Wall -Wextra -Werror -UNDEBUG)
if(WCP_SANITIZE)
    target_compile_options(test_multi_fault_model PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -fno-pie)
    target_link_options(test_multi_fault_model PRIVATE -fsanitize=address,undefined -no-pie)
endif()
add_test(NAME multi_fault_model COMMAND test_multi_fault_model)

# Opt-in ring: exercise host concurrency, overflow and capture boundaries.
find_package(Threads REQUIRED)
add_executable(test_flow_trace ../flow_trace/host.c "${parts}/will_common/src/flow_trace.c")
target_include_directories(test_flow_trace PRIVATE "${parts}/will_common/include")
target_compile_definitions(test_flow_trace PRIVATE _POSIX_C_SOURCE=200809L WILL_FLOW_TRACE=1)
target_compile_options(test_flow_trace PRIVATE -Wall -Wextra -Werror -UNDEBUG)
target_link_libraries(test_flow_trace PRIVATE Threads::Threads)
if(WCP_SANITIZE)
    target_compile_options(test_flow_trace PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -fno-pie)
    target_link_options(test_flow_trace PRIVATE -fsanitize=address,undefined -no-pie)
endif()
add_test(NAME will_flow_trace COMMAND test_flow_trace)

add_executable(test_fault_fifo_model ../fault_fifo_model/test.c)
target_include_directories(test_fault_fifo_model PRIVATE "${parts}/will_wdsm/include")
target_compile_options(test_fault_fifo_model PRIVATE -Wall -Wextra -Werror -UNDEBUG)
if(WCP_SANITIZE)
    target_compile_options(test_fault_fifo_model PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -fno-pie)
    target_link_options(test_fault_fifo_model PRIVATE -fsanitize=address,undefined -no-pie)
endif()
add_test(NAME fault_fifo_model COMMAND test_fault_fifo_model)
