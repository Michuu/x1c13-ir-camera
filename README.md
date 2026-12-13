# ThinkPad X1 Carbon Gen 13: IR camera (and colour camera) on Linux

Out-of-tree drivers that make both cameras of the **ThinkPad X1 Carbon Gen 13** with an **Intel Core
Ultra 200U (Arrow Lake, IPU6)** work on Linux, including the **IR face camera** for [Howdy](https://github.com/boltgolt/howdy) face login, without breaking the colour camera,
the privacy LED or the human-presence detection.

Tested on machine type **21NX** (Core Ultra 7 255U, BIOS N4MET31W 1.18). Gen 13 models with a Core
Ultra 200V (Lunar Lake) have an IPU7 instead and are **not** covered; the board table only matches
"ThinkPad X1 Carbon Gen 13", so check `dmesg` on other variants.

**Status (2026-12):** working daily on one laptop with Linux 6.18 (NixOS 26.05). Colour camera in
Snapshot/Zoom/browsers via libcamera + PipeWire; IR camera + IR LED for Howdy; presence detection keeps
working while no camera is in use. Use at your own risk: these modules *replace* in-kernel drivers. If
something goes wrong, boot your previous kernel/configuration; nothing here writes to firmware.

## Why it doesn't work out of the box

Both sensors sit behind a **Lattice NX33 "Intel CVS"** (Computer Vision Sensing) chip that also does
presence detection. The kernel has no driver for that chip in 6.18, and several facts Windows needs come
from Lenovo's INF files, not from ACPI:

1. **Both sensors share one CSI-2 port through the CVS**, which forwards one sensor at a time. Its output
   runs at **4 lanes × 960 Mbit/s** (`LatticeBPS=960000000`) whatever the sensor itself sends.
2. **The CVS re-tags the IR stream as virtual channel 2** (`VCID=2` in `vd55g0_extension_Lenovo.inf`).
   The receiver drops it unless it listens on VC 2.
3. **The IR sensor's ACPI `_DEP` omits the CVS** (the colour sensor's lists it), so the stock ipu-bridge
   registers the two sensors as separate cameras on the same port and fails with `-EEXIST`.
4. **Ownership of the cameras is a GPIO handshake** with the CVS: while the chip owns them it runs
   presence detection and the LED is off; the host must request them before streaming.
5. **The IR sensor is an ST VD55G0** (ACPI `SMO55F0`), which mainline `vd55g1` doesn't support; it needs
   a firmware patch loaded at power-up, and its power-up pin is called `dvdd` by int3472 here.
6. **Greyscale formats** (`Y8`/`Y10`): IPU6 in 6.18 can't capture them. Mainline added them in **6.19**,
   so on 6.19+ that part is already upstream.

Facts 1–3 live in one DMI-matched board table (`lenovo_x1c13_cvs` in `drivers/ipu-bridge/ipu-bridge.c`).

## Hardware

```mermaid
flowchart LR
    subgraph lid["Camera module (lid)"]
        RGB["OV08X40<br/>colour sensor<br/><i>ACPI OVTI08F4</i>"]
        IR["VD55G0<br/>IR sensor<br/><i>ACPI SMO55F0</i>"]
        LED["LM3643<br/>IR LED driver<br/><i>ACPI INT347D, I2C 0x63</i>"]
    end

    CVS["Lattice NX33<br/><b>Intel CVS</b><br/><i>ACPI INTC10E0</i><br/>forwards one sensor at a time,<br/>IR re-tagged as virtual channel 2"]

    subgraph soc["Core Ultra (Arrow Lake) SoC"]
        IPU["IPU6<br/>CSI-2 port 0"]
        ISH["ISH<br/>sensor hub"]
    end

    USBIO["usbio bridge<br/>I2C + GPIO over USB"]

    RGB -- "MIPI CSI-2, 4 lanes" --> CVS
    IR -- "MIPI CSI-2, 1 lane" --> CVS
    IR -. "strobe" .-> LED
    CVS == "MIPI CSI-2, 4 lanes × 960 Mbit/s" ==> IPU
    CVS -- "presence results" --> ISH

    USBIO -. "I2C control" .- RGB
    USBIO -. "I2C control" .- IR
    USBIO -. "I2C control" .- LED
    USBIO -. "GPIO: ownership request / ack" .- CVS
```

The link speed and the IR virtual channel are not in the ACPI tables. Windows takes them from
Lenovo's INF files: `iacamera64_extension_arl_lenovo_VC.inf` (`LatticeVCEnabled=1`,
`LatticeBPS=960000000`) and `vd55g0_extension_Lenovo.inf` (`VCID=2`). The IR sensor's ACPI `_DEP`
also leaves out the CVS. Here these facts live in the board table `lenovo_x1c13_cvs` in
`drivers/ipu-bridge/ipu-bridge.c`.

Running both sensors at the same time is impossible: the CVS firmware forwards only the first one
that starts, and the second corrupts the link.

## Kernel media graph (`/dev/media0`)

