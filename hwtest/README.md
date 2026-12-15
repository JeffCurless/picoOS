# picoOS hardware tests

These tests run on a real board. The runner flashes a kit with
`picotool load <kit> --force`, then drives the picoOS shell over USB serial
and checks what it prints. The host unit tests (`./build tests`) cover the
kernel's logic. These tests cover what only shows up on hardware: two cores,
real flash, USB, and the radio.

For now the target is a **Pico W with a Display Pack** (`picowos_D` kits).
Other boards work with `--board`/`--variant`, and tests that need a feature
the kit lacks are skipped.

## Running

```bash
./build pico                         # or ./build — makes kits/picowos_D-v*.uf2
python3 hwtest/run.py                # flash the newest picowos_D kit, run everything
python3 hwtest/run.py --no-flash     # test what the board already runs
python3 hwtest/run.py -k kill        # only tests whose name contains "kill"
python3 hwtest/run.py --kit kits/picowos_D-v0.4.8.uf2
python3 hwtest/run.py -v             # echo the device output live
python3 hwtest/run.py --slow         # also run slow tests (scantest, ~75 s)
python3 hwtest/run.py --list
python3 hwtest/run.py --kit builds/<dir>/src/<kit>.uf2   # e.g. a PICOOS_LOCK_DEBUG build
```

Requirements:
- `pyserial`
- picotool 2.3.0 on `PATH` (see `docs/setup.md`)
- the board running picoOS, or in BOOTSEL mode

Close any `tools/console.py` session first. The runner opens the port
exclusively, and `picotool --force` needs the board's USB reset interface.

Each run writes the full device output, with `### TEST …` markers, to
`hwtest/logs/<time>.log` (git-ignored). The exit status is 0 only if every
test passed or was skipped.

The tests create files named `hwt_*.txt` and delete them afterwards. A
`config.txt` on the board (for example `AUTORUN=`) is left alone.

## Files

