# Link Instruments MSO-19 (`link-mso19`) Driver Notes

This document describes the hardware architecture, USB calibration format, analog front-end behavior, serial register protocol, hardware timing quirks, and usage of the `link-mso19` driver in `libsigrok`.

> [!IMPORTANT]
> **Tested hardware:** This driver has only been tested on a single **MSO-19.2 (gray label)** unit with a standard **19-digit** `iSerial` (no extended 200 MSa/s calibration block). Support for the original MSO-19, MSO-19.2 units with the extended 30-digit `iSerial`, and the MSO-19.3 (blue label) is based on reference code and documentation only and has **not** been verified on hardware. See [Section 3](#3-hardware-versions--known-differences) for details.

---

## 1. Hardware Overview

- **Device:** Link Instruments MSO-19 / MSO-19.2 Mixed Signal Oscilloscope
- **USB Bridge:** Silicon Labs CP2103 USB-to-UART (`VID:PID` `3195:f190`)
- **Serial Link:** `460800` baud, `8N1`, **no flow control**, `DTR=0`, `RTS=0` (`460800/8n1/dtr=0/rts=0`)
- **Channels:**
  - **Logic Analyzer (`LA` channel group):** 8 digital channels (`D0`–`D7`, indices `0`–`7`) with programmable logic threshold (`1.2V`, `1.5V`, `1.8V`, `2.5V`, `3.0V`, `TTL` / `3.3V CMOS`, `5V CMOS`)
  - **Oscilloscope (`DSO` channel group):** 1 analog channel (`A0`, index `8`), 10-bit ADC (`0..1023`, mid-scale `512`), `1 MOhm` input impedance, software-selectable `AC` / `DC` coupling, and 12-bit vertical offset DAC
- **Buffer Depth:** Fixed `1,024` samples per hardware acquisition frame (`3,072` bytes over serial: `3` bytes per sample containing simultaneous 10-bit analog + 8-bit digital data)
- **Sample Rates:** 20 discrete rates from `100 Hz` up to `100 MSa/s` native, plus `200 MSa/s` overclocked/equivalent mode

---

## 2. USB `iSerial` Calibration Format

Factory per-unit calibration constants and hardware metadata are stored directly in the CP2103 USB `iSerial` string descriptor as decimal ASCII digits:

### 19-Digit Standard MSO-19.2 Format

| Slice | Length | Field | Conversion / Meaning |
| :--- | :---: | :--- | :--- |
| `[0..4]` | 5 | `vbit_raw` | `vbit = vbit_raw / 1e7` Volts per ADC LSB (nominal ~`0.0043 V/LSB`) |
| `[5..7]` | 3 | `dac_offset` | 12-bit DAC code corresponding to `0.0 V` DSO vertical offset (nominal ~`345`) |
| `[8..10]` | 3 | `offset_div` | `offset_vbit = 3.0 / offset_div` Volts per DAC LSB (nominal ~`0.0060 V/LSB`) |
| `[11]` | 1 | `hwmodel` | Hardware model / type digit (`6` observed on MSO-19 and MSO-19.2 units; called `msoType` in `mso19fcgi`) |
| `[12]` | 1 | `hwrev` | Hardware revision (`0`..`9`) |
| `[13..18]` | 6 | `unit_serial` | 6-digit factory unit serial number |

### 30-Digit Extended Format (Separate `200 MSa/s` Calibration)

Some units append an additional 11-digit calibration block at `[19..29]` specifically for `200 MSa/s` operation (where the 105 MSPS ADC is overclocked):

| Slice | Length | Field | Conversion / Meaning |
| :--- | :---: | :--- | :--- |
| `[19..23]` | 5 | `vbit200_raw` | `vbit200 = vbit200_raw / 1e7` V/LSB at `200 MSa/s` (falls back to `vbit` if `0`) |
| `[24..26]` | 3 | `dac_offset200` | `0.0 V` offset DAC center code at `200 MSa/s` (falls back to `dac_offset` if `0`) |
| `[27..29]` | 3 | `offset_div200` | `offset_vbit200 = 3.0 / offset_div200` V/LSB at `200 MSa/s` |

### Worked Example (Sigrok Wiki, Anonymized Serial)

For `iSerial = "4294333650260000000"` (example from the sigrok wiki, `bcdDevice 3.10`):
- `vbit = 42943 / 1e7 = 0.0042943 V/LSB`
- `dac_offset = 336`
- `offset_vbit = 3.0 / 502 = 0.0059761 V/LSB`
- `hwmodel = 6`, `hwrev = 0`, `unit_serial = 000000`

If `iSerial` cannot be read (for example when connecting over a raw serial tunnel or emulator), the driver logs an `sr_warn()` and falls back to nominal constants (`vbit = 0.0042874`, `dac_offset = 343`, `offset_vbit = 3.0 / 500`).

---

## 3. Hardware Versions & Known Differences

Link Instruments shipped several generations of the MSO-19 under the same USB `VID:PID` (`3195:f190`). They use the same register protocol and 3,072-byte sample frame, but differ in calibration data layout and (reportedly) in the CPLD sample-clock base frequency.

| Version | Identification | `iSerial` Format | Clock Divider Table | Driver Status |
| :--- | :--- | :--- | :--- | :--- |
| **MSO-19** (original / `.1`) | `bcdDevice < 3.20` (sigrok wiki example shows `3.10`, `iProduct` `"MSO-19 Link Instruments"`) | 19-digit | 100 MHz base (`rate_map_100mhz`, 20 rates: `100 Hz`–`200 MSa/s`) | Auto-detected (untested) |
| **MSO-19.2** (gray label), 19-digit `iSerial` | `bcdDevice 3.2x` (`3.20` on tested unit) or `iProduct` containing `"REV_02"` / `"19.2"` | 19-digit | 100 MHz base (`rate_map_100mhz`, 20 rates: `100 Hz`–`200 MSa/s`) | **Auto-detected & tested** |
| **MSO-19.2** (gray label), extended `iSerial` | As above | 30-digit (adds 200 MSa/s calibration block) | 100 MHz base (`rate_map_100mhz`, 20 rates: `100 Hz`–`200 MSa/s`) | Auto-detected & parsed (untested) |
| **MSO-19.3** (blue label) | `iProduct` containing `"REV_03"` / `"19.3"` or `bcdDevice >= 3.30` | 19- or 30-digit | 200 MHz base (`rate_map_200mhz`, 19 rates: `200 Hz`–`200 MSa/s`) | Auto-detected with warning (untested) |

### 3.1 What the Driver Handles Automatically

- **Hardware generation (`MSO-19`, `MSO-19.2`, `MSO-19.3`) detection:** During `scan()`, the driver reads the CP2103 USB `bcdDevice` descriptor via `libusb` (falling back to `iProduct` and defaulting to `MSO-19.2` when USB descriptors are unavailable, e.g. over `tcp-raw` or a serial forwarder):
  1. `iProduct` containing `"REV_03"` or `"19.3"` -> `MSO-19.3`
  2. `iProduct` containing `"REV_02"` or `"19.2"` -> `MSO-19.2`
  3. `bcdDevice >= 3.30` -> `MSO-19.3`
  4. `bcdDevice` in `3.20..3.29` -> `MSO-19.2`
  5. `bcdDevice < 3.20` (non-zero, e.g. `3.10`) -> `MSO-19`
- **Per-variant clock divider tables (`rate_map_100mhz` vs. `rate_map_200mhz`):**
  - `MSO-19` and `MSO-19.2` use the 20-entry **100 MHz** base-clock divider table (`100 Hz`–`200 MSa/s`) captured from the vendor software. On the tested MSO-19.2 unit, slow-mode timing was verified at `2 kHz` (`0x07f3` + `BIT_CTL2_SLOWMODE`): the pre-trigger and post-trigger fill phases each took ~`258 ms` for 512 samples (theoretical `256 ms`).
  - `MSO-19.3` automatically switches to the 19-entry **200 MHz** base-clock divider table (`200 Hz`–`200 MSa/s`, `100 Hz` omitted) from `CalcRateMSBLSB()` in Link Instruments' `mso19fcgi` (`PiMSO19`) reference code and logs an `sr_warn()` noting that `MSO-19.3` hardware is untested:

    | Rate | `MSO-19` / `MSO-19.2` (`rate_map_100mhz`) | `MSO-19.3` (`rate_map_200mhz`, `mso19fcgi`) |
    | :--- | :---: | :---: |
    | 200 MSa/s | `0x0205` | `0x0205` |
    | 100 MSa/s | `0x0105` | `0x0103` |
    | 50 MSa/s | `0x0005` | `0x0302` |
    | 20 MSa/s | `0x0303` | `0x0308` |
    | 10 MSa/s | `0x0308` | `0x0312` |
    | 5 MSa/s | `0x0312` | `0x0326` |
    | 1 MSa/s | `0x0362` | `0x03c6` |
    | Slowest | `100 Hz` (`0x9f0f`, slow mode) | `200 Hz` (`0x9f0e`, slow mode) |

- **19-digit vs. 30-digit `iSerial` calibration:** Both lengths are parsed. When the extended block is present and non-zero, `vbit200`, `dac_offset200`, and `offset_vbit200` are used automatically whenever the samplerate is `200 MSa/s`; otherwise the standard constants are used at all rates (matching `Parse19Sn()` in `mso19fcgi`).

### 3.2 Remaining Unverified Assumptions & Limitations

1. **MSO-19.3 `bcdDevice` threshold and clock table pairing.** `3.10` (sigrok wiki unit) and `3.20` (tested MSO-19.2) have been observed on real hardware, whereas the `bcdDevice >= 3.30` threshold for `MSO-19.3` and the pairing of `mso19fcgi`'s 200 MHz divider table with `MSO-19.3` have not yet been verified on physical blue-label hardware.
2. **Early MSO-19 slow-mode rates.** A comment preserved from the original vendor application logic notes that units whose `iProduct` does not contain `"REV_02"` or `"REV_03"` exposed only 16 samplerates in the vendor GUI (versus 22 for `REV_02`/`REV_03`). It is unknown whether the earliest `bcdDevice 3.10` units lack the `BIT_CTL2_SLOWMODE` rates (`100 Hz`–`5 kHz`). The driver currently offers all 20 `rate_map_100mhz` rates on both `MSO-19` and `MSO-19.2`.
3. **200 MSa/s accuracy without extended calibration.** On the tested 19-digit MSO-19.2 unit (no 200 MSa/s calibration block), a DC reading at `200 MSa/s` was ~3% higher than at `<= 100 MSa/s` (where it was within 1%), likely because the 105 MSPS KAD2710C-10 ADC is overclocked or CPLD-interleaved at `200 MSa/s`; units with the 30-digit extended `iSerial` block store separate constants to compensate for this.

---

## 4. Analog Front-End, 1x vs. 10x Range & Vertical Offset DAC

### Why 1x Probe at `0 V` Offset Clips Around `~2.16 V`

Unlike the Link Instruments MSO-28 (which includes a `/10` relay attenuator), **the MSO-19 has no hardware input attenuator or PGA**. Its `SR_CONF_VDIV` setting (`5 mV/div` to `5 V/div` across 8 vertical divisions) is a display/scaling hint; the physical ADC full-scale span is fixed:

$$\text{Total 1x ADC Span} = 1024 \times \text{vbit} \approx 4.44\text{ V} \quad (\text{datasheet rated window: } 8\text{ div} \times 500\text{ mV/div} = 4.0\text{ V})$$

Note that the analog front-end is **inverting** relative to raw ADC codes (`raw_adc = 512` is center, lower codes are more positive voltages, higher codes are more negative voltages):

$$V_{\text{measured}} = (512 - \text{raw\_adc}) \times \text{vbit} \times \text{probe\_factor} - V_{\text{offset\_adjusted}}$$

- At the default **`offset = 0.0 V`** (`DAC = dac_offset`) with a **1x** probe (`probe_factor = 1`), the `4.0 V` input window is centered at `0 V`: **`[-2.0 V, +2.0 V]`**.
- Applying a **`3.3 V` DC** signal on a **1x** probe with `offset = 0.0 V` physically saturates the front-end / ADC near rail code `0` (`raw_adc ≈ 13..16`), which computes to:
  $$(512 - 15) \times \text{vbit} \approx 497 \times 0.0043\text{ V} \approx 2.14\text{ V}$$
- Whenever `raw_adc <= 16` or `raw_adc >= 1007` on an analog capture, the driver emits a warning explaining the active 1x/10x ADC window and how to adjust `offset` or `probe_factor`.

### Shifting the Window with the 12-Bit Vertical Offset DAC

To measure signals in `+2.0 V .. +4.0 V` (such as `3.3 V` CMOS) using a **1x** probe, the MSO-19 shifts the `4.0 V` ADC window via its 12-bit DSO vertical offset DAC (`0x000..0xfff`, bit 15 = `0` for `DAC_SELECT_DSO`):

$$\text{dac\_code} = \text{round}\!\left(\text{dac\_offset} - \frac{V_{\text{offset}} / \text{probe\_factor}}{\text{offset\_vbit}}\right)$$

$$V_{\text{offset\_adjusted}} = (\text{dac\_offset} - \text{dac\_code}) \times \text{offset\_vbit} \times \text{probe\_factor}$$

| Probe | `probe_factor` | `offset` Setting | Approximate Measurable Input Window | Typical Use Case |
| :---: | :---: | :---: | :---: | :--- |
| **1x** | `1` | `0.0` (default) | `[-2.0 V, +2.0 V]` | Bipolar AC signals, low-voltage analog |
| **1x** | `1` | `-1.5` | `[-0.5 V, +3.5 V]` | `1.8 V` / `2.5 V` / `3.3 V` DC & logic |
| **1x** | `1` | `-2.0` | `[0.0 V, +4.0 V]` | Unipolar `0..3.3 V` / `0..4.0 V` signals |
| **10x** | `10` | `0.0` (default) | `[-20.0 V, +20.0 V]` | `3.3 V`, `5 V`, `12 V` rails & PulseView |
| **10x** | `10` | `-20.0` | `[0.0 V, +40.0 V]` | Unipolar signals up to `+40 V` |

*(In the official Windows MSO-19 application, dragging the ground/vertical-offset slider down or clicking **Autosetup** programs this same negative `offset` into the DSO DAC.)*

---

## 5. Hardware Quirks & Critical Timing Requirements

### 5.1 SPI DAC Load Strobe (`mso_dac_out()`)

Both the DSO vertical offset (`DAC_SELECT_DSO = 0x0000`) and the LA logic threshold (`DAC_SELECT_LA = 0x8000`) share a dual 12-bit serial SPI DAC controlled by the CPLD through `REG_DAC_MSB` (`12`), `REG_DAC_LSB` (`13`), and `BIT_CTL1_LOAD_DAC` (`0x20` in `REG_CTL1`).

- **Hardware Behavior:** When `BIT_CTL1_LOAD_DAC` transitions from `0 -> 1`, the CPLD shifts the 16-bit word out to the DAC over SPI while `BIT_CTL1_LOAD_DAC` remains asserted.
- **Pitfall:** Writing `ctlbase1 | BIT_CTL1_LOAD_DAC` followed immediately by `ctlbase1` in the **same** `@LDS~` serial control packet (~43 us apart at 460800 baud) clears `BIT_CTL1_LOAD_DAC` mid-transfer and **aborts the SPI load**, leaving the DAC unchanged.
- **Required Sequence:**
  1. Load `REG_DAC_MSB` and `REG_DAC_LSB`.
  2. Write `REG_CTL1 = ctlbase1` (ensuring `BIT_CTL1_LOAD_DAC` is `0`).
  3. Write `REG_CTL1 = ctlbase1 | BIT_CTL1_LOAD_DAC` (rising edge; leave high at end of packet).
  4. Wait `5 ms` (`MSO_DAC_SETTLE_US`) for the SPI transfer and analog bias op-amp to settle.

### 5.2 CP2103 Flow Control & Modem Lines

- USB captures of the Windows driver show the CP2103 is configured for `460800/8N1`, `ulControlHandshake = 0`, `ulFlowReplace = 0` (**no XON/XOFF**), and `DTR = 0, RTS = 0`.
- Enabling software flow control (`flow=2` / XON/XOFF) must be avoided because control packets can contain `0x11` / `0x13` bytes if ever unescaped, and the hardware does not use XON/XOFF.

### 5.3 AC / DC Coupling Switch & Capacitor Settling

- `BIT_CTL1_DC_COUPLING` (`0x80` in `REG_CTL1`) controls a solid-state switch across the input AC-coupling capacitor ahead of the `1 MOhm` analog input stage (`RC` time constant $\tau \approx 47\text{ ms}$, ~`320 ms` to decay from `3.3 V` to `< 10 mV`).
- `dev_context.ctlbase1` is initialized **without** `BIT_CTL1_DC_COUPLING` during `dev_open()` so opening the device in `AC` mode does not momentarily close the DC switch and charge the coupling capacitor.
- Whenever `dev_acquisition_start()` transitions the hardware into `AC` coupling (`hw_coupling != 'A'`), the driver waits `MSO_AC_SETTLE_US` (`320 ms`) after writing `REG_CTL1` before arming the trigger.
- After `mso_reset_adc()` (`BIT_CTL1_RESETADC`), the driver waits `20 ms` (`MSO_ANALOG_SETTLE_US`) before arming.

---

## 6. Serial Protocol, Register Map & Sample Packet Format

### 6.1 Control Packet Framing (`Host -> MSO-19`)

Every register write packet starts with `@LDS~` (`40 4c 44 53 7e`), followed by one or more 2-byte encoded register operations, and ends with `~` (`7e`). To prevent payload bytes from colliding with ASCII control characters or `~`, each `(4-bit reg, 8-bit val)` pair is packed into a 16-bit word with inverted parity bits in bit 6 of each byte:

- **16-bit register operation word (`MSB` transmitted first, `LSB` second):**
  - `MSB`: `bit 7 = 0`, `bit 6 = !val[7]`, `bits [5:4] = val[7:6]`, `bits [3:0] = reg[3:0]`
  - `LSB`: `bit 7 = 0`, `bit 6 = !val[5]`, `bits [5:0] = val[5:0]`
  ```c
  word = (val & 0x3f) | ((val & 0xc0) << 6) | ((reg & 0x0f) << 8)
       | ((~val & 0x20) << 1) | ((~val & 0x80) << 7);
  ```

### 6.2 Register Map Summary

Bank selection is controlled by bits `[1:0]` of `REG_CTL2` (`15`):

- **Bank 0 (Acquisition, Clock, Trigger, DAC):**
  - `1` (`REG_BUFFER`): Write triggers 3,072-byte sample buffer readout
  - `2` (`REG_STATUS`): Write triggers 1-byte status reply (`BITS_STATUS_ACTION`: `1` = idle, `3` = pre-fill, `4` = waiting for trigger, `5` = post-fill, `6` = data ready; bit 4 = armed; bit 5 = `0x20` status marker)
  - `3` (`REG_TRIG_THRESH`): DSO 10-bit trigger threshold `[7:0]`
  - `4` (`REG_TRIG`): Bits `[1:0]` = threshold `[9:8]`; bit `2` = slope (`0` rising / `T->F`, `1` falling / `F->T`); bits `[4:3]` = trigger out source; bits `[7:5]` = trigger source (`0` DSO, `1` DSO pulse `>=`, `2` DSO pulse `<`, `4` SPI, `5` I2C, `7` LA)
  - `5` (`REG_TRIG_LA_VAL`) / `6` (`REG_TRIG_LA_MASK`): 8-bit LA pattern value and mask (`0` = compare bit, `1` = don't care)
  - `7..8` (`REG_TRIG_POS_LSB/MSB`): Pre/post-trigger buffer split offset across the 1,024-sample ring
  - `9..10` (`REG_CLKRATE1/2`): Sample clock divider (paired with `BIT_CTL2_SLOWMODE` in `REG_CTL2` for `<= 20 kSa/s`)
  - `11` (`REG_TRIG_WIDTH`): Glitch/pulse-width sample count
  - `12..13` (`REG_DAC_MSB/LSB`): 16-bit DAC word (`bit 15`: `0` = DSO offset, `1` = LA threshold; `bits [11:0]` = DAC code)
  - `14` (`REG_CTL1`): `0x01` `RESETFSM`, `0x02` `ARM`, `0x08` `FORCE_TRIGGER`, `0x10` `ADC_ENABLE`, `0x20` `LOAD_DAC`, `0x40` `RESETADC`, `0x80` `DC_COUPLING`
  - `15` (`REG_CTL2`): `bits [1:0]` = bank select, `bit 5` (`0x20`) = `SLOWMODE`
- **Bank 1 (Pattern Generator):** `REG_PATGEN_*` (`2..13`) — documented in `protocol.h` for reference; not exposed because `libsigrok` is an acquisition framework.
- **Bank 2 (Protocol Trigger):** `REG_PT_WORD(0..3)`, `REG_PT_MASK(0..3)`, `REG_PT_SPIMODE` (`8`).

### 6.3 3,072-Byte Sample Frame Layout (`MSO-19 -> Host`)

Reading `REG_BUFFER` returns `1,024` samples × `3` bytes (`3,072` bytes total). Every valid data byte has bit 6 (`0x40`) set and bit 7 (`0x80`) clear (`(byte & 0xc0) == 0x40`):

| Byte | Bit `7` | Bit `6` | Bits `[5:4]` | Bits `[3:0]` |
| :---: | :---: | :---: | :---: | :---: |
| `buf[3*i + 0]` | `0` | `1` (`0x40` sync) | `raw_adc[5:4]` | `raw_adc[3:0]` |
| `buf[3*i + 1]` | `0` | `1` (`0x40` sync) | `logic[1:0]` (`D1`, `D0`) | `raw_adc[9:6]` |
| `buf[3*i + 2]` | `0` | `1` (`0x40` sync) | `logic[7:6]` (`D7`, `D6`) | `logic[5:2]` (`D5`..`D2`) |

If any byte fails the `(b & 0xc0) == 0x40` sync check or a frame times out (`500 ms`), the driver discards the corrupted frame, flushes the serial RX buffer, resets the hardware FSM, and automatically re-arms the frame.

---

## 7. Usage Examples

### Building & Installing

```bash
./autogen.sh
./configure --enable-link-mso19
make -j4
sudo make install && sudo ldconfig
```

### `sigrok-cli` Examples

1. **Scan for connected MSO-19.2 (and inspect parsed `iSerial` calibration with `-l 5`):**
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
     --config triggerlevel=1.65 \
     --config channel_group=DSO:coupling=DC:offset=-2.0 \
     --frames 10 -O analog
   ```

### PulseView Usage Note

PulseView exposes **Coupling** (`AC`/`DC`), **Vertical sensitivity** (`vdiv`), and **Probe factor** (`1` / `10`) for the `DSO` channel group, as well as **Logic threshold** for the `LA` channel group, but PulseView's generic device settings UI does not currently expose a control widget for `SR_CONF_OFFSET`.

- When measuring signals within **`[-2.0 V, +2.0 V]`** in PulseView, a **1x** probe (`Probe factor = 1`) works directly.
- When measuring signals outside `±2.0 V` (such as **`3.3 V` or `5 V`** logic/rails) in PulseView, switch your physical oscilloscope probe to **10x** and set **Probe factor = `10`** in PulseView (`[-20 V, +20 V]` range centered at `0 V`).
