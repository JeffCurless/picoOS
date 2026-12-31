# ---------------------------------------------------------------------------
# Version
# ---------------------------------------------------------------------------
set(PICOOS_VERSION_MAJOR 0)
set(PICOOS_VERSION_MINOR 10)
set(PICOOS_VERSION_EDIT 0)

message(STATUS "picoOS version        : ${PICOOS_VERSION_MAJOR}.${PICOOS_VERSION_MINOR}.${PICOOS_VERSION_EDIT}")

# ---------------------------------------------------------------------------
# Lock deadlock detection (debug builds only)
#
# Enable with:
#   cmake -B build -DPICOOS_LOCK_DEBUG=ON
# Override the timeout (ms) with:
#   cmake -B build -DPICOOS_LOCK_DEBUG=ON -DPICOOS_LOCK_TIMEOUT_MS=5000
#
# When ON, every blocking lock primitive times out after PICOOS_LOCK_TIMEOUT_MS
# and prints diagnostics (waiting TID/file/line + holder TID/file/line) before
# halting.  Has zero overhead when OFF.
# ---------------------------------------------------------------------------
option(PICOOS_LOCK_DEBUG "Enable lock deadlock detection (adds ~1 KB, for debug only)" OFF)
if (PICOOS_LOCK_DEBUG)
    set(PICOOS_LOCK_TIMEOUT_MS "5000" CACHE STRING "Deadlock timeout in ms")
    message(STATUS "picoOS lock debug     : ON  (timeout ${PICOOS_LOCK_TIMEOUT_MS} ms)")
endif()

# ---------------------------------------------------------------------------
# Scan-race fault injection (TEST ONLY — pico_w / pico2_w)
#
# When ON, the WiFi/BT scan callbacks go back to publishing a result slot
# before filling it, poison the slot, and busy-wait in between.  Lock-free
# readers ("run scantest raw") should then report errors, while the copy-out
# API ("run scantest") should still pass.  Never ship firmware built with it.
#   cmake -B builds/picow_INJ -DPICO_BOARD=picow -DPICOOS_SCAN_RACE_INJECT=ON
# Output names get an "_INJ" suffix so they cannot be mistaken for releases.
# ---------------------------------------------------------------------------
option(PICOOS_SCAN_RACE_INJECT "Test only: re-open the scan-buffer race for scantest" OFF)
if (PICOOS_SCAN_RACE_INJECT)
    message(STATUS "picoOS scan race inj. : ON  (TEST BUILD ONLY)")
endif()

# ---------------------------------------------------------------------------
# Display Pack feature flags  (all four share the same physical hardware)
#
# Default: all ON.  Override on the cmake command line, e.g.:
#   cmake -B build -DPICOOS_DISPLAY_ENABLE=OFF   # disable the whole pack
#   cmake -B build -DPICOOS_LED_SHELL=OFF        # keep driver, drop shell cmd
#
# Dependency rules (enforced below after the option() declarations):
#   Pull-up  — turning any sub-feature ON automatically enables
#              PICOOS_DISPLAY_ENABLE (the hardware adapter must be present).
#   Push-down — setting PICOOS_DISPLAY_ENABLE=OFF disables all sub-features
#              (PICOOS_DISPLAY_SHELL, PICOOS_LED_ENABLE, PICOOS_LED_SHELL).
#   LED shell requires LED driver: PICOOS_LED_SHELL=ON forces PICOOS_LED_ENABLE=ON.
# ---------------------------------------------------------------------------
option(PICOOS_DISPLAY_ENABLE "Include Pimoroni Pico Display Pack driver"         ON)
option(PICOOS_DISPLAY_PACK2  "Use Display Pack 2 (320x240) instead of Display Pack (240x135)" OFF)
option(PICOOS_DISPLAY_SHELL  "Register 'display' shell command"                  ON)
option(PICOOS_LED_ENABLE     "Include Pico Display Pack tri-color LED driver"    ON)
option(PICOOS_LED_SHELL      "Register 'led' shell command"                      ON)

