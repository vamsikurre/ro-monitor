# Local Web Dashboard & ESP RainMaker Integration Guide

**Document Version:** 1.0  
**Date:** 2026-08-24  
**Scope:** Local Network Web UI + AWS IoT-backed ESP RainMaker Cloud & Mobile Application

---

## 1. System Telemetry & Process Flow

The system telemetry directly visualizes the complete fluid balance and environmental status of the plant:

```
[Borewell Pump] ──> [Ground Sump (3.5m)] ──(Sump Motor)──> [RWT (Roof)] ──> [RO Plant Skid: RWP + Dosing + HPP] ──> [TWT (Roof)]
                                                                               │
                                                                               └── [Battery Room: SHT30 + Exhaust Fan]
```

---

## 2. Local Web Dashboard (Local Network Access)

The ESP32 Central Hub hosts a zero-dependency, ultra-responsive HTML5/CSS/JavaScript web server accessible by any PC, tablet, or smartphone connected to the local Wi-Fi router.

### 2.1. Access Endpoints
* **mDNS URL:** `http://ro-hub.local`
* **Direct IP URL:** `http://<ESP32_HUB_IP>` (e.g. `http://192.168.1.150`)
* **REST API Polling Endpoint:** `GET /api/telemetry` (Returns complete JSON state every 1000ms)
* **History:** `GET /api/history` — `rows`: 24 h of two-minute rows, oldest first, `[t, rwt%, twt%, dos%, flags(1=HPP,2=RWP), hpp_dA, rwp_dA, ro_dC, bat_dC, sump%, bore_dA, smot_dA, util_dC]` — thirteen columns since the ground-floor nodes were added, `-1`/`null` = no reading, RAM only (17 KB) so a reboot empties it; `days`: up to 35 `[local_midnight, hpp_min, rwp_min]` from NVS — see §2.3
* **Control Endpoints:**
  * `POST /api/fan/toggle` (Overrides Battery Room Exhaust Fan `ON` / `OFF` / `AUTO`)
  * `POST /api/interlock/override` (Manual override for Aster float emulation relays)

### 2.2. Visual Component Layout & Process Flow Mirroring
1. **Borewell Pump Card:** Shows `RUNNING` / `IDLE` (the borewell has no contact of its own, so this comes from current past a threshold with hysteresis), per-phase amps and the imbalance figure, run duration counter. No cutoff control — nothing here moves water.
2. **Ground Floor Sump Tank (3.5m Depth):** Animated liquid SVG cylinder with percentage indicator, raw millimeter depth, and which source (ultrasonic or 4-20 mA loop) the node reported.
3. **Sump Motor Card:** Shows `RUNNING` / `IDLE` from the Astero `PUMP ON` contact, plus amps and imbalance from whichever of its three CT channels have a clamp fitted.
4. **Raw Water Tank (RWT - Roof Top):** Real-time percentage, capacity volume (liters), and float status indicator.
5. **RO Plant Skid (Dashed Enclosure):**
   * **Raw Water Pump (RWP):** 240V status indicator.
   * **Chemical Dosing Tank:** Level gauge with low-reagent warning.
   * **High Pressure Pump (HPP):** 240V contactor active indicator.
   * **Astero Controller Indicators:** Real-time LED status for `TWT FLOTY`, `RL1`, `RL2`, `ALARM`, and RO Room Temperature/Humidity. An **RO control** row shows the hub's own run permit (`aster.ro_control`, `WIRING.md` §7.3), and a **Sump control** row the hub's sump permit on the RWT node relay (`aster.sump_control`, §9.8). Both turn amber on a `holding: …` word (`holding: node offline`, `holding: switches fault`, `holding: OVERFLOW`).
6. **Treated Water Tank (TWT - Roof Top):** Real-time percentage and full-tank cutoff indicator.
7. **Battery Room Climate & Ventilation Zone:**
   * Temperature & Relative Humidity gauge from Node `0x04`.
   * Animated exhaust fan icon showing rotation when active.
   * Auto-ventilation toggle (turns ON when Temp > 38°C or RH > 75%).
