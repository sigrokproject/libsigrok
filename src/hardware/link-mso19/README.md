# Link Instruments MSO-19 (`link-mso19`) Driver

Usage guide for the `link-mso19` driver in `libsigrok`, supporting the Link Instruments MSO-19 mixed-signal oscilloscope (1 analog channel `A0` + 8 digital channels `D0`–`D7`, 1,024-sample capture buffer, USB `VID:PID` `3195:f190`).

For hardware internals, USB `iSerial` calibration format, clock divider tables, register map, and serial protocol details, see [HARDWARE.md](HARDWARE.md).

> [!IMPORTANT]
> **Tested hardware:** This driver has only been tested on a single **MSO-19.2 (gray label)** unit with a standard **19-digit** `iSerial` (no extended 200 MSa/s calibration block). Support for the original MSO-19, MSO-19.2 units with the extended 30-digit `iSerial`, and the MSO-19.3 (blue label) is based on reference code and documentation only and has **not** been verified on hardware.

---

## Supported Hardware

| Version | Sample Rates | Status |
| :--- | :--- | :--- |
| **MSO-19** (original / `.1`) | `100 Hz`–`200 MSa/s` (20 rates) | Auto-detected (untested) |
| **MSO-19.2** (gray label, 19-digit `iSerial`) | `100 Hz`–`200 MSa/s` (20 rates) | **Auto-detected & tested** |
| **MSO-19.2** (gray label, 30-digit `iSerial`) | `100 Hz`–`200 MSa/s` (20 rates) | Auto-detected & parsed (untested) |
| **MSO-19.3** (blue label) | `200 Hz`–`200 MSa/s` (19 rates) | Auto-detected with warning (untested) |

