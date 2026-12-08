# RWT Sump Control Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** The hub drives a relay on RWT node 0x02 (D9) so that the sump motor's `TWT FLOTY` input fills the RWT from the low switch to the high switch, with the overflow switch, node silence and switch faults all ending in a stopped sump.

**Architecture:**
- The node stays dumb. The existing `CMD_SET_FAN_RELAY` (0x07) is accepted on 0x02, and the relay drops after 30 s without a command.
- The hub runs the existing, host-tested `twt_ctl_step()` on a second state instance with quiet hours off (start == end).
- The hub sends the result to 0x02 each poll cycle.
- Manual Auto/Run/Stop reuses the relay manual latch as a fifth entry.

**Tech Stack:** ESP-IDF 5.4 C (hub), Arduino C++ (Nano node), Python + gcc host checks under `docs/`.

**Spec:** `docs/superpowers/specs/2026-12-09-rwt-sump-control-design.md`

## Global Constraints

- **Off by default:** "Off by default, with an enable checkbox on `/cal`." The NVS default is 0.
- **Start/stop:** start at low dry, stop at high wet, and a wet overflow stops it immediately. No quiet hours.
- **Fail-safe:** hub dead, bus dead, node dead or a switch fault must each end with the relay **de-energised**.
- **Manual latch:** Run/Stop is RAM only, so a reboot returns it to Auto. A wet RWT overflow switch, or the RWT node offline for `TWT_CTL_DEBOUNCE_POLLS` polls in a row, cancels Run.
- **Node firmware:** version 1.04, and the hub's `NODE_FW_EXPECTED` becomes `0x0104`. Node 0x02's fitted mask becomes `0x0F`.
- **Silence timeout:** 30 s (`SUMP_HUB_SILENT_MS 30000UL` on the node). There is no backstop that turns the relay on.
- **Alert length:** every alert message fits in 100 bytes; `docs/check_alerts.py` enforces it.
- **Commits:** commit only the files the task names. Never commit `.playwright-mcp`. The pending 2-hour-alert rewording in `app_main.c` goes in Task 1's commit, and its commit message says so.

## Review Focus

1. **A 1.03 node that ignores 0x07 on 0x02.** The hub must not hammer the bus with a timed-out command every cycle. It sends only while control is enabled, a manual latch is set, or the last ack was "on".
2. **Manual Run while the RWT node is offline.** Run must cancel after 5 missed polls, not after 1. This is pinned by `man_cancel_*` in Task 1.
3. **RWT with only 2 switches fitted (fw 1.03, or before the new switches are wired).** Enabling control must hold with "switches fault" and never start. This is pinned by `sump_two_switches_holds`.
4. **The status words now cover two tanks.** "holding: TWT offline" would be wrong for the sump, so the words become tank-neutral and the RO control line must still read correctly.
5. **Relay power-up state on node 0x02.** `setup()` already drives D9 HIGH (off, active-low) before anything else. Task 2 must not reorder that.

---

### Task 1: Shared control helpers, tank-neutral words, manual-cancel helper

**Files:**
- Modify: `firmware/hub_prod/main/app_main.c` (TWT_CTL block, `tctl_word`, the Relay 1 manual-cancel block in the poll loop)
- Test: `docs/check_twt_ctl.py`

**Interfaces:**
- Produces:
  - `static bool man_run_cancel(uint8_t *miss, bool online, uint8_t sw);`, inside the TWT_CTL block.
    - It updates `*miss`: 0 when online, otherwise it increments and saturates at 255.
    - It returns true when `*miss >= TWT_CTL_DEBOUNCE_POLLS`, or when `online && (sw & (sw>>4) & SW_OVERFLOW)`.
  - `tctl_word()` returns `"holding: node offline"` for `TCTL_HOLD_OFFLINE`; that is the only word that changes.

- [ ] **Step 1: Write the failing tests** in the `check_twt_ctl.py` HARNESS, before `quiet_wrap`:

```c
    c = (tctl_t){0};   /* sump: quiet hours off (start == end) */
    for (int i = 0; i < 5; i++) on = twt_ctl_step(&c, true, true, 0xF1, 23, 0, 0, &why);
    CHECK("sump_starts_low_at_night", on && why == TCTL_FILLING);
    c = (tctl_t){0};
    for (int i = 0; i < 5; i++) on = twt_ctl_step(&c, true, true, 0x91, 12, 0, 0, &why);
    CHECK("sump_two_switches_holds", !on && why == TCTL_HOLD_SWITCHES);
    uint8_t miss = 0; bool cx = false;
    for (int i = 0; i < 4; i++) cx = man_run_cancel(&miss, false, 0);
    CHECK("man_cancel_not_at_4_misses", !cx);
    CHECK("man_cancel_at_5_misses", man_run_cancel(&miss, false, 0));
    CHECK("man_cancel_online_resets", !man_run_cancel(&miss, true, 0xF3) && miss == 0);
    CHECK("man_cancel_overflow_wet", man_run_cancel(&miss, true, 0xFF));
    CHECK("man_cancel_overflow_unfitted_ignored", !man_run_cancel(&miss, true, 0x78));
```

