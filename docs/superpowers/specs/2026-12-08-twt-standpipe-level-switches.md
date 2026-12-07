# TWT level: standpipe + four XKC-Y26 switches (DRAFT — pending field test)

Status: **proposed, not built.** Replaces the TWT ultrasonic (ruled out, `WIRING.md` §9.3)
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
unconnected. Old firmware still drives `D7` as an output, so no sensor goes there.

| Sensor | Nano pin | Pull-down at node | Cat5e conductor |
| :--- | :---: | :--- | :--- |
| Dead low | `D6` | 10 kΩ to GND | Orange |
| Low | `D9` | 10 kΩ to GND | Orange-white |
| High | `D10` | 10 kΩ to GND | Green |
| Overflow | `D11` | 10 kΩ to GND | Green-white |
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

Results: _pending_

## After the test passes

- `ro_node.ino`: read `D6`/`D9`/`D10`/`D11`, debounce, report four level bits, drop the
  ultrasonic path on 0x03.
- Hub: decode the bits, show the level as a band, alert on dead-low and overflow.
- `WIRING.md`: update the §9.3/§9.4 TWT text and the tank-node pin table (0x02 and
  0x03 then differ).
