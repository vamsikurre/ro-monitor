# Hub TWT control Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** The hub energises Relay 1 (`COM`/`NO` on the Aster `TWT FLOTY`) to permit RO
production from the TWT level switches: low → high by day, dead low → low in quiet
hours, with safety holds.

**Architecture:** A pure state-machine function in `app_main.c` between
`TWT_CTL_BEGIN/END` markers, host-tested by a new `docs/check_twt_ctl.py` (the
`check_switches.py` pattern). The poll task calls it each cycle and drives
`relay_set(0, …)`. Settings live in NVS via `app_cal`, edited on `/cal`. The state is
shown on the dashboard's Aster panel, in the RainMaker status and in one alert.

**Tech Stack:** ESP-IDF 5.4 C (hub_prod), vanilla JS dashboard, Python+gcc host checks.

**Spec:** `docs/superpowers/specs/2026-12-08-twt-hub-control-design.md`

## Global Constraints

- Off by default. A fresh flash or a cleared NVS must leave Relay 1 de-energised.
- Relay energised ⇔ enabled && want_run && safe && no Relay-1 test running. Never
  energise from any other path.
- Quiet hours: whole hours 0–23, default start 22, end 6. start == end means no
  quiet hours. Wrapping past midnight is supported.
- Clock not synced (`time() < 1700000000`) ⇒ day rules.
- Switch edges are debounced over `TWT_CTL_DEBOUNCE_POLLS` = 5 polls (~10 s at
  `POLL_CYCLE_MS` 2000).
- Builds clean with `idf.py build` (IDF 5.4), and every `docs/check_*.py` still passes.

## Review Focus

1. **Hub reboot mid-fill:** `want_run` starts false. Between low and high by day the
   plant stays off until low goes dry. That's acceptable (no overfill); test
   `boot_between_low_high_stays_off`.
2. **Splash flicker at the high switch:** a 1-poll wet blip must not stop a run; test
   `blip_ignored`.
3. **Node offline, then back, mid-run:** hold while offline, resume filling after;
   test `offline_resume`.
4. **Overflow wet while `want_run`:** hold and clear `want_run`, so a dried overflow
   does not restart above high; test `overflow_clears_want`.
5. **Quiet window wrap at midnight** (22→6, hour 23 and hour 3 quiet, hour 6 not);
   test `quiet_wrap`.

---

### Task 1: Control state machine + host test

**Files:**
- Modify: `firmware/hub_prod/main/app_main.c`: new block right after
  `/* SWITCH_PCT_END */` (it uses `switches_plausible()`).
- Modify: `firmware/hub_prod/main/app_priv.h`: `#define TWT_CTL_DEBOUNCE_POLLS 5`,
  next to the `SW_*` defines.
- Create: `docs/check_twt_ctl.py`

**Interfaces:**
- Produces:
  ```c
  typedef enum { TCTL_OFF, TCTL_FILLING, TCTL_IDLE, TCTL_QUIET,
                 TCTL_HOLD_OFFLINE, TCTL_HOLD_SWITCHES, TCTL_HOLD_OVERFLOW } tctl_why_t;
  typedef struct { bool want_run; uint8_t stable, cand, cand_n; } tctl_t;
  static bool tctl_quiet(int hour, uint8_t start, uint8_t end);   /* hour -1 = unknown -> false */
  static bool twt_ctl_step(tctl_t *c, bool enabled, bool online, uint8_t sw,
                           int hour, uint8_t q_start, uint8_t q_end, tctl_why_t *why);
  /* returns: energise Relay 1 */
  ```
- Rules, in order:
  1. Not enabled → `want_run=false`, `TCTL_OFF`.
  2. Debounce only while online: `sw==cand` → `cand_n++`, else `cand=sw, cand_n=1`.
     At `TWT_CTL_DEBOUNCE_POLLS` → `stable=cand`.
  3. Offline → `TCTL_HOLD_OFFLINE` (want_run kept).
  4. `stable>>4 != 0xF` or `!switches_plausible(stable)` → `TCTL_HOLD_SWITCHES`.
  5. Overflow wet → `want_run=false`, `TCTL_HOLD_OVERFLOW`.
  6. `quiet = tctl_quiet(...)`. If `want_run`, stop on (quiet ? LOW wet : HIGH wet).
     Else start on (quiet ? DEAD_LOW dry : LOW dry).
  7. `why = want_run ? FILLING : quiet ? QUIET : IDLE`. Return `want_run`.

  Every hold returns false.

