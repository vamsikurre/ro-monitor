# ESP32-S3 utility node: hub-ready hardware

Date: 2026-11-10. Status: written from the design conversation, awaiting review.

Builds on `2026-11-07-utility-node-pump-control-design.md` (what the node does)
and `2026-09-17-hub-split-design.md` ("Plan B", the later hub role). Where this
document and Plan B §5 disagree on pins or parts, this one wins: Plan B was
written before the node gained relays and a float.

## 1. Why

The utility-room node (`0x06`) is about to be built. The terrace hub works,
but its hardware will not be changed again, and it has no room for local
history. The owner wants:

* the utility node built **once**, around the ESP32-S3 (16 MB flash, 8 MB
  PSRAM) instead of the classic ESP32 DevKit, so it can become the main hub
  later (Plan B) with **no rewiring**;
* an **SD card** on it from day one, holding a local history of pump
  activity;
* for now, the node runs as a **simple node**: it does today's utility-node
  job (clamps, `PUMP ON`, sump float, three pump relays, room temperature) and
  the terrace hub stays the hub. The switchover is a later, separate decision.

## 2. Goals, non-goals, anti-goals

**Goals**
* All hardware needed for both roles is on this board now.
* Brought online as node `0x06`, behaving as the 2026-11-07 pump-control
  design specifies, plus SD history.
* Uses the parts already bought (§4) wherever they fit.

**Non-goals**
* Doing the hub switchover. No RainMaker or terrace-node work here; the only
  hub change is the dashboard's pump-history view (§7).
* Any change to the terrace hub's hardware.
* Reading the RWT float (stays dropped, induced voltages).

**Anti-goals** (failure even if it "works")
* Anything that needs rewiring or a new board on switchover day.
* A relay that can energise while the S3 is booting, reflashing, or pulled
  from its socket.
* Mains anywhere on the logic boards.

## 3. Board and pin plan

**Controller:** the owner's 7Semi ESP32-S3 DevKitC-1 copy, module
ESP32-S3-WROOM-1 **N16R8** (16 MB flash, 8 MB octal PSRAM), two USB-C
(CP2102 UART and native USB), on-board RGB LED, AMS1117-type 3.3 V regulator.
Pin labels read from the owner's photo; 22 pins per side.

Header order with the **antenna pointing up**, parts side up:

```
 left column (top→bottom)            right column (top→bottom)
 3V3 3V3 RST 4 5 6 7 15 16 17 18     GND TX RX 1 2 42 41 40 39 38 37
 8 3 46 9 10 11 12 13 14 5V GND      36 35 0 45 48 47 21 20 19 GND GND
```

| Function | GPIO | Notes |
|---|---|---|
| CT channels (bias board S1–S6) | 1, 2, 4, 5, 6, 7 | ADC1 — the only ADC usable with Wi-Fi up |
| SD card MOSI / CLK / MISO / CS | 11 / 12 / 13 / 14 | SPI2 via the GPIO matrix |
| Relay START / borewell STOP / sump STOP | 15 / 16 / 17 | **active low** (§5.2) |
| Sump float (opto ch 1) | 18 | low = float loop closed |
| Astero `PUMP ON` (opto ch 2) | 21 | low = contact closed = pump on |
| SHT40 SDA / SCL | 40 / 41 | clear of 38 and 48 (either may drive the RGB LED) |
| Spare | 8, 9, 10 (ADC1), 39, 42, 47 | 7th/8th clamp, spare relay ch 4, spare opto ch 3–4 |
| **Do not use** | 0, 3, 45, 46 (strapping), 19/20 (USB), 35–37 (octal PSRAM), 43/44 (console), 38, 48 (LED) | |

CT channel mapping (bias board header → GPIO → motor channel):

| Bias board pin | GPIO | Channel |
|---|---|---|
| S1 | 1 | sump Start |
| S2 | 2 | sump Run |
| S3 | 4 | borewell L3 |
| S4 | 5 | sump Common |
| S5 | 6 | borewell L1 |
| S6 | 7 | borewell L2 |

The bias board's 1.65 V pedestal and a 1 V-rms clamp swing 0.24–3.06 V, inside
the S3 ADC's 12 dB range.

