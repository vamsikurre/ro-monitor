# Hardware Specifications & Pin Allocations

**Document Version:** 2.1  
**Date:** 2026-08-25  
**System Architecture:** ESP32 HUB (Master) + 4x RS485 Arduino Nano Nodes + 2x Ground Floor Wi-Fi ESP32 Nodes  
**RS485 chain order:** `0x00 HUB -> 0x04 BATTERY ROOM -> 0x03 TWT -> 0x02 RWT` (**no terminators anywhere** — `WIRING.md` §12.3). Address `0x01` retired — the dosing sensor is wired direct to the hub (`WIRING.md` §13)  
**Node platforms:** `0x02`/`0x03` Arduino Nano, **`0x04` Arduino Pro Mini 5V/16MHz** (`WIRING.md` 10.1)

> **Pin allocation authority:** Section 3.1 below is kept identical to `WIRING.md` Section 1, which describes the hub as physically built. `WIRING.md` wins on conflict — this table is corrected to match it, never the reverse (phase-B spec §3.5 / §9). Aster terminal contact polarity and the `ALARM` output are specified in `WIRING.md` Section 6; read it before wiring anything to the controller.
>
> **Corrected 2026-08-25:** this table previously listed `GPIO 33 IN_RWT_FLOT`, an `IN_DOS_LVL` channel, `GPIO 27` as an input, and an 8-channel PC817 board. None of those exist on the built hub.

---

## 1. System Topology Overview

```
 [NO TERMINATOR - WIRING.md 12.3]
┌────────────────────┐
│  ESP32-S HUB (0x00)│ (RO Room Bus Master)
│   XY-485 Master    │
│ + AJ-SR04M direct │ (Dosing tank, ~1 m - no node, see WIRING.md 13)
└─────────┬──────────┘
          │ Cat5e 1: Outbound Pair (Pins 4 & 5: Blue / White-Blue - length TBM)
          ▼
┌────────────────────┐
│BATTERY ROOM (0x04) │ (Battery Room - SHT30 Climate & Exhaust Fan)
│  Pro Mini 5V/16MHz │  NO termination resistor - mid-chain
└─────────┬──────────┘
          │
          │ Cat5e 2: Outbound Pair (Pins 4 & 5: Blue / White-Blue - length TBM)
          ▼
┌────────────────────┐
│  TWT NODE (0x03)   │ (Roof Top - Treated Water Tank)
│    XY-485 Auto     │
└─────────┬──────────┘
          │
          │ Cat5e 3: Roof-to-roof Outbound Pair (length TBM)
          ▼
┌────────────────────┐
│  RWT NODE (0x02)   │ (Roof Top - Raw Water Tank)
│    XY-485 Auto     │
│  NO TERMINATOR     │  END OF BUS
└────────────────────┘

========================================================================================
GROUND FLOOR SUBSYSTEM (WI-FI LAN, POLLED BY THE HUB) - 0x05 READS ONLY, 0x06 HAS 3 RELAYS
========================================================================================
┌───────────────────────────────┐        ┌─────────────────────────────────────────┐
│     ESP32 NODE 1 (0x05)       │        │           ESP32 NODE 2 (0x06)           │
│  - Sump Level: ultrasonic OR  │        │  - Borewell + sump motor CT clamps      │
│    4-20 mA loop (J-LOOP)      │        │    (6 channels, 5 fitted, 1 empty)      │
│  - AJ-SR04M Sensor            │        │  - Astero PUMP ON dry contact (sump)    │
│  - 230V -> 12V module -> buck │        │  - Sump float opto + 3 relays (ctl)     │
│    -> 5V (loop needs the 12V) │        │  - SHT30 (utility room temp/RH)         │
│                                │        │  - Hi-Link HLK-20M5 (5V DC)             │
└───────────────────────────────┘        └─────────────────────────────────────────┘
```

**Relays on node 0x06 only.** Node 0x05 only reads. Node 0x06 carries a
3-channel relay module for borewell START/STOP and sump STOP (§3.5,
`WIRING.md` §11.2); the 4-channel interlock design of 2026-09-08 and before
was never built.

