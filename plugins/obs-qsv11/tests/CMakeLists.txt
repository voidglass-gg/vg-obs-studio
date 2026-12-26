# Standalone tests. Configure from the fork root after building libobs and
# obs-qsv-test, using the same generator and architecture as the OBS build.
# cmake -S plugins/obs-qsv11/tests -B build_qsv_tests -DOBS_BUILD:PATH=build_x64
# cmake --build build_qsv_tests --config RelWithDebInfo
# ctest --test-dir build_qsv_tests -C RelWithDebInfo --output-on-failure
# Add -DQSV_TEST_HARDWARE=ON only on a host with one physical Intel adapter.
cmake_minimum_required(VERSION 3.28)
project(QsvTests LANGUAGES CXX)
enable_testing()
option(QSV_TEST_HARDWARE "Exercise the actual Intel H.264 encoder" OFF)
get_filename_component(fork "../../.." ABSOLUTE)
set(OBS_BUILD "build_x64" CACHE PATH "OBS build tree relative to the fork root")
cmake_path(ABSOLUTE_PATH OBS_BUILD BASE_DIRECTORY "${fork}" NORMALIZE)
load_cache("${OBS_BUILD}" READ_WITH_PREFIX obs_ VPL_INCLUDE_DIR VPL_LIBRARY_RELEASE ENABLE_HEVC)

set(CMAKE_CXX_STANDARD 17)
add_compile_definitions(NOMINMAX UNICODE _UNICODE _CRT_SECURE_NO_WARNINGS)
add_compile_options(/W3 /WX /utf-8 /Zc:__cplusplus)
include_directories(SYSTEM "${obs_VPL_INCLUDE_DIR}")

add_executable(qsv-session vpl-session.cpp)
add_test(NAME qsv-session COMMAND qsv-session)

if(QSV_TEST_HARDWARE)
  get_filename_component(sdk "${obs_VPL_INCLUDE_DIR}" DIRECTORY)
  set(bin "${OBS_BUILD}/rundir/$<CONFIG>/bin/64bit")
  add_executable(
    qsv-encoder
    windows-encoder.cpp
    ../QSV_Encoder.cpp
    ../QSV_Encoder_Internal.cpp
    ../common_utils.cpp
    ../common_utils_windows.cpp
    ../common_directx11.cpp
  )
  target_include_directories(qsv-encoder PRIVATE "${fork}/libobs" "${fork}/deps/w32-pthreads" "${OBS_BUILD}/config")
  target_compile_definitions(qsv-encoder PRIVATE "$<$<BOOL:${obs_ENABLE_HEVC}>:ENABLE_HEVC>")
  target_link_libraries(
    qsv-encoder PRIVATE "${OBS_BUILD}/libobs/$<CONFIG>/obs.lib" "${obs_VPL_LIBRARY_RELEASE}" dxgi d3d11 dxguid
  )
  add_test(
    NAME qsv-copy-helper
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${bin}/obs-qsv-test.exe" "$<TARGET_FILE_DIR:qsv-encoder>"
  )
  set_tests_properties(qsv-copy-helper PROPERTIES FIXTURES_SETUP helper)
  add_test(NAME qsv-encoder COMMAND qsv-encoder)
  set_tests_properties(
    qsv-encoder
    PROPERTIES
      FIXTURES_REQUIRED helper
      TIMEOUT 90
      ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:${sdk}/bin;PATH=path_list_prepend:${bin}"
  )
endif()