# Push-down runs first: PICOOS_DISPLAY_ENABLE=OFF disables every sub-feature.
# This gives the master switch priority over individual sub-feature defaults.
if(NOT PICOOS_DISPLAY_ENABLE)
    foreach(_feat PICOOS_DISPLAY_PACK2 PICOOS_DISPLAY_SHELL PICOOS_LED_ENABLE PICOOS_LED_SHELL)
        if(${_feat})
            message(STATUS "PICOOS_DISPLAY_ENABLE=OFF — disabling ${_feat}")
            set(${_feat} OFF)
        endif()
    endforeach()
endif()

# Pull-up runs second: any sub-feature explicitly ON enables the hardware driver.
# (After push-down, sub-features are only ON if the user set them explicitly AND
#  PICOOS_DISPLAY_ENABLE was not set to OFF.)
if((PICOOS_DISPLAY_PACK2 OR PICOOS_DISPLAY_SHELL OR PICOOS_LED_ENABLE OR PICOOS_LED_SHELL) AND NOT PICOOS_DISPLAY_ENABLE)
    message(STATUS "Display Pack sub-feature enabled — forcing PICOOS_DISPLAY_ENABLE=ON")
    set(PICOOS_DISPLAY_ENABLE ON)
endif()

# LED shell requires LED driver.
if(PICOOS_LED_SHELL AND NOT PICOOS_LED_ENABLE)
    message(STATUS "PICOOS_LED_ENABLE=OFF — disabling PICOOS_LED_SHELL")
    set(PICOOS_LED_SHELL OFF)
endif()

message(STATUS "picoOS display driver : ${PICOOS_DISPLAY_ENABLE}")
if(PICOOS_DISPLAY_ENABLE)
    if(PICOOS_DISPLAY_PACK2)
        message(STATUS "picoOS display model  : Display Pack 2 (320x240)")
    else()
        message(STATUS "picoOS display model  : Display Pack (240x135)")
    endif()
endif()
message(STATUS "picoOS display shell  : ${PICOOS_DISPLAY_SHELL}")
message(STATUS "picoOS LED driver     : ${PICOOS_LED_ENABLE}")
message(STATUS "picoOS LED shell      : ${PICOOS_LED_SHELL}")

# ---------------------------------------------------------------------------
# Board / chip / WiFi detection
# (pico_sdk_init() must have run before PICO_RP2350/PICO_CYW43_SUPPORTED exist;
#  both are set in the root CMakeLists.txt before add_subdirectory(src))
# ---------------------------------------------------------------------------
#
# The filesystem takes the flash past the first 1 MB, up to the last 12 KB.
# Its allocation table is one 4 KB sector (at most 2040 clusters), so a
# region of more than about 8 MB uses clusters of several sectors: the
# Plus 2 W's gives 1916 clusters of 8 KB.  See src/kernel/fs.h.  The SparkFun
# XRP Controller has the same chip, flash and PSRAM as the Plus 2 W.
if(PICO_BOARD MATCHES "^pimoroni_pico_plus2" OR PICO_BOARD STREQUAL "sparkfun_xrp_controller")
    set(PICOOS_PLATFORM_STR "RP2350B, dual ARM Cortex-M33 (150 MHz max)")
    set(PICOOS_SRAM_STR     "520 KB (+ 8 MB PSRAM, unused)")
    set(PICOOS_FLASH_STR    "16 MB QSPI (XIP)")
    set(_picoos_fs_mb        15)                        # 16 MB total - 1 MB firmware (- 12 KB)
    set(PICOOS_FS_MAX_FILES  127u)
elseif(PICO_RP2350)
    set(PICOOS_PLATFORM_STR "RP2350, dual ARM Cortex-M33 (150 MHz max)")
    set(PICOOS_SRAM_STR     "520 KB")
    set(PICOOS_FLASH_STR    "4 MB QSPI (XIP)")
    set(_picoos_fs_mb        3)                         # 4 MB total - 1 MB firmware (- 12 KB)
    set(PICOOS_FS_MAX_FILES  127u)
else()
    set(PICOOS_PLATFORM_STR "RP2040, dual ARM Cortex-M0+ (133 MHz max)")
    set(PICOOS_SRAM_STR     "264 KB")
    set(PICOOS_FLASH_STR    "2 MB QSPI (XIP)")
    set(_picoos_fs_mb        1)                         # 2 MB total - 1 MB firmware (- 12 KB)
    set(PICOOS_FS_MAX_FILES  64u)