8. **Utility Room card:** Temperature & Relative Humidity from Node `0x06`'s SHT30, source and reading age, and an offline hatch — built by the same shared climate card the RO Room and Battery Room use (`env.utility_room`). The RWT float itself is not on this card; it shows in the Aster contact rows with the rest of that panel's state.

### 2.3. Trends and run hours (added 2026-09-07)

Two cards under the plant drawing:

* **Trends · last 24 h** — one SVG, three panels on a shared time axis: HPP and RWP
  on/off lanes (every start and stop is a visible edge), the three tank levels on a
  fixed 0–100 % axis in their fluid colours, and the two room temperatures
  (RO solid, battery dashed). Hover for the nearest minute. Drawn from
  `/api/history`, refetched every 60 s. Tank/temp lines break where a reading was
  missing rather than interpolating across a gap.
* **Pumps · today** — a Today / This week (Mon–) / This month (1st–) table of HPP
  run, RWP run and **litres produced** = HPP hours × the plant's rated L/h (`/cal`,
  "Plant output", default 900 — the skid meter's figure, not the 1200 nameplate).
  Under it: starts today (the short-cycling tell), **Dosing drum** days-to-empty
  from the 24 h slope (`--` until 6 h of falling level), and lifetime hours per
  pump. Week and month come from a **35-day ledger in NVS** (`cal_day_t`: local
  midnight, HPP min, RWP min), written on each pump stop and every 5 min while one
  runs, and served in `/api/history` as `days`. Today is restored from it at boot,
  so a reboot loses minutes, not the morning; starts-today is RAM and does reset.

Starts-per-day is the short-cycling tell; produced-litres against the TWT trace is
how you notice a membrane losing output before the TDS does.

* **Events · newest first** — `GET /api/events`, 96 entries in RAM: hub boot (with
  reset reason), HPP/RWP start and **stop with run time and average amps**, node
  online/offline, controller fault, LPS, over-current, no-production, battery fan,
  cloud connect/disconnect. Times are hub uptime, placed on the wall clock by the
  page from `sys.uptime_s`, so boot and pre-SNTP events sit where they belong.
  Polled every 10 s. This is the "when did it start and stop" list in words; the
  trend lanes are the same facts as a picture.

**No production** (added 2026-09-07): HPP has been on for every minute of the last
20 and TWT has not risen by 1 % — membranes blocked, reject valve open, feed
starved, or a closed outlet. Skipped when TWT is within 1 % of full (nowhere to
rise), when TWT is offline, or before the hub has 20 minutes of history. Raised as
a RainMaker alert after 3 confirming cycles, repeated hourly while it holds,
surfaced as `No Production` in the RO Room device, `motors.no_production` in
telemetry, a dashboard alert, and an event.

**HPP short-cycling** (added 2026-10-09): 6 HPP starts inside 10 minutes
(`SHORT_CYCLE_*` in `app_priv.h`) — the Aster's LPS stopping a starved HPP and
restarting it. Seen that day with a blocked cartridge pre-filter: on ~20 s, off
~30 s, 254 starts. RainMaker alert only, repeated hourly while it holds; the
start/stop events already show the pattern. Pinned by `docs/check_short_cycle.py`.

**Long history is RainMaker's job**, not the hub's. Every numeric and boolean
parameter carries `PROP_FLAG_TIME_SERIES`, so what the hub already reports on change
is kept as a series: charts in the app, and
`GET https://api.rainmaker.espressif.com/v1/user/nodes/tsdata?node_id=…&param_name=…&start_time=…&end_time=…`
(bearer token from `user/login2`) for CSV export. String params (status text, last-run
stamps) are not chartable and stay plain.

---

## 3. ESP RainMaker Cloud & Mobile Application Integration

ESP RainMaker provides AWS IoT cloud synchronization, remote out-of-home telemetry, and instant iOS/Android mobile alerts with **zero cloud subscription fees**.

### 3.1. ESP RainMaker Node Hierarchy

**Five devices, one per place** — not one per signal type. `app_main.c`'s
`build_node()` is the source; the tree below is that function's param order,
not an aspirational layout.