```mermaid
flowchart LR
    S1["ov08x40<br/><i>sensor subdev</i>"]
    S2["vd55g<br/><i>sensor subdev</i>"]

    subgraph cvsbox["Intel CVS — intel_cvs.ko, video mux"]
        P0(("pad 0<br/>sink"))
        P2(("pad 2<br/>sink"))
        P1(("pad 1<br/>source"))
    end

    CSI["Intel IPU6 CSI2 0"]
    CAP["Intel IPU6 ISYS Capture 0<br/><i>/dev/videoN</i>"]

    S1 -- "enabled (default)" --> P0
    S2 -. "disabled" .-> P2
    P1 == "immutable" ==> CSI
    CSI --> CAP
```

- **Selecting a camera:** the enabled input link chooses the sensor, as for the kernel's video-mux.
  To switch, disable the active link first; enabling a second one returns `EBUSY`. Switching while
  streaming is refused too.
- **The CVS output:** it reports its own lane count and link frequency (`get_mbus_config`), and the
  active input's stream on that input's virtual channel (`get_frame_desc`).
- **Graph construction:** `ipu-bridge.ko` builds the graph from ACPI and the board table. The IR
  sensor becomes CVS port 2, behind the same bridge as the colour sensor.

## Who owns the cameras

```mermaid
sequenceDiagram
    participant App as App (Zoom, Snapshot, Howdy)
    participant Sensor as sensor driver
    participant CVS as intel_cvs (runtime PM)
    participant Chip as Lattice CVS
    participant Presence as presence (ISH)

    Note over CVS,Chip: idle: CVS runtime-suspended → chip owns the cameras, LED off
    Chip->>Presence: presence via ISH
    App->>Sensor: open + start stream
    Sensor->>CVS: runtime resume (device link: sensor → CVS)
    CVS->>Chip: GPIO request = host
    Chip-->>CVS: GPIO ack
    Note over CVS,Chip: host owns the cameras, LED on
    App->>Sensor: stop stream
    Sensor->>CVS: runtime suspend (after the sensor powers down)
    Note over CVS: autosuspend 1 s
    CVS->>Chip: GPIO request = CVS
    Note over CVS,Chip: chip owns the cameras again, presence resumes
```

- **Current owner:** `/sys/bus/i2c/devices/i2c-INTC10E0:00/power/runtime_status` reads `active`
  while the host owns the cameras, and `suspended` while the chip does.
- **Pinning the cameras to the host:** `echo on > …/power/control`; `auto` returns to normal.


## What's in here

