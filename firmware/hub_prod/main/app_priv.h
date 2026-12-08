/*
 * app_priv.h — RO Monitor production hub: pins, protocol, thresholds, types
 *
 * Every GPIO here is the as-built hub. docs/check_pinmap.py holds WIRING.md §1,
 * HARDWARE.md §3.1 and the phase-B spec §3.5 to the same table; if a pin moves,
 * it moves in all three plus this file, in one commit.
 *
 * The RS485 frame layout and CRC are docs/RS485_PROTOCOL.md, and
 * docs/check_frame.py fails the build if this file and the node firmware
 * disagree about either.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ identity */
/* No FW_VERSION constant. The version is the git description, set as PROJECT_VER
 * in CMakeLists.txt and read back from the app descriptor with
 * esp_app_get_description()->version - so the boot banner, the RainMaker
 * "Firmware" attribute, the dashboard footer and the OTA version check are all
 * literally the same string, and none of them can drift from the code. */
#define NODE_TYPE               "Water Plant Monitor"
#define NODE_PROJECT            "RO Monitor"

/* ------------------------------------------------------------------ GPIO map */
/* RS485 master — XY-485 auto-flow, so no DE/RE line to drive. */
#define GPIO_RS485_RX           16
#define GPIO_RS485_TX           17
#define RS485_UART              UART_NUM_2
#define RS485_BAUD              9600

/* Local SHT30 (RO room). 4.7k pull-ups are on the GY-SHT30-D board. */
#define GPIO_I2C_SDA            21
#define GPIO_I2C_SCL            22
#define SHT30_ADDR              0x44

/* PC817 dry-contact channels. As-built channel order is a one-place rotation of
 * the order the docs carried until 2026-08-27 — see WIRING.md §5. Verified by
 * injecting 5V into each input and reading the label back. */
#define GPIO_IN_RL1_STAT        26   /* PC817 ch1 — Aster RL1 / multiport valve */
#define GPIO_IN_RL2_STAT        25   /* PC817 ch2 — Aster RL2                   */
#define GPIO_IN_LPS             33   /* PC817 ch3 — Aster LPS, C/NO             */
#define GPIO_IN_TWT_FLOT        32   /* PC817 ch4 — Aster TWT FLOTY loop        */

/*
 * Aster AUX OP (= ALARM), read WITHOUT an optocoupler — the only such input here.
 *
 * That terminal is the volt-free C/NO pair of the panel's third HF3FF relay
 * (WIRING.md §6.3). The relay contact IS the isolation barrier: its coil is the
 * Aster's, its contacts float, so a PC817 behind it would isolate something
 * already isolated. GND to the relay common, this pin to NO, internal pull-up on
 * — a self-contained switch and no added parts.
 *
 * Two things the opto path was quietly providing, and how each is handled here:
 *
 *   Wetting current. §5.2 wets the opto channels at ~4 mA from the 12 V rail
 *   through the board's 3k. The internal pull-up gives ~73 uA, which is below
 *   the HF3FF's datasheet minimum switching load. Accepted, on three grounds:
 *   3.3 V is above the fritting voltage of a sulphide film so closure punches
 *   through it, an alarm contact operates a few times a year rather than
 *   hourly, and the relay sits INSIDE the Aster enclosure rather than breathing
 *   RO-room air (observed 2026-08-27) — which is what makes film formation a
 *   non-issue here rather than merely a slow one. If this input ever does
 *   misbehave, one 1k resistor to 3V3 settles it: WIRING.md §6.6.
 *
 *   Noise immunity. A 45k node on a run past contactors is the highest-impedance
 *   input on this board. Handled in firmware instead of hardware: alarm_active()
 *   debounces 6-of-8. That part is free, so it is not left as a maybe.
 */
#define GPIO_IN_ALARM           13

/* 240 V opto modules. Read as ANALOG, not digital — see app_sensors.c. Both are
 * ADC1, so they keep working with Wi-Fi up. The module's own 47k pull-up to VCC
 * idles them high; there is no external resistor and never was (WIRING.md §8). */
#define GPIO_IN_HPP_AC          34   /* ADC1_CH6 */
#define GPIO_IN_RWP_AC          35   /* ADC1_CH7 */

/* SCT-013-030 current clamps, on the hub's last two free ADC1 pins. */
#define GPIO_IN_HPP_CT          36   /* ADC1_CH0 */
#define GPIO_IN_RWP_CT          39   /* ADC1_CH3 */

/* Dosing drum point sensor, XKC-Y25-PNP on the drum wall (WIRING.md §13.2),
 * on the old AJ-SR04M ECHO line: its 5 V output reaches GPIO 4 through the
 * existing 1k/1.8k divider, and the 1.8k holds the pin low when it is off.
 * GPIO 5 (old TRIG) is free. DOS_WET_LEVEL follows the sensor's mode wire -
 * flip it if the dashboard says "Below sensor" with the drum full. */
#define GPIO_DOS_LEVEL          4
#define DOS_WET_LEVEL           1

/* 4-channel relay board, ACTIVE LOW. Float emulation is Phase C; these are
 * driven to the de-energised state at boot and then left alone. */
#define GPIO_RLY_TWT            27
#define GPIO_RLY_RWT            23
#define GPIO_RLY_DOS            18
#define GPIO_RLY_AUX            19
#define RELAY_ON                0
#define RELAY_OFF               1

/*
 * Field relay test - MOMENTARY, and that is a safety property rather than a
 * convenience.
 *
 * Every one of these relays tells the Aster that something is WRONG when it is
 * energised: tank full, raw water empty, dosing low, pressure trip (WIRING.md
 * 7.2). De-energised means "plant permitted to run", which is why a hub crash
 * leaves the panel working. A latching test button would hand somebody the
 * ability to stop the plant by clicking a thing and walking away.
 *
 * Five seconds is long enough to hear the click and get a meter on the contact,
 * and short enough that forgetting costs nothing.
 */
/* Nominal. The release runs from the poll loop, so the pulse actually lands
 * between this and this + POLL_CYCLE_MS - measured 6970 ms for a 5000 ms
 * request. Deliberate: a dedicated timer is one more thing that can fail to
 * fire, and the poll loop runs whatever else goes wrong. If it stopped
 * running the watchdog resets the hub, and boot de-energises every relay. */