endif()
# The last 12 KB of flash are left out of the filesystem: BTstack keeps its
# pairing keys there (pico_btstack_flash_bank: the last two sectors on RP2040,
# the two before the last one on RP2350) and erases them when Bluetooth
# starts.  Left out on every board, so all builds for a board agree on the
# layout.  bluetooth.c checks the two do not overlap.
math(EXPR _picoos_fs_sectors_all "${_picoos_fs_mb} * 256 - 3")
set(PICOOS_FS_FLASH_SIZE "(${_picoos_fs_sectors_all}u * 4096u)")

# Sectors per cluster: the smallest that keeps the clusters within one table
# sector.  (fs.h: clusters = (sectors - 4) / cluster_sectors <= 2040.)
math(EXPR _picoos_fs_sectors "${_picoos_fs_sectors_all} - 4")
math(EXPR PICOOS_FS_CLUSTER_SECTORS "(${_picoos_fs_sectors} + 2039) / 2040")
math(EXPR _picoos_fs_clusters "${_picoos_fs_sectors} / ${PICOOS_FS_CLUSTER_SECTORS}")
math(EXPR _picoos_fs_cluster_kb "${PICOOS_FS_CLUSTER_SECTORS} * 4")
math(EXPR _picoos_fs_kb "${_picoos_fs_clusters} * ${_picoos_fs_cluster_kb}")
message(STATUS "picoOS filesystem     : ${_picoos_fs_kb} KB, ${_picoos_fs_clusters} clusters of ${_picoos_fs_cluster_kb} KB")

# Where the filesystem begins in flash (1 MB); the firmware must end before it.
set(PICOOS_FS_FLASH_OFFSET 0x100000)

# PICO_CYW43_SUPPORTED is set by the SDK when the selected board has a CYW43 chip.
if(PICO_CYW43_SUPPORTED)
    set(PICOOS_HAS_WIFI ON)
else()
    set(PICOOS_HAS_WIFI OFF)
endif()

message(STATUS "picoOS board          : ${PICO_BOARD}")
message(STATUS "picoOS chip           : ${PICO_PLATFORM}")
message(STATUS "picoOS WiFi           : ${PICOOS_HAS_WIFI}")

# ---------------------------------------------------------------------------
# Bluetooth detection
# Bluetooth is only available when the board has a CYW43 chip (pico_w / pico2_w).
# It is a strict subset of the WiFi feature: no CYW43 → no BT.
# Override on the cmake command line:
#   cmake -B build -DPICOOS_BT_ENABLE=OFF   # disable BT even on CYW43 boards
# ---------------------------------------------------------------------------
option(PICOOS_BT_ENABLE "Include Bluetooth support (requires CYW43)" ON)

if(PICOOS_HAS_WIFI AND PICOOS_BT_ENABLE)
    set(PICOOS_HAS_BT ON)
else()
    set(PICOOS_HAS_BT OFF)
    if(PICOOS_BT_ENABLE AND NOT PICOOS_HAS_WIFI)
        message(STATUS "picoOS Bluetooth: disabled (board has no CYW43)")
    endif()
endif()

message(STATUS "picoOS Bluetooth      : ${PICOOS_HAS_BT}")

# ---------------------------------------------------------------------------
# BTstack and lwIP settings of a parent project
#
# picoOS sizes BTstack for scanning and lwIP for its own few connections.  A
# project with a driver of its own (docs/project-submodule.md, "Extending WiFi
# and Bluetooth") sets either of these, before add_subdirectory(), to the
# absolute path of a header.  btstack_config.h / lwipopts.h include it first,
# and what it defines replaces the picoOS default.
#   set(PICOOS_BTSTACK_CONFIG ${CMAKE_CURRENT_SOURCE_DIR}/my_btstack_config.h)
#   set(PICOOS_LWIP_CONFIG    ${CMAKE_CURRENT_SOURCE_DIR}/my_lwip_config.h)
# ---------------------------------------------------------------------------
foreach(_cfg PICOOS_BTSTACK_CONFIG PICOOS_LWIP_CONFIG)
    if(${_cfg})
        if(NOT IS_ABSOLUTE "${${_cfg}}" OR NOT EXISTS "${${_cfg}}")
            message(FATAL_ERROR "${_cfg}: '${${_cfg}}' is not the absolute path of a file")
        endif()
        message(STATUS "${_cfg} : ${${_cfg}}")
    endif()
