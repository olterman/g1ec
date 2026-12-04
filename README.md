# g1ec — Linux fan / RGB control for the TECNO MEGA MINI GAMING G1

A Linux driver, CLI and small GTK4 GUI for the TECNO MEGA MINI GAMING G1
(board `G01RA`, also sold as the GEEKOM MEGAMINI G1). It talks to the same
embedded controller (EC) the Windows vendor tool talks to and controls both
fans plus the RGB backlight. It is built from the reverse-engineering in
[`vlinkevych/megamini-g1-toolkit`](https://github.com/vlinkevych/megamini-g1-toolkit)
(MIT).

Verified on the target machine (board `G01RA`, BIOS 2.24):

* `g1ec probe` reports score 11/11 and sane fan and temperature values.
* Fan 1 at 50 % → 1661 RPM, at 25 % → 1043 RPM; auto returns to the board curve.
* `g1ec_hwmon.ko` registers `g1ec-isa-0000` with both fans, both PWM channels,
  CPU/PD temperatures and the RGB on/off bit.
* The `g1ecd` + GTK4 path is covered by an end-to-end test against a fake
  hwmon directory and a private session bus.

Layout: `g1ec.c` (CLI), `daemon/` (`g1ecd` D-Bus service), `gui/` (GTK4 app),
`kmod/` (hwmon driver), `tests/`.

The front LCD is a separate subsystem and is not handled here. See
[Still missing](#still-missing).

## What was reused, and what was not

Reused (the valuable part):

| From the Windows toolkit | Used here |
|---|---|
| EC indexed-register protocol: `0x80` = read, `0x81` = write, address/value on the data port, IBF/OBF handshake on the command port | `ec_read()` / `ec_write()` in `g1ec.c` and `kmod/g1ec_hwmon.c` |
| Vendor port pair: command `0x6C`, data `0x68` ("EC2" interface) | default `--pair ec2` |
| Register map (fan RPM, debug mode, duty, temps, RGB) | constants at the top of both sources |
| Fan curve (`AutoFanController.cs`): max of a CPU curve and a board curve, fast ramp-up, 5 %/tick ramp-down, 100 % failsafe | `cmd_smart()` in `g1ec.c` |
| Fan 1 = intake, fan 2 = radiator | CLI labels and hwmon channels |

Not reused:

* `driver/inpoutx64.dll` — a Windows kernel driver (InpOut32 port). It is
  binary-only, Windows-specific and cannot be loaded on Linux. Everything it
  does for this app is 2 instructions on x86 (`in`/`out`).
* WPF UI, tray app, LibreHardwareMonitor/PawnIO sensors. On Linux `coretemp`,
  `nvme`, `spd5118`, `acpitz` etc. already cover the rest.

## How it reaches the EC on Linux

The EC has two host interfaces:

* **ACPI EC**: command `0x66`, data `0x62`. The kernel owns it (`PNP0C09:00`,
  `CONFIG_ACPI_EC=y`) and `ec_sys` exposes it. The Windows vendor tool does
  **not** use it.
* **Vendor EC2**: command `0x6C`, data `0x68`. This is what
  `ECProbe.Core/Ec/EcConfig.cs` uses by default and what this project uses.
  No kernel driver claims those ports.

The CLI uses `ioperm()` + `inb`/`outb` as root, with a `/dev/port` fallback.
The kernel module uses `request_muxed_region(0x68, 8, ...)` and the same
`inb`/`outb` handshake.

Kernel lockdown must not be in integrity/confidentiality mode (`cat
/sys/kernel/security/lockdown`; this machine reports `none`).

If EC2 ever stops responding, the fallback experiment is to load `ec_sys` with
`write_support=1` and read `/sys/kernel/debug/ec/ec0/io` at offsets
`0x9A`/`0x9B` to see whether the ACPI path exposes the same register space. Do
that read-only first; `ec_sys` writes bypass ACPI and are riskier.

## Build and probe

```sh
make
sudo ./g1ec probe          # read-only: identify EC + print known registers
sudo ./g1ec probe --dump   # full 0x00-0xFF register dump
sudo ./g1ec status         # temps, RPM, current mode/duty, RGB
```

Expected on a G1 at idle: CPU/PD temperatures in the 30–60 °C range, both fan
RPMs non-zero and under ~6000, RGB state 0 or 1. If the detection score is
below 4/11, **stop** — the register map does not match this unit.

## Userspace CLI

```sh
sudo ./g1ec fan 1 40       # intake, 40 % manual
sudo ./g1ec fan 2 60       # radiator, 60 % manual
sudo ./g1ec fan 1 auto     # intake back to the board curve
sudo ./g1ec boost          # both 100 %
sudo ./g1ec rgb off        # backlight off (also: on, toggle)
sudo ./g1ec restore        # both fans back to the board curve
```

The write sequence is exactly the vendor one: set the fan's debug-mode
register to `1`, then write the duty register; "auto" writes `0` to both.

Read-only analysis:

```sh
sudo ./g1ec watch 30 300             # which EC registers change over time
sudo ./g1ec trace 0x1e,0x1f 20 100    # values of specific registers
```

## Kernel driver (recommended for fancontrol/CoolerControl)

`kmod/` contains an out-of-tree hwmon driver. It exposes:

```
fan1_input    intake fan RPM          (0x9A/0x9B)
fan2_input    radiator fan RPM        (0x9C/0x9D)
pwm1, pwm2    duty, 0-255 (0-100 %)    (0xA1, 0xA3)
pwm1_enable   0 = board auto, 1 = manual (0xA0)
pwm2_enable   0 = board auto, 1 = manual (0xA2)
temp1_input   CPU sensor, mC          (0x72)
temp2_input   power-delivery sensor, mC (0x77)
rgb_backlight 0/1, driver-specific attribute (0x2C)
```

Build and load for the running kernel:

```sh
make kmod
sudo insmod kmod/g1ec_hwmon.ko
grep -l g1ec /sys/class/hwmon/*/name
sensors
```

Use the `hwmonN` directory that matched:

```sh
H=/sys/class/hwmon/hwmonN
cat $H/fan1_input $H/fan2_input $H/temp1_input $H/temp2_input
cat $H/pwm1_enable                    # 0 auto, 1 manual

sudo sh -c "echo 1 > $H/pwm1_enable"  # manual, defaults to 50 %
sudo sh -c "echo 64 > $H/pwm1"        # 25 %
sudo sh -c "echo 0 > $H/pwm1_enable"  # back to the board curve

cat $H/rgb_backlight
sudo sh -c "echo 0 > $H/rgb_backlight"
sudo sh -c "echo 1 > $H/rgb_backlight"
```

`pwm1` reads 0 while `pwm1_enable` is 0: in auto mode the EC owns the duty and
its duty register is zero, so 0 % in `sensors` does not mean the fan is
stopped. After returning to auto the EC can briefly overshoot (3080 RPM was
observed at 47 °C for a few seconds) before settling back to the board curve.

The module resets both fans to the board curve on remove, suspend and probe
failure. Do **not** run `g1ec smart` (or any other `g1ec` write command) while
it is loaded — both own the same EC.

### Install at boot

```sh
sudo make install-kmod
sudo modprobe g1ec_hwmon
```

This runs `modules_install` + `depmod` and installs
`/etc/modules-load.d/g1ec_hwmon.conf`. Depending on the kernel build the
module lands under `updates/` (Arch: `updates/g1ec_hwmon.ko.zst`) or `extra/`.
Verify with:

```sh
find /lib/modules/$(uname -r) -name 'g1ec_hwmon.ko*'
```

To undo it:

```sh
sudo make uninstall-kmod
```

### DKMS

`dkms` is installed on this machine (3.4.5). To move from the manual install to
DKMS without leaving two copies behind:

```sh
sudo modprobe -r g1ec_hwmon
sudo make uninstall-kmod
sudo make dkms-install
sudo modprobe g1ec_hwmon
dkms status
```

`make dkms-install` adds the source to DKMS, builds it for the running kernel,
and reinstalls `/etc/modules-load.d/g1ec_hwmon.conf`. `dkms status` should then
show `g1ec-hwmon/0.1.0, <kernel>: installed`.

DKMS copies the source tree when it is added, so after editing
`kmod/g1ec_hwmon.c` use:

```sh
sudo make dkms-remove
sudo make dkms-install
```

To remove it entirely:

```sh
sudo make dkms-remove
```

For Secure Boot, sign and enroll the module the usual way.

## GUI (GTK4)

`daemon/` contains `g1ecd`, a small root D-Bus service, and `gui/` contains the
GTK4 app. The GUI runs as your normal user: it reads telemetry from
`/sys/class/hwmon/...` and sends writes to `g1ecd`, which is the only process
that writes the hwmon files. The service requires the kernel module.

Dependencies on Arch:

```sh
sudo pacman -S python-gobject gtk4
```

Install and start:

```sh
sudo make install-app
sudo systemctl daemon-reload
sudo systemctl enable --now g1ecd
sudo systemctl reload dbus      # load the new system-bus policy; or reboot
g1ec-gui
```

The D-Bus policy allows members of `wheel` and `gamemode`. If your user is in
neither, edit `daemon/io.github.olterman.g1ec.conf` and `ALLOWED_GROUPS` in
`daemon/g1ecd.py` before installing.

The window has Auto / Smart / Boost, per-fan Manual switches, live RPM and
CPU/PD temperatures, and the case-lighting switch. The daemon restores the
board curve on stop and implements the 95 °C CPU / 85 °C PD failsafe. Do not run
`g1ec.service`, `fancontrol` or CoolerControl at the same time as `g1ecd`.

Run from the source tree instead of installing:

```sh
sudo ./daemon/g1ecd.py          # root, system bus
./gui/g1ec-gui.py               # normal user
```

The system-bus policy must already be installed for the second command to be
allowed to call the daemon.

## State persistence

`g1ecd` saves your last control choice in `/var/lib/g1ec/state.json` and
restores it when the service starts after a reboot.

It stores the global mode (`auto`, `smart`, `boost`), any per-fan manual duty,
and the RGB backlight state. The kernel module itself always probes into Auto;
`g1ecd` applies the saved choice a moment later.

- Selecting **Auto** is saved too, so Auto becomes the boot default.
- Manual duties are clamped to 1–100 % when restored.
- The thermal failsafe is not persisted; it is re-evaluated from live
  temperatures.
- `g1ecd` still returns the fans to the board curve when it stops; the saved
  choice is restored on the next start/reboot.
- To reset, stop `g1ecd`, delete `/var/lib/g1ec/state.json`, and start it again
  (or select Auto, which overwrites the file with Auto).
- systemd creates `/var/lib/g1ec` via `StateDirectory=g1ec`; the state file is
  root-owned, mode 0600.

After updating the daemon and unit:

```sh
sudo make install-app
sudo systemctl daemon-reload
sudo systemctl restart g1ecd
```

If no state file exists yet, the first start comes up in Auto; set your
preferred mode once and it will persist from then on.

## Tests

```sh
dbus-run-session -- python3 tests/test_g1ecd.py
dbus-run-session -- python3 tests/test_persist.py
```

This starts `g1ecd` against a temporary fake hwmon directory on a private
session bus, exercises the D-Bus API, drives the GTK4 client, and checks that
SIGTERM returns both fans to auto. The GUI half needs a graphical session; it
is skipped if neither `DISPLAY` nor `WAYLAND_DISPLAY` is set.

## Userspace smart-curve daemon (no GUI, no kernel module)

```sh
sudo ./g1ec smart --interval 2
```

Runs the ported curve in the foreground and restores the board curve on
Ctrl-C/SIGTERM. A systemd unit is included:

```sh
sudo make install
sudo systemctl daemon-reload
sudo systemctl enable --now g1ec.service
```

The unit runs `g1ec restore` as `ExecStopPost`. A `SIGKILL` (or hard power loss)
skips cleanup — the fans stay in manual mode until `g1ec restore` runs or the
machine reboots. Use this **or** the kernel module, not both.

## Safety

* `probe` and `status` are read-only. Run `probe` before anything else.
* EC registers are undocumented and were reverse-engineered on one unit
  (board `G01RA`, BIOS 2.24). A wrong write is not guaranteed to be harmless.
* Don't run `g1ec fan N 0`: 0 % can stop a fan. The Windows app treats slider 0
  as "auto" for this reason; here `auto` is explicit.
* Keep the machine under light load for the first manual write, watch
  `g1ec status` / `sensors`, and be ready to run `g1ec restore` or power off.
* Only fan 1, fan 2 and the RGB **on/off** bit are mapped. Colour/effect
  control is not in the Windows toolkit's register map either.

## Still missing

* **Front LCD.** It is a separate FreqChip screen module (`ffaa:5555`,
  CDC-ACM, `/dev/ttyACM0`) showing the TECNO idle logo. It does not answer the
  known FreqChip/Flydigi OTA handshake at 921600, so its normal-mode protocol
  is still unknown. The vendor Windows app needs to be captured (or extracted
  from the GEEKOM `Install.wim`) before a Linux LCD daemon can be written.
* **RGB colours/effects.** Only the on/off bit at `0x2C` is exposed. The strips
  run a firmware-generated rainbow; a focused scan of `0x00`–`0x3F` while it was
  cycling found no lighting registers. The changing `0x1E`–`0x21` are fan-RPM
  mirrors and keep moving with the strips off. Colour control would need a
  hardware or LED-controller-firmware route, not an EC register.
* **Board/charger/DTS temperatures.** `0x73`, `0x76`, `0x78`, `0x79` read 0 on
  this unit, so they are not exposed.
* **BIOS Quiet/Normal/Performance profile.** `0x7A` looks like a candidate but
  its value mapping was never confirmed.

## Register map

| Register | Purpose |
|---|---|
| `0x1E` / `0x1F` | fan 1 RPM, alternate 16-bit view (matches `0x9A`/`0x9B`) |
| `0x20` / `0x21` | fan 2 RPM, alternate 16-bit view (matches `0x9C`/`0x9D`) |
| `0x2C` | RGB backlight on/off |
| `0x72` | CPU sensor temperature, °C |
| `0x73` | board/ambient temperature, °C (0 on this unit) |
| `0x76` | charger sensor temperature, °C (0 on this unit) |
| `0x77` | power-delivery sensor temperature, °C |
| `0x78` | battery temperature, °C (0 on this unit) |
| `0x79` | CPU DTS temperature, °C (unreliable/0 on this unit) |
| `0x9A` / `0x9B` | fan 1 (intake) RPM, high/low |
| `0x9C` / `0x9D` | fan 2 (radiator) RPM, high/low |
| `0xA0` / `0xA1` | fan 1 debug mode / duty % |
| `0xA2` / `0xA3` | fan 2 debug mode / duty % |
| `0xBB` / `0xBC` | fan 1 target RPM, high/low |
| `0xBD` / `0xBE` | fan 2 target RPM, high/low |

## License

The userspace code is MIT (see `LICENSE`) and derives from the MIT-licensed
G1 Toolkit. The kernel module is `GPL-2.0-or-later` (SPDX header in
`kmod/g1ec_hwmon.c`; full text in `COPYING`), as required for kernel code; the
MIT terms are compatible with that relicensing. Keep the upstream attribution.