```
ESP32 Central Hub (RainMaker Node: "RO Plant Monitor - XXXX", MAC-suffixed)
├── Device 1: "RO Room" [Type: esp.device.other]
│   ├── Param: Status (String, Read-Only) — primary
│   ├── Param: RO Control (String, Read-Only) — hub run permit on Relay 1: off / idle / filling to high|low / holding: … / manual: run|stop (`WIRING.md` §7.3)
│   ├── Param: Sump Control (String, Read-Only) — hub sump permit on the RWT node relay: same words, no quiet hours (`WIRING.md` §9.8)
│   ├── Param: Controller Fault (Boolean, Read-Only) — Aster AUX OP
│   ├── Param: Low Pressure (Boolean, Read-Only) — Aster LPS
│   ├── Param: RL1 Multiport (Boolean, Read-Only)
│   ├── Param: RL2 Multiport (Boolean, Read-Only)
│   ├── Param: HPP Running (Boolean, Read-Only)
│   ├── Param: RWP Running (Boolean, Read-Only)
│   ├── Param: HPP Current (Float, Read-Only, A)
│   ├── Param: RWP Current (Float, Read-Only, A)
│   ├── Param: Over Current (Boolean, Read-Only)
│   ├── Param: No Production (Boolean, Read-Only)
│   ├── Param: RO Room Temp (Float, Read-Only, °C)
│   ├── Param: RO Room Humidity (Float, Read-Only, %)
│   ├── Param: HPP Last Run (String, Read-Only)
│   ├── Param: RWP Last Run (String, Read-Only)
│   └── Param: TWT Last Full (String, Read-Only)
├── Device 2: "Battery Room" [Type: esp.device.temp-sensor]
│   ├── Param: Battery Room Temp (Float, Read-Only, °C) — primary
│   ├── Param: Battery Room Humidity (Float, Read-Only, %)
│   ├── Param: Exhaust Fan (Boolean, Read-Write) — the switch; on = Force On, off = Force Off
│   ├── Param: Fan Mode (String, Read-Write) — Auto / On / Off, expires back to Auto (§4.9.2)
│   ├── Param: Fan On Above (Integer, Read-Write, °C) — the Auto threshold
│   └── Param: Fan Last Run (String, Read-Only)
├── Device 3: "Water Tanks" [Type: esp.device.water-tank]
│   ├── Param: Treated Water Level (Integer, Read-Only, 0..100 %) — primary
│   ├── Param: Raw Water Level (Integer, Read-Only, 0..100 %) — not reported while RWT is read by its two switches alone
│   ├── Param: Raw Water State (String, Read-Only) — *below dead low* / *above dead low* / *overflowing*, while RWT has no transducer (`WIRING.md` §9.7)
│   ├── Param: Dosing Level (Integer, Read-Only, 0..100 %)
│   ├── Param: TWT Float Full (Boolean, Read-Only) — Aster contact, next to the level-switch reading of the same tank
│   ├── Param: Sump Level (Integer, Read-Only, 0..100 %) — Node 0x05, ground floor
│   ├── Param: RWT Float Full (Boolean, Read-Only) — Node 0x06's read of the Astero `TWT FLOTY` terminal (`WIRING.md` §11.4)
│   ├── Param: Raw Water TDS (Integer, Read-Only)
│   ├── Param: Treated Water TDS (Integer, Read-Only)
│   ├── Param: Raw Water Temp (Float, Read-Only, °C)
│   ├── Param: Treated Water Temp (Float, Read-Only, °C)
│   └── Param: Salt Rejection (Integer, Read-Only, %)
├── Device 4: "Ground Floor" [Type: esp.device.other] — Node 0x06, utility/starter panel
    ├── Param: Borewell Running (Boolean, Read-Only) — primary; no contact of its own, current past the run threshold with hysteresis
    ├── Param: Sump Motor Running (Boolean, Read-Only) — the Astero `PUMP ON` contact
    ├── Param: Borewell Current (Float, Read-Only, A) — highest phase
    ├── Param: Sump Motor Current (Float, Read-Only, A)
    ├── Param: Utility Room Temp (Float, Read-Only, °C) — SHT30 on Node 0x06
│   └── Param: Utility Room Humidity (Float, Read-Only, %)
└── Device 5: "Outdoor" [Type: esp.device.switch] — the OPT3004 on the roof, Node 0x02
    ├── Param: Dark Outside (Boolean, Read-Only) — primary; below Dark Below, clears at double it
    ├── Param: Roof Light (Integer, Read-Only, lux)
    └── Param: Dark Below (Integer, Read-Write, lux) — the threshold, stored in NVS
```