endforeach()

# ---------------------------------------------------------------------------
# The board's own WiFi network: access point, DHCP server and the shell over
# TCP (wifi_ap.c, dhcpd.c, netcon.c).  One switch, because each needs the one
# before it.  They take about 9 KB of SRAM and 6 KB of flash.
#
# Empty (the default) = ON for every CYW43 board except Pico W + Display
# Pack 2, where the framebuffer leaves too little SRAM.  Override with
#   cmake -B builds/x -DPICOOS_WIFI_AP=ON        # or OFF
# or, in a parent project, set(PICOOS_WIFI_AP OFF) before add_subdirectory().
# ---------------------------------------------------------------------------
if(NOT DEFINED PICOOS_WIFI_AP)
    set(PICOOS_WIFI_AP "" CACHE STRING
        "Access point, DHCP server and WiFi console: ON, OFF or empty (per-variant default)")
endif()

if(NOT PICOOS_HAS_WIFI)
    set(PICOOS_HAS_AP OFF)
elseif(NOT "${PICOOS_WIFI_AP}" STREQUAL "")
    set(PICOOS_HAS_AP ${PICOOS_WIFI_AP})
elseif(PICOOS_DISPLAY_PACK2 AND NOT PICO_RP2350)
    set(PICOOS_HAS_AP OFF)
else()
    set(PICOOS_HAS_AP ON)
endif()

message(STATUS "picoOS access point   : ${PICOOS_HAS_AP}")

# ---------------------------------------------------------------------------
# Thread/process pools and kernel heap
#
# The pools are static (about 72 B per TCB, 300 B per PCB).  The kernel heap
# holds every thread stack, so it is sized per variant from what is left
# after the display framebuffer and the CYW43/lwIP/BTstack drivers.  The rest
# is the C library heap (__StackLimit - __end__), which BTstack allocates from
# (HAVE_MALLOC).  Measured on a Pico W, scanning WiFi and Bluetooth uses about
# 620 bytes of it and it never grew past 5 KB, so keep at least ~10 KB.
#
# Builds with the access point get 8 KB more kernel heap, which the WiFi console
# takes for its buffers when it first starts (netcon.c).
#
#   variant                    heap    C library heap (v0.7.2)
#   RP2350, no WiFi            128 KB  275-351 KB
#   RP2350 WiFi                136 KB  225-300 KB
#   RP2040, no WiFi            96 KB   54-129 KB
#   RP2040 WiFi, no display    104 KB  79 KB
#   RP2040 WiFi, Display Pack  104 KB  47 KB
#   RP2040 WiFi, Display Pack2 64 KB   44 KB (75 KB framebuffer, PICOOS_WIFI_AP off)
#
# Override on the command line, e.g. -DPICOOS_HEAP_KB=80 -DPICOOS_MAX_THREADS=24.
# ---------------------------------------------------------------------------
set(PICOOS_MAX_THREADS   32 CACHE STRING "Thread pool size (TCB slots)")
set(PICOOS_MAX_PROCESSES 16 CACHE STRING "Process pool size (PCB slots)")
set(PICOOS_HEAP_KB       "" CACHE STRING "Kernel heap size in KB (empty = per-variant default)")

if(PICOOS_HEAP_KB)
    set(_picoos_heap_kb ${PICOOS_HEAP_KB})
elseif(PICO_RP2350)
    set(_picoos_heap_kb 128)
elseif(PICOOS_HAS_WIFI AND PICOOS_DISPLAY_PACK2)
    set(_picoos_heap_kb 64)
else()
    set(_picoos_heap_kb 96)
endif()
if(PICOOS_HAS_AP AND NOT PICOOS_HEAP_KB)
    math(EXPR _picoos_heap_kb "${_picoos_heap_kb} + 8")
endif()