#define RELAY_HUB_COUNT         4       /* the fan on node 0x04 is the fifth */

#define GPIO_LED_STATUS         2
#define GPIO_BOOT_BUTTON        0
#define WIFI_RESET_HOLD_SEC     3
#define FACTORY_RESET_HOLD_SEC  10

/* ------------------------------------------------------------- RS485 protocol */
/* 0xAA 0x55 ADDR CMD LEN <payload> CRC_L CRC_H, CRC-16/Modbus over every
 * preceding byte, payload fields big-endian. docs/RS485_PROTOCOL.md §2. */
#define PREAMBLE_1              0xAA
#define PREAMBLE_2              0x55
#define RESPONSE_BIT            0x80
#define RS485_MAX_PAYLOAD       32

#define CMD_PING                0x01
#define CMD_READ_LEVEL          0x02
#define CMD_READ_CLIMATE        0x06
#define CMD_SET_FAN_RELAY       0x07
#define CMD_READ_WQ             0x08
#define CMD_READ_LIGHT          0x09

#define NODE_ADDR_RWT           0x02
#define NODE_ADDR_TWT           0x03
#define NODE_ADDR_BATTERY       0x04
#define NODE_ADDR_SUMP          0x05    /* ground floor, Wi-Fi, polled by app_gf.c */
#define NODE_ADDR_UTILITY       0x06

#define RS485_REPLY_TIMEOUT_MS  120
#define RS485_POLL_ATTEMPTS     3
#define RS485_GUARD_MS          5

/*
 * Giving up on a command a node has never once answered.
 *
 * ro_node.ino's dispatcher ends in `default: break;` - no reply to an unknown
 * command. So a node running a build that predates a command is not slow or
 * flaky, it is silent, and retrying it three times every cycle forever buys
 * nothing but wasted bus time and a poisoned error counter. That is exactly what
 * CMD_READ_WQ did to nodes 0x02 and 0x03: 57 polls, 57 failures, 100%.
 *
 * The condition is deliberately "never answered", not "failing a lot". One
 * successful reply and this never engages again, so a genuinely intermittent
 * node keeps being retried - which is the behaviour you want from a bus fault.
 * Latched pairs are still re-probed periodically, so reflashing a node is picked
 * up on its own without restarting the hub.
 */
#define RS485_GIVEUP_POLLS      5     /* all-failed polls before suppressing */
#define RS485_LATCH_RETRY       30    /* skipped polls between re-probes */

/* Payload lengths, per RS485_PROTOCOL.md §4. Anything else is a bad reply and is
 * treated as absence rather than as data. */
#define LEN_LEVEL_REPLY         10
#define LEN_CLIMATE_REPLY       6
#define LEN_WQ_REPLY            6
#define LEN_LIGHT_REPLY         3
#define LEN_PING_REPLY          3

/*
 * The node firmware version this hub was written against - ro_node.ino's
 * FW_VERSION. Logged against what each node actually reports, because nothing in
 * this system could answer "is that node running what I think it is", and three
 * wrong hypotheses were spent on a silent CMD_READ_WQ before that gap showed up.
 *
 * Duplicated from the node sketch by hand. If these drift, the warning below
 * fires on a healthy node, which is annoying but visible - unlike the silence it
 * replaces.
 */
#define NODE_FW_EXPECTED        0x0104

/* ------------------------------------------------------------------- sensing */
#define BLIND_ZONE_MM           200

/*
 * Minimum agreement, as the node reports it, for a level to be believed.
 *
 * The node computes quality as agreement across its rolling median window:
 * q100 is five samples within AGREE_MM of the median, q20 is one. Until
 * 2026-09-04 nothing looked at it. On that day the cloud was told both tanks
 * were at 0% - empty - from a run of q20 and q40 readings marked OK, alongside
 * a 21% salt rejection. Every one of those numbers was arithmetically correct
 * and none of them was true.
 *
 * q60 is three of five agreeing. Every good reading on this plant has been q60
 * or better; the garbage has been q20-q40. Two things produce a low score and
 * both are real faults worth refusing: a sensor with nothing solid in front of
 * it, and two nodes answering one address, which interleaves readings from
 * different sensors into the same median window.
 *
 * ponytail: a #define, matching BLIND_ZONE_MM. This wants to become a /cal knob
 * eventually - a rippling surface on a real tank may legitimately sit at q40,
 * and that is a field-tuning question rather than a constant - but a fixed floor
 * that refuses obvious rubbish beats a knob nobody has set yet.
 */
#define MIN_LEVEL_QUALITY       60

/*
 * Plausible water temperature, in tenths of a degree C.
 *
 * TDS is temperature compensated and drifts ~2 %/degC, so a TDS figure with a
 * wrong temperature is worse than no figure. The node is supposed to refuse
 * both together for exactly that reason, but on 2026-09-04 it reported status 0
 * with a water temperature of 0.0 C, and the hub published 2494 ppm and a 21%
 * salt rejection computed against it. An RO plant in this building does not see
 * 0 C, so treat it as the absent-probe signature it is.
 */
#define WATER_TEMP_MIN_DECI_C   50      /* 5.0 C */
#define WATER_TEMP_MAX_DECI_C   500     /* 50.0 C */

/* Mains present on a 240 V opto channel. The module rectifies, clamps and
 * smooths before the LED, so a live channel sits steady near 0 V rather than
 * pulsing — but the decision is taken on the MINIMUM across a full mains cycle,
 * which latches correctly either way. That is phase-B spec §5.4's prescribed fix,
 * obtained for free by measuring instead of sampling. */
#define AC_ACTIVE_BELOW_MV      500
#define AC_IDLE_ABOVE_MV        2500
#define PROBE_WINDOW_MS         30      /* > one 50 Hz cycle */

/* CT bias pedestal. 3V3 through a 10k/10k divider, shared by both channels. */
#define CT_PEDESTAL_MIN_MV      1550
#define CT_PEDESTAL_MAX_MV      1750
#define CT_RMS_SAMPLES          400     /* ~200 ms at 500 us — a full 10 cycles */
#define CT_RMS_INTERVAL_US      500