**Why "Outdoor" is a switch.** Alexa cannot read a lux figure through
RainMaker's skill, but it can see a switch and it can trigger a routine when
one turns on. So the device type is `esp.device.switch` and its power state is
`Dark Outside`: in the Alexa app it appears as a switch called *Dark Outside*,
and the routine is "when Dark Outside turns on, turn on the building lights",
with the mirror image for off. It is read-only on the hub — asking Alexa to
turn it on does nothing. If the Alexa app will not offer it as a routine
trigger, the one-line change is the device type to `esp.device.contact-sensor`,
which Alexa treats as a sensor rather than a control.

Node `0x06` controls the borewell (Start/Stop) and can stop the sump motor
through the Astero float loop; Start/Stop are in the app and on the dashboard,
and control is Alert only by default (`WIRING.md` §11.2). Node `0x05` has no
relays. There is no separate "Ground
Sump" or "Pumps & Motors" or "Ventilation" device: the sump level lives on
Water Tanks, the fan controls live on Battery Room, and there are only ever
these four devices on the node.

---

## 4. Push Notification & Alert Rules Matrix

ESP RainMaker automatically dispatches native push notifications to all paired mobile devices under the following conditions:

**`(PLANNED)` below marks something that does not fire, or does not act,
today** — design spec §7 future work, not yet wired to anything. It is not
a claim about the rest of this table, which has not been re-verified row by
row in this pass.