set(_picoos_heap_def "(${_picoos_heap_kb}u * 1024u)")
message(STATUS "picoOS kernel heap    : ${_picoos_heap_kb} KB")
message(STATUS "picoOS pools          : ${PICOOS_MAX_THREADS} threads, ${PICOOS_MAX_PROCESSES} processes")

# ---------------------------------------------------------------------------
# External application injection
#
# When picoOS is used as a git submodule, the parent project sets:
#   PICOOS_INCLUDE_DEMO_APPS=OFF   — exclude the demo apps; the
#                                    parent provides its own app_table[] via
#                                    PICOOS_APP_SOURCES.
#   PICOOS_APP_SOURCES             — list of absolute paths to extra .c files
#                                    (must be absolute: they live outside
#                                    CMAKE_CURRENT_SOURCE_DIR).
#   PICOOS_APP_INCLUDE_DIRS        — list of absolute paths to extra include
#                                    directories.
#
# Standalone picoOS builds leave all three at their defaults and are
# completely unaffected.
# ---------------------------------------------------------------------------
option(PICOOS_INCLUDE_DEMO_APPS
    "Include built-in demo apps (producer/consumer/sensor) and their app_table" ON)
# PICOOS_APP_SOURCES and PICOOS_APP_INCLUDE_DIRS must be set as normal variables
# by the parent CMakeLists.txt *before* add_subdirectory(picoOS/src).
# Do NOT declare them as CACHE variables here — a CACHE declaration with an
# empty default would shadow whatever the parent project passed in.

message(STATUS "picoOS demo apps      : ${PICOOS_INCLUDE_DEMO_APPS}")

# ---------------------------------------------------------------------------
# Sources
# ---------------------------------------------------------------------------
set(PICOOS_SOURCES
    main.c
    kernel/task.c
    kernel/sched.c
    kernel/sched_asm.S
    kernel/panic.c
    kernel/mem.c
    kernel/sync.c
    kernel/syscall.c
    kernel/dev.c
    kernel/vfs.c
    kernel/fs.c
    shell/shell.c
)

if(PICOOS_INCLUDE_DEMO_APPS)
    list(APPEND PICOOS_SOURCES apps/demo.c)
    list(APPEND PICOOS_SOURCES apps/pi.c)
    list(APPEND PICOOS_SOURCES apps/hwtest.c)
endif()

if(PICOOS_DISPLAY_ENABLE)
    list(APPEND PICOOS_SOURCES drivers/display.c)
endif()

if(PICOOS_LED_ENABLE)
    list(APPEND PICOOS_SOURCES drivers/led.c)
endif()

if(PICOOS_HAS_WIFI)
    list(APPEND PICOOS_SOURCES kernel/wifi.c kernel/scanbuf.c)
    if(PICOOS_HAS_AP)
        list(APPEND PICOOS_SOURCES kernel/wifi_ap.c kernel/dhcpd.c kernel/netcon.c)
    endif()
    if(PICOOS_INCLUDE_DEMO_APPS)
        list(APPEND PICOOS_SOURCES apps/scantest.c)
    endif()
endif()

if(PICOOS_HAS_BT)
    list(APPEND PICOOS_SOURCES kernel/bluetooth.c)
endif()

# ---------------------------------------------------------------------------
# Boot splash image (Display Pack builds only)
#
# Set PICOOS_SPLASH_IMAGE to any image Pillow can read (PNG, JPEG, BMP, ...)
# and tools/mkimage.py converts it at build time into a const RGB332 array,
# shown by display_open() in place of the "picoOS M.m.e" splash.  The array
# lives in flash (32,400 B Display Pack / 76,800 B Display Pack 2), not SRAM.
# Unset (the default): nothing is generated and the version splash is shown.
#
#   cmake -B builds/x -DPICOOS_SPLASH_IMAGE=art/logo.png     # or, in a parent
#   set(PICOOS_SPLASH_IMAGE ${CMAKE_CURRENT_SOURCE_DIR}/art/logo.png)
#
# A relative path is taken from the top-level source directory.  Requires
# Python 3 with Pillow (pip install pillow) on the build host.
# ---------------------------------------------------------------------------
if(NOT DEFINED PICOOS_SPLASH_IMAGE)
    set(PICOOS_SPLASH_IMAGE "" CACHE FILEPATH "Boot splash image for Display Pack builds (empty = version text)")
