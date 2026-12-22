# COUGAR Revenger Pro 8K — 2.4 GHz Battery Protocol

Reverse-engineered from the COUGAR UIX Windows software v1.0.2.0
(`Sys64/HIDUsb.dll` sha256 `4629f26b…fe9b`, `Sys64/COUGAR Revenger Pro 8K.exe` sha256 `14411c24…96c5`).
The binaries are not packed. `HIDUsb.dll` exports named entry points and has its PDB path
(`HIDUsbTest - V15-old`) embedded.

## 1. Device

| Item | Value |
|---|---|
| USB VID:PID | `3554:f517` ("Compx Revenger Pro 8K Wireless", 2.4 GHz dongle) |
| Interface 0 | Boot mouse (no report IDs) — **do not touch** |
| Interface 1 | **Vendor/control interface** — multi-collection, report IDs below |
| Interface 2 | Boot keyboard (macro output) — do not touch |

Interface 1 report descriptor (decoded):

| Report ID | Usage page | Direction | Size (excl. ID) | Purpose |
|---|---|---|---|---|
| 0x10 | 0xFF05 | Input | 7 | vendor event |
| 0x02 | 0xFF03 | Input | 7 | vendor event |
| 0x05 | Consumer | Input | 2 | media keys |
| 0x03 | Generic Desktop / System Ctl | Input | 1 | power keys |
| **0x08** | **0xFF02** | **Input + Output** | **16** | **command/response channel (used here)** |
| 0x06 | 0xFF04 | Feature | 7 | vendor |
| 0x09 | 0xFF06 | Input + Output | 48 | bulk/flash transfers |
| 0x0B | Generic Desktop / Mouse | Input | 7 | mouse (secondary) |

Linux: `/sys/bus/hid/devices/0003:3554:F517.*` whose `HID_PHYS` ends in `input1`
(it was `hidraw3` on this machine).

## 2. Transport (`sub_18000dcd0` in HIDUsb.dll)

* The Windows software uses plain `WriteFile`/`ReadFile` of **17 bytes** (Report ID + 16), i.e. an
  **Output report 0x08** request and an **Input report 0x08** response. It does not use
  SET_FEATURE.
* Timeout: 100 ms (`mov dword [rsp+..], 0x64`). Retries: 2 (`r9d = 2`).
* A response is accepted only when both hold:
  1. `checksum(resp[0..15]) == resp[16]`
  2. `resp[1] == req[1]` (the response echoes the command byte).
  Other input reports that arrive in between are discarded and the read is retried.

### Checksum (`sub_1800114c0(buf, start=0, end=16)`)

```
cksum = (0x55 - sum(buf[0..15])) & 0xFF      # buf[0] is the Report ID (0x08)
buf[16] = cksum
```

The function is SSE-vectorised (`paddb`), but it computes an ordinary 8-bit sum subtracted from 0x55.

## 3. Battery query — command `0x04`

Builder: `UsbFinder_GetBatteryLevel` @ `0x18000e930`
(`mov word [buf], 0x408` → `buf[0]=0x08, buf[1]=0x04`).

### Request (17 bytes)

| Offset | Value | Meaning |
|---|---|---|
| 0 | `0x08` | Report ID |
| 1 | `0x04` | Command: read battery |
| 2–4 | `0x00` | — |
| 5 | `0x00` | Bit 7 is set only when `UsbFinder_SetKeyboardMode` was called (`byte_18002c591`). It stays 0 for the mouse. |
| 6–15 | `0x00` | — |
| 16 | `0x49` | checksum = `0x55 - (0x08+0x04)` |

```
08 04 00 00 00 00 00 00 00 00 00 00 00 00 00 00 49
```

### Response (Input report 0x08, 17 bytes)

Parser: `0x18000e9a9..0x18000e9cb` (direct path) and the exported `GetDeviceBatteryStatus` @ `0x180007410`
(the GUI path), which apply the same mapping:

| Offset | Field | Notes |
|---|---|---|
| 0 | `0x08` | Report ID |
| 1 | `0x04` | echoed command |
| 2–5 | — | not used by the battery code |
| **6** | **battery percent** | passed directly as the `int` argument of `SigBattery(bool,int,bool)`. No scaling. |
| **7** | **charging state** | GUI: `charging = (resp[7] > 0)` (`cmp [rax+1], dil ; seta sil` @ EXE `0x1400f9ff5`) |
| 8–9 | u16 big-endian | `(resp[8] << 8) \| resp[9]`. Most likely battery voltage in mV. The GUI never displays it. |
| 10–15 | — | |
| 16 | checksum | `0x55 - sum(resp[0..15])` |

GUI consumer: in the EXE, the response dispatcher switches on `packet[1] - 4`. Jump-table case 0 goes to
`0x1400f9fd5`, which calls `GetDeviceBatteryStatus(payload, &out)` and then
`SigBattery(charging = out[1] > 0, percent = out[0], wireless_flag)`.

**Note:** the GUI also turns on DLL-side "Battery Optimize" smoothing
(`UsbServer_SetBatteryOptimizeEnable(1)` @ EXE `0x1400fa045`). That code hides small
downward jitter and caps the displayed value at 15 % in some states. The Linux driver has its own,
simpler smoothing (module parameter `smooth`), so the two may differ by a few percent.
`test_battery.py` prints the raw `resp[6]`.

## 4. Online query — command `0x03`

`UsbFinder_GetDeviceOnLine` @ `0x18000e440`: request `08 03 00… 4A`. The mouse is linked to the
dongle when `resp[6] != 0` (`cmp byte [resp+6], 0 ; seta al`).

## 5. Unsolicited status — command `0x0A`

`sub_180014680` handles input reports 0x08 with `resp[1] == 0x0A` that the device sends
unprompted. It caches `resp[6]` (bit 6 = flag consumed by the battery-optimize logic) and `resp[7..8]`,
then forwards them to the GUI as event type 0x0A. A driver can safely ignore these.

## 6. Hardware verification (Linux, hidraw)

| State | `0x03` reply | `0x04` reply |
|---|---|---|
| Asleep | `08 03 00 00 00 01 00 xx xx xx … e2` (online=0) | **no reply** |
| Active, on battery | `… 01 01 xx xx xx … e1` (online=1) | `08 04 00 00 00 02 50 00 0f b1 … 37` → 80 %, not charging, 4017 mV |
| Active, on cable | online=1 | `08 04 00 00 00 02 5f 01 10 08 … cf` → 95 %, charging, 4104 mV |
| Powered off | online=0 | **no reply** |

* `resp[5]` is the payload length (1 for `0x03`, 2 for `0x04`, `0x0a` for events). The `0x04` reply also
  carries the voltage beyond that length.
* `resp[8..9]` is confirmed as battery voltage in mV, big-endian.
* `0x03` reply bytes 7–9 (`xx xx xx`) are probably a dongle/pairing ID (masked above).
* Plugging in the charger produced two unsolicited `0x0A` events (`resp[6] = 0x40`, then `0x02`).
* When the mouse is offline, the dongle ignores `0x04`. Query `0x03` first.