/* Remote clamps report raw RMS mV; a channel with no clamp sits on its bias
 * pedestal and reads a few mV of noise. Under this it is "no clamp", reported
 * as null - never 0 A, which is what an idle motor reads. */
#define CT_NOISE_FLOOR_MV       15
/* 4-20 mA loop sanity band, from ro_node.ino: under it the loop is open or
 * unpowered, over it shorted or miswired. Neither is a level. */
#define PRESS_MIN_UA            3500
#define PRESS_MAX_UA            21000
#define PRESS_RANGE_MIN_MM      500
#define PRESS_RANGE_MAX_MM      10000

/* ------------------------------------------------------------------- cadence */
#define POLL_CYCLE_MS           2000

/* How much of a run may be lost to a reboot before it reaches NVS. The lifetime
 * total was written only when a motor STOPPED, so a hub that rebooted during a
 * run threw that run away entirely - and a motor that never stops contributed
 * nothing, ever. Ten minutes bounds the loss without turning this into a flash
 * writer: a motor running twelve hours a day adds ~72 writes a day, against the
 * handful of start/stop writes already being made, and NVS wear-levels those
 * across the partition. */
#define RUNTIME_COMMIT_MS       (10 * 60 * 1000)

/* Ground-floor Wi-Fi nodes, polled by app_gf.c. Online: every 5 s. After
 * GF_OFFLINE_MISSES consecutive misses the node is OFFLINE and probed every
 * 30 s instead, so a dead node costs nothing; the first reply restores 5 s. */
#define GF_POLL_MS              5000
#define GF_REPROBE_MS           30000
#define GF_OFFLINE_MISSES       3
#define GF_HTTP_TIMEOUT_MS      2000
#define GF_REPLY_MAX            512

/* Periodic one-line-per-subsystem summary to the console.
 *
 * State CHANGES are logged as they happen, but during commissioning what you
 * actually need is the raw millimetres, continuously: a percentage cannot tell
 * you whether a sensor is looking at water or at the ceiling, and "no reading"
 * looks the same either way. Three lines every 30 s stays legible for months and
 * still answers "what is that sensor actually seeing".
 *
 * Drop this to 5000 while standing in front of the plant, then put it back.
 *
 * COMMISSIONING VALUE IS SET, 2026-09-03. Put it back to 30000 once the nodes
 * are up and the tanks are calibrated. At 5 s this is roughly 17k lines a day,
 * which buries anything worth reading - and the reason for the frequency is
 * gone the moment you are no longer standing next to the sensor. */
#define LOG_SUMMARY_MS          5000    /* COMMISSIONING - restore to 30000 */
#define NODE_STALE_MS           10000   /* dashboard shows STALE past this */
#define NODE_OFFLINE_MS         30000   /* ...and OFFLINE past this        */

/* ------------------------------------------------------- battery room fan policy */
/* The hub owns the thresholds; the node keeps a hotter backstop for when this hub
 * goes quiet. Re-assert periodically even when unchanged — silence is not the
 * same as "leave it as is" (RS485_PROTOCOL.md §4.4). */
#define FAN_ON_DECI_C_DEFAULT   380
#define FAN_OFF_DECI_C_DEFAULT  360
#define ALERT_BAT_HOT_MARGIN_DECI_C 30  /* battery-room alert: 3.0 C past fan_on */
#define FAN_LIMIT_LOW_DECI      250
#define FAN_LIMIT_HIGH_DECI     550
#define FAN_MIN_HYST_DECI       10
#define FAN_REFRESH_MS          60000

/* Manual fan override. Auto is the resting state and everything returns to it:
 * a mode left set by somebody who has gone home must not become the permanent
 * policy for a battery room. */
typedef enum {
    FAN_MODE_AUTO = 0,
    FAN_MODE_ON,
    FAN_MODE_OFF,
} fan_mode_t;

#define FAN_FORCE_MS            1800000  /* 30 min, then back to Auto */
/* Force Off is a convenience, not an override of a safety system. Above this the
 * hub reverts to Auto regardless of what the app asked for.
 *
 * It is 40.0 C to match BACKSTOP_ON_DECI_C in ro_node.ino EXACTLY, and the
 * coupling is the whole point: while the hub is talking, the node obeys it and
 * stands its own backstop down (RS485_PROTOCOL.md 4.4). So a hub that commanded
 * OFF at 45 C would suppress the very fail-safe that exists for a room making
 * hydrogen. If that constant ever moves, this one moves with it. */
#define FAN_FORCE_OFF_CEILING_DECI  400

/* ------------------------------------------------------------------- alerting */
/* Thresholds behind the RainMaker push notifications in
 * DASHBOARD_AND_RAINMAKER.md §4. Each alert latches and needs the value to come
 * back past a margin before it can fire again — a threshold sitting exactly on
 * the line must not send a notification every cycle. */
/* TDS limits, shared by the conversion and its checker. TDS_MV_MAX is the
 * probe's own ceiling (0-2.3 V out); above it the input is miswired, not salty. */
/* RainMaker has no null, and a parameter's initial value is published at boot
 * whether or not anything has ever measured it. Zero is a PLAUSIBLE reading for
 * every figure this hub publishes - 0 ppm is distilled water, 0 % rejection is a
 * destroyed membrane, 0 A is an idle pump - so an unmeasured parameter must
 * start at a value nobody can mistake for data. The report guards already refuse
 * to SEND a reading that does not exist; these are what the app shows until one
 * does. */
#define VAL_NO_READING_INT      (-1)
#define VAL_NO_READING_FLOAT    (-99.0f)

#define TDS_MV_MAX              2400
#define TDS_MAX_PPM             3000
#define TDS_MIN_FEED_PPM        50
/* Poll cycles between water-quality reads. At POLL_CYCLE_MS this must be at
 * least the node's own 10 s refresh, or the hub re-reads a number the node has
 * not updated. */
#define WQ_POLL_CYCLES          10
/* Poll cycles between ambient-light reads of node 0x02. Building lights do not
 * need a 2 s decision; 10 s keeps the bus for the levels. */
#define LIGHT_POLL_CYCLES       5
/* "Dark outside" trips below this many lux and clears at double it. Streetlights
 * come on around 10-30 lux; the knob is in the app (Dark Below) and in NVS. */
