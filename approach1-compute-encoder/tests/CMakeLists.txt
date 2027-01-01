# bc250-encoding-decoding-fix v0.4.3 - https://github.com/simpmix/bc250-encoding-decoding-fix
cmake_minimum_required(VERSION 3.16)

# All four test binaries below validate exclusively via assert() - there is
# no other pass/fail signal (a failed assert() aborts with a nonzero exit
# code; ctest and manual invocation both rely on that). The top-level
# CMakeLists.txt's documented build (`-DCMAKE_BUILD_TYPE=Release`) makes
# CMake append `-DNDEBUG` to CMAKE_C_FLAGS, which compiles every assert()
# in these files into a no-op per the C standard - so a Release build of
# this test suite "passes" unconditionally, even with the exact bugs these
# tests exist to catch reintroduced (confirmed directly: temporarily
# reverting the run_before ordering fix in src/cavlc.c and rebuilding
# test_cavlc via this project's own documented Release command still
# printed "ALL CAVLC CONFORMANCE UNIT TESTS PASSED!"). -UNDEBUG below
# unconditionally re-enables assert() for these test targets only (the
# main bc250_drv_video library keeps NDEBUG/-O3 as configured) regardless
# of CMAKE_BUILD_TYPE.
add_compile_options(-UNDEBUG)

add_executable(test_bitstream test_bitstream.c ../src/bitstream.c)
target_include_directories(test_bitstream PRIVATE ../src)

add_executable(test_va_api test_va_api.c)
target_include_directories(test_va_api PRIVATE ../src ${Vulkan_INCLUDE_DIRS} ${LIBVA_INCLUDE_DIRS} ${DRM_INCLUDE_DIRS})
find_package(Threads REQUIRED)
target_link_libraries(test_va_api PRIVATE bc250_drv_video ${Vulkan_LIBRARIES} ${LIBVA_LIBRARIES} ${DRM_LIBRARIES} ${CMAKE_THREAD_LIBS_INIT} m)

add_executable(test_va_config test_va_config.c)
target_link_libraries(test_va_config PRIVATE bc250_drv_video Threads::Threads)
if(BC250_WITH_JPEG)
    target_compile_definitions(test_va_config PRIVATE BC250_HAVE_JPEG)
endif()
if(BC250_WITH_VPX)
    target_compile_definitions(test_va_config PRIVATE BC250_HAVE_VPX)
endif()

add_executable(test_va_color test_va_color.c)
target_link_libraries(test_va_color PRIVATE bc250_drv_video)

add_executable(test_va_profiles test_va_profiles.c)
target_link_libraries(test_va_profiles PRIVATE bc250_drv_video)

add_executable(test_dmabuf_sync test_dmabuf_sync.c)
target_link_libraries(test_dmabuf_sync PRIVATE bc250_drv_video ${Vulkan_LIBRARIES})

add_library(va_headless_display MODULE va_headless_display.c)
target_link_libraries(va_headless_display PRIVATE ${LIBVA_LIBRARIES})

# vaSyncSurface must not fail on a GPU fence-wait timeout (BC250_GPU_TIMEOUT_MS=1).
add_executable(test_sync_timeout test_sync_timeout.c)
target_include_directories(test_sync_timeout PRIVATE ../src ${Vulkan_INCLUDE_DIRS} ${LIBVA_INCLUDE_DIRS} ${DRM_INCLUDE_DIRS})
target_link_libraries(test_sync_timeout PRIVATE bc250_drv_video ${Vulkan_LIBRARIES} ${LIBVA_LIBRARIES} ${DRM_LIBRARIES} ${CMAKE_THREAD_LIBS_INIT} m)

add_executable(test_partial_slices test_partial_slices.c)
target_include_directories(test_partial_slices PRIVATE ../src ${Vulkan_INCLUDE_DIRS} ${LIBVA_INCLUDE_DIRS} ${DRM_INCLUDE_DIRS})
target_link_libraries(test_partial_slices PRIVATE bc250_drv_video ${Vulkan_LIBRARIES} ${LIBVA_LIBRARIES} ${DRM_LIBRARIES} ${CMAKE_THREAD_LIBS_INIT} m)

