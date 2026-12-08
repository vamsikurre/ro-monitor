# TWT level: standpipe + four XKC-Y26 switches (DRAFT — pending field test)

Status: **field test passed 2026-12-08; node firmware 1.03 + hub written.** Was: proposed, not built. Replaces the TWT ultrasonic (ruled out, `WIRING.md` §9.3)
and the PR15C pressure-transducer plan (§9.4). `WIRING.md` and `ro_node.ino` are
updated only after the field test below passes.

## Why

- XKC capacitive sensors only see through thin (≲20 mm) non-metallic walls. TWT is
  concrete, so they cannot go on the tank wall.
- Chosen over the pressure transducer: fixed trip points, no drift, no breathing
  enclosure (§9.4 requirement 1). Cost: four discrete levels instead of a continuous one.

## Plumbing

The unused bottom outlet feeds an external standpipe that rises to the top of the tank
and is open to air.

- The pipe top (vent) must be **above the overflow lip**. It may turn back into the tank.
- Use **opaque** ¾"–1" PVC/CPVC (no algae). 1" if the probes also go inside.
- Sensors go only on **straight vertical pipe**, away from fittings and collars.
- No level or sagging horizontal runs (air traps). Sideways runs slope upward.
- At the bottom: a tee and a **ball valve** for flushing silt.

| Sensor | Height |
| :--- | :--- |
| Dead low | just above the outlet |
| Low | set by alert preference (tank ~1.5 m deep) |
| High | set by alert preference |
| Overflow | ~50 mm below the overflow lip |

## Node 0x03 wiring

**Remove:** the AJ-SR04M and its wiring on `D7` (TRIG) and `D8` (ECHO). Leave both pins
unconnected. Old firmware still drives `D7` as an output, so no sensor goes there. **Not `D9` either** (corrected 2026-12-08): it is `PIN_FAN_RELAY`, driven HIGH on every node.

| Sensor | Nano pin | Pull-down at node | Cat5e conductor |
| :--- | :---: | :--- | :--- |
| Dead low | `D6` | 10 kΩ to GND | Orange |
| Low | `D10` | 10 kΩ to GND | Orange-white |
| High | `D11` | 10 kΩ to GND | Green |
| Overflow | `D12` | 10 kΩ to GND | Green-white |
| +5 V (all brown) | buck 5 V | — | Brown + brown-white |
| GND (all blue) | GND | — | Blue + blue-white |

- Sensors run on **5 V**, so the PNP output is 5 V = Nano logic, and no divider is
  needed. **Never 9/12 V into the Nano.**
- XKC wires: brown +, blue −, yellow OUT, **black (mode) insulated and floating**.
  Grounding black inverts the sensor (`WIRING.md` §13.2). Check the Y26 colours
  against its label.
- The pull-downs make a cut wire read dry (the safe failure).
- Unchanged: RS485 `D2`/`D3`, DS18B20 `D4`, TDS `D5`/`A6`, address `A0`/`A1`,
  `J-PRESS` (shunt off).

## Temperature / TDS probes

The plan is to lower them down the standpipe from the top. **Concern:** the standpipe
is a dead leg and sun-heated, so the temperature reads the pipe, not the tank, and TDS
reads stagnant water. Preferred: drop the probes through the existing roof wire hole
instead. If they must go in the pipe: hang them at the bottom near the outlet, use 1"
pipe, and bench-test that the cables passing the XKCs don't trip them.

## Field test (before buying 4× Y26)

1. **Does the pipe follow the tank?** Use a weighted string, measuring from the
   roof-slab top, down the standpipe and down the tank's roof hole. The two should
   agree within ~10 mm. Change the level ~10 cm and repeat. If the pipe trails by
   more than a minute, there's an air trap or silt: flush and check the slope.
2. **Does the XKC see water through this pipe?** Use the XKC-Y25-PNP already owned on
   a **9 V battery** (brown +, blue −, black floating). The LED lights when wet; yellow
   reads ~9 V wet / 0 V dry on a meter. Bench-test on a full and an empty offcut, then
   slide it up the standpipe: where the LED goes out should match the string depth.
   - Keep your hand more than 5 cm away, wipe the pipe dry, no air gap.
   - If there's no change on a ¾" offcut, try 1".

Results: **passed 2026-12-08**: the standpipe follows the tank and the XKC-Y25 sees water through the pipe. The pressure transducer stays planned as the TWT continuous reading and backup, fitted when a plumber is available (`J-PRESS`; switches remain the backstop).

## RWT (0x02): two XKC-Y25 switches as a backstop

Decided 2026-12-08: **4× XKC-Y26PNP on the TWT standpipe, 2× XKC-Y25 on the RWT wall.**
RWT is a plastic tank, so the sensors go straight on the outside wall with no
standpipe.

- Levels: **dead low** (`D6`) and **overflow** (`D12`), on the same pins as
  TWT, so both nodes run one firmware and the unused bits read dry. _Confirm the
  levels._
- The XKC-Y25PNP is out of stock, so buy the **XKC-Y25-V** (5–24 V, voltage output).
  Its high level equals its supply voltage, so it **must be powered from the node's
  5 V**: 12 V would go straight into the Nano. The 10 kΩ pull-downs stay. Check its
  datasheet for the wire colours and that it reads high when wet with black floating.
- **Revised 2026-12-08: RWT has no ultrasonic either** (unreliable). Two switches now, a PR15C later (its board needs the `J-LOOP`/`J-PRESS` provision added). Until then RWT shows switch state, not a percentage.

## After the test passes

- Done (fw 1.03): `ro_node.ino` reads `D6`/`D10`/`D11`/`D12`, reports the level bits in byte 7, drops the
  ultrasonic path on 0x03.
- Done: hub decodes byte 7 (step level for TWT, overflow and dead-low alerts,
  no-production alert suppressed on a step level); `docs/check_switches.py` pins it.
- Done: `WIRING.md` §9.7 and the tank-node pin table, `HARDWARE.md` §3.2,
  `RS485_PROTOCOL.md` §4.2.
