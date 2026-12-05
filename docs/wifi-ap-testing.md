# Testing the access point's DHCP server and the WiFi console

How to test the 0.7.3 changes to the board's own WiFi network (`wifi ap`):

- **#52, the DHCP server.** It gives a new computer only the address of a computer that
  has left the network. It sets aside an address a computer declined.
- **#53, the WiFi console.** When a connection starts or ends, the shell drops a line it
  was reading. A new computer never gets input the one before it left unread.
  `console.py --host` notices a board that was reset or switched off.
- **`wifi ap leases`**, the command that shows the DHCP server's table.

Parts 1 and 2 run on any computer with a board on USB. Part 3 needs a computer joined to
the board's network. Write each result in the table in part 4.

---

## Part 1: host tests (no board)

```bash
./build tests        # all 10 programs; test_dhcpd and test_tools cover these changes
./build lint
```

| Test | Checks |
|------|--------|
| `dhcpd` → `more_computers_than_addresses` | No address for a ninth computer while all 8 are joined. The address of the computer that has been quiet longest among those that left is reused first. A released one is reused |
| `dhcpd` → `who_joined_is_not_known` | Before the board knows who has joined, it takes nobody's address, but still offers a computer its own |
| `dhcpd` → `a_declined_address` | A declined address is not offered again until it is the last one left. Nobody can ask for it |
| `dhcpd` → `damaged_packets` | 200 000 cut or garbled packets, with and without a joined list, under the address sanitizer |
| `tools` → `TcpKeepaliveTest` | `console.py --host` turns on TCP keepalive (5 s idle, 3 probes 3 s apart) |

**Pass:** `100% tests passed` and lint clean.

---

## Part 2: hardware suite (board on USB)

```bash
python3 hwtest/run.py --board picow  --variant D  --slow   # Pico W + Display Pack
python3 hwtest/run.py --board pico2w --variant ND --slow   # Pico 2 W
```

`test_00_smoke.test_access_point` starts the network on channels 6 and 11. It checks
that `wifi ap leases` lists 8 free addresses, .10 to .17, and that the command reports
"Access point off" once the network is stopped. Every test types its commands into the
shell, so all of them go through the new `shell_readline()`.

**Pass:** no failures. Two skips are expected: `test_scan_keeps_connection` (needs
`HWTEST_SSID`) and, without a display, `test_button_apps`.

---

## Part 3: over the radio

### Setup

You need:

- **The board,** on USB, with a 0.7.3 kit for a WiFi board, e.g.
  `kits/pico2wos-v0.7.3.uf2`. Not Pico W + Display Pack 2: it is built without the
  access point. Keep a USB console open on it: `python3 tools/console.py`.
- **A Linux computer with a second WiFi interface** (a USB WiFi adapter), so that its
  own network stays up. Below, that interface is `wlan1`. Any computer or phone can do
  the cases that need no commands.
- **Optional:** a second client device (laptop, phone, Raspberry Pi) for cases D3 and D4.
  For D6, a device that checks an address before using it (Windows and macOS do; most
  Linux clients do not by default).

Start the network from the USB console:

```
pico> wifi ap picoOS-test testpass1 6
Access point on: 192.168.77.1 port 7777, 0 joined, console free
```

On the Linux computer, make a connection profile for it once:

```bash
nmcli dev wifi connect picoOS-test password testpass1 ifname wlan1
nmcli -f GENERAL.CONNECTION dev show wlan1      # the profile's name, below: picoOS-test
```

Useful commands for the cases:

```bash
nmcli con up picoOS-test ifname wlan1              # join (and ask DHCP)
nmcli con down picoOS-test                         # leave
ip -4 addr show wlan1                              # the address it got
ip link show wlan1                                 # its MAC address
# A new random MAC address at each join: each one looks like a new computer.
nmcli con modify picoOS-test 802-11-wireless.cloned-mac-address random
# Back to the adapter's own address:
nmcli con modify picoOS-test 802-11-wireless.cloned-mac-address permanent
```

After every step, run `wifi ap leases` on the USB console. Copy its output into your
notes when a case fails.

### DHCP cases (#52)

**D1. A computer joins.**
1. `nmcli con up picoOS-test ifname wlan1` (permanent MAC).
2. Expect: `wlan1` gets 192.168.77.10/24. `wifi ap leases` shows .10 with that MAC,
   AGE 0, `joined` (`?` for about the first second after `wifi ap`).
3. `nmcli con down picoOS-test`, wait 2 s, `wifi ap leases`. Expect: .10 is now `left`.
4. `nmcli con up …` again. Expect: .10 again, `joined`.

**D2. The leases of computers that left are reused, oldest first.**
1. `nmcli con down picoOS-test`, then set the profile to `random` (above).
2. Join and leave 8 times: `nmcli con up …`, note the address, `nmcli con down …`.
   Each new MAC is a new computer. Expect: .11 to .17 for the first 7, since D1 still
   holds .10. The 8th finds no free address and takes over D1's .10, which has been
   quiet longest.
3. `wifi ap leases`: 8 leases, all `left`; the largest AGE is on .11.
4. Join once more. Expect: .11. `wifi ap leases` shows it with the new MAC, `joined`,
   AGE 0.