add_executable(test_cavlc test_cavlc.c ../src/cavlc.c ../src/bitstream.c)
target_include_directories(test_cavlc PRIVATE ../src)

add_executable(test_encode test_encode.c)
target_include_directories(test_encode PRIVATE ../src ${Vulkan_INCLUDE_DIRS} ${LIBVA_INCLUDE_DIRS} ${DRM_INCLUDE_DIRS})
target_link_libraries(test_encode PRIVATE bc250_drv_video ${Vulkan_LIBRARIES} ${LIBVA_LIBRARIES} ${DRM_LIBRARIES} ${CMAKE_THREAD_LIBS_INIT} m)
if(TARGET OpenMP::OpenMP_C)
    target_link_libraries(test_encode PRIVATE OpenMP::OpenMP_C)
endif()

# HEVC bitstream structure test - GPU-free (hevc_encoder_encode_raw(), see
# encoder_h265.h), same "no Vulkan context needed" pattern as test_encode's
# H.264 path. Still links the full driver library since encoder_h265.c
# references gpu_compute_*() symbols (used only by the GPU-surface entry
# point this test doesn't call, but the linker still needs them resolved).
add_executable(test_hevc_encode test_hevc_encode.c)
target_include_directories(test_hevc_encode PRIVATE ../src ${Vulkan_INCLUDE_DIRS} ${LIBVA_INCLUDE_DIRS} ${DRM_INCLUDE_DIRS})
target_link_libraries(test_hevc_encode PRIVATE bc250_drv_video ${Vulkan_LIBRARIES} ${LIBVA_LIBRARIES} ${DRM_LIBRARIES} ${CMAKE_THREAD_LIBS_INIT} m)

# Unit tests for Dynamic Governor and CPU SIMD Motion Estimation
add_executable(test_cpu_simd_me test_cpu_simd_me.c ../src/cpu_simd_me.c)
target_include_directories(test_cpu_simd_me PRIVATE ../src ${Vulkan_INCLUDE_DIRS})
target_link_libraries(test_cpu_simd_me PRIVATE m ${CMAKE_THREAD_LIBS_INIT})
if(TARGET OpenMP::OpenMP_C)
    target_link_libraries(test_cpu_simd_me PRIVATE OpenMP::OpenMP_C)
endif()

add_executable(test_dynamic_governor test_dynamic_governor.c ../src/dynamic_governor.c ../src/telemetry.c ../src/rate_control.c)
target_include_directories(test_dynamic_governor PRIVATE ../src)
target_link_libraries(test_dynamic_governor PRIVATE m)

# The H.264 decoder's own unit tests. GPU-free: the decoder reconstructs
# into plain system memory and only touches the GPU to upload a finished
# picture, so these need nothing but libc.
add_executable(test_cabac_roundtrip test_cabac_roundtrip.c
               ../src/cabac.c ../src/h264_dec_tables.c)
target_include_directories(test_cabac_roundtrip PRIVATE ../src)

add_executable(test_mc test_mc.c ../src/h264_mc.c)
target_include_directories(test_mc PRIVATE ../src)
target_link_libraries(test_mc PRIVATE m)

add_executable(test_pred test_pred.c ../src/h264_pred.c)
target_include_directories(test_pred PRIVATE ../src)
target_link_libraries(test_pred PRIVATE m)

# The H.265 inverse transforms against the matrices of clause 8.6.4.2.
add_executable(test_hevc_transform test_hevc_transform.c
               ../src/hevc_transform.c ../src/hevc_dec_tables.c)
target_include_directories(test_hevc_transform PRIVATE ../src)
target_link_libraries(test_hevc_transform PRIVATE m)