See [HARDWARE.md](HARDWARE.md#3-hardware-versions-auto-detection--clock-divider-tables) for how hardware revisions are detected and the remaining unverified assumptions.

---

## Building & Installing

```bash
./autogen.sh
./configure --enable-link-mso19
make -j4
sudo make install && sudo ldconfig
```

### Platform / USB Driver Notes

- **Linux:** Uses the kernel `cp210x` serial port (`/dev/ttyUSB*`) automatically when present, or falls back to direct `libusb` CP2103 access if no VCP port is bound.
- **macOS:** No `/dev/cu.*` VCP driver is required. When no OS serial port is bound to `3195:f190`, the driver automatically falls back to communicating with the CP2103 directly over `libusb` (`conn=usb/<bus>.<addr>` or `conn=3195.f190`). Make sure `libsigrok` is built with `libusb-1.0` support (`brew install libusb`).
- **Windows:** Works with either the Link Instruments / Silicon Labs CP210x VCP driver (`COMx`, with `bcdDevice` read from cached USB hub descriptors via `libusb`) or WinUSB via Zadig (automatic direct `libusb` fallback when no `COMx` port is bound).
- **Forcing direct USB:** You can explicitly select direct `libusb` mode on any platform with `--driver link-mso19:conn=3195.f190` (or `conn=usb/<bus>.<addr>`).

---

## Analog Input Range, Probe Factor & Vertical Offset

The MSO-19 has **no hardware `/10` input attenuator**. At **1x** probe, its physical ADC span is fixed at **`4.0 V`** (`8 div × 500 mV/div`):

- At the default `offset = 0.0` with a **1x** probe, the measurable window is **`[-2.0 V, +2.0 V]`**. Signals above `~2.15 V` (such as `3.3 V` DC) will clip at the ADC rail, and the driver will log a warning.
- To measure unipolar signals above `+2.0 V` (up to `+4.0 V`) on a **1x** probe, shift the window downward using the `DSO` `offset` option (for example, `offset=-2.0` shifts the window to **`[0.0 V, +4.0 V]`**).
- For larger voltages (`3.3 V`, `5 V`, `12 V`, etc.), switch your probe to **10x** and set `probe_factor=10` (**`[-20.0 V, +20.0 V]`** at `offset=0.0`).

| Probe | `probe_factor` | `offset` Setting | Measurable Input Window | Typical Use Case |
| :---: | :---: | :---: | :---: | :--- |
| **1x** | `1` | `0.0` (default) | `[-2.0 V, +2.0 V]` | Bipolar AC signals, low-voltage analog |
| **1x** | `1` | `-1.5` | `[-0.5 V, +3.5 V]` | `1.8 V` / `2.5 V` / `3.3 V` DC & logic |
| **1x** | `1` | `-2.0` | `[0.0 V, +4.0 V]` | Unipolar `0..3.3 V` / `0..4.0 V` signals |
| **10x** | `10` | `0.0` (default) | `[-20.0 V, +20.0 V]` | `3.3 V`, `5 V`, `12 V` rails & PulseView |
| **10x** | `10` | `-20.0` | `[0.0 V, +40.0 V]` | Unipolar signals up to `+40 V` |

*(For accurate DC voltage measurements on 19-digit `iSerial` units without the extended 200 MSa/s calibration block, use `<= 100 MSa/s`.)*

---

## `sigrok-cli` Examples

1. **Scan for a connected MSO-19 (and inspect detected revision / calibration with `-l 5`):**
   ```bash
   sigrok-cli --driver link-mso19 --scan
   sigrok-cli -l 5 --driver link-mso19 --scan
   ```

2. **Analog DC capture of a `3.3 V` signal using a 1x probe** (shift the `4 V` ADC window to `[0 V, +4 V]` with `offset=-2.0`):
   ```bash
   sigrok-cli --driver link-mso19 -C A0 \
     --config samplerate=1MHz \
     --config channel_group=DSO:coupling=DC:vdiv=500mV:offset=-2.0 \
     --samples 1024 -O analog
   ```

3. **Analog capture of `3.3 V` / `5 V` / `12 V` signals using a 10x probe** (`[-20 V, +20 V]` window at `offset=0`):
   ```bash
   sigrok-cli --driver link-mso19 -C A0 \
     --config samplerate=1MHz \
     --config channel_group=DSO:coupling=DC:probe_factor=10:vdiv=1V \
     --samples 1024 -O analog
   ```

4. **8-channel digital logic capture at `10 MHz`:**
   ```bash
   sigrok-cli --driver link-mso19 -C D0,D1,D2,D3,D4,D5,D6,D7 \
     --config samplerate=10MHz \
     --samples 1024 -O bits
   ```

5. **Hardware edge triggering (`D0` digital or `A0` analog level) and multi-frame capture:**
   ```bash
   # Digital rising-edge trigger on D0 with 25% pre-trigger capture ratio
   sigrok-cli --driver link-mso19 -t D0=r --config captureratio=25 --samples 1024 -O bits

   # Analog rising-edge trigger on A0 at 1.65 V (with 1x probe shifted to 0..4 V)
   sigrok-cli --driver link-mso19 -C A0 -t A0=r \
     --config channel_group=DSO:coupling=DC:offset=-2.0:triggerlevel=1.65 \
     --frames 10 -O analog
   ```

---

## PulseView Usage Note

PulseView exposes **Coupling** (`AC`/`DC`), **Vertical sensitivity** (`vdiv`), and **Probe factor** (`1` / `10`) for the `DSO` channel group, as well as **Logic threshold** for the `LA` channel group, but PulseView's generic device settings UI does not currently expose a control widget for `SR_CONF_OFFSET`.

- When measuring signals within **`[-2.0 V, +2.0 V]`** in PulseView, a **1x** probe (`Probe factor = 1`) works directly.
- When measuring signals outside `±2.0 V` (such as **`3.3 V` or `5 V`** logic/rails) in PulseView, switch your physical oscilloscope probe to **10x** and set **Probe factor = `10`** in PulseView (`[-20 V, +20 V]` range centered at `0 V`).