- [ ] **Step 2: Run** `python docs/check_twt_ctl.py`.
  Expected: gcc fails with an implicit declaration of `man_run_cancel`.

- [ ] **Step 3: Implement `man_run_cancel` in the TWT_CTL block.**
  - Replace the inline `static uint8_t man_miss` block in the poll loop with `static uint8_t man_miss; if (s_relay_man[0]==RELAY_MAN_ON && man_run_cancel(&man_miss, local.twt_online, local.twt.sw)) {...}`.
  - Keep the existing log text.
  - Change the `TCTL_HOLD_OFFLINE` word to "holding: node offline".

- [ ] **Step 4: Run** `python docs/check_twt_ctl.py`, then all `docs/check_*.py`.
  Expected: `twt-ctl: ok`, and every check passes except the pre-existing `check_schematic`.

- [ ] **Step 5: Commit** `app_main.c` and `docs/check_twt_ctl.py`:
  "Hub control: man_run_cancel helper, tank-neutral offline word; long-run alert reworded"

### Task 2: Node fw 1.04 — sump relay on 0x02

**Files:**
- Modify: `firmware/ro_node/ro_node.ino`
- Modify: `firmware/hub_prod/main/app_priv.h` (`NODE_FW_EXPECTED 0x0104`)
- Modify: `docs/RS485_PROTOCOL.md` §4.4

**Interfaces:**
- Produces:
  - Node 0x02 answers `CMD_SET_FAN_RELAY` (payload[0]: 0 = off, else on) with a 1-byte ack, the relay state.
  - After `SUMP_HUB_SILENT_MS` (30000) with no 0x07 frame, the relay goes off.
  - Node 0x02 reports fitted `0x0F` in `CMD_READ_LEVEL` byte 7.

- [ ] **Step 1: Make the node changes.**
  - In the `CMD_SET_FAN_RELAY` case, the guard becomes `if ((!isClimate && MY_NODE_ID != 0x02) || len < 1) return;`.
  - Add `#define SUMP_HUB_SILENT_MS 30000UL` next to `HUB_SILENT_MS`.
  - In `loop()`, on 0x02 only: `if (MY_NODE_ID == 0x02 && fanOn && millis() - lastFanCommand > SUMP_HUB_SILENT_MS) setFan(false);`.
  - Change `swFitted` for 0x02 to `0x0F`.
  - Bump the firmware version constant to 1.04.
  - Update the header comment block (lines 7–11): the tanks are read by switches, and the 0x02 relay drives the sump. Update the `PIN_FAN_RELAY` comment to "(0x04 fan, 0x02 sump)".
- [ ] **Step 2: Bump `NODE_FW_EXPECTED` to `0x0104`.** Rewrite the RS485_PROTOCOL.md §4.4 title and text to say 0x07 also drives the sump relay on 0x02, which drops after 30 s of silence and has no backstop.
- [ ] **Step 3: Run** `python docs/check_node_build.py` and `python docs/check_pinmap.py`.
  Expected: node build `SKIP` (no AVR toolchain, a known gap) and pinmap `ok`.
  Run `grep -n "0x0104\|1.04" firmware/ro_node/ro_node.ino firmware/hub_prod/main/app_priv.h`. Expected: both files hit.
- [ ] **Step 4: Commit** the three files: "RWT node fw 1.04: sump relay on D9 via 0x07, drops after 30 s silence; four switches fitted".

### Task 3: Hub sump control — setting, loop, manual, status

**Files:**
- Modify: `firmware/hub_prod/main/app_cal.h`, `app_cal.c` (NVS namespace `"sumpc"`, key `"en"`, default 0)
- Modify: `firmware/hub_prod/main/app_priv.h`, `app_main.c`, `app_web.c`
- Modify: `firmware/hub/data/dashboard.html`