#define DARK_LUX_DEFAULT        30
#define DARK_LUX_MIN            1
#define DARK_LUX_MAX            5000

#define ALERT_TANK_FULL_PCT     95
#define ALERT_DOSING_LOW_PCT    20
/* Cycles the dosing point sensor must disagree before its state flips. */
#define DOS_FLIP_CYCLES         5
#define ALERT_HYST_PCT          5
/* XKC level switches on the tank nodes (spec 2026-12-08-twt-standpipe-level-switches).
 * Bits of CMD_READ_LEVEL byte 7; the high nibble says which are fitted. */
#define SW_DEAD_LOW             0x01
#define SW_LOW                  0x02
#define SW_HIGH                 0x04
#define SW_OVERFLOW             0x08
/* The level a switch-only tank reports, by highest wet switch. HIGH sits above
 * ALERT_TANK_FULL_PCT so "tank full" and Last Full fire at the high switch. */
#define SW_PCT_DEAD_LOW         10
#define SW_PCT_LOW              30
#define SW_PCT_HIGH             97
#define SW_PCT_OVERFLOW         100
/* Overflow is water on the roof: believe it in 3 polls, not ALERT_LEVEL_CONFIRM. */
#define ALERT_OVERFLOW_CONFIRM  3
/* Hub TWT control: a switch edge counts after this many polls (~10 s). */
#define TWT_CTL_DEBOUNCE_POLLS  5
/* Manual latch per hub relay, from /cal. RAM only: a reboot returns all to AUTO.
 * Relay 1 AUTO = the TWT run permit; relays 2-4 AUTO = released. */
#define RELAY_MAN_AUTO          0
#define RELAY_MAN_OFF           1
#define RELAY_MAN_ON            2
#define RELAY_MAN_SUMP          (RELAY_HUB_COUNT + 1)   /* manual latch n for the RWT-node sump relay */
bool relay_manual_set(int n, int mode);   /* n 1..RELAY_MAN_SUMP; false if out of range */
int  relay_manual_get(int n);
/* Poll loop silent this long -> the guard timer drops Relay 1. A cycle can take
 * ~7 s (POLL_CYCLE_MS note), so this is several missed cycles, not a slow one. */
#define TWT_CTL_STALL_MS        30000
/* The hub control state in words, for /cal, the dashboard, the app and alerts. */
const char *tctl_word(uint8_t why, bool quiet);
/* Consecutive cycles a level condition must hold before it is believed. At
 * POLL_CYCLE_MS that is about a minute - invisible against a tank that drains
 * over days, and longer than any flapping sensor stays on one side of a
 * threshold. Hysteresis cannot do this job: a reading that crosses BOTH
 * thresholds makes every swing a genuine new trip. */
#define ALERT_LEVEL_CONFIRM     30
/* Quiet period on the CONSOLE line for an alert that cannot be delivered yet.
 * Does not affect delivery - only how often the same warning is printed. */
#define ALERT_LOG_QUIET_MS      60000
#define ALERT_REARM_MS          300000  /* 5 min floor between repeats of one alert */
/* Hourly reminder, for the conditions that stay true until somebody walks over
 * and does something. Most alerts must NOT use this - see alert_eval(). */
#define ALERT_REPEAT_MS         3600000
/* The HPP must be off this long before "idle with room in the tank" counts as a
 * fault. Covers the Aster's flush and backwash cycles, which stop the pump. */
#define ALERT_IDLE_HOLD_MS      900000
/* HPP short-cycling: this many starts inside the window. Observed 2026-10-09
 * with a blocked cartridge pre-filter - the Aster's LPS stopped the HPP every
 * ~20 s and restarted it ~30 s later, 254 starts in a day. A normal run with
 * flushes is a handful of starts an hour, so 6 in 10 min is never normal. */
#define SHORT_CYCLE_STARTS      6
#define SHORT_CYCLE_WINDOW_MS   600000

/*
 * TEMPORARY - remove when WIRING.md 5.3 is resolved.
 *
 * The treated water tank has no trustworthy full-stop: the Aster's TWT FLOTY
 * interlock is intermittent while our sense wiring is on it, and on 2026-09-13
 * the plant ran through a full tank and overflowed. Until the wiring is fixed
 * and every interlock re-verified, this is the backstop - the hub cannot stop
 * the plant, but it can say something is wrong before the water reaches the
 * floor.
 *
 * Two hours to first alert, then hourly on ALERT_REPEAT_MS. A normal production
 * run is well under two hours, so this should be silent on a healthy plant; if
 * it is not, lengthen it rather than muting it, because a muted app is how the
 * real one gets missed.
 *
 * ALERT_RUN_GAP_MS exists because "running continuously" cannot mean what it
 * says here. The Aster flushes and backwashes and the HPP legitimately drops
 * out for a few minutes at a time - ALERT_IDLE_HOLD_MS carries the same note
 * from the other direction. A run clock reset by every backwash would never
 * reach two hours, so only a stop longer than this gap ends a run.
 */
#define ALERT_RUN_HOLD_MS       7200000
#define ALERT_RUN_GAP_MS        300000

/*
 * Cloud watchdog: reboot ONCE if RainMaker never connects.
 *
 * 30 minutes, and the number is not arbitrary - it has to clear both of the
 * windows a reboot resets, or the watchdog silences the alerts it is meant to be
 * protecting:
 *
 *   ALERT_IDLE_HOLD_MS  15 min  - hpp_last_seen_running_us seeds from boot
 *   NOPROD_WINDOW_MIN   20 rows - s_hist[] is RAM and is wiped at boot
 *
 * At the 10 min first proposed, neither alert could ever fire again: the idle
 * counter never reaches 15 and the history never reaches 20 rows. That trades
 * the two alerts protecting the membranes for a cloud connection, invisibly,
 * because everything would still look healthy.
 *
 * Nothing is watching during this window anyway - the failure it heals is silent
 * by definition - so the extra 20 minutes costs nothing real.
 */
#define CLOUD_WATCHDOG_MS       1800000

/* Over-current. Deliberately generous: this is a "something is badly wrong"
 * threshold, not a protection trip, and nothing here touches a motor circuit.
 * Per-channel because the two pumps are not the same size. Amps x10. */