---

## 2. Complete Bill of Materials (BOM)

| Item Description | Model / SKU | Qty | Location / Role |
| :--- | :--- | :---: | :--- |
| **Main RO Bus Power Supply** | Hi-Link `HLK-20M12` (12V / 20W / 1.6A) | 1 | RO Room - Master 12V DC RS485 bus power |
| **Ground Floor Power Supplies**| Hi-Link `HLK-20M5` (5V / 20W / 4.0A) | 1 | Ground Floor - **Node 2 (Utility, `0x06`) only.** Node 1 (Sump, `0x05`) needs 12 V for its `J-LOOP` transducer provision and runs 230V → 12V module → buck → 5V instead — `WIRING.md` §11.1 |
| **Auxiliary Supply** | Hi-Link `HLK-10M05` (5V / 10W / 2.0A) | 1 | Spare / Local 5V high-current logic rail |
| **RS485 Transceiver** | `XY-485` (Auto-Flow Control) | 4 | Hardware auto TX/RX direction switching (1x Hub, 3x slave nodes) |
| **Current Clamp** | `SCT-013-030` split-core CT, 30 A / 1 V output | 8 | 1x HPP + 1x RWP on the hub (`WIRING.md` §14; nameplates in §14.5 — RWP is 6.2 A max, so 3 turns), then **3 phases each** on the ground-floor sump and borewell motors (§11.3). Voltage-output variant: burden resistor is inside, do not add one. Sump and borewell have **no readable nameplate** (submersible, confirmed 2026-08-27) — size from the starter overload dial and a clamp meter, and expect to need 2-3 turns for resolution (`WIRING.md` §11.3.1) |
| **220V AC Opto Isolator** | 1-Channel 220V AC Optocoupler Module | 2 | RO Room (HPP/RWP) only. **The ground floor has none** — its motors are read by CT clamps and the Astero `PUMP ON` dry contact, not by sensing the contactor coil (`WIRING.md` §11.2). The ground floor's sump float uses its own PC817 and isolated 12 V module (rows below) — **a 5th of this AC part** is still needed only if the Aster `ALARM` output measures as switched mains — see `WIRING.md` 6.4 |
| **DC Dry-Contact Opto** | 4-Channel PC817 Optocoupler Board | 1 | RO Room - Aster controller dry switch isolation. **As-built part**; all 4 channels used: `RL1`, `RL2`, `LPS`, `TWT FLOTY`. `IN_ALARM` needed no optocoupler and moved to a direct input on GPIO 13, which freed channel 3 for `LPS` (`WIRING.md` §6.6). **An 8-channel PC817 board is already owned and unused** (order 2026-08-16) — the 4-channel one was fitted because it was to hand, so extra taps need no purchase, only a rewire. See §0.4 of `WIRING.md` for why pins, not channels, are now the limit |
| **Relay Modules** | 4-Channel 5V Relay Board | 1 | RO Room (Aster Float Emulation) only. The ground floor's only relays are node `0x06`'s 3-channel module below (`WIRING.md` §11.2); node `0x05` has none |
| **Relay Module (Utility node)** | 3-channel 5 V relay module, high/low trigger jumper set HIGH, ≥ 250 VAC 10 A, JD-VCC opto | 1 | Node `0x06`: `RLY_BORE_START` / `RLY_BORE_STOP` / `RLY_SUMP_STOP` on GPIO 16/17/18 — `WIRING.md` §11.2 |
| **Relay input pull-downs** | 10 kΩ 0.25 W | 3 | One from each relay `IN` to GND, so a floating pin reads off |
| **Isolated 12 V module** | Isolated 230 V → 12 V module | 1 | Powers the sump float loop only; output not tied to node GND (`WIRING.md` §11.2) |
| **Float-loop opto** | PC817 (single) | 1 | Sump float → GPIO 26, isolated |
| **Float-loop parts** | 1.2 kΩ 0.25 W, 1N4148, 10 kΩ, 100 nF × 2, TVS SMBJ15CA | 1 set | 1.2 kΩ sets ~9 mA; 1N4148 reverse across the opto LED; 10 kΩ + 100 nF on GPIO 26 (second 100 nF spare); TVS across the float wires at the board |
| **Bypass switches** | 2-pole (borewell), 1-pole (sump) | 2 | Take the node out of the starter / float circuit — `WIRING.md` §11.2 |
| **Junction box** | Weatherproof | 1 | Above-water joint between the float extension cable and the sump float |
| **Relay Module (Single)** | 1-Channel 5V Relay Board | 2 | Battery Room (Exhaust Fan Switching); RWT node `0x02` sump float relay (`WIRING.md` §9.8) |
| **Ultrasonic Sensors** | Waterproof Ultrasonic (**AJ-SR04M**) | 4 | **Dosing (wired direct to hub)**, RWT (`0x02`), TWT (`0x03`), Ground Sump (`0x05`). Confirm `R19` mode pad is empty (Trig/Echo mode) — `WIRING.md` §9.0 |
| **Resistors** | 1 kΩ + 1.8 kΩ (1/4 W) | 2 pairs | `ECHO` 5V→3.3V dividers: hub dosing sensor + ground-floor sump sensor. **1.8 kΩ as built**, not the 2 kΩ originally specified — `WIRING.md` §1, §13 |
| **Environmental Sensors** | GY-SHT30-D Digital Temp & Humidity | 2 | 1x RO Room (Hub I2C) + 1x Battery Room (Node 4 I2C) |
| **Ambient Light Sensor** | 7Semi OPT3004 Digital Ambient Light breakout (I2C, Qwiic) | 1 | RWT node `0x02`, `A4`/`A5`, address `0x45`. Faces the sky; drives **Dark Outside** for the building lights via Alexa — `WIRING.md` §9.6, `RS485_PROTOCOL.md` §4.6 |
| **Microcontrollers** | ESP32-WROOM-32 DevKit — **record pins-per-side AND row pitch before reordering** (TODO: measure the hub's socket) | 3 | 1x Central Hub + 2x Ground Floor Nodes. **Pin count alone is not enough to order by** — ESP32 DevKits ship in several row pitches (commonly 0.9" and 1.0", some 1.1") with identical pin counts and identical labels, and listings rarely state which. A wrong-pitch board arrives looking correct and will not seat. Count the perfboard holes between the two socket rows and order to that number (`WIRING.md` §0.3.1) — cost a wasted purchase 2026-09-03 |
| **Microcontrollers** | Arduino Nano (ATmega328P) | 2 | RS485 Slave Nodes `0x02`, `0x03` |
| **Microcontrollers** | Arduino Pro Mini (ATmega328P-AU, **5V / 16 MHz**) | 1 | RS485 Slave Node `0x04` Battery Room. Needs an FTDI/CP2102 adapter to program — see `WIRING.md` 10.1 |

---

## 3. Pin Allocations by Subsystem

### 3.1. ESP32-S Central Hub Pin Allocations (RO Room)
| ESP32 GPIO | Pin Function | Connected Hardware / Circuit | Direction | Interface Notes |
| :--- | :--- | :--- | :--- | :--- |
| **GPIO 16** | `RS485_RX` | XY-485 Module `RXD` | Input | 3.3V UART2 RX |
| **GPIO 17** | `RS485_TX` | XY-485 Module `TXD` | Output | 3.3V UART2 TX |
| **GPIO 21** | `I2C_SDA` | GY-SHT30-D `SDA` (RO Room) | Bidirectional | I2C SDA (4.7kΩ pull-up to 3.3V) |
| **GPIO 22** | `I2C_SCL` | GY-SHT30-D `SCL` (RO Room) | Output | I2C SCL (100kHz standard) |
| **GPIO 34** | `IN_HPP_AC` | 220V AC Optocoupler Module 1 `OUT` | Input | Active LOW when HPP 240V contactor active. Onboard 47 k pull-up to `VCC`; wire `VCC` to 3V3 |
| **GPIO 35** | `IN_RWP_AC` | 220V AC Optocoupler Module 2 `OUT` | Input | Active LOW when RWP 240V active. Onboard 47 k pull-up to `VCC`; wire `VCC` to 3V3 |
| **GPIO 32** | `IN_TWT_FLOT` | 4-Ch PC817 Board Ch 4 `V4` | Input | Aster `TWT FLOTY` loop. LOW = closed = tank not full |
| **GPIO 26** | `IN_RL1_STAT` | 4-Ch PC817 Board Ch 1 `V1` | Input | Aster RL1 contact. LOW = closed = output active |
| **GPIO 25** | `IN_RL2_STAT` | 4-Ch PC817 Board Ch 2 `V2` | Input | Aster RL2 contact. LOW = closed = output active |
| **GPIO 33** | `IN_LPS` | 4-Ch PC817 Board Ch 3 `V3` | Input | Aster `LPS` low-pressure contact, `C`/`NO`. Took this channel from `IN_ALARM` on 2026-08-27 |
| **GPIO 13** | `IN_ALARM` | Aster `AUX OP` relay `C`/`NO`, **direct** | Input | No optocoupler, no external parts — the relay contact is already the isolation barrier and the relay is enclosed. `INPUT_PULLUP`, debounced 6-of-8 in firmware (`WIRING.md` §6.6) |
| **GPIO 36** | `IN_HPP_CT` | SCT-013-030 clamp (HPP) | Input | Analog, ADC1_CH0. Motor current for health trending — spec §7.3 |
| **GPIO 39** | `IN_RWP_CT` | SCT-013-030 clamp (RWP) | Input | Analog, ADC1_CH3. Motor current for health trending — spec §7.3 |
| **GPIO 27** | `OUT_RLY_TWT` | 4-Ch Relay Module IN1 | Output | TWT Float Switch Emulation (`COM`/`NC`, de-energized = closed). Phase C |
| **GPIO 23** | `OUT_RLY_RWT` | 4-Ch Relay Module IN2 | Output | RWT Float Switch Emulation (`COM`/`NC`, de-energized = closed). Phase C |
| **GPIO 18** | `OUT_RLY_DOS` | 4-Ch Relay Module IN3 | Output | Dosing Level Switch Emulation (`COM`/`NC`, de-energized = closed). Phase C |
| **GPIO 19** | `OUT_RLY_AUX` | 4-Ch Relay Module IN4 | Output | Auxiliary / interlock override. Polarity depends on target terminal (`WIRING.md` 7.2). Phase C |
| **GPIO 5** | - | Free | - | Was the AJ-SR04M `TRIG` (`WIRING.md` §13.2) |
| **GPIO 4** | `DOS_LEVEL` | XKC-Y25-PNP (Dosing) `OUT` | Input | High = liquid at sensor (`WIRING.md` §13.2). **1 kΩ/1.8 kΩ divider as built** (5V→3.21V) |
| **GPIO 2** | `LED_STATUS` | System Heartbeat LED | Output | Active HIGH onboard LED |
| **GPIO 0** | `BTN_BOOT` | Onboard BOOT Button | Input | Factory reset / provisioning trigger |

**Constraints:** GPIO 34-39 have no internal pull-up, but the AC opto module supplies a 47 k pull-up from `OUT` to `VCC` (**corrected 2026-08-27** — `WIRING.md` §1), so 34 and 35 need no external resistor, only `VCC` on 3V3. The four open-collector PC817 channels sit on pull-up-capable pins (25/26/32/33). GPIO 6-11 are flash, 1/3 are the serial console. **Updated 2026-08-27:** 4/5 went to the dosing ultrasonic and **13 now carries `IN_ALARM` directly** (§6.6), so of what is left **12 and 15 are strapping pins** — 12 selects flash voltage at boot — which leaves **GPIO 14 as the last comfortable spare on this board**.

---

### 3.2. Arduino Nano Tank Nodes Pin Allocations (Nodes 0x02, 0x03)
| Nano Pin | Pin Function | Connected Hardware | Direction | Notes |
| :--- | :--- | :--- | :--- | :--- |
| **D2** | `RS485_RX` | XY-485 Module `RXD` | Input | SoftwareSerial RX |
| **D3** | `RS485_TX` | XY-485 Module `TXD` | Output | SoftwareSerial TX |
| **D6** | `SW_DEAD_LOW` | XKC level switch `OUT` (yellow) | Input | HIGH = wet. 10 kΩ pull-down. `0x02` and `0x03` (`WIRING.md` §9.7) |
| **D7** | `US_TRIG` | — (was AJ-SR04M `TRIG`) | Output | **Unused since 2026-12-08**: no ultrasonic on either tank. Driven LOW; wire nothing |
| **D8** | `US_ECHO` | — (was AJ-SR04M `ECHO`) | Input | **Unused since 2026-12-08** |
| **D9** | `OUT_SUMP_RLY` | 1-Channel Relay Board `IN` | Output | `0x02` only, fw 1.04: active LOW sump-motor float relay (`WIRING.md` §9.8). Unconnected on `0x03` |
| **D10** | `SW_LOW` | XKC level switch `OUT` | Input | HIGH = wet. 10 kΩ pull-down. `0x03`, and `0x02` from fw 1.04 |
| **D11** | `SW_HIGH` | XKC level switch `OUT` | Input | HIGH = wet. 10 kΩ pull-down. `0x03`, and `0x02` from fw 1.04 |
| **D12** | `SW_OVERFLOW` | XKC level switch `OUT` | Input | HIGH = wet. 10 kΩ pull-down. `0x02` and `0x03` |
| **A0** | `ADDR_SEL0` | Hardware Node Address Bit 0 | Input | `INPUT_PULLUP`: open = 1, GND = 0. `ADDR_MAP` lookup: `WIRING.md` §9.1 |
| **A1** | `ADDR_SEL1` | Hardware Node Address Bit 1 | Input | `0x02` = A0 GND. `0x03` = A1 GND. `0x04` = both open. Both GND = unassigned |
| **D13** | `LED_STATUS` | Status / RS485 Activity | Output | Blinks on successful poll |

---

### 3.3. Arduino Pro Mini Battery Room Node (Node 0x04)

Built on a **Pro Mini (5V / 16 MHz)**, not a Nano. Pin functions are identical — same ATmega328P, same firmware binary — but the power feed, the `A4`/`A5` breakout and programming differ. Build notes: `WIRING.md` 10.1.

| Pro Mini Pin | Pin Function | Connected Hardware | Direction | Notes |
| :--- | :--- | :--- | :--- | :--- |
| **VCC** | `+5V_IN` | Mini560 / LM2596 buck `VOUT+` | Power In | **Feed here, not `RAW`.** `RAW` routes through a SOT-23 LDO that cannot dissipate 12V→5V at this node's load |
| **D2** | `RS485_RX` | XY-485 Module `RXD` | Input | SoftwareSerial RX. `D0`/`D1` stay free for the FTDI header |
| **D3** | `RS485_TX` | XY-485 Module `TXD` | Output | SoftwareSerial TX |
| **A4** | `I2C_SDA` | GY-SHT30-D `SDA` | Bidirectional | Hardware I2C SDA (`PC4`). **Inner pad — not on the edge header** |
| **A5** | `I2C_SCL` | GY-SHT30-D `SCL` | Output | Hardware I2C SCL (`PC5`). **Inner pad — not on the edge header** |
| **D9** | `OUT_FAN_RLY` | 1-Channel Relay Board `IN` | Output | Active LOW Exhaust Fan control |
| **D13** | `LED_STATUS` | Onboard LED | Output | Heartbeat indicator |
| **A0 / A1** | `ADDR_SEL0/1` | Address jumpers | Input | **`0x04` = both left unconnected** (as-built). Leave both pads open — `WIRING.md` §9.1 |
| **DTR / TXO / RXI** | Programming | FTDI / CP2102 adapter (5V) | — | `DTR` must be wired or uploads time out. Disconnect the buck 5V while the adapter is attached |

---

### 3.4. Ground Floor ESP32 Node 1: Sump Telemetry (0x05)
| ESP32 GPIO | Pin Function | Connected Hardware | Direction | Notes |
| :--- | :--- | :--- | :--- | :--- |
| **GPIO 5** | `US_TRIG` | AJ-SR04M Sensor `TRIG` | Output | 10µs ultrasonic trigger |
| **GPIO 18** | `US_ECHO` | AJ-SR04M Sensor `ECHO` | Input | 5V $\to$ 3.3V resistor voltage divider (1kΩ/2kΩ) |
| **GPIO 34** | `LOOP_SENSE` | `J-LOOP` pin 2, 4-20 mA loop sense | Input | Analog, ADC1_CH6. 0 when no transducer is fitted — `WIRING.md` §11.1, §9.4.2 |
| **GPIO 25** | `PRESS_FIT` | `J-PRESS` shunt to GND | Input, pull-up | Shunt fitted = pressure transducer is the source; off = ultrasonic — `WIRING.md` §11.1 |

---

### 3.5. Ground Floor ESP32 Node 2: Utility Room Monitoring (0x06)

**History.** Until 2026-11-07 this node only read the panel (a 4-channel relay
interlock design of 2026-09-08 and before was never built). The pump-control
design supersedes that: three relays on GPIO 16/17/18 and the sump float on
GPIO 26 (`WIRING.md` §11.2). The RWT floaty is no longer read (`rwt_floty` is
always `null`).

| ESP32 GPIO | Pin Function | Connected Hardware | Direction | Notes |
| :--- | :--- | :--- | :--- | :--- |
| **GPIO 32** | `BORE_CT_L1` | SCT-013-030 clamp | Input | Analog, ADC1_CH4. Borewell phase L1 — `WIRING.md` §11.3 |
| **GPIO 33** | `BORE_CT_L2` | SCT-013-030 clamp | Input | Analog, ADC1_CH5. Borewell phase L2 |
| **GPIO 34** | `BORE_CT_L3` | SCT-013-030 clamp | Input | Analog, ADC1_CH6. Borewell phase L3 |
| **GPIO 35** | `SUMP_CT_L1` | SCT-013-030 clamp | Input | Analog, ADC1_CH7. Sump motor phase L1 |
| **GPIO 36** | `SUMP_CT_L2` | SCT-013-030 clamp | Input | Analog, ADC1_CH0. Sump motor phase L2 |
| **GPIO 39** | `SUMP_CT_L3` | SCT-013-030 clamp | Input | Analog, ADC1_CH3. Sump motor phase L3 — socket built, no clamp fitted yet |
| **GPIO 25** | `PUMP_ON` | Astero `PUMP ON (C, NO)` dry contact | Input, pull-up | Sump-motor run signal, wired like the hub's own `IN_ALARM` — `WIRING.md` §11.2, §11.4 |
| **GPIO 26** | `SUMP_FLOAT` | PC817 opto across the float loop | Input, pull-up | Low = opto on = float loop closed (`CONFIG_GF_FLOAT_LOW_LEVEL`); the node's own sump-low reading for pump control |
| **GPIO 16** | `RLY_BORE_START` | Relay, borewell START | Output | High-trigger, 10 k pull-down on the relay input; 1 s pulse |
| **GPIO 17** | `RLY_BORE_STOP` | Relay, borewell STOP | Output | High-trigger, 10 k pull-down on the relay input |
| **GPIO 18** | `RLY_SUMP_STOP` | Relay, sump motor STOP | Output | High-trigger, 10 k pull-down on the relay input |
| **GPIO 21** | `I2C_SDA` | GY-SHT30-D `SDA` | Bidirectional | Utility room temperature/humidity |
| **GPIO 22** | `I2C_SCL` | GY-SHT30-D `SCL` | Output | I2C SCL |

**No status LED on either ground-floor node.** Both tables listed `GPIO 2` as a
Wi-Fi heartbeat LED; `firmware/gf_node/main/gf.h` defines no such pin and no
node source drives one, so the row was documentation of a feature that does not
exist — exactly the documented-but-unread shape `docs/check_pinmap.py` now fails
on for these two tables. Liveness is read from the hub's node list, or directly
from `GET /` on the node, which prints its role, id and firmware.
