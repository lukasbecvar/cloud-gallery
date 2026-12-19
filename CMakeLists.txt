cmake_minimum_required(VERSION 3.22)
project(CloudGallery VERSION 1.9.10 LANGUAGES C CXX)
set(CG_VERSION "${PROJECT_VERSION}" CACHE STRING "Version shown in the app and in packages")
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

option(CG_BUILD_TESTS "Build unit tests" ON)

# static third-party libraries prebuilt in the compiler image (see Dockerfile)
if(ANDROID)
    set(CG_DEPS_DEFAULT /opt/deps/android)
elseif(WIN32)
    set(CG_DEPS_DEFAULT /opt/deps/windows)
else()
    set(CG_DEPS_DEFAULT /opt/deps/linux)
endif()
set(CG_DEPS ${CG_DEPS_DEFAULT} CACHE PATH "Prefix with static SDL3, libcurl, mbedTLS, FFmpeg and dav1d")
set(CG_SQLITE_DIR /opt/deps/src/sqlite CACHE PATH "SQLite amalgamation")
list(APPEND CMAKE_PREFIX_PATH ${CG_DEPS})
list(APPEND CMAKE_FIND_ROOT_PATH ${CG_DEPS})

# everything static: C++ runtime included (glibc stays dynamic on Linux, as it must)
if(WIN32)
    add_link_options(-static)
elseif(NOT ANDROID)
    add_link_options(-static-libstdc++ -static-libgcc)
endif()

# explicit paths: cross toolchains (Android NDK) would otherwise re-root these searches
set(SDL3_DIR ${CG_DEPS}/lib/cmake/SDL3 CACHE PATH "SDL3 CMake package")
find_package(SDL3 CONFIG REQUIRED COMPONENTS SDL3-static)

# libcurl (HTTP + mbedTLS)
find_library(CG_CURL_LIB NAMES curl libcurl PATHS ${CG_DEPS}/lib NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH REQUIRED)
find_library(CG_MBEDTLS_LIB NAMES mbedtls PATHS ${CG_DEPS}/lib NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH REQUIRED)
find_library(CG_MBEDX509_LIB NAMES mbedx509 PATHS ${CG_DEPS}/lib NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH REQUIRED)
find_library(CG_MBEDCRYPTO_LIB NAMES mbedcrypto PATHS ${CG_DEPS}/lib NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH REQUIRED)
add_library(cg_net_deps INTERFACE)
target_include_directories(cg_net_deps INTERFACE ${CG_DEPS}/include)
target_compile_definitions(cg_net_deps INTERFACE CURL_STATICLIB)
target_link_libraries(cg_net_deps INTERFACE ${CG_CURL_LIB} ${CG_MBEDTLS_LIB} ${CG_MBEDX509_LIB} ${CG_MBEDCRYPTO_LIB})
if(WIN32)
    target_link_libraries(cg_net_deps INTERFACE ws2_32 crypt32 bcrypt iphlpapi secur32)
elseif(NOT ANDROID)
    find_package(Threads REQUIRED)
    target_link_libraries(cg_net_deps INTERFACE Threads::Threads)
endif()

# FFmpeg + dav1d (the in-app video player). Static libraries from the compiler image
find_path(CG_FFMPEG_INCLUDE_DIR libavcodec/avcodec.h PATHS ${CG_DEPS}/include NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH REQUIRED)
foreach(lib avformat avcodec avutil swscale swresample)
    string(TOUPPER ${lib} CG_UPPER)
    find_library(CG_${CG_UPPER}_LIB NAMES ${lib} PATHS ${CG_DEPS}/lib NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH REQUIRED)
endforeach()
find_library(CG_DAV1D_LIB NAMES dav1d PATHS ${CG_DEPS}/lib NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH REQUIRED)
add_library(cg_media_deps INTERFACE)
target_include_directories(cg_media_deps INTERFACE ${CG_FFMPEG_INCLUDE_DIR})

# a group resolves the circular references between the static FFmpeg libraries
target_link_libraries(cg_media_deps INTERFACE
    -Wl,--start-group ${CG_AVFORMAT_LIB} ${CG_AVCODEC_LIB} ${CG_SWSCALE_LIB} ${CG_SWRESAMPLE_LIB} ${CG_AVUTIL_LIB} ${CG_DAV1D_LIB} -Wl,--end-group)
if(WIN32)
    target_link_libraries(cg_media_deps INTERFACE -pthread bcrypt ws2_32 secur32 ole32 user32 shell32)
elseif(ANDROID)
    target_link_libraries(cg_media_deps INTERFACE m dl)
else()
    find_package(Threads REQUIRED)
    target_link_libraries(cg_media_deps INTERFACE m dl Threads::Threads atomic)
endif()

