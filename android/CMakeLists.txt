# SPDX-License-Identifier: MIT

cmake_minimum_required(VERSION 3.22)

project(erofs_utils_android LANGUAGES C)

if(NOT ANDROID)
  message(FATAL_ERROR "This build is only supported with the Android NDK toolchain")
endif()

if(NOT CMAKE_ANDROID_ARCH_ABI STREQUAL "arm64-v8a")
  message(FATAL_ERROR "Only arm64-v8a is supported (got '${CMAKE_ANDROID_ARCH_ABI}')")
endif()

set(EROFS_ANDROID_API "${ANDROID_PLATFORM}")
string(REGEX REPLACE "^android-" "" EROFS_ANDROID_API "${EROFS_ANDROID_API}")
if(NOT EROFS_ANDROID_API MATCHES "^[0-9]+$" OR EROFS_ANDROID_API LESS 30)
  message(FATAL_ERROR "Android API 30 or newer is required (got '${ANDROID_PLATFORM}')")
endif()

get_filename_component(EROFS_SOURCE_DIR "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
set(LZ4_SOURCE_DIR "${CMAKE_CURRENT_LIST_DIR}/.deps/lz4"
    CACHE PATH "Path to the locked upstream LZ4 checkout")

foreach(lz4_file IN ITEMS lz4.c lz4.h lz4hc.c lz4hc.h)
  if(NOT EXISTS "${LZ4_SOURCE_DIR}/lib/${lz4_file}")
    message(FATAL_ERROR
      "Missing ${LZ4_SOURCE_DIR}/lib/${lz4_file}; run scripts/build-android.ps1")
  endif()
endforeach()

file(STRINGS "${EROFS_SOURCE_DIR}/VERSION" EROFS_VERSION_LINES LIMIT_COUNT 1)
list(GET EROFS_VERSION_LINES 0 EROFS_UTILS_VERSION)
configure_file(config.h.in "${CMAKE_CURRENT_BINARY_DIR}/generated/config.h" @ONLY)

add_library(lz4_vendor STATIC
  "${LZ4_SOURCE_DIR}/lib/lz4.c"
  "${LZ4_SOURCE_DIR}/lib/lz4hc.c"
)
target_include_directories(lz4_vendor PUBLIC "${LZ4_SOURCE_DIR}/lib")
set_target_properties(lz4_vendor PROPERTIES POSITION_INDEPENDENT_CODE ON)

set(EROFS_LIBRARY_SOURCES
  lib/base64.c
  lib/bitops.c
  lib/blobchunk.c
  lib/block_list.c
  lib/cache.c
  lib/compress.c
  lib/compress_hints.c
  lib/compressor.c
  lib/compressor_deflate.c
  lib/compressor_lz4.c
  lib/compressor_lz4hc.c
  lib/config.c
  lib/data.c
  lib/decompress.c
  lib/dedupe.c
  lib/dedupe_ext.c
  lib/dir.c
  lib/diskbuf.c
  lib/exclude.c
  lib/fragments.c
  lib/global.c
  lib/gzran.c
  lib/hashmap.c
  lib/importer.c
  lib/inode.c
  lib/io.c
  lib/kite_deflate.c
  lib/metabox.c
  lib/namei.c
  lib/rebuild.c
  lib/sha256.c
  lib/super.c
  lib/tar.c
  lib/tar_export.c
  lib/uuid.c
  lib/uuid_unparse.c
  lib/vmdk.c
  lib/xattr.c
  lib/xxhash.c
  lib/zmap.c
)
list(TRANSFORM EROFS_LIBRARY_SOURCES PREPEND "${EROFS_SOURCE_DIR}/")

add_library(erofs_core STATIC ${EROFS_LIBRARY_SOURCES})
target_include_directories(erofs_core
  PUBLIC "${EROFS_SOURCE_DIR}/include"
  PRIVATE
    "${EROFS_SOURCE_DIR}/lib"
    "${CMAKE_CURRENT_BINARY_DIR}/generated"
)
target_compile_definitions(erofs_core PRIVATE
  HAVE_CONFIG_H=1
  _FILE_OFFSET_BITS=64
)
target_compile_options(erofs_core PRIVATE
  -Wall
  -ffunction-sections
  -fdata-sections
)
target_link_libraries(erofs_core PUBLIC lz4_vendor)
set_target_properties(erofs_core PROPERTIES POSITION_INDEPENDENT_CODE ON)

function(add_erofs_static_executable target source output_name)
  add_executable(${target} "${EROFS_SOURCE_DIR}/${source}")
  target_include_directories(${target} PRIVATE
    "${EROFS_SOURCE_DIR}/include"
    "${EROFS_SOURCE_DIR}/lib"
    "${CMAKE_CURRENT_BINARY_DIR}/generated"
  )
  target_compile_definitions(${target} PRIVATE
    HAVE_CONFIG_H=1
    _FILE_OFFSET_BITS=64
  )
  target_compile_options(${target} PRIVATE
    -Wall
    -ffunction-sections
    -fdata-sections
  )
  target_link_libraries(${target} PRIVATE erofs_core)
  target_link_options(${target} PRIVATE
    -static-pie
    -Wl,--gc-sections
    -Wl,--build-id=sha1
  )
  set_target_properties(${target} PROPERTIES
    OUTPUT_NAME "${output_name}"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/bin"
  )
endfunction()

add_erofs_static_executable(erofs2tar erofs2tar/main.c erofs2tar)
add_erofs_static_executable(mkfs_erofs mkfs/main.c mkfs.erofs)
