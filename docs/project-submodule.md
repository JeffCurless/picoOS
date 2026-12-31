# Building a Project on picoOS

This tutorial walks through creating a new project that uses picoOS as its operating system via a git submodule.  Your application code lives in your own repository; the kernel, shell, and drivers live in picoOS and are pulled in at build time.

---

## How it works

picoOS is added to your project as a **git submodule** — a pinned reference to a specific picoOS commit.  This means:

- Your project always builds against a known-good kernel.
- You can pull upstream picoOS fixes with a single command.
- If you ever need a kernel change, you do it on a named feature branch in picoOS and update the pointer.  That workflow is covered at the end of this document.

Your project supplies two things picoOS does not: an **app table** (the list of applications the shell can launch) and the **application source files** themselves.  The kernel, shell, and drivers are compiled from the picoOS submodule unchanged.

---

## Prerequisites

- Raspberry Pi Pico SDK 2.x installed (picoOS is tested with 2.3.1).  Set `PICO_SDK_PATH` to its location, or adjust the path in the build script.
- The exact picotool version that SDK requires (2.3.0 for SDK 2.3.1), with `PICOTOOL_FETCH_FROM_GIT_PATH` pointing at it: the SDK needs it to make the `.uf2`.  See "Install a matching picotool" in [setup.md](setup.md#install-a-matching-picotool).
- `cmake` 3.13+ (3.18+ to apply the picoOS warning set to your app sources, see Step 4), `make`, `gcc-arm-none-eabi`, `python3`.
- A GitHub account (or any git remote) to host your project repo.

---

## Step 1 — Create the project repository

```bash
mkdir myproject
cd myproject
git init
```

Create a `.gitignore` so build directories and generated images are not tracked:

```
build_*/
kits/
```

---

## Step 2 — Add picoOS as a submodule

```bash
git submodule add https://github.com/JeffCurless/picoOS.git picoOS
git submodule update --init
```

Copy the Pico SDK import helper to your project root (it must be present before CMake's `project()` call):

```bash
cp picoOS/pico_sdk_import.cmake .
```

Your project now looks like this:

```
myproject/
├── .gitmodules
├── .gitignore
├── pico_sdk_import.cmake
└── picoOS/               ← submodule
```

---

## Step 3 — Add your application files

Create an `apps/` directory for your application code:

```bash
mkdir apps
```

### `apps/myapp.h`

Declare your application entry function.  Every picoOS application has the same signature: a single `void *arg` parameter.  It is `NULL`, except after `run <app> <word>`, which passes a copy of `<word>` on the kernel heap that the app must `kfree()` (see "Passing an argument" in [application.md](application.md#passing-an-argument)).

```c
#ifndef APPS_MYAPP_H
#define APPS_MYAPP_H

void myapp_entry(void *arg);

#endif
```

### `apps/myapp.c`

Implement the entry function.  The application runs as its own process; it can loop forever, call `sys_exit()`, or be killed from the shell with `kill` / `killproc`.

```c
#include "kernel/syscall.h"
#include "shell/shell.h"

void myapp_entry(void *arg)
{
    (void)arg;
    shell_println("myapp: started");

    for (;;) {
        shell_println("myapp: tick");
        sys_sleep(1000);     /* sleep 1 second */
    }
}
```

The headers are resolved via the `picoOS/src` include path, which picoOS adds automatically.  Available kernel APIs:

| Header | What it provides |
|--------|-----------------|
| `kernel/syscall.h` | `sys_sleep(ms)`, `sys_yield()`, `sys_exit(code)`, `sys_getpid()`, `sys_gettid()`, `sys_getcore()` |
| `kernel/sync.h` | Semaphores (`ksemaphore_t`), mutexes (`kmutex_t`), event flags (`event_flags_t`), message queues (`mqueue_t`) |
| `kernel/task.h` | Extra threads (`task_create_thread`, or `task_create_thread_on` to pin one to a core), `CURRENT_TCB->affinity` |
| `kernel/mem.h` | `kmalloc()` / `kfree()` (e.g. to free a `run` argument) |
| `kernel/vfs.h` | File I/O — `vfs_open/read/write/close` |
| `kernel/dev.h` | Device access — `dev_ioctl()`, device IDs (`DEV_DISPLAY`, etc.) |
| `drivers/display.h` | Colours, panel size and pins; drawing goes through `dev_ioctl()` (only when `PICOOS_DISPLAY_ENABLE=ON`) |
| `drivers/led.h` | RGB LED pins; use `dev_ioctl()` to set it (only when `PICOOS_LED_ENABLE=ON`) |
| `shell/shell.h` | `shell_print(fmt, ...)`, `shell_println(str)` |
| `kernel/wifi.h`, `kernel/bluetooth.h` | WiFi, multicast UDP, scan results via `wifi_copy_scan_results()` / `bt_copy_scan_results()` (pico_w / pico2_w only). For more, see [Extending WiFi and Bluetooth](#extending-wifi-and-bluetooth) |

Apps should use only picoOS APIs — not the Pico SDK, lwIP or the CYW43 driver directly, and never `kernel/arch.h`.  See [picoOS_API.md](picoOS_API.md).

### `apps/app_table.c`

This file tells picoOS which applications exist and what priority to run them at.  The shell `run <name>` command looks up entries in this table.

```c
#include "apps/app_table.h"   /* app_entry_t — resolved via picoOS/src */
#include "myapp.h"

const app_entry_t app_table[] = {
    { "myapp", myapp_entry, 4u, 0u },   /* name, entry, priority, stack (0 = 2 KB default) */
};

const int app_table_size = (int)(sizeof(app_table) / sizeof(app_table[0]));
```

Priority runs from 0 (highest) to 7 (lowest).  The idle threads run at 7, `wifi-poll` at 6, the shell at 2 and the button monitor at 3; user apps typically use 4–5.

To start an app automatically at boot, put `AUTORUN=<name>` (a name from this table) in `config.txt` on the Pico's filesystem — see [application.md](application.md#launching-an-app-automatically).

If your project needs more than that at boot, such as its own shell commands or a
thread that always runs, define `picoos_project_init()` in one of your sources.
picoOS calls it once from the shell thread, before it waits for a USB host:

```c
#include "kernel/task.h"
#include "shell/shell.h"

void picoos_project_init(void)
{
    (void)shell_register_cmd(&my_cmd);   /* a static shell_cmd_t */

    /* A thread that always runs, in a process of its own. */
    pcb_t *proc = task_create_process("control", task_alloc_pid(PID_RANGE_AUTORUN));
    if (proc != NULL &&
        task_create_thread(proc, "control", control_entry, NULL,
                           4u, DEFAULT_STACK_SIZE) == NULL) {
        task_free_process(proc);
    }
}
```

- **Return soon.** The shell starts after it.
- **Give your threads their own process**, as above. Threads added to the shell's or the
  kernel's process are in the protected PID range (1–9), so `kill` and `killproc` refuse them.
- **Keep the stack use small.** It runs on the shell thread's 2 KB stack. Do heavy work in a
  thread of your own.
- **An `AUTORUN=` app starts first**, and may already be running on either core. If it needs
  something your project sets up, start that app from here instead of with `AUTORUN=`.

To add more applications, add their entry functions to the `app_table[]` array and list their source files in `CMakeLists.txt` (see Step 4).

---

## Step 4 — Create the project `CMakeLists.txt`

Your root `CMakeLists.txt` replaces picoOS's own root for the project build.  It calls `add_subdirectory(picoOS/src)` directly — **not** `add_subdirectory(picoOS)` — because picoOS's root calls `project()` and `pico_sdk_init()`, which must not run twice.

The board alias block (the five `if/elseif` lines) is a short duplication from picoOS's root; it normalises friendly board names like `picow` into the SDK-canonical `pico_w`.

```cmake
cmake_minimum_required(VERSION 3.13)

# ---------------------------------------------------------------------------
# Board name aliases — mirrors picoOS/CMakeLists.txt.
# Required here because we call add_subdirectory(picoOS/src) directly,
# bypassing picoOS's root.
# ---------------------------------------------------------------------------
if(PICO_BOARD STREQUAL "picow")
    set(PICO_BOARD "pico_w" CACHE STRING "" FORCE)
elseif(PICO_BOARD STREQUAL "pico2w")
    set(PICO_BOARD "pico2_w" CACHE STRING "" FORCE)
endif()

include(pico_sdk_import.cmake)

project(myproject C CXX ASM)
set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)

pico_sdk_init()

# ---------------------------------------------------------------------------
# Application injection
#
# Use a project-owned option so the user can pass -DMYPROJECT_DEMO=ON to
# substitute the picoOS built-in demo apps for hardware bring-up.
#
# IMPORTANT: set PICOOS_INCLUDE_DEMO_APPS and PICOOS_APP_SOURCES as normal
# CMake variables (not CACHE variables) before add_subdirectory().  Passing
# them as -D flags would create cache entries that conflict with picoOS's own
# option() declarations inside the subdirectory.
# ---------------------------------------------------------------------------
option(MYPROJECT_DEMO "Build with picoOS demo apps instead of project apps" OFF)

if(MYPROJECT_DEMO)
    set(PICOOS_INCLUDE_DEMO_APPS ON)
else()
    set(PICOOS_INCLUDE_DEMO_APPS OFF)
    # Absolute paths are required — picoOS/src resolves relative paths against
    # its own source directory, not the project root.
    set(PICOOS_APP_SOURCES
        ${CMAKE_CURRENT_SOURCE_DIR}/apps/app_table.c
        ${CMAKE_CURRENT_SOURCE_DIR}/apps/myapp.c
    )
    set(PICOOS_APP_INCLUDE_DIRS
        ${CMAKE_CURRENT_SOURCE_DIR}/apps
    )
endif()

add_subdirectory(picoOS/src)
```

When you add a new application file (e.g. `apps/otherapp.c`), append it to `PICOOS_APP_SOURCES` in `CMakeLists.txt` and add its entry to `apps/app_table.c`.

picoOS builds its own sources with a broad warning set and `-Werror` (see "Warnings are errors" in `docs/setup.md`), but leaves `PICOOS_APP_SOURCES` alone. To hold your apps to the same standard, add after `add_subdirectory(picoOS/src)`:

```cmake
set_source_files_properties(${PICOOS_APP_SOURCES}
    TARGET_DIRECTORY picoos
    PROPERTIES COMPILE_OPTIONS "${PICOOS_WARNINGS}")
```

`TARGET_DIRECTORY picoos` is required.  Source-file properties are scoped to the directory that sets them, and the `picoos` target is defined in `picoOS/src`, not in your project root.  Without it the call is silently ignored: CMake reports no error, but your app sources are compiled without the warning flags.  `TARGET_DIRECTORY` needs CMake 3.18 or later, so raise the first line of your `CMakeLists.txt` to `cmake_minimum_required(VERSION 3.18)`.

To check that the flags are applied, build with `make VERBOSE=1` and look for `-Werror` on the compile line for one of your app files.

The same rule applies to any other per-source property you set on your app files from the project root, such as `COMPILE_DEFINITIONS`: pass `TARGET_DIRECTORY picoos` there as well.

### Optional: boot splash image

On Display Pack builds your project can replace the "picoOS M.m.e" boot screen with its own image.  Set `PICOOS_SPLASH_IMAGE` as a normal variable before `add_subdirectory(picoOS/src)`:

```cmake
set(PICOOS_SPLASH_IMAGE ${CMAKE_CURRENT_SOURCE_DIR}/art/logo.png)
add_subdirectory(picoOS/src)
```

`picoOS/tools/mkimage.py` converts the image at build time into a `const` RGB332 array sized for the panel the build targets, and rebuilds it when the image changes.  It costs flash only (32,400 B Display Pack / 76,800 B Display Pack 2), no SRAM, and is shown the moment the display starts, before the filesystem is mounted.  The build host needs Python 3 with Pillow (`pip install pillow`).  Builds without a display ignore the variable.  See "Boot splash image" in `docs/setup.md`.

---

## Step 5 — Create the `build` script

```bash
#!/usr/bin/bash
# build — compile firmware variants and collect .uf2 images into kits/
#
# Usage:
#   ./build           build all 12 variants (4 boards × 3 display configs)
#   ./build pico      build pico + picow only
#   ./build pico2     build pico2 + pico2w only
#
# Set PICO_SDK_PATH if the SDK is not at ~/workspace/pico-sdk.

SDK="${PICO_SDK_PATH:-$HOME/workspace/pico-sdk}"
JOBS="$(nproc)"

case "${1:-all}" in
    all)   BOARDS="pico picow pico2 pico2w" ;;
    pico)  BOARDS="pico picow" ;;
    pico2) BOARDS="pico2 pico2w" ;;
    *)     echo "Usage: $0 [all|pico|pico2]" >&2; exit 1 ;;
esac

mkdir -p kits

build_variant() {
    local board="$1" disp="$2" flags="$3"
    local dir="build_${board}_${disp}"
    echo "--- ${board} / ${disp} ---"
    cmake -B "$dir" -DPICO_SDK_PATH="$SDK" -DPICO_BOARD="$board" $flags || return 1
    make -j"$JOBS" -C "$dir"                                              || return 1
    cp -f "$dir"/picoOS/src/*.uf2 kits/
}

for board in $BOARDS; do
    build_variant "$board" ND  "-DPICOOS_DISPLAY_ENABLE=OFF"
    build_variant "$board" D   "-DPICOOS_DISPLAY_ENABLE=ON  -DPICOOS_DISPLAY_PACK2=OFF"
    build_variant "$board" D2  "-DPICOOS_DISPLAY_ENABLE=ON  -DPICOOS_DISPLAY_PACK2=ON"
done

echo ""
echo "Done. kits/ contents:"
ls -1 kits/*.uf2
```

Make it executable:

```bash
chmod +x build
```

The output `.uf2` files land in `build_${board}_${disp}/picoOS/src/` (CMake nests the subdirectory under the picoOS path) and are then copied to `kits/`.  The naming follows picoOS convention — board name + display suffix + version — for example `picoos_D2-v0.7.4.uf2`.

---

## Step 6 — Create the `clean` script

```bash
#!/usr/bin/bash
# clean — remove all variant build directories

mkdir -p kits
for board in pico picow pico2 pico2w; do
    for disp in ND D D2; do
        dir="build_${board}_${disp}"
        [ -d "$dir" ] && echo "Cleaning $dir..." && rm -rf "$dir"
    done
done
```

```bash
chmod +x clean
```

---

## Step 7 — First build and flash

Build for a single board to verify everything links:

```bash
./build pico
```

cmake and make run for three variants (no display, Display Pack, Display Pack 2).  The resulting images appear in `kits/`.

Flash the appropriate `.uf2` to your Pico:

1. Hold **BOOTSEL** while plugging in USB.  The Pico mounts as a mass-storage drive.
2. Copy the `.uf2` to the drive:
   ```bash
   cp kits/picoos_D-v0.7.4.uf2 /media/$USER/RPI-RP2/
   ```
3. The Pico reboots automatically.

Connect to the shell via USB serial (115200 baud, or use `tools/console.py` from the picoOS repo).  At the `pico>` prompt:

```
pico> run myapp
run: started 'myapp' as PID 100 TID 4
myapp: started
myapp: tick
myapp: tick
...
```

Kill the app with `killproc <pid>` (find the PID with `ps`; apps started with `run` get PIDs 100–199). PIDs 1–9 are the kernel range and cannot be killed.

---

## Building with the picoOS built-in demo apps

The picoOS repo ships demonstration apps — **producer**, **consumer** and **sensor** (inter-process communication with message queues and semaphores), **pi** (a dual-core Monte Carlo benchmark) and **hwtest** (the device side of the hardware test suite).  These are useful for smoke-testing the kernel on new hardware or as reference code.

The project `CMakeLists.txt` exposes a project-owned flag `MYPROJECT_DEMO` (rename this to match your project).  Pass it to `cmake` to swap in the picoOS demo apps:

```bash
cmake -B build_pico_demo \
      -DPICO_SDK_PATH="$HOME/workspace/pico-sdk" \
      -DPICO_BOARD=pico \
      -DPICOOS_DISPLAY_ENABLE=ON \
      -DMYPROJECT_DEMO=ON
make -j$(nproc) -C build_pico_demo
```

When `MYPROJECT_DEMO=ON`:
- `picoOS/src/apps/demo.c` is compiled (defines `app_table[]` with the demo apps).
- Your project's `apps/app_table.c` is **not** compiled — `PICOOS_APP_SOURCES` is not set.
- The shell `run` command offers `producer`, `consumer`, `sensor`, `pi` and `hwtest`.

On WiFi boards (`picow`, `pico2w`) the `scantest` on-device test is also included.

To add a `demo` target to your `build` script:

```bash
case "${1:-all}" in
    all)   BOARDS="pico picow pico2 pico2w" ;;
    pico)  BOARDS="pico picow" ;;
    pico2) BOARDS="pico2 pico2w" ;;
    demo)
        cmake -B build_pico_demo  -DPICO_SDK_PATH="$SDK" -DPICO_BOARD=pico  \
              -DPICOOS_DISPLAY_ENABLE=ON -DMYPROJECT_DEMO=ON
        make -j"$JOBS" -C build_pico_demo
        cmake -B build_pico2_demo -DPICO_SDK_PATH="$SDK" -DPICO_BOARD=pico2 \
              -DPICOOS_DISPLAY_ENABLE=ON -DMYPROJECT_DEMO=ON
        make -j"$JOBS" -C build_pico2_demo
        cp -f build_*_demo/picoOS/src/*.uf2 kits/
        exit 0
        ;;
    *)     echo "Usage: $0 [all|pico|pico2|demo]" >&2; exit 1 ;;
esac
```

---

## Adding more applications

1. **Create the source file** — `apps/newapp.c` with a `void newapp_entry(void *arg)` function.
2. **Create the header** — `apps/newapp.h` declaring `void newapp_entry(void *arg)`.
3. **Register it** — add a row to `app_table[]` in `apps/app_table.c`:
   ```c
   { "newapp", newapp_entry, 4u, 0u },
   ```
4. **Add it to the build** — append the source file to `PICOOS_APP_SOURCES` in `CMakeLists.txt`:
   ```cmake
   set(PICOOS_APP_SOURCES
       ${CMAKE_CURRENT_SOURCE_DIR}/apps/app_table.c
       ${CMAKE_CURRENT_SOURCE_DIR}/apps/myapp.c
       ${CMAKE_CURRENT_SOURCE_DIR}/apps/newapp.c   # ← new
   )
   ```
5. **Rebuild** — run `./build pico` (or your target board).  The new app appears in the list printed by `run` with no arguments and can be launched with `run newapp`.

---

## Keeping picoOS up to date

To pull the latest picoOS fixes into your project:

```bash
cd picoOS
git fetch origin
git checkout main
git pull
cd ..
git add picoOS
git commit -m "Update picoOS submodule to latest main"
```

To bring a collaborator's machine in sync after a submodule pointer update:

```bash
git pull
git submodule update --init
```

---

## The 10% case: making a kernel change

When a project needs a kernel change, always work on a named branch in the picoOS repo — never leave the submodule with uncommitted changes.

```bash
# 1. Create a feature branch inside the submodule
cd picoOS
git checkout -b feature/myproject-xyz
# edit kernel files, then:
git commit -am "Add interrupt priority override for myproject"
git push origin feature/myproject-xyz

# 2. Record the new submodule pointer in your project
cd ..
git add picoOS
git commit -m "Pin picoOS to kernel feature branch"
```

Update `.gitmodules` so collaborators know which branch to pull from:

```
[submodule "picoOS"]
    path   = picoOS
    branch = feature/myproject-xyz
    url    = https://github.com/JeffCurless/picoOS.git
```

**Keeping in sync as picoOS main advances:**

```bash
cd picoOS
git fetch origin
git rebase origin/main
git push --force-with-lease origin feature/myproject-xyz
cd ..
git add picoOS
git commit -m "Rebase picoOS feature branch onto updated main"
```

**When the feature is merged upstream:**

```bash
cd picoOS
git checkout main && git pull
cd ..
# restore branch field in .gitmodules to "main"
git add .gitmodules picoOS
git commit -m "Return picoOS submodule to main (feature upstreamed)"
```

---

## Extending WiFi and Bluetooth

picoOS does what every project needs: it starts the radio, scans, joins and leaves
networks, runs the board's own network, and turns Bluetooth on and off.  What only your
project needs, such as a Bluetooth game controller or a UDP protocol, goes in your
project, in a driver that uses BTstack or lwIP directly.

Keep that code in a layer of its own.  Your apps should call your driver, not BTstack or
lwIP.  Two working examples:

| Project | Driver | What it adds |
|---------|--------|--------------|
| XRP | `src/xrp/gamepad.c` | A Bluetooth game controller: Classic and LE, pairing, `/dev/gamepad` |
| picoCluster | `cluster/net.c` | UDP to one board, with larger packets than `wifi_mcast_*` |

### 1. Make room

picoOS sizes BTstack for scanning only, with no connections at all, and lwIP for its own
few sockets.  Put the settings your driver needs in a header of your own, and name it
before `add_subdirectory(picoOS/src)`.  The paths must be absolute:

```cmake
set(PICOOS_BTSTACK_CONFIG ${CMAKE_CURRENT_SOURCE_DIR}/src/my_btstack_config.h)
set(PICOOS_LWIP_CONFIG    ${CMAKE_CURRENT_SOURCE_DIR}/src/my_lwip_config.h)
```

```c
/* my_btstack_config.h: one LE connection */
#define HCI_ACL_PAYLOAD_SIZE        (255 + 4)
#define MAX_NR_HCI_CONNECTIONS      1
#define MAX_NR_GATT_CLIENTS         1
```

Yours is read first.  It can replace every setting that is inside an `#ifndef` in
`picoOS/src/btstack_config.h` or `picoOS/src/lwipopts.h`, and add others.

### 2. Set up before the radio starts (Bluetooth)

BTstack's protocols must be set up before Bluetooth is powered on, which is long before
`picoos_project_init()`.  Define `picoos_bt_setup()`, and picoOS calls it at the right time:

```c
#include "kernel/arch.h"
#include "kernel/bluetooth.h"
#include "btstack.h"

void picoos_bt_setup(void)
{
    l2cap_init();
    sm_init();
    gatt_client_init();
    my_events.callback = my_handler;
    hci_add_event_handler(&my_events);
}
```

No thread runs yet: do not sleep, take a lock or register a device here.  Shell commands
and devices belong in `picoos_project_init()`.

### 3. Take the lock

Every call to BTstack, lwIP or the CYW43 driver from a thread goes between
`wifi_lwip_begin()` and `wifi_lwip_end()` (`kernel/wifi.h`), never
`cyw43_arch_lwip_begin/end()`.  Callbacks already run under that lock, in an interrupt on
core 0: keep them short, and do not call `wifi_lwip_begin()`, sleep or print in them.

### 4. Share the radio (Bluetooth)

To look for a device, claim the radio first, so that `bt scan` and apps that scan do not
get in the way:

```c
wifi_lwip_begin();
int rc = bt_claim("my driver");         /* shown to users */
if (rc == 0) { gap_start_scan(); }
wifi_lwip_end();
/* ... found it, or gave up, usually in a callback: */
gap_stop_scan();
bt_release("my driver");
```

You do not need the claim to stay connected, only to search.

### 5. Survive `bt off`

`bt_power(false)` can turn Bluetooth off at any time.  It takes back a claim and closes
the connections.  In your event handler, treat `BTSTACK_EVENT_STATE` with `HCI_STATE_OFF`
as "everything is gone", and `HCI_STATE_WORKING` as "start afresh".  What
`picoos_bt_setup()` did is still in place.  If you start inquiries or scans from a
callback, check `bt_claimed_by()` first.

### 6. Offer it as a device (optional)

`dev_register()` and `vfs_mount_dev()` give your driver a path such as `/dev/gamepad`: see
"Devices of your own" in [picoOS_API.md](picoOS_API.md#devices-of-your-own).

---

## Final project structure

After completing all steps your project directory looks like this:

```
myproject/
├── .gitignore
├── .gitmodules
├── CMakeLists.txt
├── pico_sdk_import.cmake
├── build                   ← build script
├── clean                   ← clean script
├── picoOS/                 ← git submodule (do not edit directly)
│   └── src/ ...
├── apps/
│   ├── app_table.c         ← app registry
│   ├── myapp.h
│   └── myapp.c
└── kits/                   ← built .uf2 images (gitignored)
```
