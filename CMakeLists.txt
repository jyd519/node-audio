cmake_minimum_required(VERSION 3.28)

project(audio)

set(ENABLE_SAMPLE_PROGRAMS OFF CACHE BOOL "")

message(STATUS ">>>CMAKE_SYSTEM_PROCESSOR=${CMAKE_SYSTEM_PROCESSOR}")

if (CMAKE_SYSTEM_PROCESSOR STREQUAL "loong64")
  message(STATUS ">>>>Disable webm info and ts support for loongarch64")
  set(ENABLE_WEBMINFO OFF CACHE BOOL "")
  set(ENABLE_WEBMTS OFF CACHE BOOL "")
endif()

message(STATUS ">>>CMAKE_JS_LIB=${CMAKE_JS_LIB}  CMAKE_JS_SRC=${CMAKE_JS_SRC} CMAKE_JS_INC=${CMAKE_JS_INC}")

set(CMAKE_CXX_VISIBILITY_PRESET hidden)
set(CMAKE_VISIBILITY_INLINES_HIDDEN 1)
set(CMAKE_EXPORT_COMPILE_COMMANDS 1)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_BUILD_WITH_INSTALL_RPATH ON)
set(CMAKE_OSX_DEPLOYMENT_TARGET "10.13.0" CACHE STRING "Minimum OS X deployment version")
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

set(ENABLE_SAMPLE_PROGRAMS OFF CACHE BOOL "")

if(APPLE)
  set(CMAKE_INSTALL_RPATH "@executable_path")
else()
  set(CMAKE_INSTALL_RPATH "$ORIGIN:$ORIGIN/..")
endif()

option(BUILD_WEBM_DLL "build webm shared library" ON)
option(ENABLE_FFMPEG "build with ffmpeg library" ON)
option(ENABLE_FFMPEG_FULL "build with ffprobe/ffmpeg" ON)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

if(WIN32)
  add_compile_options(/utf-8)
  add_compile_definitions(UNICODE _UNICODE)
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()
if (LINUX)
  add_compile_definitions(__USE_LARGEFILE64 __USE_FILE_OFFSET64 _FILE_OFFSET_BITS=64 _GNU_SOURCE)
endif()
if(ENABLE_FFMPEG)
  find_package(ffmpeg REQUIRED)
endif(ENABLE_FFMPEG)

find_package(OpenSSL REQUIRED)

if(ENABLE_FFMPEG)
  include_directories(${FFMPEG_INCLUDE_DIRS})
  link_directories(${FFMPEG_LIBRARY_DIRS})
  link_libraries(${FFMPEG_LIBRARIES})
endif(ENABLE_FFMPEG)

# Include N-API wrappers
execute_process(
  COMMAND node -p "require('node-addon-api').include"
  WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
  OUTPUT_VARIABLE NODE_ADDON_API_DIR)
string(REPLACE "\n" "" NODE_ADDON_API_DIR ${NODE_ADDON_API_DIR})
string(REPLACE "\"" "" NODE_ADDON_API_DIR ${NODE_ADDON_API_DIR})

set (SOURCE_FILES
  src/audio-napi.cc
  src/napi_help.cc
)

if (ENABLE_FFMPEG)
  list( APPEND SOURCE_FILES src/webm_muxer_ffmpeg.cc)
else()
  file(GLOB WEBVTT_FILES "src/webvtt/*.cc")
  list(APPEND SOURCE_FILES ${WEBVTT_FILES} "src/webm_muxer.cc" "src/sample_muxer_metadata.cc")
endif()

add_subdirectory(src/encrypt)

set(FFMPEG_SRC
    src/ffmpeg.c
    src/ffmpeg_dec.c
    src/ffmpeg_demux.c
    src/ffmpeg_enc.c
    src/ffmpeg_filter.c
    src/ffmpeg_hw.c
    src/ffmpeg_mux.c
    src/ffmpeg_mux_init.c
    src/ffmpeg_opt.c
    src/objpool.c
    src/sync_queue.c
    src/thread_queue.c
    src/cmdutils.c
    src/opt_common.c)

set(FFPROBE_SRC src/ffprobe.c src/cmdutils.c src/opt_common.c)

