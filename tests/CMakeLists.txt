# Test executables. Tests rely on assert(), so NDEBUG is always undefined
# for them, even in Release builds.
set(SCI_TEST_DATA_DIR ${CMAKE_CURRENT_SOURCE_DIR}/data)

function(sci_add_test name source)
    cmake_parse_arguments(ARG "" "WORKING_DIRECTORY" "LIBS;ARGS" ${ARGN})
    add_executable(${name} ${source})
    set_target_properties(${name} PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
    target_link_libraries(${name} PRIVATE ${ARG_LIBS})
    target_compile_options(${name} PRIVATE -UNDEBUG)
    if(ARG_WORKING_DIRECTORY)
        add_test(NAME ${name} COMMAND ${name} ${ARG_ARGS} WORKING_DIRECTORY ${ARG_WORKING_DIRECTORY})
    else()
        add_test(NAME ${name} COMMAND ${name} ${ARG_ARGS})
    endif()
endfunction()

# ---------------------------------------------------------------- core ----
sci_add_test(core_threadpool  core/test_threadpool.cpp  LIBS sci_core)
sci_add_test(core_atomic_file core/test_atomic_file.cpp LIBS sci_core)
sci_add_test(core_data_root   core/test_data_root.cpp   LIBS sci_core)
sci_add_test(core_env         core/test_env.cpp         LIBS sci_core)
sci_add_test(core_retention   core/test_retention.cpp   LIBS sci_core)
sci_add_test(core_web_server  core/test_web_server.cpp  LIBS sci_core sci_httplib)

# -------------------------------------------------------------- models ----
# Header-only wind rotation; needs no ecCodes.
sci_add_test(models_wind_rotation models/test_wind_rotation.cpp)
target_include_directories(models_wind_rotation PRIVATE ${PROJECT_SOURCE_DIR}/models/include)
sci_add_test(models_idx_period models/test_idx_period.cpp)
target_include_directories(models_idx_period PRIVATE ${PROJECT_SOURCE_DIR}/models/include)
sci_add_test(models_latlon_wrap models/test_latlon_wrap.cpp)
target_include_directories(models_latlon_wrap PRIVATE ${PROJECT_SOURCE_DIR}/models/include)
sci_add_test(models_grib_fields models/test_grib_fields.cpp)
target_include_directories(models_grib_fields PRIVATE ${PROJECT_SOURCE_DIR}/models/include)
sci_add_test(models_inventory models/test_inventory.cpp)
target_include_directories(models_inventory PRIVATE ${PROJECT_SOURCE_DIR}/models/include)
sci_add_test(models_projection models/test_projection.cpp)
target_include_directories(models_projection PRIVATE ${PROJECT_SOURCE_DIR}/models/include)

# --------------------------------------------------------------- mrms ----
# Header-only block sampling; needs no ecCodes.
sci_add_test(mrms_grid_block mrms/test_grid_block.cpp)
target_include_directories(mrms_grid_block PRIVATE ${PROJECT_SOURCE_DIR}/mrms/include)
sci_add_test(mrms_profile_fill mrms/test_profile_fill.cpp)
target_include_directories(mrms_profile_fill PRIVATE ${PROJECT_SOURCE_DIR}/mrms/include)

# ----------------------------------------------------------------- aws ----
if(TARGET sci_aws)
    sci_add_test(aws_s3_helpers aws/test_s3_helpers.cpp LIBS sci_aws)
endif()

# ------------------------------------------------------------ Level II ----
if(SCI_BUILD_L2)
    set(L2_DATA ${SCI_TEST_DATA_DIR}/l2)
    set(L2_LIBS sci_core sci_l2)
    find_package(ZLIB REQUIRED)
    find_package(BZip2 REQUIRED)

    # Unit tests
    sci_add_test(l2_unit_parser_metadata l2/unit/test_parser_metadata.cpp LIBS ${L2_LIBS} ARGS ${L2_DATA}/KTLX20260209_162244_V06)
    sci_add_test(l2_unit_multi_product   l2/unit/test_multi_product.cpp   LIBS ${L2_LIBS} ARGS ${L2_DATA}/KTLX20260209_162244_V06)
    sci_add_test(l2_unit_all_moments     l2/unit/test_all_moments.cpp     LIBS ${L2_LIBS} ARGS ${L2_DATA}/KABR20250621_041210_V06)
    sci_add_test(l2_unit_aws_initializer l2/unit/test_aws_initializer.cpp LIBS ${L2_LIBS})
    sci_add_test(l2_unit_decompression   l2/unit/test_decompression.cpp   LIBS ${L2_LIBS})
    sci_add_test(l2_unit_truncated_bzip2 l2/unit/test_truncated_bzip2.cpp LIBS ${L2_LIBS})
    sci_add_test(l2_unit_legacy_volume   l2/unit/test_legacy_volume.cpp   LIBS sci_l2_decode ZLIB::ZLIB)
    sci_add_test(l2_unit_segmenter       l2/unit/test_segmenter.cpp       LIBS ${L2_LIBS})
    sci_add_test(l2_unit_streaming_volume l2/unit/test_streaming_volume.cpp LIBS ${L2_LIBS} ARGS ${L2_DATA}/KTLX20260209_162244_V06)
    add_test(NAME l2_unit_streaming_volume_kcrp COMMAND l2_unit_streaming_volume ${L2_DATA}/KCRP20260213_171946_V06)
    add_test(NAME l2_unit_streaming_volume_kabr COMMAND l2_unit_streaming_volume ${L2_DATA}/KABR20250621_041210_V06)
    sci_add_test(l2_unit_rescans         l2/unit/test_rescans.cpp         LIBS ${L2_LIBS})
    sci_add_test(l2_unit_volume_azimuth  l2/unit/test_volume_azimuth.cpp  LIBS ${L2_LIBS} ZLIB::ZLIB)
    sci_add_test(l2_unit_quantization    l2/unit/test_quantization.cpp    LIBS ${L2_LIBS})
    sci_add_test(l2_unit_dealias         l2/unit/test_dealias.cpp         LIBS ${L2_LIBS} ZLIB::ZLIB)
    sci_add_test(l2_unit_gate_indexing   l2/unit/test_gate_indexing.cpp   LIBS ${L2_LIBS})
    sci_add_test(l2_unit_frame_storage   l2/unit/test_frame_storage.cpp   LIBS ${L2_LIBS})
    sci_add_test(l2_unit_config_manager  l2/unit/test_config_manager.cpp  LIBS ${L2_LIBS})

    # Integration tests. test_real_data opens "../<volume>" relative to its
    # working directory, so give it a run directory whose parent links the
    # tracked volumes.
    set(L2_REAL_DATA_ROOT ${CMAKE_CURRENT_BINARY_DIR}/l2_real_data)
    file(MAKE_DIRECTORY ${L2_REAL_DATA_ROOT}/run)
    foreach(volume KTLX20260209_162244_V06 KCRP20260213_171946_V06)
        file(CREATE_LINK ${L2_DATA}/${volume} ${L2_REAL_DATA_ROOT}/${volume} SYMBOLIC)
    endforeach()
    sci_add_test(l2_integration_real_data l2/integration/test_real_data.cpp LIBS ${L2_LIBS}
                 WORKING_DIRECTORY ${L2_REAL_DATA_ROOT}/run)
    sci_add_test(l2_integration_volumetric_generation l2/integration/test_volumetric_generation.cpp LIBS ${L2_LIBS})
    sci_add_test(l2_integration_check_sequence l2/integration/check_sequence.cpp LIBS ${L2_LIBS} ARGS ${L2_DATA}/KTLX20260209_162244_V06)
    sci_add_test(l2_integration_benchmark_memory_concurrency l2/integration/benchmark_memory_concurrency.cpp LIBS ${L2_LIBS} ARGS ${L2_DATA}/KTLX20260209_162244_V06)
    sci_add_test(l2_integration_deadlock_simulation l2/integration/deadlock_simulation.cpp LIBS ${L2_LIBS})
    sci_add_test(l2_integration_repro_munmap l2/integration/repro_munmap.cpp LIBS ${L2_LIBS})

    # Fuzz tests
    sci_add_test(l2_fuzz_corrupt_data l2/fuzz/test_fuzz_corrupt_data.cpp LIBS ${L2_LIBS} ARGS ${L2_DATA}/KTLX20260209_162244_V06)
endif()

# ----------------------------------------------------------- Level III ----
if(SCI_BUILD_L3)
    find_package(ZLIB REQUIRED)
    find_package(BZip2 REQUIRED)
    sci_add_test(l3_unit_retention l3/test_retention.cpp LIBS sci_core sci_l3 ${SCI_SQLITE3_TARGET})
    sci_add_test(l3_unit_parser_short_input l3/test_parser_short_input.cpp LIBS sci_core sci_l3 ZLIB::ZLIB)
    sci_add_test(l3_unit_parser_truncated_bzip2 l3/test_parser_truncated_bzip2.cpp LIBS sci_core sci_l3 BZip2::BZip2 ARGS ${SCI_TEST_DATA_DIR}/l3/fuzz_l3_bzip2_huge_claim)
    sci_add_test(l3_unit_fetch_retry l3/test_fetch_retry.cpp LIBS sci_l3)
    sci_add_test(l3_unit_rda_writer_full_disk l3/test_rda_writer_full_disk.cpp LIBS sci_l3)
    sci_add_test(l3_unit_rda_product_field l3/test_rda_product_field.cpp LIBS sci_core sci_l3 ZLIB::ZLIB ${SCI_SQLITE3_TARGET})
    sci_add_test(l3_unit_rda_range_fold l3/test_rda_range_fold.cpp LIBS sci_core sci_l3 ZLIB::ZLIB ${SCI_SQLITE3_TARGET})
    sci_add_test(l3_unit_frame_encoder l3/test_frame_encoder.cpp LIBS sci_core sci_l3 ZLIB::ZLIB ${SCI_SQLITE3_TARGET})
    sci_add_test(l3_unit_station_freshness l3/test_station_freshness.cpp LIBS sci_l3)
    sci_add_test(l3_unit_discovery_key_state l3/test_discovery_key_state.cpp LIBS sci_l3)
    sci_add_test(l3_unit_empty_feature_product l3/test_empty_feature_product.cpp LIBS sci_l3)
    sci_add_test(l3_unit_precip_type_sampling l3/test_precip_type_sampling.cpp LIBS sci_l3)
    sci_add_test(l3_unit_config    l3/test_level3_config.cpp LIBS sci_core sci_l3)
    sci_add_test(l3_unit_tdwr_long_range l3/test_tdwr_long_range.cpp LIBS sci_core sci_l3 ZLIB::ZLIB BZip2::BZip2 ARGS ${SCI_TEST_DATA_DIR}/l3/OKC_TZL_2026_12_27_00_02_40)
    sci_add_test(l3_unit_parse_from_memory l3/test_parse_from_memory.cpp LIBS sci_core sci_l3 ZLIB::ZLIB BZip2::BZip2 ARGS ${SCI_TEST_DATA_DIR}/l3/OKC_TZL_2026_12_27_00_02_40 ${SCI_TEST_DATA_DIR}/l3/DGX_NVW_2023_03_25_00_04_50)
    sci_add_test(l3_unit_vad_wind_profile l3/test_vad_wind_profile.cpp LIBS sci_core sci_l3 ZLIB::ZLIB BZip2::BZip2 ARGS ${SCI_TEST_DATA_DIR}/l3/DGX_NVW_2023_03_25_00_04_50 ${SCI_TEST_DATA_DIR}/l3/TLX_NVW_2026_12_24_17_17_45)
endif()
