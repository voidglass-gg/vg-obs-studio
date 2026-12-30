cmake_minimum_required(VERSION 3.28...3.30)

option(ENABLE_FFMPEG_MUX_DEBUG "Enable FFmpeg-mux debugging" OFF)

find_package(FFmpeg REQUIRED COMPONENTS avcodec avutil avformat)

add_executable(obs-ffmpeg-mux)
add_executable(OBS::ffmpeg-mux ALIAS obs-ffmpeg-mux)

target_sources(obs-ffmpeg-mux PRIVATE ffmpeg-mux.c ffmpeg-mux.h mux-buffer.h mux-pcm.h mux-receipt.c mux-receipt.h)

set(temporal_default "")
if(WIN32 AND CMAKE_SIZEOF_VOID_P EQUAL 8 AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../../../../native/temporal/native-index.cpp")
  get_filename_component(temporal_default "${CMAKE_CURRENT_SOURCE_DIR}/../../../../native/temporal" ABSOLUTE)
endif()
set(VOIDGLASS_TEMPORAL_SOURCE_DIR "${temporal_default}" CACHE PATH "Native temporal adapter sources from VoidGlass Recorder")
if(VOIDGLASS_TEMPORAL_SOURCE_DIR AND WIN32 AND CMAKE_SIZEOF_VOID_P EQUAL 8)
  find_package(OpenSSL REQUIRED COMPONENTS Crypto)
  set(progressive_dir "${VOIDGLASS_TEMPORAL_SOURCE_DIR}/../../tests/temporal-progressive/cpp")
  add_library(vg-native-temporal STATIC "${VOIDGLASS_TEMPORAL_SOURCE_DIR}/native-index.cpp" "${progressive_dir}/builder.cpp")
  target_include_directories(vg-native-temporal PUBLIC "${VOIDGLASS_TEMPORAL_SOURCE_DIR}" PRIVATE
    "${progressive_dir}" "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/../../../libobs")
  target_compile_features(vg-native-temporal PUBLIC cxx_std_20)
  if(MSVC)
    target_compile_options(vg-native-temporal PRIVATE /EHsc /UNOMINMAX)
    # J7.3 writes the complemented 32-bit CRC into its exact wire width.
    set_source_files_properties("${progressive_dir}/builder.cpp" PROPERTIES COMPILE_OPTIONS /wd4319)
  endif()
  target_link_libraries(vg-native-temporal PRIVATE OpenSSL::Crypto $<$<PLATFORM_ID:Windows>:psapi>)
  target_link_libraries(obs-ffmpeg-mux PRIVATE vg-native-temporal)
  target_compile_definitions(obs-ffmpeg-mux PRIVATE VG_NATIVE_TEMPORAL=1)
  if(VOIDGLASS_TEST_FAULTS)
    target_compile_definitions(obs-ffmpeg-mux PRIVATE VOIDGLASS_TEST_FAULTS)
  endif()
  target_sources(obs-ffmpeg-mux PRIVATE mux-geometry.c mux-geometry.h mux-media-guard.c mux-media-guard.h)
endif()

target_link_libraries(
  obs-ffmpeg-mux
  PRIVATE OBS::libobs FFmpeg::avcodec FFmpeg::avutil FFmpeg::avformat $<$<PLATFORM_ID:Windows>:OBS::w32-pthreads>
)

target_compile_definitions(obs-ffmpeg-mux PRIVATE $<$<BOOL:${ENABLE_FFMPEG_MUX_DEBUG}>:ENABLE_FFMPEG_MUX_DEBUG>)

set_target_properties_obs(obs-ffmpeg-mux PROPERTIES FOLDER plugins/obs-ffmpeg)

if(TARGET vg-native-temporal AND NOT OPENSSL_USE_STATIC_LIBS)
  if(NOT VOIDGLASS_TEMPORAL_CRYPTO_DLL)
    unset(VOIDGLASS_TEMPORAL_CRYPTO_DLL CACHE)
    find_file(VOIDGLASS_TEMPORAL_CRYPTO_DLL libcrypto-3-x64.dll
      HINTS "${OPENSSL_INCLUDE_DIR}/../bin" "${OPENSSL_ROOT_DIR}/bin" ENV PATH
      DOC "OpenSSL Crypto runtime DLL matching the helper import library")
  endif()
  if(NOT EXISTS "${VOIDGLASS_TEMPORAL_CRYPTO_DLL}")
    message(FATAL_ERROR "The native helper requires -DVOIDGLASS_TEMPORAL_CRYPTO_DLL=<OpenSSL x64 Crypto DLL> or static OpenSSL")
  endif()
  add_custom_command(TARGET obs-ffmpeg-mux POST_BUILD
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${VOIDGLASS_TEMPORAL_CRYPTO_DLL}" "$<TARGET_FILE_DIR:obs-ffmpeg-mux>"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${VOIDGLASS_TEMPORAL_CRYPTO_DLL}" "${OBS_OUTPUT_DIR}/$<CONFIG>/${OBS_EXECUTABLE_DESTINATION}"
    VERBATIM)
  install(FILES "${VOIDGLASS_TEMPORAL_CRYPTO_DLL}" DESTINATION "${OBS_EXECUTABLE_DESTINATION}" COMPONENT Runtime)
endif()