if(ENABLE_FFMPEG)
  list(APPEND SOURCE_FILES ${FFPROBE_SRC} ${FFMPEG_SRC})
  list(
    APPEND
    SOURCE_FILES
    src/fixwebm.cc
    src/av_api.cc
    src/screen_capturer.cc
    src/recorder_api.cc
    src/duration.cc
    src/combine.cc
    src/buffer_io.c
    src/get_volume.cc
    src/check_av.cc
    src/metatags.cc
    src/encrypt/joye_writer.c
    src/encrypt/joye_reader.c
  )
endif(ENABLE_FFMPEG)

if(MSVC)
  add_definitions(/wd4706 /wd4819 /wd4701 /wd4703)
endif(MSVC)

if(ENABLE_FFMPEG)
  add_executable(ffprobe ${FFPROBE_SRC})
  target_include_directories(ffprobe PRIVATE src src/compat src/encrypt)
  if (LINUX)
    target_link_libraries(ffprobe PRIVATE m)
  endif()
  # add_executable(ffmpeg ${FFMPEG_SRC}) target_include_directories(ffmpeg
  # PRIVATE src src/compat)
  if(MSVC)
    # target_compile_options(ffmpeg PRIVATE /experimental:c11atomics /std:c11)
    target_compile_options(ffprobe PRIVATE /experimental:c11atomics /std:c11)
    target_compile_options(ffprobe PRIVATE /wd4100 /wd4389 /wd4244)
    # target_compile_options(ffmpeg PRIVATE /wd4100 /wd4389 /wd4244)
  endif(MSVC)

  add_subdirectory(src/avcpp)
  # add_subdirectory(sample)
endif(ENABLE_FFMPEG)

if(BUILD_WEBM_DLL AND NOT ENABLE_FFMPEG)
  add_subdirectory(libwebm)
endif()

add_library(${PROJECT_NAME} SHARED ${SOURCE_FILES} ${CMAKE_JS_SRC})
target_compile_definitions(${PROJECT_NAME} PRIVATE BUILD_DLL
                                                   NAPI_DISABLE_CPP_EXCEPTIONS
                                                   NAPI_VERSION=8
                                                 )

target_include_directories(${PROJECT_NAME} PRIVATE src ${OPENSSL_CRYPTO_INCLUDE_DIR})
if (ENABLE_FFMPEG)
  target_link_libraries(${PROJECT_NAME} PRIVATE OpenSSL::Crypto ${CMAKE_JS_LIB})
  if (APPLE)
    set(FFMEPG_COMPONENTS ffmpeg::avutil ffmpeg::swscale ffmpeg::swresample
        ffmpeg::postproc ffmpeg::avcodec ffmpeg::avformat ffmpeg::avfilter ffmpeg::avdevice)
    target_link_libraries(${PROJECT_NAME} PRIVATE ${FFMEPG_COMPONENTS}) 
    target_link_libraries(ffprobe PRIVATE ${FFMEPG_COMPONENTS}) 
  endif()
else()
  target_include_directories(${PROJECT_NAME} PRIVATE libwebm src)
  target_link_libraries(${PROJECT_NAME} PRIVATE ${CMAKE_JS_LIB} webm)
endif(ENABLE_FFMPEG)

target_include_directories(${PROJECT_NAME} PRIVATE ${CMAKE_JS_INC})

if (LINUX)
  set_target_properties(${PROJECT_NAME} PROPERTIES
      CXX_VISIBILITY_PRESET hidden
      VISIBILITY_INLINES_HIDDEN YES
  )

  target_link_options(${PROJECT_NAME} PRIVATE
      "LINKER:--version-script=${CMAKE_CURRENT_SOURCE_DIR}/openssl-hide.map"
  )
endif(LINUX)

if(WIN32)
  target_compile_options(${PROJECT_NAME} PRIVATE /experimental:c11atomics
                                                 /std:c11 /Gy)
 target_link_options(${PROJECT_NAME} PRIVATE /OPT:REF /OPT:ICF)
  target_link_libraries(${PROJECT_NAME} PRIVATE delayimp.lib)
endif()
if(ENABLE_FFMPEG)
  target_compile_definitions(${PROJECT_NAME} PRIVATE ENABLE_FFMPEG)
  target_include_directories(${PROJECT_NAME} PRIVATE ./src/compat)
  target_link_libraries(${PROJECT_NAME} PRIVATE avcpp)
