# Hub controls RO production from the TWT level switches — design

Status: **approved and implemented** (2026-12-08); plan `docs/superpowers/plans/2026-12-08-twt-hub-control.md`. Builds on
`2026-12-08-twt-standpipe-level-switches.md` (four XKC switches on the TWT standpipe,
node 0x03, fw 1.03).

## Intent

The hub, not the Aster float, decides when the RO plant makes water: it fills TWT
from the low switch to the high switch, and it keeps the plant quiet at night unless
the tank has actually run down. The Aster's TWT float stays **disconnected**. The
fallback, if the hub misbehaves, is the operator rewiring the panel by hand to bypass
the hub.

## Goals

- **Day:** start when the **low** switch goes dry, stop when the **high** switch goes
  wet. The gap between them stops the plant short-cycling.
- **Quiet hours (default 22:00–06:00):** start only when the **dead-low** switch goes
  dry, and stop when the **low** switch goes wet.
- A run in progress follows the rules of the period it is in. A night run (started at
  dead low) that is still going at 06:00 continues to high. A day run still going at
  22:00 stops at low if low is already wet.
- **Off by default.** Flashing changes nothing until it is enabled on `/cal`.

## Anti-goals

- Any hub failure that can overflow the tank.
- Silently holding the plant off. Every hold must be visible and say why.

## Approach (chosen: A)

| | Wiring of Relay 1 on `TWT FLOTY` | Hub dead / crashed / unpowered |
| :--- | :--- | :--- |
| **A (chosen)** | `COM`/`NO`, float removed. **Energised = loop closed = run permitted** | loop open → `TW TANK FULL!!` → **plant stops** |
| B | `COM`/`NC` (today's `WIRING.md` §7.2 spec) | loop closed → plant runs with nothing to stop it → overflow |

B was rejected: with the float disconnected, any hub crash becomes the 2026-09-13
overflow. A third option, running the control on the TWT node, does not fit: the
relay and the clock are on the hub. Under A the worst a hub failure does is let TWT
drain, and the dead-low alert reports that.

The hub can only **permit** a run. The Aster still starts and stops the plant
according to its own interlocks (LPS, RWT, dosing, flush cycles).

## Behaviour

State: `want_run` (bool), held across cycles. Relay 1 energised ⇔ `enabled && want_run
&& safe`.

- **safe** is false, so the relay drops and the plant stops, when any of these holds:
  - TWT node offline;
  - switches implausible or not all four fitted;
  - the **overflow** switch is wet;
  - (manual, 2026-12-08) `/cal` can latch Relay 1 to Run or Stop, which overrides the
    level rules and quiet hours until set back to Auto or the hub reboots. A wet
    overflow switch still cancels a manual Run.
- **Start** (`want_run` false → true):
  - day: low dry;
  - quiet hours: dead low dry.
- **Stop** (`want_run` true → false):
  - day: high wet;
  - quiet hours: low wet.
- **Clock not yet set** (no SNTP since boot): treat as day. Better to make water
  than to hold a tank empty on a guess.
- **When disabled:** relay de-energised, i.e. the plant is held off under A. The
  page says so, because under A wiring "disabled" means "the plant cannot run until
  rewired".
- **Debounce:** a switch edge counts only after it has held for a few polls, so
  splash at a switch does not flip `want_run` (builder's call: ~10 s).

## Settings and visibility

- **Settings, on `/cal` and stored in NVS:**
  - `TWT control` enable (default off);
  - quiet start and quiet end, as whole hours.
- **Dashboard and the RainMaker status:** one line, e.g. "RO control: filling to
  high", "holding: quiet hours", "holding: TWT offline", "off".
- **Alerts:**
  - on every change into a *safety* hold (node offline, switches implausible,
    overflow), once;
  - reuse the existing overflow and dead-low alerts.
  - Ordinary start/stop is already announced by the plant on/off notifications.

## Commissioning (WIRING.md §7.2 to be rewritten)

1. Lift the float wires off `TWT FLOTY`, and land Relay 1 `COM`/`NO` there.
2. Meter it: hub idle reads open; `/cal` Relay 1 Run reads closed. This
   also settles the as-built inversion recorded in §7.2.
3. Enable on `/cal`. Watch one full day cycle (low → high) and one quiet-hours
   decision.
4. Backup: put the float back on `TWT FLOTY` and lift the relay wires. The plant is
   then exactly as it was before the hub.

## Left to the builder

- Where the state machine lives: a pure function, tested on the host like
  `check_switches.py`.
- Exact status words, and the debounce count.
- The `/cal` form layout, following the dark-lux and fan settings.
