# Hub controls the sump motor from the RWT level switches — design

Status: **approved and implemented** (2026-12-09); plan `docs/superpowers/plans/2026-12-09-rwt-sump-control.md`. Sibling of
`2026-12-08-twt-hub-control-design.md`, which did the same for the RO plant and TWT.

## Intent

The sump motor (Astero Submersible 2.0 HP panel, ground floor, `WIRING.md` §11.2)
fills the RWT. Today the RWT float drives it, through a wire that already runs from
the RWT down to the panel's `TWT FLOTY` input. The operator wants the non-contact
XKC switches to decide instead. Later the float will be removed. Until then the
float stays as the manual backup: rewire it in place of the relay.

## Goals

- **Start** the sump when the RWT **low** switch goes dry. **Stop** it when the
  **high** switch goes wet. No quiet hours (my call: none were asked for, and the
  sump has to keep the RWT ready for the RO plant at night).
- The **overflow** switch going wet stops the sump immediately.
- **Off by default**, with an enable checkbox on `/cal`.
- `/cal` manual Auto / Run / Stop latch, as for the hub relays. A reboot returns
  it to Auto, and a wet overflow switch or an offline RWT node cancels Run.

## Anti-goals

- Any failure that can overflow the RWT. Hub dead, bus dead, node dead or a
  switch fault must all end with the sump **stopped**.
- A hold the operator cannot see. The status shows why the sump is held.

## Approach (chosen: B)

| | Decides | Hub / bus down |
| :--- | :--- | :--- |
| A | the RWT Nano, on its own | keeps filling, but rules and overrides change only by USB at the tank |
| **B (chosen)** | **the hub**; the Nano only holds the relay | sump stops; the RWT drains until the RO plant stops on RWT dead low. That never overflows, and the dead-low alert reports it |

## Design

- **Hardware:**
  - Two more XKC-Y25 switches on the RWT, at **low** (D10) and **high** (D11). The
    Nano already reads those pins. Its fitted mask for 0x02 changes from `0x09` to
    `0x0F`.
  - A 1-channel relay module on **D9** (`PIN_FAN_RELAY`, active-low). It is the
    same part as the battery-room fan relay, so it needs no new pin. The relay
    contact goes on the existing float wire at the sump panel's `TWT FLOTY` input,
    and the float wires are lifted.
- **Fail-safe contact:** wire the contact so that **de-energised reads as "tank
  full"** on `TWT FLOTY`. If the Astero reads an open loop as full, use COM/NO.
  If it reads a closed loop as full, use COM/NC. Settle this with a meter at
  commissioning. The firmware does not care which.
- **Node (fw 1.04):**
  - `CMD_SET_FAN_RELAY` (0x07) is accepted on 0x02 as well as on 0x04.
  - On 0x02 the relay drops if the hub has sent no command for **30 s**. There is
    no fan-style backstop that turns it **on**.
  - At boot the relay is off.
- **Hub:**
  - Runs the existing, host-tested `twt_ctl_step()` on a second state instance,
    with quiet hours disabled (start == end). That covers start at low dry, stop
    at high wet, per-bit debounce, the overflow stop, holds for switch faults and
    for 5 polls offline, and the start-up state.
  - The hub sends the relay state to 0x02 every poll cycle. The existing stall
    guard also covers this relay.
- **Settings and visibility:**
  - `/cal` gets an *RWT sump control* fieldset: an enable checkbox (NVS), a
    status line, and Auto / Run / Stop.
  - The RainMaker app and the dashboard get a "Sump control" line, alongside
    "RO control".
  - Safety holds raise an alert, as the RO hold does.
- **Docs:** a new `WIRING.md` section (relay, contact choice, commissioning,
  bypass). `RS485_PROTOCOL.md` §4.4 notes that 0x07 is also accepted on 0x02.

## Commissioning

1. Fit the low and high switches and flash node fw 1.04. The dashboard should show
   all four RWT switches.
2. Fit the relay on D9. At the sump panel, lift the float wires and land the relay
   contact. Meter it, and choose NO or NC so that hub idle reads "full".
3. `/cal` Run: the sump starts. Stop or Auto with control off: it stays stopped.
   Leave it on Auto.
4. Enable it, then watch one fill from low to high.

**Bypass:** lift the relay wires and land the float back on the input.

## Left to the builder

- Exact status words, the `/cal` layout, and the names of the NVS keys.
- Whether the hub's relay command rides on the existing read of 0x02 or gets its
  own frame.