#define OC_HPP_DECI_A_DEFAULT   170     /* 17.0 A — 1.4x the 12.2 A motor-plate I(max); WIRING.md 14.5 */
#define OC_RWP_DECI_A_DEFAULT   90      /*  9.0 A — 1.45x the 6.2 A nameplate max; WIRING.md 14.5 */
#define OC_BORE_DECI_A_DEFAULT  150     /* 15.0 A - no nameplate; set from the overload dial (WIRING.md 11.3.1) */
#define OC_SUMP_DECI_A_DEFAULT  100     /* 10.0 A - 2 HP three-phase submersible */
#define RUN_DECI_A_DEFAULT      10      /*  1.0 A - highest phase above this = running */
/* Hysteresis band below RUN_DECI_A_DEFAULT: a real CT on a real motor dithers
 * by a count or two, and without a band a dithering reading toggles `running`
 * every poll cycle - and every toggle is an MQTT publish (report_bool has no
 * deadband). 0.3 A matches the deadband already used for the amps readings
 * themselves elsewhere in this file, and is generous next to a 1.0 A
 * threshold without hiding a real stop/start. */
#define RUN_HYST_DECI           3       /*  0.3 A */

/* Borewell dry-run. A submersible with no water to lift has almost no
 * hydraulic load - air is about 1/800 the density of water - so its current
 * collapses well below the loaded figure while the motor is still energised
 * and still reads as "running". That drop is the signal; it is how a bought
 * dry-run relay works, and this hub already has three clamps on that motor.
 *
 * NOT a second "running" threshold. run_deci_amps (1.0 A) answers "is the
 * motor energised at all" and is deliberately left alone here: rewriting the
 * running state machine would put run accounting and the borewell run hours at
 * risk to detect a fault, which is the wrong trade. Dry is an independent test
 * layered on top - running AND drawing less than the dry threshold.
 *
 * Default 0 = off, the same convention press_range_mm uses for "no
 * transducer". A placeholder guess here would either cry wolf on a healthy
 * pump or read plausibly and be wrong, and there is no honest number until
 * somebody sees the real dry current. Set it on /cal to about 70% of the
 * observed loaded current, between run_deci_amps and oc_deci_amps.
 * Until then there is no borewell dry alert. */
#define BORE_DRY_DECI_A_DEFAULT 0
/* Seconds the current must stay under the threshold, while running, before the
 * flag is raised. Rides out the start surge and the priming that follows it,
 * and any reset clears the counter so a reading that dithers across the line
 * cannot chatter the flag. 20 s: dry running costs a submersible its seals in
 * minutes, so this is short next to the damage and long next to a start. */
#define BORE_DRY_DEBOUNCE_S     20

/* Rated permeate output (L/h) - the skid meter says ~900 against a 1200
 * nameplate, so 900 is the default and /cal owns the real figure. */
#define PLANT_LPH_DEFAULT       900
#define PLANT_LPH_MIN           100
#define PLANT_LPH_MAX           5000

/* Rated motor input, watts, for "kWh" = run hours x this. Same idea as the
 * L/h above - a rate the hub cannot measure, so /cal owns it. The HPP is the
 * 3 HP behind the TCDP302 contactor (RO_HARDWARE_ANALYSIS.md 3.1); the RWP
 * default is a 1 HP guess until its nameplate is read. TARIFF is paise per
 * kWh, flat, for the cost column beside it: the top LT-II A commercial slab,
 * Rs 10.15, since the plant's units land on top of whatever else the meter
 * carries. */
#define MOTOR_W_DEFAULT_HPP     2200
#define MOTOR_W_DEFAULT_RWP     750
#define MOTOR_W_MIN             50
#define MOTOR_W_MAX             20000
#define TARIFF_PAISE_DEFAULT    1015
#define TARIFF_PAISE_MAX        10000

/* 24 h of history in RAM, for the dashboard's trend strip. Gone on reboot on
 * purpose: RainMaker time series holds the long record, this only has to answer
 * "what happened since last night".
 *
 * Two-minute rows, not one-minute. The row grew to 24 bytes when the four
 * ground-floor columns were added, which took 1440 one-minute rows to 34,560
 * bytes - and that pushed the FIRST-PROVISIONING peak past what RainMaker's
 * MQTT client needs to start. Observed on a bench hub 2026-09-08: BLE pairing,
 * Wi-Fi and this ring resident together left heap_min at 11,148 bytes and
 * "mqtt_client: Error create mqtt task", then "esp_rmaker_mqtt_connect()
 * returned -1. Aborting" - a hub that serves its own dashboard perfectly and
 * never reaches the phone, silently, once per board at commissioning.
 *
 * Halving the rows and doubling the period keeps the full 24 h span and frees
 * 17,280 bytes, roughly twice what the client was short of. What is lost is
 * resolution, one sample per two minutes instead of per minute, which nothing
 * reading a tank-level strip will ever notice. HIST_N x HIST_PERIOD_S is the
 * span; keep their product at 86,400 s if either is ever changed.
 * ponytail: RAM ring, no flash partition. Add one if reboots lose too much. */
#define HIST_PERIOD_S           120
#define HIST_N                  720

/* "No production": HPP has run continuously for this many minutes and TWT has
 * not risen by at least NOPROD_RISE_PCT. 20 min at 900 L/h is 300 L, several
 * percent of any tank here. Evaluated from the history ring, so it also needs
 * the hub to have been up that long. */
#define NOPROD_WINDOW_MIN       20
#define NOPROD_RISE_PCT         1

/* Event log: what happened and when, in RAM, newest kept. 12 bytes each. */
#define EVENTS_N                96

#define OC_LIMIT_LOW_DECI       10
#define OC_LIMIT_HIGH_DECI      300
#define OC_CONFIRM_CYCLES       3       /* must persist — one bad RMS read is not a fault */

/* ------------------------------------------------------- RainMaker parameters */
/* These strings are the keys the cloud and phone app use. Changing one orphans
 * its history in the app, so they are append-only in practice. */
/* Devices are ROOMS, not functions. Someone standing in the RO room wants one
 * screen with everything in that room on it - the pumps, the contacts, the
 * climate - rather than three screens split by what kind of signal it is. */
#define DEV_RO_ROOM             "RO Room"
#define DEV_BATTERY_ROOM        "Battery Room"
#define DEV_TANKS               "Water Tanks"
#define DEV_GROUND              "Ground Floor"
#define DEV_OUTDOOR             "Outdoor"

