cmake_minimum_required(VERSION 3.13)

# ---------------------------------------------------------------------------
# Board name aliases — map underscore-free names to SDK-canonical names.
# This must run before pico_sdk_import.cmake reads PICO_BOARD.
#
#   picow   → pico_w
#   pico2w  → pico2_w
#   pico2pw → pimoroni_pico_plus2_w_rp2350   (Pimoroni Pico Plus 2 W)
#   pico2p  → pimoroni_pico_plus2_rp2350     (Pimoroni Pico Plus 2)
#
# Usage: cmake -B builds/picow -DPICO_BOARD=picow   (not "build" — that is a script)
# ---------------------------------------------------------------------------
if(PICO_BOARD STREQUAL "picow")
    set(PICO_BOARD "pico_w" CACHE STRING "" FORCE)
elseif(PICO_BOARD STREQUAL "pico2w")
    set(PICO_BOARD "pico2_w" CACHE STRING "" FORCE)
elseif(PICO_BOARD STREQUAL "pico2pw")
    set(PICO_BOARD "pimoroni_pico_plus2_w_rp2350" CACHE STRING "" FORCE)
elseif(PICO_BOARD STREQUAL "pico2p")
    set(PICO_BOARD "pimoroni_pico_plus2_rp2350" CACHE STRING "" FORCE)
endif()

# Pull in the Pico SDK before the project() call so the toolchain is set.
# Optimise for size by default (-Os).  The SDK would otherwise pick Release
# (-O3), which inlines and unrolls the kernel's pool loops: about 25% more
# flash for no benefit that matters here.  Must be set before the SDK import,
# which applies its own default.  Override with -DCMAKE_BUILD_TYPE=Release.
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE MinSizeRel CACHE STRING
        "Choose the type of build, options are: 'Debug', 'Release', 'MinSizeRel', 'RelWithDebInfo'.")
endif()

include(pico_sdk_import.cmake)

project(picoos C CXX ASM)
set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)

# Initialize the Pico SDK.
pico_sdk_init()

add_subdirectory(src)

# ---------------------------------------------------------------------------
# IDE file list
#
# An IDE such as Qt Creator shows only the files that belong to a target.
# "picoos_files" builds nothing and is not part of "all": it lists every file
# worth editing (headers, sources this variant does not compile, tests, tools,
# hardware tests, docs), so the whole tree is in the project view.
# Parent projects add only src/, so they never see it.
# ---------------------------------------------------------------------------
file(GLOB_RECURSE _ide_files CONFIGURE_DEPENDS
    src/*.c     src/*.h     src/*.S     src/*.ld
    tests/*.c   tests/*.h   tests/*.py  tests/CMakeLists.txt
    tools/*.py  hwtest/*.py hwtest/*.md docs/*.md  docs/*.py)
list(APPEND _ide_files
    ${CMAKE_SOURCE_DIR}/README.md
    ${CMAKE_SOURCE_DIR}/build
    ${CMAKE_SOURCE_DIR}/clean
    ${CMAKE_SOURCE_DIR}/pyproject.toml)

add_custom_target(picoos_files SOURCES ${_ide_files})
source_group(TREE ${CMAKE_SOURCE_DIR} FILES ${_ide_files})
