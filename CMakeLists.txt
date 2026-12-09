cmake_minimum_required(VERSION 3.16)

project(obs-smooth-media VERSION 2.1.0)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

option(BUILD_PLUGIN "Build the OBS plugin module" ON)
# Windows: OBS loads a small FFmpeg-free loader (obs-smooth-media.dll), which
# picks the plugin build matching the FFmpeg of the running OBS
# (obs-smooth-media-ffmpegNN.dll, shipped in the data folder's bin/).
option(SMOOTH_MEDIA_LOADER "Build the Windows loader and name the plugin after its FFmpeg version" ${WIN32})
option(BUILD_TESTING "Build the standalone reliability tests" OFF)
option(ENABLE_SANITIZERS "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(ENABLE_THREAD_SANITIZER "Enable ThreadSanitizer" OFF)

include(CTest)

if(ENABLE_SANITIZERS AND ENABLE_THREAD_SANITIZER)
    message(FATAL_ERROR "Address/UB sanitizers cannot be combined with ThreadSanitizer")
endif()

if(BUILD_PLUGIN)
# Find OBS libraries
# For Windows: set OBS_DIR to the OBS Studio install or SDK path
# e.g. cmake -DOBS_DIR="C:/obs-studio" ..
if(WIN32)
    if(NOT OBS_DIR)
        set(OBS_DIR "C:/obs-studio" CACHE PATH "OBS Studio install directory")
    endif()

    # OBS headers — can be overridden via -DOBS_INCLUDE_DIR=...
    if(NOT OBS_INCLUDE_DIR)
        if(EXISTS "${OBS_DIR}/include")
            set(OBS_INCLUDE_DIR "${OBS_DIR}/include")
        elseif(EXISTS "${OBS_DIR}/libobs")
            set(OBS_INCLUDE_DIR "${OBS_DIR}")
        endif()
    endif()

    # OBS import library — can be overridden via -DOBS_LIB=...
    if(NOT OBS_LIB)
        find_library(OBS_LIB obs PATHS
            "${OBS_DIR}/lib" "${OBS_DIR}/bin/64bit"
            "${OBS_DIR}/build_x64/libobs/Release")
    endif()
else()
    # Linux/macOS: use pkg-config or find_package
    find_package(PkgConfig QUIET)
    if(PKG_CONFIG_FOUND)
        pkg_check_modules(OBS QUIET libobs)
    endif()
    if(NOT OBS_FOUND)
        if(NOT OBS_INCLUDE_DIR)
            find_path(OBS_INCLUDE_DIR obs-module.h
                PATHS /usr/include/obs /usr/local/include/obs
                      "${OBS_DIR}/include" "${OBS_DIR}/libobs")
        endif()
        if(NOT OBS_LIB)
            find_library(OBS_LIB obs PATHS /usr/lib /usr/local/lib "${OBS_DIR}/lib")
        endif()
    endif()
endif()

# OBS source archives contain obsconfig.h.in but not the generated
# obsconfig.h included by obs-config.h. Standalone plugin builds only need
# the install-path definitions below, so generate a private copy when an OBS
# build tree did not already provide one.
set(OBS_GENERATED_INCLUDE_DIR "")
if(NOT EXISTS "${OBS_INCLUDE_DIR}/obsconfig.h")
    set(OBS_GENERATED_INCLUDE_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated/obs")
    file(MAKE_DIRECTORY "${OBS_GENERATED_INCLUDE_DIR}")
    configure_file(
        cmake/obsconfig.h.in
        "${OBS_GENERATED_INCLUDE_DIR}/obsconfig.h"
        @ONLY
    )
endif()

# Find FFmpeg
find_package(PkgConfig QUIET)
if(PKG_CONFIG_FOUND)
    pkg_check_modules(AVFORMAT QUIET libavformat)
    pkg_check_modules(AVCODEC QUIET libavcodec)
    pkg_check_modules(AVUTIL QUIET libavutil)
    pkg_check_modules(SWRESAMPLE QUIET libswresample)
    pkg_check_modules(SWSCALE QUIET libswscale)
    pkg_check_modules(AVDEVICE QUIET libavdevice)
endif()

if(NOT AVFORMAT_FOUND)
    # Manual FFmpeg search for Windows
    if(NOT FFMPEG_DIR)
        set(FFMPEG_DIR "" CACHE PATH "FFmpeg directory (contains include/ and lib/)")
    endif()

    find_path(AVFORMAT_INCLUDE_DIRS libavformat/avformat.h
        PATHS "${FFMPEG_DIR}/include" "${OBS_DIR}/include")
    find_library(AVFORMAT_LINK avformat
        PATHS "${FFMPEG_DIR}/lib" "${FFMPEG_DIR}/bin" "${OBS_DIR}/bin/64bit")
    find_library(AVCODEC_LINK avcodec
        PATHS "${FFMPEG_DIR}/lib" "${FFMPEG_DIR}/bin" "${OBS_DIR}/bin/64bit")
    find_library(AVUTIL_LINK avutil
        PATHS "${FFMPEG_DIR}/lib" "${FFMPEG_DIR}/bin" "${OBS_DIR}/bin/64bit")
    find_library(SWRESAMPLE_LINK swresample
        PATHS "${FFMPEG_DIR}/lib" "${FFMPEG_DIR}/bin" "${OBS_DIR}/bin/64bit")
    find_library(SWSCALE_LINK swscale
        PATHS "${FFMPEG_DIR}/lib" "${FFMPEG_DIR}/bin" "${OBS_DIR}/bin/64bit")
    find_library(AVDEVICE_LINK avdevice
        PATHS "${FFMPEG_DIR}/lib" "${FFMPEG_DIR}/bin" "${OBS_DIR}/bin/64bit")

    set(AVFORMAT_LIBRARIES ${AVFORMAT_LINK})
    set(AVCODEC_LIBRARIES ${AVCODEC_LINK})
    set(AVUTIL_LIBRARIES ${AVUTIL_LINK})
    set(SWRESAMPLE_LIBRARIES ${SWRESAMPLE_LINK})
    set(SWSCALE_LIBRARIES ${SWSCALE_LINK})
    set(AVDEVICE_LIBRARIES ${AVDEVICE_LINK})
    set(AVFORMAT_INCLUDE_DIRS ${AVFORMAT_INCLUDE_DIRS})
endif()

# Plugin sources
set(PLUGIN_SOURCES
    src/plugin-main.c
    src/smooth-media-source.c
    src/sm-input.c
    src/sm-video.c
    src/sm-output.c
    src/sm-props.c
    src/sm-update.c
    src/audio-ring.c
    src/jitter-stats.c
    src/media-clock.c
    src/tempo.c
    src/timeline.c
    src/unit-track.c
    src/websocket-api.c
)

set(PLUGIN_HEADERS
    src/smooth-media-source.h
    src/sm-internal.h
    src/sm-props.h
    src/sm-update.h
    src/audio-ring.h
    src/jitter-stats.h
    src/media-clock.h
    src/tempo.h
    src/timeline.h
    src/unit-track.h
    src/websocket-api.h
    src/obs-websocket-api.h
)

add_library(${PROJECT_NAME} MODULE ${PLUGIN_SOURCES} ${PLUGIN_HEADERS})

target_include_directories(${PROJECT_NAME} PRIVATE
    src
    ${OBS_INCLUDE_DIR}
    ${OBS_INCLUDE_DIRS}
    ${OBS_GENERATED_INCLUDE_DIR}
    ${AVFORMAT_INCLUDE_DIRS}
)
target_compile_definitions(${PROJECT_NAME} PRIVATE
    SMOOTH_MEDIA_VERSION="${PROJECT_VERSION}")

if(WIN32 AND SMOOTH_MEDIA_LOADER)
    # The FFmpeg ABI the plugin is built against names the build.
    set(SMOOTH_MEDIA_FFMPEG_ABI "")
    foreach(_dir ${AVFORMAT_INCLUDE_DIRS})
        if(EXISTS "${_dir}/libavformat/version_major.h")
            file(STRINGS "${_dir}/libavformat/version_major.h" _lavf
                REGEX "^#define[ \t]+LIBAVFORMAT_VERSION_MAJOR[ \t]+[0-9]+")
            string(REGEX REPLACE ".*LIBAVFORMAT_VERSION_MAJOR[ \t]+([0-9]+).*" "\\1"
                SMOOTH_MEDIA_FFMPEG_ABI "${_lavf}")
            break()
        endif()
    endforeach()
    if(NOT SMOOTH_MEDIA_FFMPEG_ABI)
        message(FATAL_ERROR "Could not read LIBAVFORMAT_VERSION_MAJOR from the FFmpeg headers")
    endif()
    message(STATUS "Smooth Media: plugin build for FFmpeg ${SMOOTH_MEDIA_FFMPEG_ABI}")
    set_target_properties(${PROJECT_NAME} PROPERTIES
        OUTPUT_NAME "${PROJECT_NAME}-ffmpeg${SMOOTH_MEDIA_FFMPEG_ABI}")

    add_library(${PROJECT_NAME}-loader MODULE src/loader/smooth-media-loader.c)
    set_target_properties(${PROJECT_NAME}-loader PROPERTIES
        OUTPUT_NAME "${PROJECT_NAME}" PREFIX "")
    target_include_directories(${PROJECT_NAME}-loader PRIVATE
        ${OBS_INCLUDE_DIR}
        ${OBS_GENERATED_INCLUDE_DIR}
        ${W32_PTHREADS_INCLUDE_DIR})
    target_link_libraries(${PROJECT_NAME}-loader PRIVATE ${OBS_LIB} shell32)
    if(MSVC)
        target_compile_options(${PROJECT_NAME}-loader PRIVATE /std:c11 /W4)
    endif()
endif()

# On Windows, OBS uses w32-pthreads for pthread support
if(WIN32 AND W32_PTHREADS_INCLUDE_DIR)
    target_include_directories(${PROJECT_NAME} PRIVATE ${W32_PTHREADS_INCLUDE_DIR})
endif()

target_link_libraries(${PROJECT_NAME} PRIVATE
    ${OBS_LIB}
    ${OBS_LIBRARIES}
    ${AVFORMAT_LIBRARIES}
    ${AVCODEC_LIBRARIES}
    ${AVUTIL_LIBRARIES}
    ${SWRESAMPLE_LIBRARIES}
    ${SWSCALE_LIBRARIES}
    ${AVDEVICE_LIBRARIES}
)

if(UNIX AND NOT APPLE)
    target_link_libraries(${PROJECT_NAME} PRIVATE m)
endif()

if(MSVC)
    target_compile_options(${PROJECT_NAME} PRIVATE
        /std:c11
        /experimental:c11atomics
        /W4
    )
else()
    target_compile_options(${PROJECT_NAME} PRIVATE
        -Wall -Wextra -Wpedantic -Wshadow
    )
endif()

if(WIN32)
    if(W32_PTHREADS_LIB)
        target_link_libraries(${PROJECT_NAME} PRIVATE ${W32_PTHREADS_LIB})
    endif()
    target_link_libraries(${PROJECT_NAME} PRIVATE ws2_32 winhttp shell32)
    set_target_properties(${PROJECT_NAME} PROPERTIES PREFIX "")
endif()

# Install to OBS plugin directory
if(WIN32 AND SMOOTH_MEDIA_LOADER)
    # The layout the installer uses: OBS 33 and newer load the loader from
    # the plugin folder itself, OBS 30 to 32 from its bin\64bit.
    file(TO_CMAKE_PATH "$ENV{ProgramData}" _programdata)
    set(OBS_PLUGIN_ROOT "${_programdata}/obs-studio/plugins/${PROJECT_NAME}" CACHE PATH "Plugin folder")
    install(TARGETS ${PROJECT_NAME}-loader LIBRARY DESTINATION "${OBS_PLUGIN_ROOT}")
    install(TARGETS ${PROJECT_NAME}-loader LIBRARY DESTINATION "${OBS_PLUGIN_ROOT}/bin/64bit")
    install(TARGETS ${PROJECT_NAME} LIBRARY DESTINATION "${OBS_PLUGIN_ROOT}/data/bin")
    install(DIRECTORY data/ DESTINATION "${OBS_PLUGIN_ROOT}/data")
    install(FILES installer/windows/update.ps1 DESTINATION "${OBS_PLUGIN_ROOT}/data")
elseif(WIN32)
    set(OBS_PLUGIN_DIR "${OBS_DIR}/obs-plugins/64bit" CACHE PATH "OBS plugin install directory")
    set(OBS_DATA_DIR "${OBS_DIR}/data/obs-plugins/${PROJECT_NAME}" CACHE PATH "OBS plugin data directory")
else()
    set(OBS_PLUGIN_DIR "$ENV{HOME}/.config/obs-studio/plugins/${PROJECT_NAME}/bin/64bit" CACHE PATH "OBS plugin install directory")
    set(OBS_DATA_DIR "$ENV{HOME}/.config/obs-studio/plugins/${PROJECT_NAME}/data" CACHE PATH "OBS plugin data directory")
endif()

if(NOT (WIN32 AND SMOOTH_MEDIA_LOADER))
    install(TARGETS ${PROJECT_NAME} LIBRARY DESTINATION "${OBS_PLUGIN_DIR}")
    install(DIRECTORY data/ DESTINATION "${OBS_DATA_DIR}" OPTIONAL)
endif()
endif()

# the tests are kept out of the public repository
if(BUILD_TESTING AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/CMakeLists.txt")
    add_subdirectory(tests)
endif()