## 4. Parts

### 4.1 Already owned

| Part | Use |
|---|---|
| ESP32-S3 DevKitC-1 N16R8 (7Semi) | controller |
| 6-channel CT bias board, built 2026-11-08, with 6 panel sockets | `WIRING.md` §11.3 |
| 6 × SCT-013-030 (30 A / 1 V) | borewell L1–L3, sump Common / Start / Run |
| Hi-Link **HLK-10M05** (5 V 2 A 10 W) | node 5 V. Budget ≈ 4 W worst case (S3 + Wi-Fi, 3 relays on, SD write) |
| 4-relay module **HW-316**, JQC3F-05VDC-C, 10 A 250 VAC, JD-VCC jumper | channels 1–3 used, 4 spare |
| 2 × "817 Module" 2-channel opto boards (PC817C, 3 kΩ input resistor + LED per channel; outputs `V1`/`G`, `V2`/`G`; a jumper per channel of unknown purpose) | ch 1 float, ch 2 `PUMP ON`, ch 3–4 spare |
| MicroSD SPI module (VHC125 level shifter, AMS1117 regulator; pins CS SCK MOSI MISO VCC GND) | SD history; **VCC = 5 V** |
| GY-SHT40 breakout (VIN GND SCL SDA, 10 kΩ pull-ups on board, **no regulator**) | room temperature / humidity; **VIN = 3.3 V only** |
| Double-sided perfboard ≈ 7 × 9 cm | node board |
| Male header strips, 2 × 2-way screw terminals | connectors |

### 4.2 To buy

| Part | Qty | Note |
|---|:-:|---|
| Isolated 230 V → 12 V module, 3–5 W, e.g. Hi-Link **HLK-5M12** | 1 | float and `PUMP ON` loops only; its − never joins node GND. **Must be an isolated type** (≥ 3 kVAC input-output); a non-isolated buck would put mains potential on the float cable |
| 1 A fuse + holder | 2 | HLK-10M05; 12 V module |
| 22-pin female header | 2 | S3 is socketed |
| 10 kΩ ¼ W | 6 | 3 relay `IN` pull-ups, 2 opto output pull-ups, 1 SD CS pull-up |
| 470 µF 16 V + 100 nF | 1 each | 5 V entry |
| SMBJ15CA TVS | 2 | across each 12 V loop at the opto inputs |
| 1.8 kΩ ¼ W | 2 | only if a loop reads unreliably (§5.3) |
| MicroSD 8–32 GB, endurance / industrial grade | 1 | FAT32 |
| 2-pole switch, 1-pole switch | 1 each | bypass, `WIRING.md` §11.2 |
| Weatherproof junction box | 1 | float joint above water |
| Enclosure with a separate mains section, enclosed terminal blocks, ~6 cable glands, ferrules, wire | — | |
| 14-pin female header or 8-wire lead | 1 | to the CT bias board |

Superseded from earlier BOMs: HLK-20M5, 3-channel high-trigger relay module,
relay pull-downs, discrete PC817 + 1.2 kΩ + 1N4148 + float RC.

## 5. Wiring

### 5.1 Power

* HLK-10M05 fed from the **same L-N as the borewell contactor coil** (if the
  coil is 230 V) through a 1 A fuse — losing that phase drops coil and node
  together. If the coil is 415 V, feed it from a separate L-N, **never L-L**.
* HLK +5 V → node board 5 V entry (470 µF + 100 nF) → S3 `5V` pin, SD module
  `VCC`, relay module `JD-VCC` (and `VCC`, §5.2).
* S3 `3V3` pin → 3.3 V rail: CT bias board, SHT40, all pull-ups.
* Isolated 12 V module from the same fused feed, own fuse. Its output feeds
  only the two opto loops.

### 5.2 Relay module (HW-316, low-trigger)

* `JD-VCC` jumper **removed**. `JD-VCC` = 5 V, relay `GND` = node GND.
* `IN1/2/3` ← GPIO 15 / 16 / 17. **10 kΩ from each `IN` to 3.3 V** (never to
  5 V: the S3 pins are 3.6 V max). `IN4` left open (spare).