- [ ] **Step 1: Write `docs/check_twt_ctl.py`.** Lift the block between
  `/* TWT_CTL_BEGIN` and `/* TWT_CTL_END */`, plus the `SWITCH_PCT` block, plus
  `#define SW_`/`TWT_CTL_` lines from `app_priv.h`. Build with
  `gcc -Wall -Werror` like `check_switches.py`. A helper `run(c, n, sw, hour)` steps
  `n` times (enabled, online, q 22→6). Cases (sw = 0xF0 | wet):
  - `off_by_default`: enabled=false, sw 0xF0 → false, `TCTL_OFF`.
  - `day_start_low`: 0xF1 ×5 at hour 12 → true, `FILLING`.
  - `day_stop_high`: then 0xF7 ×5 → false, `IDLE`.
  - `day_no_restart_above_low`: then 0xF3 ×5 → false.
  - `night_waits_dead_low`: fresh c, 0xF1 ×5 at hour 23 → false, `QUIET`; 0xF0 ×5 → true.
  - `night_stops_low`: then 0xF3 ×5 at hour 23 → false.
  - `night_run_continues_at_6`: fresh, 0xF0 ×5 h23 → true; 0xF3 ×5 h6 → still true;
    0xF7 ×5 h6 → false.
  - `unknown_clock_is_day`: fresh, 0xF1 ×5 hour -1 → true.
  - Review Focus 1–5 as named above. `blip_ignored`: filling at 0xF3, one 0xF7 then
    0xF3 ×5 → still true. `offline_resume`: filling, `online=false` ×3 → false and
    `HOLD_OFFLINE`; online 0xF3 ×5 → true. `overflow_clears_want`: filling, 0xFF ×5 →
    false `HOLD_OVERFLOW`; 0xF7 ×5 → false. `quiet_wrap`: `tctl_quiet` 23,3 true;
    6,12,21 false; `tctl_quiet(3,5,5)` false.
  - `implausible_holds`: 0xF4 ×5 → false, `HOLD_SWITCHES`.
- [ ] **Step 2:** Run `python docs/check_twt_ctl.py`. Expected: fails (markers not found).
- [ ] **Step 3:** Implement the block and the define per Interfaces.
- [ ] **Step 4:** Run `python docs/check_twt_ctl.py`. Expected: `twt-ctl: ok`.

### Task 2: Settings (NVS + /cal form)

**Files:**
- Modify: `firmware/hub_prod/main/app_cal.h`, `app_cal.c` (dark-lux pattern).
- Modify: `firmware/hub_prod/main/app_web.c`: `/cal` section and
  `/api/cal/twtc` POST.

**Interfaces:**
- Produces:
  - `bool cal_twtc_enabled(void);`
  - `uint8_t cal_twtc_quiet_start(void);` and `uint8_t cal_twtc_quiet_end(void);`
  - `esp_err_t cal_set_twtc(bool en, uint8_t qs, uint8_t qe);` returns
    `ESP_ERR_INVALID_ARG` if either hour > 23.
  - NVS namespace `"twtc"`, keys `"en"`, `"qs"`, `"qe"` (u16 via `store_u16` /
    `load_u16`). Defaults 0 / 22 / 6.
- `/cal` section `id=twtc`, titled **RO control (TWT)**. It has:
  - a checkbox `en`, and number inputs `qs` and `qe` (0–23);
  - the live state word from Task 3;
  - this warning, verbatim: "Relay 1 must be wired COM/NO on TWT FLOTY with the
    float lifted. With control OFF the plant cannot run - put the float back to
    bypass the hub (WIRING.md 7.2)."
- The POST treats an absent `en` as off, then redirects to `/cal#twtc`. Bad hours →
  `bad(req, "rejected: hours 0-23")`.

- [ ] **Step 1:** Add the getters, setter and load in `cal_load` (beside
  `load_u16(h, "light", "dark", …)`).
- [ ] **Step 2:** Add the form, the handler and the route
  `{ "/api/cal/twtc", HTTP_POST, cal_twtc_post, false }`.