endif()
target_include_directories(${PROJECT_NAME} PRIVATE ${NODE_ADDON_API_DIR})

if(ENABLE_FFMPEG)
  set_target_properties(${PROJECT_NAME} PROPERTIES PREFIX "" SUFFIX ".node")
else()
  set_target_properties(${PROJECT_NAME} PROPERTIES PREFIX "" SUFFIX
                                                             "-noffmpeg.node")
endif()

if(BUILD_WEBM_DLL)
  set(WEBMDLL "webmdll")
  if (ENABLE_FFMPEG)
    add_library(${WEBMDLL} SHARED "src/webm_muxer_ffmpeg.cc" "src/fixwebm.cc")
    target_compile_definitions(${WEBMDLL} PRIVATE NO_ENCRYPTION=1)
    target_link_libraries(${WEBMDLL} PRIVATE avcpp)
  else()
    add_library(${WEBMDLL} SHARED
        "src/webm_muxer.cc" "src/webvtt/vttreader.cc" "src/webvtt/webvttparser.cc"
        "src/sample_muxer_metadata.cc")
    target_include_directories(${WEBMDLL} PRIVATE libwebm src)
    target_link_libraries(${WEBMDLL} PRIVATE webm)
  endif()

  if(ENABLE_FFMPEG)
    set_target_properties(${WEBMDLL} PROPERTIES OUTPUT_NAME  "webm")
  else()
    set_target_properties(${WEBMDLL} PROPERTIES OUTPUT_NAME  "webm-noffmpeg")
  endif()
endif()

if(MSVC
   AND CMAKE_JS_NODELIB_DEF
   AND CMAKE_JS_NODELIB_TARGET)
  # Generate node.lib
  execute_process(
    COMMAND ${CMAKE_AR} /def:${CMAKE_JS_NODELIB_DEF}
            /out:${CMAKE_JS_NODELIB_TARGET} ${CMAKE_STATIC_LINKER_FLAGS})
endif()

# Turn on exporting compile commands json
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(EXISTS "${CMAKE_CURRENT_BINARY_DIR}/compile_commands.json")
  execute_process(
    COMMAND
      ${CMAKE_COMMAND} -E copy_if_different
      ${CMAKE_CURRENT_BINARY_DIR}/compile_commands.json
      ${CMAKE_CURRENT_SOURCE_DIR}/compile_commands.json)
endif()

get_filename_component(BUILD_NAME "${CMAKE_CURRENT_BINARY_DIR}" NAME)
set(BIN_DIR "${CMAKE_SOURCE_DIR}/bin/${BUILD_NAME}")

add_custom_command(
  TARGET audio
  POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E make_directory ${BIN_DIR}
  COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:audio> ${BIN_DIR}/
  COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:${WEBMDLL}> ${BIN_DIR}/)


get_filename_component(BUILD_NAME "${CMAKE_CURRENT_BINARY_DIR}" NAME)
set(BIN_DIR "${CMAKE_SOURCE_DIR}/bin/${BUILD_NAME}")
add_custom_command(
  TARGET ${PROJECT_NAME}
  POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E make_directory ${BIN_DIR}
  COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:${PROJECT_NAME}> ${BIN_DIR}/)

if(ENABLE_FFMPEG)

  if(APPLE)
  else()
    if(WIN32)
      file(GLOB FFMPEG_BIN_FILES "$ENV{FFMPEG_ROOT}/bin/*.exe"
           "$ENV{FFMPEG_ROOT}/bin/*.dll")
    elseif(APPLE)
      file(GLOB FFMPEG_BIN_FILES "$ENV{FFMPEG_ROOT}/lib/*")
    else()
      file(GLOB FFMPEG_BIN_FILES "$ENV{FFMPEG_ROOT}/lib/lib*.so*")
    endif()

    message(INFO ">>> COPY FFmpeg shared files: ${FFMPEG_BIN_FILES}")

    add_custom_command(
      TARGET ${PROJECT_NAME}
      POST_BUILD
      COMMAND
        ${CMAKE_COMMAND} -E copy_if_different ${FFMPEG_BIN_FILES} $<TARGET_FILE_DIR:${PROJECT_NAME}>
      COMMAND
        ${CMAKE_COMMAND} -E copy_if_different ${FFMPEG_BIN_FILES} ${BIN_DIR})
  endif()
endif()