# SQLite amalgamation
add_library(cg_sqlite STATIC ${CG_SQLITE_DIR}/sqlite3.c)
target_include_directories(cg_sqlite PUBLIC ${CG_SQLITE_DIR})
target_compile_definitions(cg_sqlite PRIVATE SQLITE_THREADSAFE=1 SQLITE_OMIT_LOAD_EXTENSION SQLITE_DQS=0 SQLITE_DEFAULT_FOREIGN_KEYS=1)
set_target_properties(cg_sqlite PROPERTIES POSITION_INDEPENDENT_CODE ON)
if(NOT WIN32 AND NOT ANDROID)
    target_link_libraries(cg_sqlite PRIVATE ${CMAKE_DL_LIBS})
endif()

add_subdirectory(third_party/gumbo)

# assets compiled into the binary
include(cmake/EmbedAssets.cmake)
file(GLOB_RECURSE CG_ASSET_FILES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/assets/*)
list(FILTER CG_ASSET_FILES EXCLUDE REGEX "\\.(txt|md)$")
cg_embed_assets(${CMAKE_CURRENT_BINARY_DIR}/assets.cpp ${CMAKE_CURRENT_SOURCE_DIR}/assets ${CG_ASSET_FILES})

# core: everything except the UI (also used by the tests)
add_library(cg_core STATIC
    src/core/Util.cpp src/core/Log.cpp src/core/Tasks.cpp
    src/net/Http.cpp src/net/Html.cpp
    src/hosts/Providers.cpp
    src/db/Database.cpp src/db/Exchange.cpp
    src/media/Image.cpp src/media/Video.cpp src/media/StbImpl.cpp
    src/sync/UploadQueue.cpp src/sync/VideoParts.cpp src/sync/RemoteVideo.cpp src/sync/ImageLoader.cpp
    src/sync/SyncService.cpp
    src/app/Settings.cpp
    ${CMAKE_CURRENT_BINARY_DIR}/assets.cpp)
target_include_directories(cg_core PUBLIC src third_party/stb third_party)
set_source_files_properties(src/media/StbImpl.cpp PROPERTIES COMPILE_OPTIONS -w)
target_link_libraries(cg_core PUBLIC SDL3::SDL3-static cg_net_deps cg_media_deps cg_sqlite PRIVATE gumbo)
target_compile_definitions(cg_core PUBLIC CG_VERSION="${CG_VERSION}")
set_target_properties(cg_core PROPERTIES POSITION_INDEPENDENT_CODE ON)
if(NOT MSVC)
    target_compile_options(cg_core PRIVATE -Wall -Wextra -Wno-missing-field-initializers)
endif()

# the app (on Android: libmain.so loaded by SDLActivity)
set(CG_APP_SOURCES
    src/ui/Gfx.cpp src/ui/Font.cpp src/ui/Ui.cpp
    src/app/App.cpp src/app/Views.cpp src/app/Viewer.cpp src/app/Dialogs.cpp src/app/main.cpp)
if(ANDROID)
    add_library(main SHARED ${CG_APP_SOURCES})
    set(CG_APP main)
    # SDL is linked statically into libmain.so: keep its JNI entry points (nothing references them from C, the Java side calls them), and use 16 KB pages (required by Android 15+)
    find_library(CG_SDL_STATIC NAMES SDL3 PATHS ${CG_DEPS}/lib NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH REQUIRED)
    # FFmpeg's aarch64 assembly uses adrp+add for its globals; bind those references inside this shared library instead of requiring preemptible symbols.
    target_link_options(main PRIVATE -Wl,--whole-archive ${CG_SDL_STATIC} -Wl,--no-whole-archive -Wl,-z,max-page-size=16384 -Wl,-Bsymbolic)
else()
    add_executable(cloud-gallery ${CG_APP_SOURCES})
    set(CG_APP cloud-gallery)
    if(WIN32)
        set_target_properties(cloud-gallery PROPERTIES WIN32_EXECUTABLE ON)
        if(CG_WIN_RC)
            target_sources(cloud-gallery PRIVATE ${CG_WIN_RC}) # icon, generated by build.sh
        endif()
    endif()
endif()
target_include_directories(${CG_APP} SYSTEM PRIVATE third_party/nanosvg)
target_link_libraries(${CG_APP} PRIVATE cg_core)
if(NOT MSVC)
    target_compile_options(${CG_APP} PRIVATE -Wall -Wextra -Wno-missing-field-initializers)
endif()

# build helper for icons (host only)
if(NOT ANDROID AND NOT CMAKE_CROSSCOMPILING)
    add_executable(cg-icongen tools/icongen.cpp)
    target_include_directories(cg-icongen PRIVATE third_party/nanosvg third_party/stb)
    target_compile_options(cg-icongen PRIVATE -w)
endif()

if(CG_BUILD_TESTS AND NOT ANDROID AND NOT CMAKE_CROSSCOMPILING)
    enable_testing()
    add_executable(cg_tests tests/test_main.cpp tests/test_hosts.cpp tests/test_core.cpp tests/test_video.cpp)
    target_include_directories(cg_tests PRIVATE third_party/doctest)
    target_compile_definitions(cg_tests PRIVATE CG_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures")
    target_link_libraries(cg_tests PRIVATE cg_core)
    add_test(NAME unit COMMAND cg_tests)
endif()