**Interfaces:**
- Consumes: `twt_ctl_step`, `man_run_cancel`, `tctl_word` (Task 1); the node's 0x07 on 0x02 (Task 2).
- Produces:
  - `bool cal_sumpc_enabled(void); esp_err_t cal_set_sumpc(bool en);`
  - `#define RELAY_MAN_SUMP (RELAY_HUB_COUNT + 1)`. `relay_manual_set/get` accept n = 1..`RELAY_MAN_SUMP`, `s_relay_man` is sized `RELAY_MAN_SUMP`, and the hub-relay loop still stops at `RELAY_HUB_COUNT`.
  - `hub_state_t` gains `uint8_t sump_ctl_why; bool sump_on;`.
  - `#define PARAM_SUMP_CONTROL "Sump Control"`. The telemetry `aster` object gains `"sump_control":"%s"`.

- [ ] **Step 1: Poll loop**, right after the Relay 1 block:
  - `static tctl_t s_sctl;`, then `why`/`on` from `twt_ctl_step(&s_sctl, cal_sumpc_enabled(), local.rwt_online, local.rwt.sw, hour, 0, 0, &why)`.
  - Manual latch at index `RELAY_MAN_SUMP-1`, with the cancel via its own `static uint8_t` miss counter and `man_run_cancel(&miss, local.rwt_online, local.rwt.sw)`.
  - Log `"SUMP manual RUN cancelled: %s"`.
  - Send `rs485_poll(NODE_ADDR_RWT, CMD_SET_FAN_RELAY, &req, 1, ack)` only when `cal_sumpc_enabled() || latch != AUTO || local.sump_on` (Review Focus 1).
  - `local.sump_on = (len == 1 && ack[0])`; `local.sump_ctl_why = why` (the MANUAL words when latched).
- [ ] **Step 2: Alerts and RainMaker.**
  - `static alert_t s_al_sump_hold`. Message: `"Sump held off by the hub: %s."`, raised on the same three hold whys as `s_al_ctl_hold`, with confirm `ALERT_LEVEL_CONFIRM`.
  - `PARAM_SUMP_CONTROL` on `s_dev_ro_room`, reported with `report_str` and its own `static char last_sump[32]`.
- [ ] **Step 3: `/cal`.**
  - A fieldset `id=sumpc` titled "Sump control (RWT)", with the status `tctl_word(sump_ctl_why,false)`, relay state ON/OFF, and an `en` checkbox.
  - It posts to `/api/cal/sumpc` (handler `cal_sumpc_post`, registered like `cal_twtc_post`, behind `gate()`).
  - The Relays (manual) panel gets a 5th row, "Sump (RWT node)", with Auto/Run/Stop. The panel's help text gains one sentence: "Sump Run fills the RWT whatever the level; a wet RWT overflow or the RWT node offline cancels it."
  - The `/api/cal/relay` error text becomes "relay 1-5, mode auto/on/off".
- [ ] **Step 4: Telemetry and dashboard.** Add `"sump_control"` next to `"ro_control"` in both telemetry emitters (`app_web.c` ~737 and ~1399). In the dashboard, add a "Sump control" row with the same `startsWith("holding")` warn rule, and add `sump_control:"idle"` to the demo object.
- [ ] **Step 5: Build and checks.**
  - Run the IDF 5.4 build into `$CLAUDE_JOB_DIR/tmp/hubbuild`. Expected: exit 0, no new warnings.
  - Run all `docs/check_*.py`. Expected: all pass except `check_schematic`, and `check_alerts` lists the new sump message at no more than 100 bytes.
- [ ] **Step 6: Commit** the task's files: "Hub drives the sump from the RWT switches via node 0x02 relay (off by default)".

### Task 4: Docs

**Files:**
- Modify: `docs/WIRING.md`
  - §9.7: the RWT gets low/high switches on D10/D11.
  - A new §9.8, "Sump relay on the RWT node": D9 relay module (active-low, 5 V, IN from D9), contact on the existing float wire at the sump panel `TWT FLOTY`, the NO-vs-NC rule ("de-energised must read full"), commissioning steps 1–4, and the bypass, all from the spec.
  - §11.2 Sump motor: a cross-reference noting that `RLY_SUMP_STOP` on node 0x06 must not also be landed on this loop while §9.8 is in use.
- Modify: `docs/HARDWARE.md` (BOM: +2 XKC-Y25-V, +1 1-ch 5 V relay module for 0x02)
- Modify: `docs/DASHBOARD_AND_RAINMAKER.md` (Sump Control param, the dashboard row, and the "node offline" word change)
- Modify: `docs/superpowers/specs/2026-12-09-rwt-sump-control-design.md` (status → approved and implemented, with a link to this plan)

- [ ] **Step 1: Write the doc changes above.**
- [ ] **Step 2: Run** `grep -rn "holding: TWT offline" docs firmware`.
  Expected: no hits.
- [ ] **Step 3: Commit** the four docs, the spec and this plan: "Docs: RWT sump relay wiring, commissioning and BOM".