# Unit test for HEVC 10-bit & 8-bit Motion Compensation and Residual Addition
add_executable(test_hevc_mc test_hevc_mc.c)
target_include_directories(test_hevc_mc PRIVATE ../src ${Vulkan_INCLUDE_DIRS} ${LIBVA_INCLUDE_DIRS} ${DRM_INCLUDE_DIRS})
target_link_libraries(test_hevc_mc PRIVATE bc250_drv_video ${Vulkan_LIBRARIES} ${LIBVA_LIBRARIES} ${DRM_LIBRARIES} ${CMAKE_THREAD_LIBS_INIT} m)

add_executable(test_rate_control_fallback test_rate_control_fallback.c)
target_include_directories(test_rate_control_fallback PRIVATE ../src ${Vulkan_INCLUDE_DIRS} ${LIBVA_INCLUDE_DIRS} ${DRM_INCLUDE_DIRS})
target_link_libraries(test_rate_control_fallback PRIVATE bc250_drv_video ${Vulkan_LIBRARIES} ${LIBVA_LIBRARIES} ${DRM_LIBRARIES} ${CMAKE_THREAD_LIBS_INIT} m)

add_executable(test_telemetry test_telemetry.c ../src/telemetry.c)
target_include_directories(test_telemetry PRIVATE ../src)
target_link_libraries(test_telemetry PRIVATE ${CMAKE_THREAD_LIBS_INIT} m)

enable_testing()
add_test(NAME BitstreamTest COMMAND test_bitstream)
add_test(NAME CavlcUnitTest COMMAND test_cavlc)
add_test(NAME VaApiDriverTest COMMAND test_va_api WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME VaConfigTest COMMAND test_va_config)
add_test(NAME VaColorTest COMMAND test_va_color WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
set_tests_properties(VaColorTest PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)
add_test(NAME VaProfilesTest COMMAND test_va_profiles WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
set_tests_properties(VaProfilesTest PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
add_test(NAME DmabufSyncTest COMMAND test_dmabuf_sync WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
set_tests_properties(DmabufSyncTest PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)
add_test(NAME SyncSurfaceTimeoutTest COMMAND test_sync_timeout WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME PartialSliceTest COMMAND test_partial_slices)
add_test(NAME EncodeBitstreamTest COMMAND test_encode WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME HevcEncodeBitstreamTest COMMAND test_hevc_encode WORKING_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME CpuSimdMeTest COMMAND test_cpu_simd_me)
add_test(NAME DynamicGovernorTest COMMAND test_dynamic_governor)
add_test(NAME CabacRoundtripTest COMMAND test_cabac_roundtrip)
add_test(NAME McUnitTest COMMAND test_mc)
add_test(NAME IntraPredUnitTest COMMAND test_pred)
add_test(NAME HevcTransformUnitTest COMMAND test_hevc_transform)
add_test(NAME HevcMcUnitTest COMMAND test_hevc_mc)
add_test(NAME RateControlFallbackTest COMMAND test_rate_control_fallback)
add_test(NAME TelemetryStatsTest COMMAND test_telemetry)

# The libx264 backend, when the driver was built with it.
if(X264_FOUND)
    add_executable(test_x264 test_x264.c)
    target_include_directories(test_x264 PRIVATE ../src ${X264_INCLUDE_DIRS})
    target_link_libraries(test_x264 PRIVATE bc250_drv_video ${CMAKE_DL_LIBS} ${Vulkan_LIBRARIES} ${LIBVA_LIBRARIES} ${DRM_LIBRARIES} ${CMAKE_THREAD_LIBS_INIT} m)
    add_test(NAME X264BackendTest COMMAND test_x264)
endif()

# The libx265 backend, when the driver was built with it.
if(X265_FOUND)
    add_executable(test_x265 test_x265.c)
    target_include_directories(test_x265 PRIVATE ../src ${X265_INCLUDE_DIRS})
    target_link_libraries(test_x265 PRIVATE bc250_drv_video ${CMAKE_DL_LIBS} ${Vulkan_LIBRARIES} ${LIBVA_LIBRARIES} ${DRM_LIBRARIES} ${CMAKE_THREAD_LIBS_INIT} m)
    add_test(NAME X265BackendTest COMMAND test_x265)
endif()