| Directory | Contents | Based on |
|---|---|---|
| `drivers/cvs/` | Intel CVS driver, extended from one sensor to several inputs as a video mux; ownership via runtime PM + device links | Intel's linux-media series [v5 "media: i2c: cvs: Add driver of Intel Computer Vision Sensing"](https://ratatoskr.run/linux-media/2026/05/17037838) (2026-05) |
| `drivers/ipu-bridge/` | CVS ACPI IDs, several sensors per bridge port, per-sensor lane count, the Lenovo board table, a fix for stale fwnode pointers after a failed setup | Linux 6.18 |
| `drivers/include/` | `ipu-bridge.h` with the shared-port fields | Linux 6.18 |
| `drivers/ipu6/` | `Y8`/`Y10` capture formats (in mainline since 6.19) | Linux 6.18 |
| `drivers/vd55g/` | VD55G0 support, `dvdd` supply name, frame descriptor | linux-surface [PR 169](https://github.com/linux-surface/kernel/pull/169) (ST's driver, genericized) |
| `firmware/` | `vd55g0-cut1.bin`, `vd55g0-cut2.bin` sensor patches, as loaded by the VD55G0 driver | linux-surface PR 169 |
| `tools/x1c13_ir.py` | Python: switch the CVS to IR, capture `Y10 644×604`, IR LED (LM3643) on/off, auto-exposure for faces | — |
| `howdy/x1c13_reader.py` | Howdy recording plugin using the above | — |
| `nix/package.nix` | NixOS package of the modules + firmware | — |

## Install (any distribution)

Requirements: kernel **6.18.x** with its headers, `make`, `gcc`; `media-ctl` (v4l-utils) and `python3-numpy`
for the IR tools.

```sh
make                       # refuses other kernel series (see "Kernel versions")
sudo make install          # modules -> /lib/modules/$(uname -r)/updates/x1c13-ir-camera, firmware, depmod
sudo reboot
```

The modules in `updates/` take precedence over the in-kernel ones. `sudo make uninstall` removes them.
After a kernel **point** update (6.18.x → 6.18.y) run `make && sudo make install` again (or wrap it in
DKMS).

Check after reboot:

```sh
dmesg | grep -i -E 'intel_cvs|cvs:|ipu-bridge|vd55g'
#   intel_cvs ...: 2 inputs, 4 output lanes, own link frequency
#   intel_cvs ...: input 0: ov08x40 ..., virtual channel 0
#   intel_cvs ...: input 2: vd55g ..., virtual channel 2
media-ctl -p | grep -A3 '"Intel CVS"'
cat /sys/bus/i2c/devices/i2c-INTC10E0:00/power/runtime_status   # "suspended" when no camera is in use
```

The colour camera then works through libcamera/PipeWire as usual.

### NixOS

```nix
{ config, ... }: let
  x1c13 = config.boot.kernelPackages.callPackage /path/to/x1c13-ir-camera/nix/package.nix {};
in {
  boot.kernelPackages = pkgs.linuxPackages_6_18;   # until re-based, see "Kernel versions"
  boot.extraModulePackages = [ x1c13 ];
  hardware.firmware = [ x1c13 ];
}
```

## IR camera and face login (Howdy 3)

The IR sensor isn't a plain webcam node: the CVS input has to be switched to IR first, and frames are
10-bit grey. `tools/x1c13_ir.py` does that; `howdy/x1c13_reader.py` plugs it into Howdy.

```sh
sudo make install-tools        # tools/x1c13_ir.py -> /usr/local/lib/x1c13-ir-camera
sudo modprobe i2c-dev          # the IR LED driver is reached over /dev/i2c-* (load it at boot too)
sudo cp howdy/x1c13_reader.py /usr/lib/security/howdy/recorders/   # Howdy's recorders/ dir; path varies
```

Howdy has no plugin mechanism for recorders, so add one branch to `recorders/video_capture.py`
(`_create_reader`), next to the other `recording_plugin` cases (tabs, as in the file):

```python
		elif recording_plugin == "x1c13":
			from recorders.x1c13_reader import x1c13_reader
			self.internal = x1c13_reader(None, None)
```

And in Howdy's `config.ini`:

```ini
[video]
recording_plugin = x1c13
# any existing path; Howdy checks it exists, the plugin finds the camera itself
device_path = /sys/bus/i2c/devices/i2c-SMO55F0:00
max_height = 320
timeout = 4
# % of near-black pixels above which a frame counts as "too dark": the IR LED is always on here, the
# face is lit but the room behind it is dark at night (~88 %), so only skip near-black frames
dark_threshold = 95
```

Then `sudo howdy add` and test with `sudo -k; sudo true`. `howdy test` doesn't support custom recorders.

Notes from use:
- **Exposure:** the VD55G0's auto-exposure meters the whole frame; with the IR LED on, a face close to the
  screen and a dark room, the default target clips the face to white and Howdy finds no face.
  `x1c13_ir.py` sets the AE bias to 2 (of 0–12) before each stream.
- **Framing:** the IR camera's field of view is narrow; with the lid tilted far back the chin is cut off
  and no face is detected.
- **Liveness:** like Howdy in general, this is a 2D IR match without anti-spoofing. The two IR LEDs sit
  next to each other (no parallax), so this hardware can't do depth. Treat face login as a convenience,
  not as strong authentication; keep disk encryption with a passphrase.


## Kernel versions

`drivers/ipu6` and `drivers/ipu-bridge` are **copies of the 6.18 in-tree drivers** and replace them.
Loading them into another series would mix 6.18 code into that kernel, so both the Makefile and the Nix
package refuse other series (`make FORCE=1` overrides; don't). To move to a new series:

1. Copy that kernel's `drivers/media/pci/intel/ipu6/`, `ipu-bridge.c` and `include/media/ipu-bridge.h`.
2. Re-apply our changes (`git log -p -- drivers/ipu-bridge drivers/include drivers/ipu6`). On 6.19+ the
   greyscale formats are already in IPU6, so `drivers/ipu6` can probably be dropped entirely.
3. Check whether the CVS driver and VD55G0 support have been merged meanwhile.
4. Test: both cameras, switching between them, the privacy LED going off ~1 s after the last stream,
   presence detection, Howdy.

## Credits and upstream

- **Intel CVS driver:** Miguel Vadillo, Intel (linux-media v5). Multi-input/video-mux extension here.
- **VD55G driver and VD55G0 support:** Benjamin Mugnier and Sylvain Petinot (STMicroelectronics), Peter
  Marshall (VD55G0, linux-surface PR 169).
- **IPU6 and ipu-bridge:** the Linux kernel media subsystem.
- Related: the X1 Carbon **Gen 14** has a VD55G1 IR sensor without a CVS:
  [jriff/x1c14-ir-vd55g1](https://github.com/jriff/x1c14-ir-vd55g1).

Nothing here has been submitted upstream yet. The natural pieces are the ipu-bridge failure-path fix
(independent of this laptop), a Tested-by plus the multi-input case for Intel's CVS series, and the board
facts above. Issues and reports from other Gen 13 owners (other machine types, BIOS versions) are welcome.

Developed with the help of an AI coding assistant (Claude Code); tested on real hardware by the author.

## Licence

The code is GPL-2.0-only, like the kernel code it is derived from (`LICENSE`). The VD55G0 firmware
patches in `firmware/` are STMicroelectronics' sensor patches as distributed with linux-surface PR 169;
see there for their origin and terms.