endif()

set(_picoos_splash OFF)
if(PICOOS_SPLASH_IMAGE AND NOT PICOOS_DISPLAY_ENABLE)
    message(STATUS "picoOS splash image   : ignored (no display)")
elseif(PICOOS_SPLASH_IMAGE)
    get_filename_component(_splash_src "${PICOOS_SPLASH_IMAGE}" ABSOLUTE
                           BASE_DIR "${CMAKE_SOURCE_DIR}")
    if(NOT EXISTS "${_splash_src}")
        message(FATAL_ERROR "PICOOS_SPLASH_IMAGE: '${_splash_src}' does not exist")
    endif()

    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    execute_process(COMMAND ${Python3_EXECUTABLE} -c "import PIL"
                    RESULT_VARIABLE _pil_rc OUTPUT_QUIET ERROR_QUIET)
    if(NOT _pil_rc EQUAL 0)
        message(FATAL_ERROR "PICOOS_SPLASH_IMAGE needs Pillow for "
                            "${Python3_EXECUTABLE}: pip install pillow")
    endif()

    if(PICOOS_DISPLAY_PACK2)
        set(_splash_w 320)
        set(_splash_h 240)
    else()
        set(_splash_w 240)
        set(_splash_h 135)
    endif()

    set(_splash_tool "${CMAKE_CURRENT_SOURCE_DIR}/../tools/mkimage.py")
    set(_splash_c    "${CMAKE_CURRENT_BINARY_DIR}/splash_img.c")
    add_custom_command(
        OUTPUT  "${_splash_c}"
        COMMAND ${Python3_EXECUTABLE} "${_splash_tool}" "${_splash_src}" "${_splash_c}"
                --width ${_splash_w} --height ${_splash_h}
        DEPENDS "${_splash_src}" "${_splash_tool}"
        COMMENT "Converting splash image ${_splash_src}"
        VERBATIM)
    list(APPEND PICOOS_SOURCES "${_splash_c}")
    set(_picoos_splash ON)
    message(STATUS "picoOS splash image   : ${_splash_src} (${_splash_w}x${_splash_h})")
endif()

# Inject parent-project app sources (absolute paths required).
if(PICOOS_APP_SOURCES)
    list(APPEND PICOOS_SOURCES ${PICOOS_APP_SOURCES})
endif()

add_executable(picoos ${PICOOS_SOURCES})

# ---------------------------------------------------------------------------
# Warnings — every picoOS source is built with a broad warning set, and any
# warning fails the build.
#
# The flags go on the picoOS source files, not on the picoos target: the SDK,
# lwIP, CYW43 and BTstack sources are compiled into the same target and are
# not written to this standard.  Parent-project PICOOS_APP_SOURCES are left
# alone too.  For a quick experiment, turn -Werror off with:
#   cmake -B build_x -DPICOOS_WERROR=OFF
# ---------------------------------------------------------------------------
option(PICOOS_WERROR "Treat warnings in picoOS sources as errors" ON)

set(PICOOS_WARNINGS
    -Wall
    -Wextra
    -Wshadow
    -Wundef
    -Wpointer-arith
    -Wwrite-strings
    -Wformat=2
    -Wformat-truncation=2
    -Wimplicit-fallthrough
    -Wnull-dereference
    -Wdouble-promotion
    -Wredundant-decls
    -Wstrict-prototypes
    -Wmissing-prototypes
    -Wold-style-definition
    -Wnested-externs
)
if(PICOOS_WERROR)
    list(APPEND PICOOS_WARNINGS -Werror)
endif()
# Visible to a parent project, which may apply it to its PICOOS_APP_SOURCES
# (docs/project-submodule.md).
set(PICOOS_WARNINGS "${PICOOS_WARNINGS}" PARENT_SCOPE)

set(_picoos_own_sources ${PICOOS_SOURCES})
if(PICOOS_APP_SOURCES)
    list(REMOVE_ITEM _picoos_own_sources ${PICOOS_APP_SOURCES})
endif()
list(FILTER _picoos_own_sources INCLUDE REGEX "\\.c$")
set_source_files_properties(${_picoos_own_sources} PROPERTIES
    COMPILE_OPTIONS "${PICOOS_WARNINGS}")