| File | What it is |
|------|------------|
| `run.py` | Runner: picks and flashes the kit, connects, runs `test_*.py`, prints a summary |
| `pico.py` | `Pico`: flash, connect/reconnect, `cmd()`, `expect()`, parsed `threads()`/`ps()` |
| `harness.py` | `check()`, `@requires(...)`, `run_device_test()`, the `Context` each test gets |
| `test_00_smoke.py` | Version matches the kit, commands present, core threads running; a too-long network name is refused (#47); with `HWTEST_SSID`/`HWTEST_PASSWORD` set, a scan keeps the connection (#49; the log shows the password) |
| `test_10_fs.py` | `fs write`/`append`/`cat`/`rm`, multi-line write, a file surviving `reboot`, over-long names refused (#7), truncation surviving a reboot (#18), a full-length line keeping its newline (#39), other fds during a write and after a delete (#31, #8) |
| `test_15_upload.py` | `console.py --upload`: a file arrives unchanged, what the shell cannot store is refused, and a refused upload runs nothing (#50); a 21 KB file (several clusters) reads back before and after a reboot, and `rm` gives its space back (`ls` footer) |
| `test_20_kill.py` | A kill does not leak a held mutex or open files (#26), or a thread blocked on a primitive that is never signalled (#5), never hits another thread (#27), and is safe while the thread is being created (#55) |
| `test_25_wake.py` | A woken thread preempts a lower-priority one within a tick or two, and equal threads still take turns (#41) |
| `test_26_fpu.py` | FPU registers survive context switches and changes of core; only RP2350 can fail this (#57) |
| `test_26_current.py` | `CURRENT_TCB` stays right while a thread changes core (#42) |
| `test_27_flash_wake.py` | A thread that wakes during a flash erase does not leave core 1 halted (#43) |
| `test_28_print.py` | No output is lost when three threads print at once (#44) |
| `test_29_locks.py` | More spinlocks than hardware locks, locks held inside each other, and event-flag waiters that each wait for other flags (#13) |
| `test_30_stacks.py` | Runs every app that can run unattended, then reports each thread's peak stack use and a suggested `stack_size` |
| `test_40_gpio.py` | What `/dev/gpio` allows and refuses (#16, #32). **Drives GPIO 22**, which must have nothing connected |
| `test_41_api.py` | The app-facing API with good and bad arguments: every syscall (incl. an unknown number, bad fds, missing files, a free mutex, a kernel thread for `SYS_KILL`), the timer/flash ioctls and a bad device ID, `mqueue_try_*` on a full/empty queue, `kmalloc` refusals |
| `test_45_demo.py` | A waiting `consumer` gets messages from every `producer` started after it (#10) |
| `test_46_launch.py` | `run` arguments are freed (#34), an unknown app is reported, two runs of `pi` do not disturb each other (#19), and `AUTORUN=` and `BUTTONx=` lines are read (#23). Reboots, and puts an existing `config.txt` back |
| `test_90_panic.py` | A CPU fault on either core and a stack overflow halt the system with a message, also while threads print (#58, #22). On a `PICOOS_LOCK_DEBUG` build, a thread blocked on a mutex past the timeout halts it with a report naming the waiter, the holder and the line of each lock. Resets the board with `picotool reboot -f` |
| `../src/apps/hwtest.c` | Device side: `run hwtest <mode>` |

## Commands go in step with the shell, never on a timer

The shell reads a line, runs it, prints `pico> `, and only then reads the
next line. Input that arrives early is not lost. It sits in the USB buffer
until something reads the console, and that may not be the shell prompt:
`fs write <file>` reads lines into the file, and an app could read them too.
Sleeping between commands only makes this less likely, and the right sleep
changes whenever the board is busy.

So `Pico` never sends ahead of the shell:

- **`cmd(line)`** sends one line and returns once that command's prompt comes
  back. The next `cmd()` therefore always starts at an idle shell.
- **`sync()`** (run before every test) sends a unique token, `hwsyncN`, and
  waits for `Unknown command: 'hwsyncN'` followed by the prompt. An empty line
  is not enough. A line sent while the board was still booting can be
  answered *after* ours, and its stray prompt would end the next `cmd()`
  early. That really happened during development: `cat` came back empty after
  a reboot. The shell answers lines in order, so once the token's reply has
  arrived, nothing older is still pending. The `Unknown command` lines in the
  log are these tokens.
- **`start(line)` + `expect()`** handle commands that don't go straight back to
  `pico> `, such as `fs write <f>` (which prompts `> `). **`type_lines()`**
  then sends each line only after its prompt.
- **`expect(regex, since=mark)`** searches everything received since a mark.
  An app's line that arrived before you started waiting still matches.
  Output from other threads is mixed into command output, so tests search
  for what they need rather than comparing whole outputs.

## When the host is too slow: push the timing onto the device

Each `cmd()` round trip costs a few milliseconds. A test that needs two
events closer together than that, such as "kill it *while* it holds the
lock, then check the next instant", can't be timed from the host. The
`hwtest` app (`src/apps/hwtest.c`, built into every kit that has the demo
apps) handles those in two ways:

- **Self-checking modes** run the whole sequence on the board and print
  `[hwtest] <mode>: RESULT: PASS|FAIL`, plus one `ok`/`FAIL` line per check.
  The host only starts them and reads the verdict. Example: `kill-mutex`
  kills a thread while it holds a `kmutex` and checks that, right after the
  kill, the thread still exists, is `kill_pending`, and has `mutex_depth == 1`.
- **Holder modes** set up a state and hold it for seconds, or forever, and
  print the PID/TID the host needs. The window is wide, so host timing
  doesn't matter. Example: `holdfile` keeps `hwt_hold.txt` open for writing
  until it is killed.

| Mode | Kind | Does |
|------|------|------|
| `kill-mutex` | self-checking | a kill waits for `kmutex_unlock`; the mutex is free afterwards |
| `kill-file` | self-checking | a killed process's open file is committed and the write buffer freed |
| `kill-blocked` | self-checking | a thread killed while blocked on a semaphore, event flags, a queue (either side) or a mutex is freed at once; then `MAX_THREADS` + 8 kills in a row leak nothing (#5) |
| `kill-reuse` | self-checking | kills 1000 processes while their threads exit and other threads take over their TCBs, in a nearly full thread table so that slots are reused at once; none of those may die (#27) |
| `kill-new` | self-checking | kills 10,000 threads, each at the moment it can first be found; none may run or leak memory. Then checks that threads made for one core start there (#55) |
| `exit` | self-checking | 10,000 threads note their TID and end at once, half with `sys_exit()`, while the maker is interrupted at every tick; `SYS_THREAD_CREATE` must have returned that TID, and nothing may be left behind (#30, #56) |
| `gpio` | self-checking | bad arguments and system pins are refused; an unused pin works at once; a pin used by PWM is left alone (#16, #32). Drives GPIO 22 |
| `api` | self-checking | each syscall through `syscall_dispatch()`, `dev_ioctl()` on the timer, flash and console, `mqueue_try_*`, `kmutex_trylock` and `kmalloc`: what each must accept, and what it must refuse with an error. Creates and deletes `hwt_api.txt` |
| `wake` | self-checking | times wake-ups from a sleep and from a semaphore against busy lower-priority threads on each core (limit 2.5 ms), then checks that three equal busy threads share two cores fairly while being interrupted (#41) |
| `current` | self-checking | three threads keep changing core for 4 s and compare `CURRENT_TCB` with their own TCB (#42) |
| `flash-wake` | self-checking | writes 20 files from a low-priority thread while a high one wakes at every tick and checks that core 1 is still counting (#43) |
| `fs-longname` | self-checking | `vfs_open` refuses a 16-char name and makes no entry under its 15-char prefix (#7) |
| `fs-fds` | self-checking | another fd reads the committed file during a pending write; an fd left open on a deleted file fails instead of reading the next file (#31, #8) |
| `fpu` | self-checking | four threads keep values in `s0`-`s31` for 4 s while 1300 short threads that use the FPU come and go (#57) |
| `locks` | self-checking | 12 spinlocks, taken from both cores around a counter; the spinlocks of 8 mutexes held at once; a mutex that only its owner can unlock (#20); four event-flag waiters. Also prints what a mutex costs (#13) |
| `fault0`, `fault1` | host-checked | a thread on that core reads from a bad address while two others print: the system halts with a message (#58). Reset with `picotool reboot -f` |
| `overflow` | host-checked | the same for a stack overflow (#22) |
| `deadlock` | host-checked | `PICOOS_LOCK_DEBUG` builds only: the mode's thread keeps a mutex and `hwt-dlwait` blocks on it; after `PICOOS_LOCK_TIMEOUT_MS` the system halts with the deadlock report. Each side first prints its TID and the line of its `kmutex_lock()` |
| `print` | host-checked | three threads print 300 numbered lines each at once, on both cores; the host checks that each arrived whole and in order (#44) |
| `holdmutex` | holder | holds a mutex for 3 s, then releases it |
| `holdfile` | holder | keeps `hwt_hold.txt` open for writing, forever |
| `leakfile` | holder | writes `hwt_leak.txt` and exits without closing it |

`run hwtest` with no mode lists them.

## Stack measurement (`test_30_stacks.py`)

This file sizes `app_table[]` stacks from measurements. It resets the
records (`stacks reset`), then runs:
- the demo apps
- `pi` in both modes
- the `hwtest` modes
- a spread of shell commands, plus `wifi`/`bt scan` on W boards
- `scantest`, with `--slow`

`test_stack_report` then prints a table like this, and saves it to
`hwtest/logs/stacks-<time>.txt`:

```
thread            peak  size  use  seen  suggest  note
scantest          1264  2048  61%     1     1792  app_table[]
shell             1096  2048  53%     1     1536
pi                 608  2048  29%     2     1024  app_table[]
pi-worker           96  2048   4%     8      512
```

Short-lived threads, such as the `pi` workers, are gone before `threads`
could catch them. The measurement is therefore taken on the device:
`task_free_thread()` records each thread's high-water mark as it frees it,
keyed by thread name. The shell `stacks` command merges those records with
the live threads.

The suggested size is the peak plus a quarter (at least 256 B), rounded up
to 256 B. A reading only covers the paths that ran, so it is a lower bound,
and the margin is for the paths that didn't. The test fails if any thread
used more than 80% of its stack.

Run `-k test_30` (add `--slow` for `scantest`) to get a complete report.
`ctx.info()` is how a test adds lines like these under its result.

## Adding a test

Add a function `test_<name>(ctx)` to a `test_NN_<area>.py` file. Files run in
name order, and tests within a file run in source order.

```python
from harness import Context, check, requires

@requires("wifi")                      # skipped on kits without WiFi
def test_wifi_status(ctx: Context) -> None:
    out = ctx.pico.cmd("wifi status")
    check("WiFi state:" in out, "wifi status answers")
```

`run_device_test(ctx.pico, mode)` runs a self-checking `hwtest` mode and fails
unless it says PASS. Run `./build lint` after a change: pylint and mypy must pass.

`ctx` carries `pico`, `kit`, `version`, `board`, `variant` and `features`
(`wifi`, `ap`, `bt`, `display`, `led` from the kit's name; `slow` with `--slow`; `network` with `HWTEST_SSID`; `lockdebug` when `info` shows `Lock debug: on`), and
`ctx.info(text)` prints a report under the test's result. Use `check()` rather than `assert`. Delete
any files you create in a `finally:` block. If a test needs timing tighter
than a shell round trip, add a mode to `hwtest.c` rather than adding sleeps
on the host.
