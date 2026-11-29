cmake_minimum_required(VERSION 3.16)
project(obs-airplay-receiver VERSION 2.3.0 LANGUAGES C RC)

# --- Paths ---
set(DEPS_DIR "${CMAKE_SOURCE_DIR}/deps")

# UxPlay built libs
set(UXPLAY_BUILD_DIR "${DEPS_DIR}/uxplay-build/build")
set(UXPLAY_LIB_DIR "${DEPS_DIR}/UxPlay/lib")

# OBS headers. Build against the oldest supported release so OBS 32+'s module
# version gate also accepts this binary. Newer hosts remain API compatible.
set(OBS_SDK_VERSION "30.0.0" CACHE STRING "Oldest supported OBS SDK")
set(OBS_SRC_DIR "${DEPS_DIR}/obs-sdk/obs-studio-${OBS_SDK_VERSION}"
    CACHE PATH "OBS Studio source/SDK root")

# Private FFmpeg 7 runtime. These DLLs ship beside the plugin, so an OBS
# upgrade from FFmpeg 7 to 8 does not make the module unloadable.
set(FFMPEG_ROOT "${DEPS_DIR}/ffmpeg7-runtime"
    CACHE PATH "FFmpeg 7 shared development package root")
set(FFMPEG_INCLUDE_DIR "${FFMPEG_ROOT}/include")
set(FFMPEG_LIB_DIR "${FFMPEG_ROOT}/lib")
set(FFMPEG_RUNTIME_DIR "${FFMPEG_ROOT}/bin")

# OpenSSL
if(NOT DEFINED OPENSSL_DIR OR OPENSSL_DIR STREQUAL "")
    if(DEFINED ENV{OPENSSL_ROOT_DIR})
        set(OPENSSL_DIR "$ENV{OPENSSL_ROOT_DIR}")
    elseif(EXISTS "C:/Program Files/OpenSSL-Win64")
        set(OPENSSL_DIR "C:/Program Files/OpenSSL-Win64")
    elseif(EXISTS "C:/Program Files/OpenSSL")
        set(OPENSSL_DIR "C:/Program Files/OpenSSL")
    else()
        set(OPENSSL_DIR "C:/Users/kitti/scoop/apps/openssl/current")
    endif()
endif()
set(OPENSSL_DIR "${OPENSSL_DIR}" CACHE PATH "OpenSSL installation root")

# Find OpenSSL libcrypto
find_library(OPENSSL_CRYPTO_LIB NAMES libcrypto crypto libcrypto-3-x64
    PATHS
        "${OPENSSL_DIR}/lib"
        "${OPENSSL_DIR}/lib/VC"
        "${OPENSSL_DIR}/lib/VC/x64"
        "${OPENSSL_DIR}/lib/VC/x64/MD"
        "${OPENSSL_DIR}/lib/VC/x64/MT"
        "${OPENSSL_DIR}/lib/VC/x86_64"
    NO_DEFAULT_PATH)
if(NOT OPENSSL_CRYPTO_LIB)
    find_library(OPENSSL_CRYPTO_LIB NAMES libcrypto crypto)
endif()
message(STATUS "OpenSSL crypto lib: ${OPENSSL_CRYPTO_LIB}")

foreach(REQUIRED_DIR
        "${OBS_SRC_DIR}/libobs"
        "${OBS_SRC_DIR}/deps/w32-pthreads"
        "${FFMPEG_INCLUDE_DIR}"
        "${FFMPEG_LIB_DIR}")
    if(NOT IS_DIRECTORY "${REQUIRED_DIR}")
        message(FATAL_ERROR "Required dependency directory not found: ${REQUIRED_DIR}")
    endif()
endforeach()

if(NOT OPENSSL_CRYPTO_LIB)
    message(FATAL_ERROR "OpenSSL libcrypto import library was not found")
endif()

# libplist
set(LIBPLIST_DIR "${DEPS_DIR}/libplist-2.7.0")