#define PARAM_SUMP_PCT          "Sump Level"
#define PARAM_RWT_FLOAT         "RWT Float Full"
#define PARAM_BORE_ON           "Borewell Running"
#define PARAM_SMOT_ON           "Sump Motor Running"
#define PARAM_BORE_AMPS         "Borewell Current"
#define PARAM_SMOT_AMPS         "Sump Motor Current"
#define PARAM_UTIL_TEMP         "Utility Room Temp"
#define PARAM_UTIL_HUM          "Utility Room Humidity"
/* Momentary (esp.ui.trigger): a write queues the command, nothing is reported back. */
#define PARAM_BORE_START        "Borewell Start"
#define PARAM_BORE_STOP         "Borewell Stop"
#define PARAM_SMOT_START        "Sump Motor Start"
#define PARAM_SMOT_STOP         "Sump Motor Stop"
/* Toggles: a write saves the hub cal and pushes it; the value shown is the node's. */
#define PARAM_BORE_ACT          "Borewell Protection Acts"
#define PARAM_SUMP_ACT          "Sump Protection Acts"

#define PARAM_RWT_PCT           "Raw Water Level"
#define PARAM_RWT_STATE         "Raw Water State"   /* switch word while RWT has no transducer */
#define PARAM_TWT_PCT           "Treated Water Level"
#define PARAM_TWT_FLOAT         "TWT Float Full"
#define PARAM_RWT_TDS           "Raw Water TDS"
#define PARAM_TWT_TDS           "Treated Water TDS"
#define PARAM_RWT_WTEMP         "Raw Water Temp"
#define PARAM_TWT_WTEMP         "Treated Water Temp"
#define PARAM_REJECTION         "Salt Rejection"
#define PARAM_DOS_PCT           "Dosing Level"
#define PARAM_HPP_ON            "HPP Running"
#define PARAM_RWP_ON            "RWP Running"
#define PARAM_HPP_AMPS          "HPP Current"
#define PARAM_RWP_AMPS          "RWP Current"
#define PARAM_OVERCURRENT       "Over Current"
#define PARAM_NO_PRODUCTION     "No Production"
#define PARAM_RO_TEMP           "RO Room Temp"
#define PARAM_RO_HUM            "RO Room Humidity"
#define PARAM_BAT_TEMP          "Battery Room Temp"
#define PARAM_BAT_HUM           "Battery Room Humidity"
#define PARAM_FAN_ON            "Exhaust Fan"
#define PARAM_FAN_THRESHOLD     "Fan On Above"
#define PARAM_ALARM             "Controller Fault"
#define PARAM_LPS               "Low Pressure"
#define PARAM_RL1               "RL1 Multiport"
#define PARAM_RL2               "RL2 Multiport"
#define PARAM_STATUS            "Status"
#define PARAM_RO_CONTROL        "RO Control"   /* hub TWT control state, tctl_word() */
#define PARAM_SUMP_CONTROL      "Sump Control" /* hub RWT sump control state, tctl_word() */
#define PARAM_HUB_IP            "IP Address"
/* Wall-clock strings, not numbers: RainMaker has no timestamp type, and "02 Sep
 * 14:32" is what someone actually wants to read. Em-dash until the event has
 * been observed at least once with a synchronised clock. */
#define PARAM_HPP_LAST_ON       "HPP Last Run"
#define PARAM_RWP_LAST_ON       "RWP Last Run"
#define PARAM_TWT_LAST_FULL     "TWT Last Full"
#define PARAM_FAN_LAST_ON       "Fan Last Run"
#define PARAM_FAN_MODE          "Fan Mode"
#define PARAM_DARK              "Dark Outside"
#define PARAM_LUX               "Roof Light"
#define PARAM_DARK_BELOW        "Dark Below"

/* ------------------------------------------------------------------ web server */
#define WEB_PORT                80
#define CAL_USER                "admin"
#define CAL_PASS_DEFAULT        "ro-calibrate"   /* changeable at /cal, stored in NVS */
/* The hub's own access point. ON since 2026-09-13, having been off since
 * 2026-09-01.
 *
 * The cost of OFF was written down here in advance and then collected in full.
 * A building power cut dropped the terrace AP; the hub booted before it came
 * back, exhausted its retries and sat there. With no local AP there was no way
 * in at all — no dashboard, no /cal — so the only lever left was a BLE
 * re-provision, which WIPES the credentials to fix a hub that had merely
 * stopped retrying. That is a trip to the roof with a phone for a fault a
 * button could have cleared.
 *
 * So it is back on, and /cal now carries Reconnect and Join (see cal_wifi_post)
 * — the AP is what makes that page reachable when the router is the thing that
 * has failed. Still a compile-time switch: a runtime toggle would need an NVS
 * key, a control on /cal and a way to recover when somebody turns the AP off
 * from the AP, and none of that is worth building for a setting that changes
 * about once a year. */
#define AP_MODE_ENABLED         1
#define AP_SSID                 "RO-HUB"
#define AP_PASS                 "ro-monitor"   /* default only: changeable at /cal, stored in NVS */
#define MDNS_HOSTNAME           "ro-hub"

/* --------------------------------------------------------------------- types */

/* Sensor status as the node reports it — RS485_PROTOCOL.md §4.2. */
typedef enum {
    SENSOR_OK        = 0,
    SENSOR_BLIND     = 1,
    SENSOR_NO_ECHO   = 2,
    SENSOR_HW_FAULT  = 3,
    SENSOR_BELOW     = 4,   /* hub only: dosing drum is under its point sensor */
    SENSOR_NONE      = 5,   /* node has no continuous sensor; level is from switches */
} sensor_status_t;

typedef enum {
    LINK_ONLINE  = 0,
    LINK_STALE   = 1,
    LINK_OFFLINE = 2,
} link_state_t;

/* One tank, whether read over RS485 or straight off the hub. */
/* One TDS probe and its DS18B20, in one tank. Reported together because they
 * are only meaningful together - see tdsPPM(). */
