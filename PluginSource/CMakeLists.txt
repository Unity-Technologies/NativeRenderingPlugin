cmake_minimum_required(VERSION 3.20)
project(Insta360StreamPluginTests LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(DEFINED ENV{FFMPEG_DIR} AND NOT "$ENV{FFMPEG_DIR}" STREQUAL "")
    set(FFMPEG_DIR "$ENV{FFMPEG_DIR}")
else()
    set(FFMPEG_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/ffmpeg")
endif()

if(NOT EXISTS "${FFMPEG_DIR}/include/libavcodec/avcodec.h")
    message(FATAL_ERROR "FFmpeg headers not found at ${FFMPEG_DIR}/include. Set FFMPEG_DIR or extract FFmpeg into PluginSource/third_party/ffmpeg.")
endif()

add_executable(Insta360DecoderTests
    tests/test_runner.cpp
    source/StreamDecoder.cpp
    source/PluginLog.cpp
)

target_include_directories(Insta360DecoderTests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/source"
    "${FFMPEG_DIR}/include"
)

set(CUDA_INCLUDE_DIR "$ENV{CUDA_INCLUDE_DIR}" CACHE PATH "Optional CUDA Driver API headers")
if(WIN32 AND CMAKE_SIZEOF_VOID_P EQUAL 8 AND CUDA_INCLUDE_DIR)
    target_include_directories(Insta360DecoderTests PRIVATE "${CUDA_INCLUDE_DIR}")
    target_compile_definitions(Insta360DecoderTests PRIVATE INSTA360_CUDA_D3D12)
endif()

target_link_directories(Insta360DecoderTests PRIVATE
    "${FFMPEG_DIR}/lib"
)

target_link_libraries(Insta360DecoderTests PRIVATE
    avcodec
    avutil
    swscale
    d3d12
    dxgi
)

if(MSVC)
    target_compile_options(Insta360DecoderTests PRIVATE /W3 /EHsc /utf-8)
    target_compile_definitions(Insta360DecoderTests PRIVATE WIN32 UNICODE _UNICODE)
endif()