# --- Plugin shared library ---
# ProductName/ProductVersion metadata, required by SignPath file metadata restrictions
configure_file(src/version.rc.in "${CMAKE_BINARY_DIR}/version.rc" @ONLY)

add_library(obs-airplay-receiver MODULE
    src/plugin-main.c
    src/airplay-source.c
    src/video-decoder.c
    src/audio-decoder.c
    ${CMAKE_BINARY_DIR}/version.rc
)

# --- Include directories ---
target_include_directories(obs-airplay-receiver PRIVATE
    ${CMAKE_SOURCE_DIR}/src
    # OBS headers
    ${OBS_SRC_DIR}/libobs
    ${OBS_SRC_DIR}/deps/w32-pthreads
    # UxPlay headers (raop.h, dnssd.h, stream.h, logger.h)
    ${UXPLAY_LIB_DIR}
    ${UXPLAY_LIB_DIR}/playfair
    ${UXPLAY_LIB_DIR}/llhttp
    # libplist headers
    ${LIBPLIST_DIR}/include
    # FFmpeg headers
    ${FFMPEG_INCLUDE_DIR}
    # OpenSSL headers
    ${OPENSSL_DIR}/include
)

# --- Link libraries ---
# UxPlay static libs
target_link_libraries(obs-airplay-receiver PRIVATE
    ${UXPLAY_BUILD_DIR}/airplay.lib
    ${UXPLAY_BUILD_DIR}/playfair.lib
    ${UXPLAY_BUILD_DIR}/llhttp.lib
)

# libplist
target_link_libraries(obs-airplay-receiver PRIVATE
    ${LIBPLIST_DIR}/build/plist.lib
)

# OBS
target_link_libraries(obs-airplay-receiver PRIVATE ${DEPS_DIR}/obs.lib)

# OpenSSL
target_link_libraries(obs-airplay-receiver PRIVATE
    ${OPENSSL_CRYPTO_LIB}
)

# FFmpeg
target_link_directories(obs-airplay-receiver PRIVATE ${FFMPEG_LIB_DIR})
target_link_libraries(obs-airplay-receiver PRIVATE
    avcodec avutil swscale swresample
)

# Windows (dnssd.dll is loaded dynamically by UxPlay's dnssd.c at runtime)
target_link_libraries(obs-airplay-receiver PRIVATE
    ws2_32 iphlpapi
    ${DEPS_DIR}/w32-pthreads.lib
)

target_compile_definitions(obs-airplay-receiver PRIVATE
    WIN32
    _CRT_SECURE_NO_WARNINGS
    WIN32_LEAN_AND_MEAN
    LIBPLIST_STATIC
    PLUGIN_VERSION="${PROJECT_VERSION}"
)

set_target_properties(obs-airplay-receiver PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    PREFIX ""
)

# Install
set(OBS_PLUGIN_DEST "$ENV{PROGRAMDATA}/obs-studio/plugins/obs-airplay-receiver/bin/64bit")
install(TARGETS obs-airplay-receiver DESTINATION ${OBS_PLUGIN_DEST})

set(FFMPEG_RUNTIME_FILES
    "${FFMPEG_RUNTIME_DIR}/avcodec-61.dll"
    "${FFMPEG_RUNTIME_DIR}/avutil-59.dll"
    "${FFMPEG_RUNTIME_DIR}/swscale-8.dll"
    "${FFMPEG_RUNTIME_DIR}/swresample-5.dll"
)
foreach(RUNTIME_FILE IN LISTS FFMPEG_RUNTIME_FILES)
    if(NOT EXISTS "${RUNTIME_FILE}")
        message(FATAL_ERROR "Required FFmpeg runtime not found: ${RUNTIME_FILE}")
    endif()
endforeach()
install(FILES ${FFMPEG_RUNTIME_FILES} DESTINATION ${OBS_PLUGIN_DEST})