typedef struct {
    uint16_t tds_mv;               /* raw probe output, as the node measured it */
    int16_t  temp_deci_c;          /* water, not air */
    uint16_t ppm;                  /* TDS_INVALID when it cannot be computed */
    bool     fitted;               /* a DS18B20 answered its presence pulse */
    bool     live;                 /* read this window with the probe under water;
                                    * false = ppm/temp are HELD from the last time
                                    * the level was above cal tds_min_pct */
    int64_t  last_ok_us;
} wq_state_t;

typedef struct {
    uint16_t        distance_mm;   /* transducer face to liquid surface */
    uint16_t        raw_mm;
    int16_t         pct;           /* -1 = not computable (uncalibrated or out of range) */
    uint8_t         quality;       /* 0..100, RS485 nodes only */
    sensor_status_t sensor;
    uint8_t         sw;            /* CMD_READ_LEVEL byte 7: hi nibble fitted, lo wet (SW_*) */
    bool            sw_level;      /* pct is a switch step, not a measurement */
    int64_t         last_ok_us;
} tank_state_t;

typedef struct {
    int16_t  temp_deci_c;
    uint16_t hum_deci_pct;
    bool     fault;                /* SHT30 unreadable */
    int64_t  last_ok_us;
} climate_state_t;

/* The OPT3004 on the roof (node 0x02). lux is the hub's arithmetic on the raw
 * result register the node ships; fitted false = no sensor answered, or the
 * node is offline, and lux then means nothing. */
typedef struct {
    uint32_t lux;
    bool     fitted;
    int64_t  last_ok_us;
} light_state_t;

typedef struct {
    bool     running;              /* mains present on the contactor opto */
    bool     ac_floating;          /* opto VCC or OUT lost continuity - `running`
                                    * then reads false and means nothing. Seen on
                                    * this build once, a broken wire at the
                                    * module (WIRING.md 1) */
    int16_t  deci_amps;            /* -1 while no clamp is fitted */
    uint32_t mv_lo;                /* 240 V opto window - NOT the clamp. Idle is
                                    * both ends high on the module's 47k pull-up
                                    * (~3100 mV); active is the opto pulling the
                                    * pin down. ac_probe() fills these. */
    uint32_t mv_hi;
    /* The CURRENT CLAMP's bias pedestal, which is a different pin and a
     * different number, and which /cal spent its life mislabelling: it printed
     * mv_lo/mv_hi under the heading "pedestal" beside help text saying anything
     * that is not ~1650 mV means the breakout is wrong. On an idle pump that
     * read ~3129 mV, so the page accused a perfectly good board every time
     * nothing was running - while printing "reading live" on the same line,
     * because the real pedestal was in band all along.
     * 0 = not sampled yet; this channel is only read every other cycle. */
    uint32_t ct_mid_mv;
} motor_state_t;

/* A remote motor read by clamps on the utility node: per-phase, so the
 * imbalance figure exists, and "running" derived from the highest phase. */
typedef struct {
    bool     running;
    int16_t  deci_amps;            /* highest phase, -1 = no clamp anywhere */
    int16_t  phase_da[3];          /* -1 = no clamp on that channel */
    uint8_t  imbalance_pct;        /* (max-min)/max over fitted phases, 0 if < 2 */
} gf_motor_state_t;

/* Utility node pump-control flags - mirrored from firmware/gf_node/main/ctl.h;
 * docs/check_gf.py fails if a value drifts. */
#define GF_CTL_F_START_FAILED     0x0001  /* commanded on, no current after retry */
#define GF_CTL_F_SINGLE_PHASE     0x0002  /* latched */
#define GF_CTL_F_BORE_DRY         0x0004  /* dry stop active (resting or latched) */
#define GF_CTL_F_BORE_DRY_LATCH   0x0008  /* 3 attempts used, waits for a person */
#define GF_CTL_F_MAX_RUN          0x0010  /* alert only, never stops */
#define GF_CTL_F_SUMP_HOLD        0x0020  /* borewell failed + float low */
#define GF_CTL_F_SUMP_DRY         0x0040  /* no-load current */
#define GF_CTL_F_USER_STOP_BORE   0x0080
#define GF_CTL_F_USER_STOP_SUMP   0x0100
#define GF_CTL_F_NOT_SETTLED      0x0200
#define GF_CTL_F_CAP_SUSPECT      0x0400  /* optional, Task 3 */

typedef struct {
    int8_t   float_low;                 /* -1 unknown, 0 water ok, 1 low */
    bool     ctrl_node, bore_act, sump_act;
    uint16_t flags;                     /* GF_CTL_F_* */
    bool     relays[3];                 /* bore_stop, bore_start, sump_stop */
    char     last_cmd[24];              /* "<src>:<motor>:<cmd>" or "" */
} gf_ctl_t;

/* Everything the dashboard and RainMaker read. Written only by the poll task,
 * read by the web handlers — see the note on locking in app_main.c. */
