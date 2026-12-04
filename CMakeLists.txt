cmake_minimum_required(VERSION 3.21)
project(SloppedClipper VERSION 0.1.0 LANGUAGES CXX)

if(NOT WIN32)
    message(FATAL_ERROR "Slopped Clipper is Windows-only (MSVC or MinGW-w64).")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# ---------------------------------------------------------------------------
# FFmpeg (shared, LGPL). Point FFMPEG_ROOT at an extracted dev package, or let
# CMake download BtbN's prebuilt one (includes NVENC/AMF/QSV encoders).
# ---------------------------------------------------------------------------
set(FFMPEG_ROOT "" CACHE PATH "Folder containing FFmpeg include/, lib/ and bin/")
set(FFMPEG_URL
    "https://github.com/BtbN/FFmpeg-Builds/releases/download/latest/ffmpeg-n8.1-latest-win64-lgpl-shared-8.1.zip"
    CACHE STRING "FFmpeg shared build downloaded when FFMPEG_ROOT is empty")

if(NOT FFMPEG_ROOT)
    set(_ff_dir "${CMAKE_BINARY_DIR}/_deps/ffmpeg")
    if(NOT EXISTS "${_ff_dir}/include/libavcodec/avcodec.h")
        set(_ff_zip "${CMAKE_BINARY_DIR}/_deps/ffmpeg.zip")
        message(STATUS "Downloading FFmpeg: ${FFMPEG_URL}")
        file(DOWNLOAD "${FFMPEG_URL}" "${_ff_zip}" STATUS _st)
        list(GET _st 0 _code)
        if(NOT _code EQUAL 0)
            message(FATAL_ERROR "FFmpeg download failed: ${_st}. Set FFMPEG_ROOT manually.")
        endif()
        set(_ff_tmp "${CMAKE_BINARY_DIR}/_deps/ffmpeg_extract")
        file(REMOVE_RECURSE "${_ff_tmp}")
        file(ARCHIVE_EXTRACT INPUT "${_ff_zip}" DESTINATION "${_ff_tmp}")
        file(GLOB _ff_inner LIST_DIRECTORIES true "${_ff_tmp}/*")
        list(GET _ff_inner 0 _ff_inner)
        file(REMOVE_RECURSE "${_ff_dir}")
        file(RENAME "${_ff_inner}" "${_ff_dir}")
        file(REMOVE_RECURSE "${_ff_tmp}")
        file(REMOVE "${_ff_zip}")
    endif()
    set(FFMPEG_ROOT "${_ff_dir}")
endif()

set(_ff_libs avcodec avformat avutil swresample)
set(FFMPEG_LIBRARIES "")
foreach(_l IN LISTS _ff_libs)
    find_library(FF_${_l}_LIB NAMES ${_l} PATHS "${FFMPEG_ROOT}/lib" NO_DEFAULT_PATH REQUIRED)
    list(APPEND FFMPEG_LIBRARIES "${FF_${_l}_LIB}")
endforeach()
file(GLOB FFMPEG_DLLS
    "${FFMPEG_ROOT}/bin/avcodec-*.dll"
    "${FFMPEG_ROOT}/bin/avformat-*.dll"
    "${FFMPEG_ROOT}/bin/avutil-*.dll"
    "${FFMPEG_ROOT}/bin/swresample-*.dll")

# ---------------------------------------------------------------------------
add_executable(SloppedClipper WIN32
    src/main.cpp
    src/common.cpp src/common.h
    src/config.cpp src/config.h
    src/packet_ring.cpp src/packet_ring.h
    src/video_pipeline.cpp src/video_pipeline.h
    src/audio_pipeline.cpp src/audio_pipeline.h
    src/clip_writer.cpp src/clip_writer.h
    src/recorder.cpp src/recorder.h
    src/notify.cpp src/notify.h
    src/settings_window.cpp src/settings_window.h
    res/app.rc
)

target_include_directories(SloppedClipper SYSTEM PRIVATE "${FFMPEG_ROOT}/include")
target_include_directories(SloppedClipper PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/res")
target_compile_definitions(SloppedClipper PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00 _CRT_SECURE_NO_WARNINGS)
target_link_libraries(SloppedClipper PRIVATE ${FFMPEG_LIBRARIES} d3d11 dxgi ole32 winmm shell32 user32 gdi32 comctl32 mmdevapi uuid)

if(MSVC)
    target_compile_options(SloppedClipper PRIVATE /W4 /utf-8 /permissive- /wd4100)
    target_link_options(SloppedClipper PRIVATE /MANIFEST:NO)  # manifest is embedded via res/app.rc
else()
    target_compile_options(SloppedClipper PRIVATE -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers)
    target_link_options(SloppedClipper PRIVATE -static -static-libgcc -static-libstdc++)
endif()

add_custom_command(TARGET SloppedClipper POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${FFMPEG_DLLS} $<TARGET_FILE_DIR:SloppedClipper>
    VERBATIM)

install(TARGETS SloppedClipper RUNTIME DESTINATION .)
install(FILES ${FFMPEG_DLLS} README.md DESTINATION .)
install(FILES "${FFMPEG_ROOT}/LICENSE.txt" DESTINATION . RENAME FFMPEG-LICENSE.txt OPTIONAL)