| Alert Trigger | Severity | Mobile Push Notification Message | Automated Interlock Action |
| :--- | :---: | :--- | :--- |
| **Sump Level low / high** `(PLANNED)` | — | No alert fires for either threshold today — the hub raises no sump-level alert at all. Sump-low, borewell dry-run and imbalance alarms are design spec §7 future work, once the ground-floor numbers have been watched. | None — nothing performs an action for this today. |
| **TWT Level > 95%** | `INFO` | ✅ **Treated Water Tank Full!** RO Plant entering standby flush cycle. | `(PLANNED)` The relay hardware is real (`WIRING.md` §7, Phase C — §14 is the hub's own motor clamps, not these relays) but nothing wires this alert to it — the four relays are de-energised at boot and left alone. |
| **Dosing Level < 20%** | `WARNING` | ⚠️ **Dosing Chemical Low!** Replenish anti-scalant / dosing reagent tank. | Astero Dosing Relay opened; Alarm flag set. |
| **Battery Room Temp > 38°C**| `ALERT` | 🌡️ **High Battery Room Temperature!** Room temp is {X}°C. Exhaust fan turned ON. | Node `0x04` Exhaust Fan Relay automatically energized. |
| **Astero Controller Trip** | `CRITICAL` | ⚠️ **RO Controller Trip!** Aster Alarm contact active. Check feed pressure (LPS), dosing level and pump overload. | System status set to FAULT; Alarm flagged in UI. |
| **RWP contactor in** (plant on) | `INFO` | RO plant started. RWT {X}%, TWT {Y}%. Three poll cycles of confirmation; the RWP rather than the HPP because the HPP drops out during flushes. | None. |
| **RWP contactor out** (plant off) | `INFO` | RO plant stopped after {H} h {MM} min. TWT {Y}%. Not raised for a plant already idle when the hub booted. | None. |
| **Wi-Fi Node Disconnect** | `WARNING` | 📡 **Node offline: 0x05 Sump / 0x06 Utility.** Fifteen seconds of no reply; re-probed every 30 s. | None to revert — nothing here moves water. The node's status is set to OFFLINE, its cards hatch on the dashboard, and this alert names it. |

**Two constraints on the `alarm` field, both from `WIRING.md` Section 6:**
1. ~~The Aster `ALARM` terminal is the configurable `AUX OP`. Until it is confirmed set to `ALARM` (password 678), the signal may actually mean "RWP running" and must not be surfaced as a fault.~~ **Closed 2026-08-26:** observed open in normal running and closed on a plant issue, so it is a genuine fault flag and may be surfaced as one. It does not say *which* fault — the panel multiplexes every condition onto the one contact — so alert text must read "controller fault, check the panel" rather than naming a cause (`WIRING.md` §6.3).
2. `HPS` is unwired on this plant, so over-pressure can never be the cause of a trip and no `hps` state should be published. Low pressure additionally lags the display by up to the `LPS TRIP` time (factory 3 min), so alarm onset and fault onset are separate timestamps.

---

## 4.9. What the App Shows — devices are rooms

RainMaker groups by *device*, so the devices are named after **places**, not
signal types. Someone standing in the RO room wants one screen with everything
in that room on it.

| Device | Primary | Carries |
| :--- | :--- | :--- |
| **RO Room** | `Status` | HPP/RWP running + current, over-current, RL1/RL2, LPS, controller fault, room temp/RH, and **HPP / RWP last run, TWT last full** |
| **Battery Room** | `Battery Room Temp` | temp/RH, **the exhaust fan switch**, fan mode, fan-on threshold, fan last run |
| **Water Tanks** | `Treated Water Level` | RWT/TWT/dosing/**sump** levels, TWT float, **RWT float**, TDS ×2, water temp ×2, salt rejection |
| **Ground Floor** | `Borewell Running` | borewell/sump-motor running + current, utility room temp/RH — Node `0x06` |
| **Outdoor** | `Dark Outside` | roof lux and the **Dark Below** threshold — Node `0x02`'s OPT3004, for the building lights via Alexa |

### 4.9.1. Nothing shows a plausible zero before it has been measured

**RainMaker has no null**, and a parameter's initial value is published at boot
whether or not anything has ever measured it. Zero is a *plausible reading* for
every figure here — 0 ppm is distilled water, 0 % rejection is a destroyed
membrane, 0 A is an idle pump, 0 °C is a cold room — so unmeasured parameters
start at **`-1`** (integers) or **`-99`** (temperatures and currents), values
nobody can mistake for data.

The report guards already refuse to *send* a reading that does not exist; these
sentinels are what the app shows until one does. **Seeing `-1` or `-99` means the
sensor is not fitted or its node is offline — it is not a fault in the hub.**

### 4.9.2. The exhaust fan: one opinion at a time

The fan can be switched from the app, and there are three ways to look at it:

| Control | Does |
| :--- | :--- |
| **Exhaust Fan** (toggle) | The switch. On sets Force On, off sets Force Off |
| **Fan Mode** (Auto / On / Off) | The same thing, said explicitly — and it is what tells you *why* the fan is where it is |
| **Fan On Above** (slider) | The Auto threshold, 25–55 °C |

**Both overrides expire back to Auto after 30 minutes** (`FAN_FORCE_MS`). A
battery room must not inherit its ventilation policy from somebody who set a
toggle and went home.

**Force Off is refused above 40.0 °C** (`FAN_FORCE_OFF_CEILING_DECI`) — the hub
reverts to Auto and logs it. That figure matches `BACKSTOP_ON_DECI_C` in
`ro_node.ino` exactly, and the coupling is the point: while the hub is talking,
the node obeys it and stands its own backstop down (§4.4), so a hub commanding
OFF at 45 °C would suppress the very fail-safe that exists for a room making
hydrogen. Forcing the fan **on** is never restricted — ventilating is the safe
direction.

### 4.9.3. "Last run" times

`HPP Last Run`, `RWP Last Run`, `TWT Last Full` and `Fan Last Run` are wall-clock
strings — RainMaker has no timestamp type, and "02 Sep 14:32" is what someone
wants to read. They answer the question a live boolean cannot: a pump that is off
*right now* says nothing about whether the plant has worked today.

- Recorded on the **rising edge**, stored in NVS, so a power cut does not erase
  when the plant last ran.
- **`--` until observed with a synchronised clock.** An event stamped before SNTP
  syncs would read 1970, and a plant that "last ran in 1970" is a bug someone has
  to chase; one that has never run is a fact.
- **TWT full comes from the level, not the Aster float.** `TWT FLOTY` is a C/NC
  contact whose *open* state means full, and an unwired input reads open
  (`WIRING.md` §0.3.2) — so trusting the float would stamp "tank full" at every
  boot of every hub not yet wired to the panel.

---

## 4.10. OTA — pushing a new image without a ladder

Verified 2026-09-07 against fw `65c3f34`:

| Check | State |
| :--- | :--- |
| Partition room | two `ota_0`/`ota_1` slots of 0x1C0000 (1.75 MB); the image is ~0x176800 (1.53 MB), **16 % free** |
| Rollback | `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y`. RainMaker marks the new image valid only once MQTT connects, within `ROLLBACK_WAIT_PERIOD` = 90 s; otherwise the bootloader boots the previous slot. A boot-looping image (see `65c3f34`) rolls back on its own |
| Trigger | `esp_rmaker_ota_enable_default()`, topics mode: a job from the RainMaker dashboard starts immediately; `OTA_AUTOFETCH` also checks every 24 h |
| Version gate | `CONFIG_ESP_RMAKER_SKIP_VERSION_CHECK` is **off**: an image whose version string equals the running one is refused. Version is `git describe --always --tags --dirty`, so **commit before building an OTA image** — two `-dirty` builds of the same commit are indistinguishable to the cloud and the second is rejected |
| Project gate | the image's project name must be `ro_hub` (`CMakeLists.txt`); it is |

Procedure: commit → **`idf.py reconfigure build`** (CMake caches the version at configure time; a plain `build` after a commit still stamps the previous hash — seen 2026-09-07) → `dashboard.rainmaker.espressif.com` → *Firmware Images* → upload `build/ro_hub.bin` → *Start OTA Job* on node **`WbghCiucNjUHruMS8sVnD4`** — *RO Plant Monitor - DB28*.
From a PC instead: `python docs/rmaker_ota.py WbghCiucNjUHruMS8sVnD4 build/ro_hub.bin "Water Plant Monitor-<n>"` — see [RAINMAKER_OTA.md](RAINMAKER_OTA.md).

> **Two nodes named `RO Plant Monitor` exist on the account, and only one is live.**
> The name suffix is the last two bytes of the Wi-Fi STA MAC
> (`app_main.c:2252-2255`), so it identifies the physical board:
>
> | Node ID | Name | State |
> | :--- | :--- | :--- |
> | `WbghCiucNjUHruMS8sVnD4` | RO Plant Monitor - **DB28** | **online — this is the hub** |
> | `agc63S2ihft9zDvhaFqxXf` | RO Plant Monitor - 6130 | offline, retired board |
>
> A RainMaker node ID is bound to the chip's certificate and survives a factory
> reset, so a *different* ID means a **different physical ESP32** — `6130` is a
> board that was replaced, not this one re-provisioned. This document named
> `agc63S2ihft9zDvhaFqxXf` until 2026-09-13; an OTA job started there uploads
> fine and then simply never lands, because the node is not connected. Retire
> the stale node from the account to stop the two being confused. The hub logs `OTA state`; the dashboard footer's `fw` changes on the reboot after. If the new image never connects to the cloud, the old one is back within ~2 minutes with nothing lost but the ledger's last five minutes.

Heap is the resource to watch, not flash, and **the tightest moment in this
hub's life is its first provisioning** — not an OTA, and not steady running.

**An OTA is the second tightest, and on 2026-09-16 it was too tight.** Job on
fw `5368ad3` after 39 h up: `heap_free` 42 KB steady, three attempts, two
failing in the connect path with `errno=11` and the last with
`mbedtls_ssl_setup returned -0x7F00` (`MBEDTLS_ERR_SSL_ALLOC_FAILED`).
`heap_min` afterwards read **128**. The OTA opens a second TLS session beside
MQTT's, and at the default mbedTLS settings each costs ~42 KB, so the download
never began. Two consequences:

* `CONFIG_MBEDTLS_DYNAMIC_BUFFER` (+ `DYNAMIC_FREE_CONFIG_DATA`, which
  also frees the CA certificate) is on from `775ae9e`: Espressif
  measures the same session at ~22 KB, and MQTT's resident one shrinks by the
  same amount. See `sdkconfig.defaults` for the reasoning.
* **The image that has to receive an OTA is the one already running**, so a
  config change cannot rescue the hub that needs it. Procedure for a hub on a
  pre-dynamic-buffer build: reboot it first, close every dashboard tab so
  httpd holds no sockets, and
  start the job within a few minutes of it reconnecting, while the heap is
  unfragmented. Check `/api/telemetry` → `sys.heap_free` before starting; below
  ~50 KB, do not bother. **Rebooting:** builds up to `8a92252` have no remote
  reboot at all — the RainMaker system service was never enabled — so it is a
  power cycle at the RO room. From the commit after, the node's page in the
  RainMaker app carries a *Reboot* control (reboot only; factory and Wi-Fi
  reset are deliberately not exposed from a phone).

Measured on a bench hub, 2026-09-08, all on firmware `122f81e`:

| Moment | `heap_min` |
| :--- | ---: |
| First provisioning: BLE pairing + Wi-Fi + everything resident | **11,148** |
| Steady running once BLE has released | 91,756 free, `heap_min` ~19,600 |
| Before the ground-floor branch, steady running | ~16,500 |

At 11 KB the RainMaker MQTT client could not allocate its task:

```
E (57504) mqtt_client: Error create mqtt task
E (57514) esp_mqtt_glue: esp_mqtt_client_start() failed with err = -1
E (57514) esp_rmaker_core: esp_rmaker_mqtt_connect() returned -1. Aborting
```

It aborts rather than retrying, so the hub came up serving its own dashboard
perfectly and never reached the phone. BLE released its memory four seconds
later, and a reboot — which never starts pairing again — connected first try.
**That is the failure mode to know about: silent, once per board, and it looks
like a working hub.** If a newly provisioned hub is missing from the app,
reboot it before looking anywhere else.

**Do not trust an "above ~40 KB" rule of thumb.** This paragraph used to carry
one; the hub had never met it. Steady-state `heap_min` was ~16.5 KB before the
ground-floor work and is ~19.6 KB after, and both are fine. The number that
matters is the provisioning trough, and the only way to see it is to provision.

The ring was halved to buy that trough back: `hist_rec_t` grew from 16 to
**24 bytes** when the sump level, the two ground-floor motor currents and the
utility-room temperature were added, which took 1440 one-minute rows to 34,560
bytes. It is now **720 two-minute rows, 17,280 bytes** — same 24 h span, half
the resolution, 17 KB freed, roughly twice what the client was short of.
`HIST_N` × `HIST_PERIOD_S` is the span; keep their product at 86,400 s.

The ground-floor branch's remaining static cost, if `heap_min` is ever
uncomfortable again, in the order worth attacking: the `/cal` page buffer
10240 → 14336 (+4 KB), the telemetry buffer 3100 → 4400 (+1.3 KB), and the
`gf` poll task's 6 KB stack — which could be created only when a node address
is actually configured, since a hub with no ground floor fitted has nothing
for it to poll.

## 5. Provisioning & Pairing Procedure

1. **BLE pairing — not SoftAP.** A hub that has never been provisioned is already in pairing mode at boot and stays there **30 minutes** (`CONFIG_APP_NETWORK_PROV_TIMEOUT_PERIOD`). To re-arm it afterwards, **hold `BOOT` for ~5 seconds and release** — the action fires on release, and the accepted window is **3 to 9 seconds**:

   | Hold | On release | Notes |
   | :--- | :--- | :--- |
   | tap, < 3 s | **nothing** | Not a pairing gesture. Neither is a power cycle — a provisioned hub just reconnects |
   | **3-9 s** | **Wi-Fi reset → pairing mode** | The one you want. `esp_rmaker_wifi_reset(2, 2)` |
   | **≥ 10 s** | **factory reset** | `esp_rmaker_factory_reset(2, 2)` — also unclaims the node from the RainMaker account, and re-claiming needs the app and internet again. **Let go before ten.** |

   > **Releasing `BOOT` after a flash no longer erases the Wi-Fi credentials.** The
   > flash sequence is *hold `BOOT`, tap `EN`, release `BOOT`*, and `idf.py` hard-resets
   > the board over RTS when it finishes — so a hub could come back up with the button
   > still held, count to three, and treat the release as a deliberate Wi-Fi reset.
   > **This happened on 2026-09-02:** a reflashed hub came back advertising over BLE
   > with its provisioning gone. The button is now armed only after it has been seen
   > *released* at least once since boot, so a press has to have a beginning.
   >
   > **If it does happen** (older firmware, or a genuine long press): only the Wi-Fi
   > credentials are cleared, **not** the node claim. Re-pair with **Add Device →
   > `PROV_xxxxxx`**, PoP `rohub1234`, and the same node comes back with its devices,
   > calibration and schedules intact. `esp_rmaker_factory_reset` is the one that
   > unclaims, and that needs a ten-second hold.

   > **`BOOT` held while the board is reset is NOT pairing mode — it is flash download mode.** `GPIO 0` is a strapping pin. Press and hold `BOOT` on an already-running hub; never combine it with `EN` or a power cycle. Easy to get wrong with the FTDI sitting right there (`WIRING.md` §0.3.1).

   > **The blue LED is not a pairing indicator.** `GPIO 2` is driven only by the poll loop — one blink per 2 s cycle, provisioned or not. It says the poll task is alive and nothing else. Judge pairing from the serial log or from the app, never from the LED. *(This line previously claimed a "flashing Blue Status LED" marked pairing mode. It never did.)*
2. **ESP RainMaker App:** Open the ESP RainMaker app (available on Google Play Store & Apple App Store).
3. **Scan QR Code / BLE Device:** Select "Add Device" $\to$ scan the QR printed on the serial console at boot, or choose "I don't have a QR code" and pick the BLE device named **`PROV_xxxxxx`**. The proof of possession is **`rohub1234`** (`app_network_set_custom_pop()` in `app_main.c`).

   > **The phone needs working internet during pairing.** This hub uses **Assisted Claiming** — the original ESP32-WROOM-32 cannot self-claim, so the app fetches the node certificate from the RainMaker cloud and hands it over during the BLE session. On a roof with no mobile data, pairing fails at the claim step and the error does not name the cause. Pair where there is signal.
4. **Wi-Fi Configuration:** Select the home/facility Wi-Fi network and enter the credentials. The Hub connects, authenticates with AWS IoT, and registers all devices automatically. A wrong password is recoverable without touching the board: after `CONFIG_APP_NETWORK_PROV_MAX_RETRY_CNT` = 3 failed attempts, `CONFIG_APP_NETWORK_RESET_PROV_ON_FAILURE` returns it to pairing mode by itself.

**There is no `RO-HUB` access point any more.** As of 2026-09-01 the hub's own AP is **off** (`AP_MODE_ENABLED 0` in `app_priv.h`) and the dashboard and `/cal` are reachable **over the house LAN only** — `http://ro-hub.local/` or the hub's DHCP address. Provisioning is still BLE and is unaffected.

> **What that costs, so it is not a surprise on a bad day:** if the router dies or the hub drops off the Wi-Fi, there is no local way in at all — no dashboard, no `/cal`, no calibrating a tank on a roof without a working network. RS485 polling, the alerts and the fan policy all continue regardless; the hub keeps running the plant, you just cannot see or configure it until the LAN is back. Bringing the AP back is `AP_MODE_ENABLED 1` and a reflash — deliberately a compile-time switch, because a runtime one has to answer "what happens when somebody turns the AP off while connected to the AP".

### 5.1. Who needs the password

The dashboard is deliberately open — it is read-only, it shows tank levels and pump states, and anyone already on the house LAN can see the plant without hunting for a password. Everything that *changes* something is behind HTTP Basic (`admin` / the password stored in NVS, default `ro-calibrate`, changeable at `/cal`).

| Route | Password | Why |
| :--- | :---: | :--- |
| `/` | no | Read-only view |
| `/api/telemetry` | no | What the dashboard polls |
| `/cal` and every `/api/cal/*` | **yes** | Changes calibration, thresholds, the password itself |
| *anything added later* | **yes, by default** | See below |

**Protected is the default in the code, not a convention.** Every route is registered through a single `gate()` in `app_web.c` that refuses unless the route is explicitly marked `.open = true`. A relay toggle added later is password-protected because somebody would have to go out of their way to make it public. The previous arrangement put the check inside each handler, which protects exactly the handlers somebody remembered to protect.