* **Logic is inverted:** `IN` low = relay energised. Firmware drives these
  pins active-low; the pull-ups make a floating pin (boot, flashing, S3 out of
  its socket) read off.
* **`VCC` (input side) — decided on the bench, before wiring:**
  1. Feed `VCC` from **5 V**. Touch `IN1` to 3.3 V: the relay must stay off
     and its LED dark. Touch `IN1` to GND: it must click on.
  2. If the relay clicks, chatters or the LED glows faintly with `IN1` at
     3.3 V, move `VCC` to **3.3 V** and repeat step 1.
  3. Record which one passed in `WIRING.md`.
* Contacts: unchanged from `WIRING.md` §11.2 (STOP = COM/NC in series, START =
  COM/NO across the button, 1 s pulse; bypass switches as there).
* **If the borewell coil measures 415 V**, the 250 VAC contact is under-rated
  for STOP: re-specify that relay before wiring (`WIRING.md` §11.2).

### 5.3 Opto boards (float and `PUMP ON`)

Each channel: input `IN`/`G` (3 kΩ + LED in series with the PC817 LED),
output `Vx`/`G` = the PC817 transistor.

* **Float, ch 1:** 12 V+ → float wire A; float wire B → `IN1`; `G` (input) →
  12 V −. TVS across `IN1`/`G`.
* **`PUMP ON`, ch 2:** 12 V+ → Astero `PUMP ON` C; NO → `IN2`; `G` → 12 V −.
  TVS across `IN2`/`G`.
* **Outputs:** `V1` → GPIO 18, `V2` → GPIO 21, each with 10 kΩ to 3.3 V;
  output `G` → node GND.
* Loop closed → opto on → GPIO low. Same polarity as the ESP32 design
  (`CONFIG_GF_FLOAT_LOW_LEVEL`, `PUMP ON` closed = low).
* Loop current ≈ 3 mA (12 V, 3 kΩ, two LEDs). If a contact reads unreliably,
  solder 1.8 kΩ across that channel's 3 kΩ (≈ 9 mA).
* **Bench check per channel, before wiring:** meter on Ω across `Vx`–`G`: open
  with no input, low (≤ a few hundred Ω) with 12 V on `IN`. Repeat with the
  yellow jumper removed; if either reading changes, record what the jumper
  does. Otherwise leave it as supplied.

### 5.4 SD module

`VCC` 5 V, `GND`, `MOSI` ← 11, `SCK` ← 12, `MISO` → 13, `CS` ← 14 with 10 kΩ
to 3.3 V. Only device on that SPI bus.