typedef struct {
    tank_state_t    rwt, twt, dosing;
    wq_state_t      rwt_wq, twt_wq;
    int16_t         rejection_pct;  /* -1 = not computable */
    climate_state_t ro_room, battery_room;
    motor_state_t   hpp, rwp;
    light_state_t   roof_light;
    bool            dark_outside;   /* hysteresis on roof_light against cal_dark_lux() */

    /* Ground floor, from nodes 0x05 and 0x06 over Wi-Fi (app_gf.c). configured
     * = an IP is set on /cal; online = it answered within the latch. */
    tank_state_t     sump;
    bool             sump_pressure;         /* node reports the 4-20 mA loop, not the ultrasonic */
    gf_motor_state_t borewell, sump_motor;
    climate_state_t  utility_room;
    int8_t           rwt_floty;             /* -1 unknown, 0 open, 1 closed */
    gf_ctl_t         ctl;                   /* utility node's pump-control state; zeroed when offline */
    bool             sump_configured, utility_configured;
    bool             sump_online, utility_online;
    int64_t          sump_last_us, utility_last_us;
    char             sump_fw[16], utility_fw[16];

    bool     fan_on;
    bool     twt_float_closed;
    uint8_t  twt_ctl_why;           /* tctl_why_t from app_main.c: hub RO control state */
    bool     twt_ctl_quiet;         /* inside quiet hours right now */
    uint8_t  sump_ctl_why;          /* tctl_why_t: hub sump control state (RWT switches) */
    bool     sump_on;               /* node 0x02 acked its sump relay ON */
    bool     rl1_active;
    bool     rl2_active;
    bool     alarm_active;
    bool     lps_active;

    /* Epoch seconds, 0 = never observed with a synchronised clock. Persisted, so
     * a power cut does not erase when the plant last ran. */
    uint32_t hpp_last_on, rwp_last_on, twt_last_full, fan_last_on;
    fan_mode_t fan_mode;

    bool     rwt_online, twt_online, battery_online;
    uint32_t rs485_errors;
    uint32_t last_cycle_ms;
    bool     overcurrent;
    bool     no_production;        /* HPP running, TWT not rising - see NOPROD_* */
    bool     bore_dry;             /* borewell energised, not lifting water - BORE_DRY_* */
    uint8_t  bore_dry_why;         /* BORE_DRY_BY_*, 0 while bore_dry is false */
    uint16_t bore_run_min;         /* this borewell run so far, 0 while stopped */

    /* Run accounting. "today" resets at local midnight and is lost on reboot;
     * the totals are the NVS figure (cal_runtime_get) and survive both. */
    uint32_t hpp_run_today_s, rwp_run_today_s;
    uint16_t hpp_starts_today, rwp_starts_today;
    uint32_t hpp_run_total_s, rwp_run_total_s;
    /* The RWP as run_account() sees it (a floating opto holds the last state),
     * and how long the current or most recent run has lasted. The plant on/off
     * alerts read these rather than the raw contactor bit. */
    bool     rwp_acct_on;
    uint32_t rwp_run_s;
    /* Same three figures for the ground-floor motors. They are accounted only
     * while node 0x06 is answering: an offline node reports nothing, and
     * neither a stop that may not have happened nor hours of running nobody
     * could see is a fact worth storing. See run_account() in app_main.c. */
    uint32_t bore_run_today_s, smot_run_today_s;
    uint16_t bore_starts_today, smot_starts_today;
    uint32_t bore_run_total_s, smot_run_total_s;
} hub_state_t;

/* One minute of history. Percentages -1 = no level, amps -1 = no clamp,
 * temperatures INT16_MIN = no reading. flags: bit0 HPP on, bit1 RWP on.
 * sump/bore_da/smot_da/util_t are the ground-floor Wi-Fi nodes, same
 * no-reading conventions as their RS485 counterparts. */
typedef struct {
    uint32_t t;                    /* epoch seconds, 0 = clock not yet synced */
    int8_t   rwt, twt, dos;
    uint8_t  flags;
    int16_t  hpp_da, rwp_da;
    int16_t  ro_t, bat_t;
    int8_t   sump;                 /* -1 = no level */
    int16_t  bore_da, smot_da;     /* -1 = no clamp */
    int16_t  util_t;               /* INT16_MIN = no reading */
} hist_rec_t;

/* Oldest first. Take hub_state_lock() around the pair, as for hub_state(). */
uint16_t          history_count(void);
const hist_rec_t *history_at(uint16_t i);

/* Event log. Time is UPTIME seconds, not epoch: events happen before SNTP has
 * synced (boot, first node contact) and the dashboard can place them from the
 * telemetry's uptime_s and its own clock. a/b are per-kind: a pump stop
 * carries run minutes and average deci-amps; a node event carries the address. */
typedef enum {
    EVT_BOOT = 0,
    EVT_HPP_ON, EVT_HPP_OFF, EVT_RWP_ON, EVT_RWP_OFF,
    EVT_NODE_ON, EVT_NODE_OFF,
    EVT_ALARM_ON, EVT_ALARM_OFF, EVT_LPS_ON, EVT_LPS_OFF,
    EVT_OC_ON, EVT_OC_OFF, EVT_NOPROD_ON, EVT_NOPROD_OFF,
    EVT_FAN_ON, EVT_FAN_OFF, EVT_CLOUD_ON, EVT_CLOUD_OFF,
    /* Appended, never inserted: these codes are stored in the ring and decoded
     * by the dashboard's EV map, so renumbering would relabel history. */
    EVT_BORE_ON, EVT_BORE_OFF, EVT_SMOT_ON, EVT_SMOT_OFF,
    /* Borewell energised but not lifting water. arg says which detector fired
     * (BORE_DRY_BY_*), a carries the deci-amps at the moment it tripped. */
    EVT_BORE_DRY_ON, EVT_BORE_DRY_OFF,
    /* Roof light fell below / rose back above the Dark Below threshold. */
    EVT_DARK_ON, EVT_DARK_OFF,
    /* A pump Start/Stop forwarded to the utility node, and its answer.
     * arg = (motor << 4) | (cmd << 2) | src, the node's ctl.h values
     * (motor 0 bore 1 sump; cmd 0 start 1 stop; src 1 app 2 dash).
     * a = HTTP status, 0 if the POST never got one (no node, no LAN, timeout).
     * b = why: 0 ok, 1 single_phase, 2 sump_hold, 3 not_settled, 4 sump_full,
     * 5 no_float, 15 anything else (403 token, 400, no answer). */
    EVT_MOTOR_CMD,
} evt_kind_t;

/* Why bore_dry went true. Carried in the event's arg so the log says which
 * detector saw it, and so a current trip can be told from a 20-minute one. */
#define BORE_DRY_BY_AMPS        1
#define BORE_DRY_BY_NO_YIELD    2
typedef struct {
    uint32_t up_s;
    uint8_t  kind;
    uint8_t  arg;
    uint16_t a, b;
} event_t;
void           event_push(uint8_t kind, uint8_t arg, uint16_t a, uint16_t b);
uint16_t       events_count(void);
const event_t *event_at(uint16_t i);   /* oldest first; under hub_state_lock() */

/*
 * Shared state accessors, implemented in app_main.c.
 *
 * The poll task is the only writer; the web handlers and the RainMaker reporter
 * are readers. A mutex rather than volatile reads: a telemetry response that
 * mixes half of one cycle with half of the next is a bug that only shows up as
 * an impossible reading months later, and holding a lock for the length of a
 * snprintf costs nothing here.
 */
void hub_state_lock(void);
void hub_state_unlock(void);
hub_state_t *hub_state(void);

#ifdef __cplusplus
}
#endif
