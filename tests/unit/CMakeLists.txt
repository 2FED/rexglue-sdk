# Unit Tests for ReXGlue core components

add_executable(unit_tests
    audio/sdl_audio_config_test.cpp
    audio/audio_route_audit_test.cpp
    audio/audio_output_mix_test.cpp
    audio/xma_doubling_fixes_test.cpp
    audio/xma_sibling_trace_test.cpp
    audio/xma_frame_trim_test.cpp
    audio/xma_frame_walk_test.cpp
    audio/xma_canary_fixes_test.cpp
    memory/access_diagnostics_test.cpp
    memory/watch_census_test.cpp
    memory/unwatched_invalidation_test.cpp
    memory/read_watch_test.cpp
    memory/physical_mapping_test.cpp
    memory/heap_allocation_test.cpp
    input/sdl_slot_mapping_test.cpp
    input/sdl_controller_matrix_test.cpp
    input/sdl_wheel_mapping_test.cpp
    input/sdl_wheel_ffb_rearm_test.cpp
    kernel/object_table_test.cpp
    kernel/offline_service_test.cpp
    kernel/offline_service_route_test.cpp
    kernel/locale_route_test.cpp
    kernel/rtl_critical_section_test.cpp
    kernel/xboxkrnl_reached_compat_test.cpp
    kernel/xam_user_profile_test.cpp
    system/xam_content_persistence_test.cpp
    system/xam_content_unmount_test.cpp
    core/content_log_test.cpp
    kernel/xmp_fallback_test.cpp
    core/cvar_test.cpp
    core/fiber_test.cpp
    core/filesystem_test.cpp
    core/frame_audit_test.cpp
    core/perf_split_test.cpp
    core/frame_hitch_test.cpp
    core/frame_dip_test.cpp
    core/play_state_test.cpp
    core/log_async_test.cpp
    core/graphics_performance_diagnostic_test.cpp
    graphics/primitive_processor_cache_test.cpp
    graphics/descriptor_binding_snapshot_test.cpp
    graphics/pending_pipeline_wait_test.cpp
    graphics/storage_creation_threads_test.cpp
    graphics/livery_diag_test.cpp
    graphics/livery_diag2_test.cpp
    graphics/readback_sync_test.cpp
    graphics/wait_reg_mem_stats_test.cpp
    graphics/replay_wake_test.cpp
    graphics/readback_slots_test.cpp
    graphics/readback_pending_test.cpp
    graphics/deferred_fence_writes_test.cpp
    graphics/submission_stats_test.cpp
    graphics/frame_lead_limit_test.cpp
    graphics/l92_probes_test.cpp
    graphics/cp_freeze_watchdog_test.cpp
    graphics/fetch_identity_test.cpp
    graphics/bulk_register_writes_test.cpp
    graphics/cp_packet_census_test.cpp
    graphics/cp_l100_levers_test.cpp
    graphics/cp_l101_levers_test.cpp
    graphics/cp_l117_levers_test.cpp
    graphics/rt_memo2_test.cpp
    graphics/vb_slot_check_test.cpp
    graphics/shm_census_test.cpp
    graphics/shm_hot_test.cpp
    graphics/gpu_category_timing_test.cpp
    graphics/transfer_census_test.cpp
    graphics/transfer_elision_test.cpp
    graphics/transfer_diagnostics_test.cpp
    graphics/draw_extent_rect_test.cpp
    graphics/extent_below_audit_test.cpp
    graphics/verify_query_budget_test.cpp
    graphics/transfer_sample_map_test.cpp
    graphics/video_mode_hidef_test.cpp
    graphics/texture_churn_test.cpp
    graphics/placed_heap_allocator_test.cpp
    graphics/blend_min_max_test.cpp
    graphics/edram_extended_test.cpp
    graphics/edram_extended_levers_test.cpp
    core/sha256_test.cpp
    core/stream_test.cpp
    core/byte_order_test.cpp
    core/chrono_test.cpp
    core/timer_queue_wait_test.cpp
    core/platform_defaults_test.cpp
    codegen/config_test.cpp
    codegen/template_registry_test.cpp
    ppc/import_function_test.cpp
    ppc/stack_test.cpp
    system/guest_path_test.cpp
    system/achievement_manager_test.cpp
    system/function_dispatcher_test.cpp
    system/thread_start_test.cpp
    system/crash_report_test.cpp
    system/short_sleep_test.cpp
    system/zero_delay_test.cpp
    system/guest_thread_priority_test.cpp
    codegen/manifest_test.cpp
    rexglue/migration_scan_test.cpp
    rexglue/ui_test.cpp
    ui/imgui_dialog_test.cpp
    ui/sdl_event_observer_test.cpp
    ui/low_latency_test.cpp
    ui/d3d12_adapter_selection_test.cpp
)

add_executable(sdl_wheel_probe
    input/sdl_wheel_probe.cpp
)
target_link_libraries(sdl_wheel_probe PRIVATE SDL3::SDL3)
set_target_properties(sdl_wheel_probe PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY $<TARGET_FILE_DIR:rexruntime>
)

target_sources(unit_tests PRIVATE
    # Exercise the real CPU index conversion/cache without exporting or loading
    # the renderer plugin (which has private symbols and no link consumers).
    ${PROJECT_SOURCE_DIR}/src/graphics/primitive_processor.cpp
    ${PROJECT_SOURCE_DIR}/src/graphics/shared_memory.cpp
    ${PROJECT_SOURCE_DIR}/src/graphics/register_file.cpp
    ${PROJECT_SOURCE_DIR}/src/graphics/trace_writer.cpp
    ${PROJECT_SOURCE_DIR}/src/rexglue/commands/migration_scan.cpp
    ${PROJECT_SOURCE_DIR}/src/rexglue/ui/ui.cpp
    ${PROJECT_SOURCE_DIR}/src/rexglue/ui/progress.cpp
)

target_include_directories(unit_tests PRIVATE
    ${PROJECT_SOURCE_DIR}/include
    ${PROJECT_SOURCE_DIR}/src
)

target_link_libraries(unit_tests PRIVATE
    rexcodegen
    rexruntime
    snappy
    # M11 l119: src/graphics/shared_memory.cpp (compiled in above) hashes
    # census pages with XXH3 (rex/hash.h).
    xxHash::xxhash
    Catch2::Catch2WithMain
)

# ReXApp is shipped as source for recomp projects, rather than compiled into
# rexui. Keep its SDK-consumer compilation path covered by the test build.
add_library(rexapp_compile_test OBJECT
    ${PROJECT_SOURCE_DIR}/src/ui/rex_app.cpp
)
target_link_libraries(rexapp_compile_test PRIVATE
    rexruntime
    rexui
    rexinput
    rexaudio
    rexgraphics
)
add_dependencies(unit_tests rexapp_compile_test)

# Strip Tracy/profiling instrumentation from test targets
target_compile_options(unit_tests PRIVATE
    -UTRACY_ENABLE -UREXGLUE_ENABLE_PROFILING
    -UREXGLUE_ENABLE_PERF_COUNTERS -UREXGLUE_PROFILE_GUEST_FUNCTIONS
)

set_target_properties(unit_tests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY $<TARGET_FILE_DIR:rexruntime>
)
if(UNIX AND NOT APPLE)
    set_target_properties(unit_tests PROPERTIES
        INSTALL_RPATH "$ORIGIN"
        BUILD_WITH_INSTALL_RPATH ON
    )
endif()

# Discover tests
include(Catch)
catch_discover_tests(unit_tests
    TEST_PREFIX "unit."
    PROPERTIES
        LABELS "unit"
        TIMEOUT 60
)