**Before the S3 is plugged in:** power the module from 5 V with a card in and
measure `MISO` to GND. It must not exceed 3.6 V (the VHC125 on these modules
normally runs from the module's own 3.3 V regulator). If it does, add a
1 kΩ / 2 kΩ divider on `MISO`.

### 5.5 SHT40

`VIN` 3.3 V, `GND`, `SDA` 40, `SCL` 41. I2C address 0x44. Mounted where it
reads room air, away from the HLK and relay coils.

### 5.6 CT bias board

Its 14-pin header (`WIRING.md` §11.3): S1–S6 → GPIO per §3, one `G` → S3 GND
(signal side, not the relay ground), `3V3` → S3 `3V3`. Lead ≤ 15 cm.

## 6. Node board layout (zones)

S3 on female headers, antenna overhanging the top edge with no copper or
parts under it; nothing in front of the USB-C ports so a cable fits.

* **Left of the S3, top:** CT header (GPIO 4–7 and 3V3 are here; GPIO 1/2 come
  across under the S3 from the right column).
* **Left, middle:** relay header (5 V, GND, IN1–3) with its three pull-ups;
  float input pull-up (GPIO 18).
* **Left, bottom:** SD header (GPIO 11–14, 5 V, GND); 5 V entry terminal with
  470 µF + 100 nF at the `5V`/`GND` pins.
* **Right of the S3:** SHT40 header (40/41), `PUMP ON` input (21) pull-up, opto
  output header (V1, V2, G).
* Ground: signal grounds (CT, opto outputs, SHT40, SD) meet at the S3 GND
  pins; the relay module's ground returns straight to the 5 V entry terminal.

Off the node board, in their own sections of the enclosure: HLK-10M05 and the
12 V module (mains), relay module (switches panel circuits), opto boards
(12 V loops), CT bias board. Hole-level layout is drawn once this design is
approved.

## 7. Bringing it online as a node

Firmware (`firmware/gf_node`, utility role) gains an `esp32s3` build:
* target `esp32s3`, octal PSRAM enabled;
* the pin map in §3 and the CT channel mapping;
* relays active-low;
* SHT40 driver in place of SHT30;
* SD history (below).

Everything else in the 2026-11-07 pump-control design carries over unchanged:
same node id `0x06`, same `/api/telemetry` and `/api/ctl*` contract, so the
terrace hub needs no change to see it. The ESP32 utility build stays buildable
(the sump node `0x05` still uses the classic ESP32).

**SD history, node role.** Recorded locally, independent of the hub and the
internet:
* every borewell and sump start and stop: time, run length, average current
  per channel, and the cause (float, app/dashboard command, protection trip,
  manual at the panel);
* float changes, relay actions, protection trips and holds;
* one row a minute of the channel currents, float, `PUMP ON`.

FAT32, never auto-formatted; a missing or failed card is reported and the
node runs on without it. A power cut loses at most the row being written.

**Viewing it (owner's decision, 2026-11-10): a history view on the current
hub's dashboard.** A firmware/dashboard change only — the terrace hub's
hardware is untouched.
* The node serves its history over HTTP (a range query by date returning the
  start/stop events and per-day run totals; minute rows on request).
* The hub's dashboard gains a **Pump history** view for the borewell and sump
  motor: runs for a chosen day / week / month with time, length, average
  current and cause, plus daily totals.
* *Author's call:* the dashboard's browser fetches the history **from the node
  directly** (the node adds a CORS header to that GET), using the node address
  the hub already holds. The hub never proxies it, so its tight heap
  (67 KB free, 31 KB low point, 2026-11-09) pays nothing. The view needs the
  viewer on the house LAN, as the dashboard already does.
* After the switchover the same view reads the card locally.

*Calls made in review (the author's, not the owner's — check them):*
* **Time:** SNTP over the house Wi-Fi. Until the clock is set, rows are
  stamped with boot count + uptime and flagged unsynced; nothing is held back.
* **Cause of a start/stop:** the node's own command (app/dashboard, protection,
  auto-by-float in node mode) if one was issued in the 10 s before the change;
  otherwise "panel / other" (NEC-49, Astero, or a hand on the buttons).
* **Retention:** one file per local day, never deleted. ~13 MB a year, so a
  32 GB card does not fill in the node's life; if it ever does, logging stops
  and the node reports it.
* **Build:** a third build directory (`build_util_s3`) with its own sdkconfig
  defaults and a 16 MB partition table; `build_util` (ESP32) and the sump
  build are untouched.

## 8. Hub switchover (later, not part of this work)

No hardware change: PSRAM and SD are on the board, and the hub talks to the
terrace over Wi-Fi. The firmware side is Plan B §3–§8 (terrace board becomes a
node; `hub_prod` targets the S3 and absorbs the utility role). Plan B's §5 pin
table is replaced by §3 here.

## 9. Bench tests before the panel

1. Relay `VCC` decision (§5.2) and opto channel checks (§5.3).
2. Power: 5 V at the S3 and relay `JD-VCC`; 3.3 V rail; SD module powered.
3. CT bias board checks from `WIRING.md` §11.3, then each clamp present at
   0 A reads 1–14 mV in the node's telemetry.
4. Relays: S3 out of its socket → no relay energised. S3 booting and
   reflashing → no relay clicks. The lamp tests of `WIRING.md` §11.2.
5. SD: card in → rows appear each minute; card out → node keeps running and
   reports the card missing.
6. SHT40 reads a plausible room temperature.

## 10. Still to measure on site (unchanged from `WIRING.md` §11.2)

Borewell contactor coil voltage (decides the STOP relay rating and the HLK
feed), float pair that closes hanging down, running currents, cable route.

## 11. Left to the builder

Hole-level perfboard layout; header pin orders; SD file format; the history
endpoint's exact shape and the dashboard view's look, within §7; firmware
structure for the S3 build.