- [ ] **Step 3:** Build. Expected: `Project build complete`, and no warnings in
  `main/`.

### Task 3: Drive the relay, state, alert, dashboard, app

**Files:**
- Modify: `firmware/hub_prod/main/app_main.c`, `app_priv.h`, `app_web.c`
- Modify: `firmware/hub/data/dashboard.html`
- Modify: `docs/check_telemetry.py` only if it rejects the new key.

**Interfaces:**
- Consumes: Task 1 `twt_ctl_step`, `tctl_why_t`; Task 2 getters.
- Produces:
  - `hub_state_t.twt_ctl_why` (`tctl_why_t`, stored as `uint8_t` in `app_priv.h` to
    avoid moving the enum);
  - `const char *tctl_word(uint8_t why)`, non-static in `app_main.c`, declared in
    `app_priv.h`. Its words, verbatim: "off", "filling to high" (day) or "filling to
    low" (quiet), "idle", "holding: quiet hours", "holding: TWT offline",
    "holding: switches fault", "holding: OVERFLOW".

- [ ] **Step 1:** In the poll loop, right after `relay_test_expire();`:
  - `hour` comes from `localtime_r`, or -1 if `now_epoch()==0`.
  - Call `twt_ctl_step(&s_tctl, cal_twtc_enabled(), local.twt_online, local.twt.sw,
    hour, …)`.
  - If `s_relay_test_until_us[0]==0`, call `relay_set(0, on)`.
  - Store `why` in `local.twt_ctl_why`.

  "Filling to low" needs the quiet flag: store `tctl_quiet()` beside `why`, or make
  `tctl_word` take it.
- [ ] **Step 2: Alert.** In `evaluate_alerts`, add `static alert_t s_al_ctl_hold`:
  - tripped when `why` is `HOLD_OFFLINE` / `HOLD_SWITCHES` / `HOLD_OVERFLOW`;
  - msg `"RO plant held off by the hub: %s."` with `tctl_word`, `repeat 0`, confirm
    `ALERT_LEVEL_CONFIRM`.
- [ ] **Step 3: RainMaker.** Add `PARAM_RO_CONTROL "RO Control"` as a string status
  param on `s_dev_ro_room`, initial `"-"`, reported via `report_str` with a static
  last-buffer[32].
- [ ] **Step 4: Telemetry and dashboard.**
  - Telemetry: add `"ro_control":"%s"` inside the `aster` object in
    `/api/telemetry` (`app_web.c`, beside `twt_floty`).
  - Dashboard: add a row
    `["RO control", A.ro_control == null ? "—" : A.ro_control, A.ro_control && A.ro_control.startsWith("holding") ? "warn" : "on"]`
    after `TWT FLOTY` in `rows($("#cAster"), …)`.
  - Demo data: add `ro_control: "idle"` to the demo `aster` object.
- [ ] **Step 5:** Run `python docs/check_telemetry.py`, `check_offline_view.py`,
  `check_alerts.py` and `check_twt_ctl.py`, then build. Expected: all OK, and
  `Project build complete`.

### Task 4: Docs + commit

**Files:** `docs/WIRING.md` §7.2, `docs/DASHBOARD_AND_RAINMAKER.md`, the spec (status →
implemented).

- [ ] **Step 1: `WIRING.md` §7.2.** Change the Relay 1 row to `COM`/`NO`, with
  "de-energised = open = TW TANK FULL (plant held); energised = run permitted (hub
  control, §7.3)".
- [ ] **Step 2: New §7.3 "Hub control of RO production".** Cover:
  - commissioning steps 1–4 from the spec;
  - the bypass: put the float back and lift the relay wires;
  - that hub failure = plant stops.
- [ ] **Step 3: `DASHBOARD_AND_RAINMAKER.md`.** Add the `RO Control` param and the
  Aster-panel row.
- [ ] **Step 4:** Run every `docs/check_*.py`. Expected: all OK or SKIP.
- [ ] **Step 5: Commit** these files only:
  - the spec and this plan;
  - `app_main.c`, `app_priv.h`, `app_cal.c`, `app_cal.h`, `app_web.c`;
  - `dashboard.html`, `check_twt_ctl.py`, `WIRING.md`, `DASHBOARD_AND_RAINMAKER.md`;
  - `check_telemetry.py` if touched.