message(STATUS "picoOS -Werror        : ${PICOOS_WERROR}")

# ---------------------------------------------------------------------------
# Output file naming — board + display variant + version.
#
# Strip underscores from PICO_BOARD so that pico_w → picow, pico2_w → pico2w,
# then append "os", an optional display suffix (_D / _D2), and the version.
#
# Examples (no display / Display Pack / Display Pack 2):
#   pico    → picoos-v0.1.9        picoos_D-v0.1.9        picoos_D2-v0.1.9
#   pico_w  → picowos-v0.1.9       picowos_D-v0.1.9       picowos_D2-v0.1.9
#   pico2   → pico2os-v0.1.9       pico2os_D-v0.1.9       pico2os_D2-v0.1.9
#   pico2_w → pico2wos-v0.1.9      pico2wos_D-v0.1.9      pico2wos_D2-v0.1.9
#   Plus 2 W→ pico2pwos-v0.1.9     pico2pwos_D-v0.1.9     pico2pwos_D2-v0.1.9
# ---------------------------------------------------------------------------
# The Pimoroni Plus 2 boards use their short names (pico2pw, pico2p).
set(_board_clean "${PICO_BOARD}")
if(PICO_BOARD STREQUAL "pimoroni_pico_plus2_w_rp2350")
    set(_board_clean "pico2pw")
elseif(PICO_BOARD STREQUAL "pimoroni_pico_plus2_rp2350")
    set(_board_clean "pico2p")
endif()
string(REPLACE "_" "" _board_clean "${_board_clean}")
if(PICOOS_DISPLAY_PACK2)
    set(_disp_suffix "_D2")
elseif(PICOOS_DISPLAY_ENABLE)
    set(_disp_suffix "_D")
else()
    set(_disp_suffix "")
endif()
if(PICOOS_SCAN_RACE_INJECT)
    string(APPEND _disp_suffix "_INJ")
endif()
set(_output_name
    "${_board_clean}os${_disp_suffix}-v${PICOOS_VERSION_MAJOR}.${PICOOS_VERSION_MINOR}.${PICOOS_VERSION_EDIT}")
message(STATUS "picoOS output name    : ${_output_name}")
set_target_properties(picoos PROPERTIES OUTPUT_NAME "${_output_name}")

# ---------------------------------------------------------------------------
# Include paths
# ---------------------------------------------------------------------------
target_include_directories(picoos PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
)

# Inject parent-project include paths (absolute paths required).
if(PICOOS_APP_INCLUDE_DIRS)
    target_include_directories(picoos PRIVATE ${PICOOS_APP_INCLUDE_DIRS})
endif()

# ---------------------------------------------------------------------------
# Compile-time definitions — version and feature flags
# ---------------------------------------------------------------------------
target_compile_definitions(picoos PRIVATE
    PICOOS_VERSION_MAJOR=${PICOOS_VERSION_MAJOR}
    PICOOS_VERSION_MINOR=${PICOOS_VERSION_MINOR}
    PICOOS_VERSION_EDIT=${PICOOS_VERSION_EDIT}
    PICOOS_PLATFORM_STR="${PICOOS_PLATFORM_STR}"
    PICOOS_SRAM_STR="${PICOOS_SRAM_STR}"
    PICOOS_FLASH_STR="${PICOOS_FLASH_STR}"
    FS_FLASH_OFFSET=${PICOOS_FS_FLASH_OFFSET}u
    FS_FLASH_SIZE=${PICOOS_FS_FLASH_SIZE}
    FS_MAX_FILES=${PICOOS_FS_MAX_FILES}
    FS_CLUSTER_SECTORS=${PICOOS_FS_CLUSTER_SECTORS}u
    HEAP_SIZE=${_picoos_heap_def}
    MAX_THREADS=${PICOOS_MAX_THREADS}
    MAX_PROCESSES=${PICOOS_MAX_PROCESSES}
)