**D3. A joined computer keeps its address (the #52 bug).** Needs the second device.
1. With the access point freshly started (`wifi ap off`, then `wifi ap picoOS-test
   testpass1 6`), join the second device first and leave it joined. It gets .10.
2. On `wlan1` (random MAC), join and leave 8 times as in D2, then join once more.
3. Expect: the second device's lease has the largest AGE, but it is `joined`, so it is
   never taken over. `wlan1` gets the oldest `left` one each time. The second device
   keeps .10 throughout: check its address, and `ping 192.168.77.1` from it.
4. Before 0.7.3, step 2's ninth join took .10 from the second device.

**D4. Every address held by a computer still here (optional).** Needs 9 devices at once,
and the radio must allow that many. Join 8; the ninth gets no address (it times out, or
falls back to a 169.254 address). If the radio turns a device away before DHCP, the
board's station limit was reached first. Note how many joined and skip the rest of D4.

**D5. Right after start.**
1. `wifi ap off`, then `wifi ap picoOS-test testpass1 6`, and run `wifi ap leases` at
   once. Expect: 8 free (within the first second, any used lease would show `?`).
2. Join with `wlan1` straight away. Expect: .10, as in D1. A new computer needs no
   takeover while free addresses are left, so this works before the board knows who
   has joined.

**D6. A declined address (#52).** Needs a device you can give a fixed address, and a
client that checks addresses.
1. Fresh access point. Join the fixed device with the static address 192.168.77.10/24
   (no gateway). It does not ask the DHCP server, so the server does not know about it.
2. Join the checking client (Windows or macOS) with DHCP. The server offers .10. The
   client finds it in use, declines it, and asks again.
3. Expect: the client ends up with .11. `wifi ap leases` shows .10 `declined` with no
   MAC, and .11 with the client's MAC.
4. Before 0.7.3, the client was offered .10 again and again.
5. If the client takes .10 without checking, step 2 shows nothing. Try another client.
   Some Linux clients check when NetworkManager's `ipv4.dad-timeout` is set, but this
   was not confirmed.

### WiFi console cases (#53)

Join with `wlan1` as in D1 and connect from that computer:

```bash
python3 tools/console.py --host 192.168.77.1
```

Keep the USB console open too. Output goes to both.

**C1. A half-typed line is dropped.**
1. On the WiFi console type `ech` (no Enter). Close `console.py` with Ctrl-C.
2. Reconnect and type `help` + Enter.
3. Expect: `help` runs. Before 0.7.3: `Unknown command: 'echhelp'`. The USB console
   shows a fresh `pico> ` prompt at each disconnect and connect.

**C2. `fs write` ends when its connection does.**
1. On the WiFi console: `fs write t.txt`, then type two lines, each with Enter.
2. Type a third line without Enter, then close `console.py`.
3. Expect, on the USB console:
   `fs write: input ended (WiFi console connection changed)`, then
   `fs write: wrote N bytes to 't.txt'`. `cat t.txt` shows the two complete lines only.
4. Reconnect and type `ls`. Expect: it runs as a command and does not go into the file.

**C3. Unread input is not passed on.**
1. From the WiFi console run a command that keeps the shell busy for a few seconds,
   e.g. `wifi scan`. (`run` does not: it starts the app and returns.) While it runs,
   type `ls` + Enter, and close `console.py` before the command ends.
2. Reconnect at once, before the command ends.
3. Expect: when the command ends, `ls` does not run. The new computer gets a prompt
   and nothing else.
4. Without step 2, the old input still runs after the command ends. That is intended:
   a computer may send a command and then hang up.

**C4. A USB line is dropped when a WiFi computer connects.**
1. On the USB console type `inf` (no Enter).
2. Connect `console.py --host` from the other computer.
3. Expect: the USB console shows a new prompt. Typing `o` + Enter gives
   `Unknown command: 'o'`. This is how it is meant to work.

**C5. `console.py --host` notices a board that is gone.**
1. Leave `console.py --host` connected and idle.
2. Unplug the board's USB, or press reset if it has a button.
3. Expect: within about 15 s, without typing anything, `console.py` reports the lost
   connection and starts waiting to reconnect. Before 0.7.3 it waited until a key
   was pressed.
4. Plug the board back in and run `wifi ap picoOS-test testpass1 6` over USB.
   `wlan1` joins again by itself. Expect: `console.py` reconnects.

**C6. Another computer is still turned away.** Connect `console.py --host` from a second
computer while the first is connected. Expect: `[another computer is connected]` and
the connection closes. The first computer's session goes on unaffected, with no new
prompt.

---

## Part 4: results

Copy this table into the commit message's "Tested:" and "Not tested:" lines.

| Case | Board | Result | Notes |
|------|-------|--------|-------|
| Part 1, host tests | — | Pass | all 10 programs, lint clean |
| Part 2, Pico W + Display Pack | picow D | Pass | 56 passed, 1 skipped |
| Part 2, Pico 2 W | pico2w ND | Pass | 55 passed, 2 skipped |
| D1 a computer joins | Pico W | Pass | 0.7.3 (265267b), 2026-12-05 |
| D2 leases of those who left reused | Pico W | Pass | 0.7.3 (265267b), 2026-12-05 |
| D3 a joined computer keeps its address | Pico W | Pass | 0.7.3 (265267b), 2026-12-05 |
| D4 all joined (optional) | Pico W | Pass | 0.7.3 (265267b), 2026-12-05 |
| D5 right after start | Pico W | Pass | 0.7.3 (265267b), 2026-12-05 |
| D6 declined address | Pico W | Pass | 0.7.3 (265267b), 2026-12-05 |
| C1 half-typed line | Pico W | Pass | 0.7.3 (265267b), 2026-12-05 |
| C2 `fs write` cut off | Pico W | Pass | 0.7.3 (265267b), 2026-12-05 |
| C3 unread input | Pico W | Pass | 0.7.3 (265267b), 2026-12-05 |
| C4 USB line dropped | Pico W | Pass | 0.7.3 (265267b), 2026-12-05 |
| C5 `--host` notices a gone board | Pico W | Pass | 0.7.3 (265267b), 2026-12-05 |
| C6 second computer turned away | Pico W | Pass | 0.7.3 (265267b), 2026-12-05 |
