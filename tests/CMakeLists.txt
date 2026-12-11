# ---------------------------------------------------------------------------
# picoOS host-native tests
#
# These tests compile kernel subsystem sources directly against the host
# toolchain — no Pico SDK or hardware required.
#
# Build and run:
#   cd tests
#   cmake -B build
#   make -C build
#   ctest --test-dir build --output-on-failure
#
# Or from the project root:
#   ./build tests
# ---------------------------------------------------------------------------
cmake_minimum_required(VERSION 3.13)
project(picoos_tests C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

enable_testing()

set(KERNEL_SRC ${CMAKE_CURRENT_SOURCE_DIR}/../src/kernel)

# Common compile flags shared by all test targets: the same warning set as
# the firmware build (src/CMakeLists.txt, PICOOS_WARNINGS), with -Werror.
set(TEST_FLAGS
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
    -Werror
)

# ---------------------------------------------------------------------------
# Memory allocator tests
# ---------------------------------------------------------------------------
add_executable(test_mem
    mem/test_mem.c
    ${KERNEL_SRC}/mem.c
    ${KERNEL_SRC}/sync.c
    sync/mock_sched.c
)
target_include_directories(test_mem PRIVATE
    ${KERNEL_SRC}
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/sync
)
target_compile_options(test_mem PRIVATE ${TEST_FLAGS})
add_test(NAME mem COMMAND test_mem)

# ---------------------------------------------------------------------------
# Sync primitives tests (spinlock, mutex, semaphore, event flags, mqueue)
#
# sched.c is replaced by sync/mock_sched.c so the scheduler is a no-op.
# Tests cover only non-blocking paths (sched_yield is a no-op on the host).
# ---------------------------------------------------------------------------
add_executable(test_sync
    sync/test_sync.c
    sync/mock_sched.c
    ${KERNEL_SRC}/sync.c
)
target_include_directories(test_sync PRIVATE ${KERNEL_SRC} ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(test_sync PRIVATE ${TEST_FLAGS})
# Enable the deadlock detection instrumentation so the debug tests run.
# PICOOS_LOCK_TIMEOUT_MS is set to 100 ms: short enough for a fast CI spin
# (the spinlock timeout test busy-waits for this long), long enough to be
# reliable on slow machines.
target_compile_definitions(test_sync PRIVATE
    PICOOS_LOCK_DEBUG=1
    PICOOS_LOCK_TIMEOUT_MS=100)
add_test(NAME sync COMMAND test_sync)

# ---------------------------------------------------------------------------
# Thread table tests (TIDs and slots)
#
# test_task.c includes task.c, so that it can set next_tid, and has its own
# small stand-ins for the heap, the locks and the scheduler.
#
# Built twice: with the default 32 slots, and with 24.  When the table size is
# not a power of two, the slot order jumps where the TIDs wrap.
# ---------------------------------------------------------------------------
foreach(t test_task test_task_24)
    add_executable(${t} task/test_task.c)
    target_include_directories(${t} PRIVATE ${KERNEL_SRC} ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_options(${t} PRIVATE ${TEST_FLAGS} -fsanitize=address,undefined)
    target_link_options(${t} PRIVATE -fsanitize=address,undefined)
endforeach()
target_compile_definitions(test_task_24 PRIVATE MAX_THREADS=24)
add_test(NAME task COMMAND test_task)
add_test(NAME task_24 COMMAND test_task_24)

# ---------------------------------------------------------------------------
# Bluetooth tests (names of Classic devices in a one-shot scan)
#
# test_bt.c includes bluetooth.c and has a fake BTstack and clock.
# ---------------------------------------------------------------------------
add_executable(test_bt bt/test_bt.c ${KERNEL_SRC}/scanbuf.c)
target_include_directories(test_bt PRIVATE ${KERNEL_SRC}/.. ${KERNEL_SRC} ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(test_bt PRIVATE ${TEST_FLAGS} -fsanitize=address,undefined)
target_compile_definitions(test_bt PRIVATE PICOOS_BT_ENABLE=1 PICOOS_WIFI_ENABLE=1)
target_link_options(test_bt PRIVATE -fsanitize=address,undefined)
add_test(NAME bt COMMAND test_bt)

# ---------------------------------------------------------------------------
# Filesystem tests
#
# Flash hardware (XIP reads, erase, program, multicore lockout) is replaced
# by fs/mock_flash.c which uses a malloc'd RAM buffer.  The HOST_TEST
# compile definition activates the arch.h HOST_TEST block so that XIP_BASE
# resolves to the mock buffer address and the flash function stubs in arch.h
# are suppressed (letting mock_flash.c provide them instead).
#
# FS_MAX_FILES=8 and a 32-sector (128 KB) region keep the mock small and
# make "filesystem full" quick to reach: 28 clusters of 4 KB.  test_fs_cs2
# builds the same tests with 2-sector clusters (14 of 8 KB), the layout the
# Pico Plus 2 W uses.
# ---------------------------------------------------------------------------
foreach(t test_fs test_fs_cs2)
    add_executable(${t}
        fs/test_fs.c
        fs/mock_flash.c
        ${KERNEL_SRC}/fs.c
        ${KERNEL_SRC}/sync.c         # fs.c uses a kmutex_t
        sync/mock_sched.c            # sched_* stubs + current_tcb for sync.c / fs.c
    )
    target_include_directories(${t} PRIVATE
        ${KERNEL_SRC}
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/fs
    )
    target_compile_definitions(${t} PRIVATE
        HOST_TEST
        FS_MAX_FILES=8
        FS_FLASH_SIZE=131072
    )
    target_compile_options(${t} PRIVATE ${TEST_FLAGS} -fsanitize=address,undefined)
    target_link_options(${t} PRIVATE -fsanitize=address,undefined)
endforeach()
target_compile_definitions(test_fs_cs2 PRIVATE FS_CLUSTER_SECTORS=2)
add_test(NAME fs COMMAND test_fs)
add_test(NAME fs_cs2 COMMAND test_fs_cs2)

# ---------------------------------------------------------------------------
# VFS routing layer tests
#
# dev.c and fs.c are replaced by vfs/mock_dev.c and vfs/mock_fs.c.
# Tests verify that vfs.c routes paths and delegates calls correctly without
# any real device or flash hardware.
# ---------------------------------------------------------------------------
add_executable(test_vfs
    vfs/test_vfs.c
    vfs/mock_dev.c
    vfs/mock_fs.c
    ${KERNEL_SRC}/vfs.c
    ${KERNEL_SRC}/sync.c
    sync/mock_sched.c
)
target_include_directories(test_vfs PRIVATE
    ${KERNEL_SRC}
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/vfs
    ${CMAKE_CURRENT_SOURCE_DIR}/sync
)
target_compile_options(test_vfs PRIVATE ${TEST_FLAGS})
add_test(NAME vfs COMMAND test_vfs)

# ---------------------------------------------------------------------------
# Scan triple-buffer tests
#
# scanbuf.c is pure index rotation with no locking or SDK dependencies, so
# it builds on its own.  wifi.c and bluetooth.c supply the locking on target.
# ---------------------------------------------------------------------------
add_executable(test_scanbuf
    scanbuf/test_scanbuf.c
    ${KERNEL_SRC}/scanbuf.c
)
target_include_directories(test_scanbuf PRIVATE ${KERNEL_SRC} ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(test_scanbuf PRIVATE ${TEST_FLAGS})
add_test(NAME scanbuf COMMAND test_scanbuf)

# ---------------------------------------------------------------------------
# DHCP server tests
#
# dhcpd.c turns a request into a reply and calls nothing else, so it builds on
# its own.  The sanitizers catch any read outside a damaged packet.
# ---------------------------------------------------------------------------
add_executable(test_dhcpd
    dhcpd/test_dhcpd.c
    ${KERNEL_SRC}/dhcpd.c
)
target_include_directories(test_dhcpd PRIVATE ${KERNEL_SRC} ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(test_dhcpd PRIVATE ${TEST_FLAGS} -fsanitize=address,undefined)
target_link_options(test_dhcpd PRIVATE -fsanitize=address,undefined)
add_test(NAME dhcpd COMMAND test_dhcpd)

# ---------------------------------------------------------------------------
# Python tools (tools/*.py)
#
# console.py needs pyserial, so without it this test is left out.
# ---------------------------------------------------------------------------
find_package(Python3 COMPONENTS Interpreter)
if(Python3_FOUND)
    execute_process(COMMAND ${Python3_EXECUTABLE} -c "import serial"
                    RESULT_VARIABLE NO_PYSERIAL OUTPUT_QUIET ERROR_QUIET)
    if(NO_PYSERIAL)
        message(STATUS "pyserial not found: skipping the tests of the Python tools")
    else()
        add_test(NAME tools COMMAND ${Python3_EXECUTABLE}
                 ${CMAKE_CURRENT_SOURCE_DIR}/tools/test_tools.py)
    endif()
endif()