# Fail the link if the firmware reaches the filesystem.  mem_report.py reads
# __picoos_fs_start from the map.
math(EXPR _picoos_fs_start "0x10000000 + ${PICOOS_FS_FLASH_OFFSET}" OUTPUT_FORMAT HEXADECIMAL)
target_link_options(picoos PRIVATE
    "LINKER:--defsym=__picoos_fs_start=${_picoos_fs_start}"
    "${CMAKE_CURRENT_SOURCE_DIR}/flash_limit.ld")
set_property(TARGET picoos APPEND PROPERTY
    LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/flash_limit.ld")

if(PICOOS_DISPLAY_ENABLE)
    target_compile_definitions(picoos PRIVATE PICOOS_DISPLAY_ENABLE=1)
endif()

if(PICOOS_DISPLAY_PACK2)
    target_compile_definitions(picoos PRIVATE PICOOS_DISPLAY_PACK2=1)
endif()

if(PICOOS_INCLUDE_DEMO_APPS)
    target_compile_definitions(picoos PRIVATE PICOOS_DEMO_APPS=1)
endif()

if(PICOOS_DISPLAY_SHELL)
    target_compile_definitions(picoos PRIVATE PICOOS_DISPLAY_SHELL=1)
endif()

if(_picoos_splash)
    target_compile_definitions(picoos PRIVATE PICOOS_HAS_SPLASH_IMAGE=1)
endif()

if(PICOOS_LED_ENABLE)
    target_compile_definitions(picoos PRIVATE PICOOS_LED_ENABLE=1)
endif()

if(PICOOS_LED_SHELL)
    target_compile_definitions(picoos PRIVATE PICOOS_LED_SHELL=1)
endif()

if(PICOOS_HAS_WIFI)
    target_compile_definitions(picoos PRIVATE PICOOS_WIFI_ENABLE=1)
endif()

if(PICOOS_HAS_AP)
    target_compile_definitions(picoos PRIVATE PICOOS_WIFI_AP_ENABLE=1)
endif()

if(PICOOS_HAS_BT)
    target_compile_definitions(picoos PRIVATE PICOOS_BT_ENABLE=1)
endif()

if(PICOOS_BTSTACK_CONFIG)
    target_compile_definitions(picoos PRIVATE PICOOS_BTSTACK_CONFIG_FILE="${PICOOS_BTSTACK_CONFIG}")
endif()

if(PICOOS_LWIP_CONFIG)
    target_compile_definitions(picoos PRIVATE PICOOS_LWIP_CONFIG_FILE="${PICOOS_LWIP_CONFIG}")
endif()

if(PICOOS_LOCK_DEBUG)
    target_compile_definitions(picoos PRIVATE
        PICOOS_LOCK_DEBUG=1
        PICOOS_LOCK_TIMEOUT_MS=${PICOOS_LOCK_TIMEOUT_MS})
endif()

if(PICOOS_SCAN_RACE_INJECT AND PICOOS_HAS_WIFI)
    target_compile_definitions(picoos PRIVATE PICOOS_SCAN_RACE_INJECT=1)
endif()

# ---------------------------------------------------------------------------
# Link libraries
# ---------------------------------------------------------------------------
set(PICOOS_LIBS
    pico_stdlib
    cmsis_core
    hardware_timer
    hardware_irq
    hardware_flash
    hardware_sync
    hardware_clocks
    pico_multicore
    pico_stdio_usb
    pico_flash          # provides flash_safe_execute() — thread-safe flash erase/program
)

if(PICOOS_DISPLAY_ENABLE)
    list(APPEND PICOOS_LIBS hardware_spi hardware_pwm)
elseif(PICOOS_LED_ENABLE)
    list(APPEND PICOOS_LIBS hardware_pwm)
endif()

if(PICOOS_HAS_WIFI)
    list(APPEND PICOOS_LIBS pico_cyw43_arch_lwip_threadsafe_background)
endif()

if(PICOOS_HAS_BT)
    list(APPEND PICOOS_LIBS
        pico_btstack_ble
        pico_btstack_classic
        pico_btstack_cyw43
    )
endif()

target_link_libraries(picoos ${PICOOS_LIBS})

# Route stdio over USB CDC; disable UART stdio.
pico_enable_stdio_usb(picoos 1)
pico_enable_stdio_uart(picoos 0)

# Generate .uf2, .bin, .hex, .map, .dis output files.
pico_add_extra_outputs(picoos)
