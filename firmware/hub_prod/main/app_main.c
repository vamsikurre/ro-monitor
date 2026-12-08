/*
 * app_main.c — RO Monitor production hub
 *
 * Structure follows the gate-controller in this workspace: ESP-IDF, RainMaker as
 * a managed component, two OTA slots, BLE provisioning with a static PoP, and
 * remote firmware updates pushed from the RainMaker dashboard. If you can flash
 * the gates over the air, you can flash this the same way.
 *
 * What is different here: this node is almost entirely a *sensor*. Nothing in
 * this firmware moves water. The only thing it actuates is the battery room
 * exhaust fan, over RS485, and even that has a hotter backstop in the node for
 * when this hub goes quiet. Float emulation relays exist on the board and are
 * driven to de-energised at boot and then left alone — that is Phase C.
 *
 * Three consumers of the same state:
 *   - the local dashboard, once a second, over HTTP          (app_web.c)
 *   - the RainMaker cloud and phone app, on change           (here)
 *   - RainMaker push notifications, on threshold crossings   (here)
 *
 * The poll task is the only writer. Readers take a mutex; see hub_state_lock().
 */

#include <inttypes.h>
#include <stdarg.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "driver/gpio.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_attr.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mdns.h"
#include "nvs_flash.h"

#include <app_network.h>
#include <esp_rmaker_common_events.h>
#include <esp_rmaker_core.h>
#include <esp_rmaker_ota.h>
#include <esp_app_desc.h>
#include <esp_rmaker_scenes.h>
#include <esp_rmaker_schedule.h>
#include <esp_rmaker_standard_params.h>
#include <esp_rmaker_standard_types.h>
#include <esp_rmaker_utils.h>

#include "app_cal.h"
#include "app_gf.h"
#include "app_priv.h"
#include "app_rs485.h"
#include "app_sensors.h"
#include "app_web.h"

static const char *TAG = "app_main";

/* ------------------------------------------------------------ shared state */

static hub_state_t s_state;
static SemaphoreHandle_t s_state_mux;

void hub_state_lock(void)   { xSemaphoreTake(s_state_mux, portMAX_DELAY); }
void hub_state_unlock(void) { xSemaphoreGive(s_state_mux); }
hub_state_t *hub_state(void) { return &s_state; }

/* ---------------------------------------------------------- history ring */

static hist_rec_t s_hist[HIST_N];
static uint16_t   s_hist_head;      /* next slot to write */
static uint16_t   s_hist_count;

uint16_t history_count(void) { return s_hist_count; }

const hist_rec_t *history_at(uint16_t i)
{
    if (i >= s_hist_count) return NULL;
    uint16_t start = (s_hist_count < HIST_N) ? 0 : s_hist_head;
    return &s_hist[(start + i) % HIST_N];
}

/* Called under the state lock, once a minute, from the poll task. */
static void history_push(const hub_state_t *s, uint32_t epoch)
{
    hist_rec_t *r = &s_hist[s_hist_head];
    r->t      = epoch;
    r->rwt    = (int8_t)(s->rwt_online ? s->rwt.pct : -1);
    r->twt    = (int8_t)(s->twt_online ? s->twt.pct : -1);
    r->dos    = (int8_t)s->dosing.pct;
    r->flags  = (s->hpp.running ? 1 : 0) | (s->rwp.running ? 2 : 0);
    r->hpp_da = s->hpp.deci_amps;
    r->rwp_da = s->rwp.deci_amps;
    r->ro_t   = s->ro_room.fault ? INT16_MIN : s->ro_room.temp_deci_c;
    r->bat_t  = (!s->battery_online || s->battery_room.fault) ? INT16_MIN : s->battery_room.temp_deci_c;
    r->sump    = (int8_t)(s->sump_online ? s->sump.pct : -1);
    r->bore_da = s->utility_online ? s->borewell.deci_amps : -1;
    r->smot_da = s->utility_online ? s->sump_motor.deci_amps : -1;
    r->util_t  = (!s->utility_online || s->utility_room.fault) ? INT16_MIN : s->utility_room.temp_deci_c;
    s_hist_head = (s_hist_head + 1) % HIST_N;
    if (s_hist_count < HIST_N) s_hist_count++;
}

/* ------------------------------------------------------------ event log */

static event_t  s_evts[EVENTS_N];
static uint16_t s_evt_head, s_evt_count;

/* Callable from any task: the ring has its own lock so the cloud event handler
 * can log a disconnect without the poll task's mutex. */
static portMUX_TYPE s_evt_mux = portMUX_INITIALIZER_UNLOCKED;

void event_push(uint8_t kind, uint8_t arg, uint16_t a, uint16_t b)
{
    portENTER_CRITICAL(&s_evt_mux);
    event_t *e = &s_evts[s_evt_head];
    e->up_s = (uint32_t)(esp_timer_get_time() / 1000000);
    e->kind = kind; e->arg = arg; e->a = a; e->b = b;
    s_evt_head = (s_evt_head + 1) % EVENTS_N;
    if (s_evt_count < EVENTS_N) s_evt_count++;
    portEXIT_CRITICAL(&s_evt_mux);
}

uint16_t events_count(void) { return s_evt_count; }

const event_t *event_at(uint16_t i)
{
    if (i >= s_evt_count) return NULL;
    uint16_t start = (s_evt_count < EVENTS_N) ? 0 : s_evt_head;
    return &s_evts[(start + i) % EVENTS_N];
}

/* Every boolean the log cares about, in one place, so a new flag gets logged by
 * adding a line here rather than by remembering to at each site. Pumps are NOT
 * here: run_account() logs those, because it has the duration and the amps. */
static void diff_events(const hub_state_t *was, const hub_state_t *now)
{
    #define EDGE(field, on, off, argv) \
        if (was->field != now->field) event_push(now->field ? (on) : (off), (argv), 0, 0)
    EDGE(rwt_online,     EVT_NODE_ON,  EVT_NODE_OFF,  NODE_ADDR_RWT);
    EDGE(twt_online,     EVT_NODE_ON,  EVT_NODE_OFF,  NODE_ADDR_TWT);
    EDGE(battery_online, EVT_NODE_ON,  EVT_NODE_OFF,  NODE_ADDR_BATTERY);
    EDGE(sump_online,    EVT_NODE_ON,  EVT_NODE_OFF,  NODE_ADDR_SUMP);
    EDGE(utility_online, EVT_NODE_ON,  EVT_NODE_OFF,  NODE_ADDR_UTILITY);
    EDGE(alarm_active,   EVT_ALARM_ON, EVT_ALARM_OFF, 0);
    EDGE(lps_active,     EVT_LPS_ON,   EVT_LPS_OFF,   0);
    EDGE(overcurrent,    EVT_OC_ON,    EVT_OC_OFF,    0);
    EDGE(no_production,  EVT_NOPROD_ON, EVT_NOPROD_OFF, 0);
    EDGE(fan_on,         EVT_FAN_ON,   EVT_FAN_OFF,   0);
    EDGE(dark_outside,   EVT_DARK_ON,  EVT_DARK_OFF,  0);
    #undef EDGE
    /* Not an EDGE: this one carries the current it tripped at in `a`, which is
     * the figure somebody setting the dry threshold actually needs and cannot
     * otherwise get - the trip happens while nobody is watching, and the 24 h
     * trend ring is gone by the time they look. The event log keeps it. */
    if (was->bore_dry != now->bore_dry) {
        event_push(now->bore_dry ? EVT_BORE_DRY_ON : EVT_BORE_DRY_OFF,
                   now->bore_dry_why,
                   now->borewell.deci_amps > 0 ? (uint16_t)now->borewell.deci_amps : 0, 0);
    }
}

/* HPP has been on for every one of the last NOPROD_WINDOW_MIN rows and TWT is
 * no higher now than it was then. Reads the ring without the lock: only the
 * poll task writes it and only the poll task calls this. */
static bool no_production_now(const hub_state_t *s)
{
    if (!s->hpp.running || !s->twt_online || s->twt.pct < 0) return false;
    if (s->twt.sw_level) return false;   /* a step level sits still for hours between switches */
    if (s->twt.pct >= ALERT_TANK_FULL_PCT - NOPROD_RISE_PCT) return false;   /* full: nowhere to rise */
    uint16_t n = history_count();
    if (n < NOPROD_WINDOW_MIN) return false;
    const hist_rec_t *then = history_at(n - NOPROD_WINDOW_MIN);
    if (then->twt < 0) return false;
    for (uint16_t i = n - NOPROD_WINDOW_MIN; i < n; i++) {
        if (!(history_at(i)->flags & 1)) return false;                       /* HPP was off somewhere */
    }
    return s->twt.pct < then->twt + NOPROD_RISE_PCT;
}

/* ------------------------------------------------------- run accounting */

/* Per pump: seconds run today, starts today, and the persisted lifetime total.
 * Time is accumulated from the cycle clock, not counted in cycles, so a slow
 * cycle does not under-count. The total is written to NVS on each STOP, which
 * is the moment the figure is final and a few times a day at most. */
typedef struct {
    cal_ct_t which;
    int64_t  last_us;               /* previous accounting instant */
    uint32_t run_ms;                /* today's, sub-second precision */
    /* This run, in MILLISECONDS, for the NVS write on stop. Milliseconds, not
     * seconds, because it used to be `+= dt_ms / 1000` once per cycle: the poll
     * lands a few ms under POLL_CYCLE_MS, so each call truncated ~1 s off a
     * ~2 s tick and this run - and therefore the lifetime total written to NVS,
     * and the duration in the stop event - accumulated at roughly HALF the real
     * rate. Measured on the bench 2026-09-08: today_s climbed 21 s in 21 s
     * while total_s climbed 10 s. today's figure was always right because
     * run_ms already accumulated ms and divided once; this now does the same. */
    uint32_t run_since_start_ms;
    /* How much of run_since_start_ms is already in NVS. The lifetime total used
     * to be written ONLY on the stop transition, which has two consequences that
     * were both visible live on 2026-09-11: a motor that has not stopped yet has
     * contributed nothing to its lifetime figure, and a reboot part-way through
     * a run discards that whole run from the lifetime figure for good. The
     * borewell was reading today_s 40012 against total_s 658 - eleven hours
     * today against eleven minutes ever, which is impossible on its face.
     * "today" survives a reboot because it is restored from the day ledger;
     * lifetime did not, because nothing had written it. */
    uint32_t committed_ms;
    uint32_t da_sum;                /* deci-amps summed over this run, for the log */
    uint16_t da_n;
    bool     was_running;
} run_acct_t;

/* Which pair of event codes a channel logs. A conditional was fine while there
 * were two pumps; with four it books a borewell start as an RWP one. */
static const uint8_t s_run_evt[CAL_CT_COUNT][2] = {
    [CAL_CT_HPP]  = { EVT_HPP_ON,  EVT_HPP_OFF  },
    [CAL_CT_RWP]  = { EVT_RWP_ON,  EVT_RWP_OFF  },
    [CAL_CT_BORE] = { EVT_BORE_ON, EVT_BORE_OFF },
    [CAL_CT_SUMP] = { EVT_SMOT_ON, EVT_SMOT_OFF },
};

/*
 * `known` = this motor is observable right now. False is NOT "off".
 *
 * The roof pumps are always observable - the hub reads their contactor optos
 * itself - so they pass true, and hold their last state through a floating
 * channel at the call site. The ground-floor motors sit behind a Wi-Fi node
 * that can be gone for hours, and gf_apply() forces `running` false the whole
 * time it is. Booking that as a stop invents a stop that may never have
 * happened; holding `running` true instead books hours of running nobody could
 * see. Both are invented data, which is what this codebase refuses everywhere.
 *
 * So an unobservable motor is not accounted at all: the clock is advanced so
 * the blind window can never be credited retroactively, and nothing else
 * moves. A node that comes back with its motor still running finds was_running
 * still true and books no second start; one that comes back stopped books the
 * stop then, with the run length measured to the last moment it was visible.
 */
/* RUN_ACCT_BEGIN - lifted and compiled by docs/check_run_hours.py, so what is
 * tested is what ships. Keep it self-contained: cal_runtime_get/set and
 * event_push are stubbed there, nothing else may creep in. */
static void run_account(run_acct_t *a, bool known, bool running, int16_t deci_amps, int64_t now_us,
                        uint32_t *today_s, uint16_t *starts, uint32_t *total_s)
{
    if (a->last_us == 0) a->last_us = now_us;
    uint32_t dt_ms = (uint32_t)((now_us - a->last_us) / 1000);
    a->last_us = now_us;
    uint8_t on_evt  = s_run_evt[a->which][0];
    uint8_t off_evt = s_run_evt[a->which][1];

    /* Whatever of this run NVS has not been told about yet. Used both to report
     * the total and to decide when to flush, so the two can never disagree. */
    #define RUN_UNCOMMITTED_MS(acct) ((acct)->run_since_start_ms - (acct)->committed_ms)

    if (!known) {
        /* last_us is already advanced above, which is the entire point: the
         * blind gap is discarded rather than counted. The reported figures keep
         * whatever they last honestly were. */
        *today_s = a->run_ms / 1000;
        *total_s = cal_runtime_get(a->which) +
                   (a->was_running ? RUN_UNCOMMITTED_MS(a) / 1000 : 0);
        return;
    }

    if (running) {
        a->run_ms += dt_ms;
        if (!a->was_running) {
            (*starts)++;
            a->run_since_start_ms = 0;
            a->committed_ms = 0;
            a->da_sum = 0; a->da_n = 0;
            event_push(on_evt, 0, 0, 0);
        }
        a->run_since_start_ms += dt_ms;
        /* Flush mid-run so a reboot costs at most RUNTIME_COMMIT_MS of lifetime
         * hours instead of the entire run. Only whole seconds move, and
         * committed_ms follows exactly what was written, so the remainder is
         * never counted twice and never dropped. */
        if (RUN_UNCOMMITTED_MS(a) >= RUNTIME_COMMIT_MS) {
            uint32_t whole_s = RUN_UNCOMMITTED_MS(a) / 1000;
            cal_runtime_set(a->which, cal_runtime_get(a->which) + whole_s);
            a->committed_ms += whole_s * 1000;
        }
        if (deci_amps >= 0 && a->da_n < 0xFFFF) { a->da_sum += deci_amps; a->da_n++; }
    } else if (a->was_running) {
        cal_runtime_set(a->which, cal_runtime_get(a->which) + RUN_UNCOMMITTED_MS(a) / 1000);
        a->committed_ms = a->run_since_start_ms;
        event_push(off_evt, 0, (uint16_t)(a->run_since_start_ms / 60000),
                   a->da_n ? (uint16_t)(a->da_sum / a->da_n) : 0xFFFF);
    }
    a->was_running = running;
    *today_s = a->run_ms / 1000;
    /* Lifetime = stored total + the part of the run in progress NVS has not been
     * told about, so it moves while running. It must be the UNCOMMITTED part,
     * not the whole run: once a flush has happened those seconds are already
     * inside cal_runtime_get() and adding them again counts them twice. */
    *total_s = cal_runtime_get(a->which) + (running ? RUN_UNCOMMITTED_MS(a) / 1000 : 0);
    #undef RUN_UNCOMMITTED_MS
}
/* RUN_ACCT_END */

/* Local midnight of today as epoch seconds, or 0 without a synced clock. The
 * day ledger is keyed on this: it changes exactly when the calendar does, and
 * it does not depend on newlib exposing a timezone offset. */
static uint32_t local_midnight(void)
{
    time_t now = time(NULL);
    if (now < 1700000000) return 0;
    struct tm tm;
    localtime_r(&now, &tm);
    tm.tm_hour = tm.tm_min = tm.tm_sec = 0;
    return (uint32_t)mktime(&tm);
}

/* Today's run minutes into the ledger. Called on each stop and every
 * DAY_SAVE_S while a pump runs, so a reboot loses minutes, not hours. */
#define DAY_SAVE_S 300
static void day_ledger_save(uint32_t midnight, const run_acct_t *hpp, const run_acct_t *rwp,
                            const run_acct_t *bore, const run_acct_t *smot)
{
    cal_day_set(midnight, (uint16_t)(hpp->run_ms / 60000), (uint16_t)(rwp->run_ms / 60000),
                (uint16_t)(bore->run_ms / 60000), (uint16_t)(smot->run_ms / 60000));
}

/* --------------------------------------------------------- RainMaker handles */

static esp_rmaker_device_t *s_dev_ro_room, *s_dev_battery, *s_dev_tanks;
static esp_rmaker_device_t *s_dev_ground;
/* The ground-floor control toggles' last reported values (bore_act, sump_act;
 * -1 none yet). Node mode (ctrl_node) is not in the app: it changes who runs
 * the borewell, so it is set on /cal only. Shared by the poll task's
 * report_bool() and write_cb, which reports straight back after a write; a
 * stale read between the two only costs one extra report. */
static int s_last_ctl[2] = { -1, -1 };

static esp_rmaker_device_t *s_dev_outdoor;
static esp_rmaker_device_t *s_dev_ro_room;
static esp_rmaker_device_t *s_dev_ro_room;
static esp_rmaker_device_t *s_dev_battery;
static esp_rmaker_device_t *s_dev_ro_room;

static bool s_cloud_up = false;

/*
 * Reboot once if the cloud never arrives.
 *
 * DASHBOARD_AND_RAINMAKER records the failure this exists for: at first
 * provisioning, with BLE still resident, heap_min hit 11,148 and the MQTT client
 * could not allocate its task. It ABORTS rather than retrying, so the hub comes
 * up serving its own dashboard perfectly and never reaches the phone - "silent,
 * once per board, and it looks like a working hub". The documented recovery is a
 * reboot. This performs it without somebody having to know to.
 *
 * ONCE, not on a loop, and that is the whole design. This building's internet
 * does not survive a power cut, so "cloud unreachable" is a routine condition
 * here rather than a fault. A loop would reboot the hub every half hour through
 * an ISP outage, and every reboot wipes s_hist[] and re-seeds the idle timer -
 * see CLOUD_WATCHDOG_MS for why that silences the two alerts that protect the
 * membranes.
 *
 * RTC_DATA_ATTR, so the flag survives the reboot it causes but clears on a real
 * power cycle. That is the right lifetime: a hub that has genuinely lost power
 * has not spent its one attempt yet.
 *
 * Not gated on the station being up. A hub that has given up on Wi-Fi is also
 * fixed by a reboot - that is what cost a trip to the terrace on 2026-09-13 -
 * and "no cloud" already covers "no Wi-Fi" without a second condition.
 */
static RTC_DATA_ATTR bool s_cloud_reboot_done;

static void cloud_watchdog(void)
{
    static int64_t last_up_us = 0;
    int64_t now_us = esp_timer_get_time();

    /* Seeded from boot, like hpp_last_seen_running_us and for the same reason:
     * a hub that has never connected must still be able to time out. */
    if (last_up_us == 0 || s_cloud_up) {
        last_up_us = now_us;
        return;
    }
    if (s_cloud_reboot_done) {
        return;
    }
    if (now_us - last_up_us < (int64_t)CLOUD_WATCHDOG_MS * 1000) {
        return;
    }

    /* Set BEFORE restarting. If this write were skipped the hub would loop, and
     * looping is the one outcome this must not have. */
    s_cloud_reboot_done = true;
    ESP_LOGW(TAG, "cloud down %d min - rebooting once, which is the documented fix",
             CLOUD_WATCHDOG_MS / 60000);
    /* No event_push: the restart lands as EVT_BOOT carrying esp_reset_reason()
     * ESP_RST_SW, which says the same thing and is already persisted. */
    esp_restart();
}

/* Report to the cloud only when a value actually moves. A 2 s poll cycle times
 * fourteen parameters is a lot of MQTT for readings that mostly do not change,
 * and RainMaker charges nothing but the radio still costs power and airtime. */
static void report_int(esp_rmaker_device_t *dev, const char *name, int val, int *last, int deadband)
{
    if (!s_cloud_up || dev == NULL) {
        return;
    }
    if (*last != INT32_MIN && abs(val - *last) < deadband) {
        return;
    }
    esp_rmaker_param_t *p = esp_rmaker_device_get_param_by_name(dev, name);
    if (p) {
        esp_rmaker_param_update_and_report(p, esp_rmaker_int(val));
        *last = val;
    }
}

static void report_float(esp_rmaker_device_t *dev, const char *name, float val, float *last, float deadband)
{
    if (!s_cloud_up || dev == NULL) {
        return;
    }
    if (*last > -1000.0f && fabsf(val - *last) < deadband) {
        return;
    }
    esp_rmaker_param_t *p = esp_rmaker_device_get_param_by_name(dev, name);
    if (p) {
        esp_rmaker_param_update_and_report(p, esp_rmaker_float(val));
        *last = val;
    }
}

static void report_bool(esp_rmaker_device_t *dev, const char *name, bool val, int *last)
{
    if (!s_cloud_up || dev == NULL) {
        return;
    }
    if (*last == (val ? 1 : 0)) {
        return;
    }
    esp_rmaker_param_t *p = esp_rmaker_device_get_param_by_name(dev, name);
    if (p) {
        esp_rmaker_param_update_and_report(p, esp_rmaker_bool(val));
        *last = val ? 1 : 0;
    }
}

/* Every other report_* here has a deadband and this one had none, so the status
 * string was published on every 2 s cycle whether or not it had changed - about
 * 43,000 MQTT messages a day saying the same thing. RainMaker budgets messages
 * (the node logs "MQTT Budgeting initialised. Default: 100, Max: 1024" at boot),
 * so that is not merely wasteful, it is a node that eventually gets throttled.
 * Observed on the first cloud-connected boot, 2026-08-28. */
static void report_str(esp_rmaker_device_t *dev, const char *name, const char *val,
                       char *last, size_t last_len)
{
    if (!s_cloud_up || dev == NULL) {
        return;
    }
    if (strncmp(last, val, last_len) == 0) {
        return;                                  /* unchanged: say nothing */
    }
    esp_rmaker_param_t *p = esp_rmaker_device_get_param_by_name(dev, name);
    if (p) {
        esp_rmaker_param_update_and_report(p, esp_rmaker_str(val));
        strncpy(last, val, last_len - 1);
        last[last_len - 1] = '\0';
    }
}

/* ----------------------------------------------------------------- alerting */

/*
 * One latch per alert, per DASHBOARD_AND_RAINMAKER.md §4.
 *
 * Two guards, both learned from alarms that get ignored: an alert cannot re-fire
 * until the value has come back past a margin (so a reading sitting exactly on
 * the threshold does not notify every cycle), and there is a hard floor between
 * repeats. An alert that cries wolf teaches somebody to mute the app, and a
 * muted app protects nothing.
 */
typedef struct {
    bool     latched;
    int64_t  last_fired_us;
    int64_t  last_log_us;     /* throttles the console line, not the alert */
    uint16_t streak;          /* consecutive cycles the condition has held */
} alert_t;

static alert_t s_al_twt_full, s_al_rwt_full, s_al_dos_low, s_al_bat_hot;
static alert_t s_al_fault, s_al_overcurrent, s_al_node_lost, s_al_idle, s_al_noprod;
/* TEMPORARY, see ALERT_RUN_HOLD_MS - goes when WIRING.md 5.3 is resolved. */
static alert_t s_al_longrun;
/* Utility-node pump-control flags (GF_CTL_F_*), one alert each. */
static alert_t s_al_bore_start, s_al_bore_phase, s_al_bore_dry, s_al_bore_latch;
static alert_t s_al_bore_maxrun, s_al_sump_hold, s_al_sump_dry, s_al_sump_cap;
static alert_t s_al_plant_on, s_al_plant_off;
static alert_t s_al_short_cycle, s_al_dos_start;
static alert_t s_al_twt_over, s_al_twt_dry, s_al_rwt_over, s_al_rwt_dry, s_al_ctl_hold, s_al_sumpc_hold;

/* SWITCH_PCT_BEGIN - lifted and compiled by docs/check_switches.py.
 *
 * Tank-node level switches, CMD_READ_LEVEL byte 7: high nibble = fitted,
 * low nibble = wet, bit 0 dead low .. bit 3 overflow (SW_*). Water fills from
 * the bottom, so a wet switch above a dry FITTED one is a wiring or sensor
 * fault, not a level. */
static bool switches_plausible(uint8_t sw)
{
    uint8_t fitted = sw >> 4, wet = sw & fitted;
    for (int i = 1; i < 4; i++) {
        if ((wet & (1 << i)) && (fitted & ((1 << i) - 1) & ~wet)) return false;
    }
    return true;
}

/* Step level from the switches, -1 if there is none: needs all four fitted. */
static int16_t tank_switch_pct(uint8_t sw)
{
    static const int16_t step[4] = { SW_PCT_DEAD_LOW, SW_PCT_LOW, SW_PCT_HIGH, SW_PCT_OVERFLOW };
    if ((sw >> 4) != 0x0F || !switches_plausible(sw)) return -1;
    int16_t pct = 0;
    for (int i = 0; i < 4; i++) {
        if (sw & (1 << i)) pct = step[i];
    }
    return pct;
}
/* SWITCH_PCT_END */

/* TWT_CTL_BEGIN - lifted and compiled by docs/check_twt_ctl.py.
 *
 * The hub's RO run permit (spec 2026-12-08-twt-hub-control-design). Relay 1 is
 * COM/NO on the Aster TWT FLOTY input with the float lifted, so energised
 * PERMITS production and anything that drops it stops the plant: that is the
 * fail-safe, and every hold below returns false. Day fills low -> high; quiet
 * hours start only at dead low and stop at low. A run follows the rule of the
 * hour it is in. */
typedef enum { TCTL_OFF, TCTL_FILLING, TCTL_IDLE, TCTL_QUIET,
               TCTL_HOLD_OFFLINE, TCTL_HOLD_SWITCHES, TCTL_HOLD_OVERFLOW,
               TCTL_MANUAL_RUN, TCTL_MANUAL_STOP } tctl_why_t;   /* last two: set by the caller */
typedef struct {
    bool    want_run;
    uint8_t stable;          /* debounced switch byte, bit by bit */
    uint8_t last;            /* previous raw byte */
    uint8_t n[8];            /* polls each bit has held its raw value */
    uint8_t offline_n;       /* consecutive polls the node has not answered */
} tctl_t;

/* hour -1 = clock not set: never quiet. start == end: no quiet hours. */
static bool tctl_quiet(int hour, uint8_t start, uint8_t end)
{
    if (hour < 0 || start == end) return false;
    return start < end ? (hour >= start && hour < end)
                       : (hour >= start || hour < end);
}

static bool twt_ctl_step(tctl_t *c, bool enabled, bool online, uint8_t sw,
                         int hour, uint8_t q_start, uint8_t q_end, tctl_why_t *why)
{
    if (!enabled) { c->want_run = false; *why = TCTL_OFF; return false; }
    if (online) {
        /* Per bit, so one flickering switch cannot freeze the others - a
         * whole-byte debounce let a loose dead-low hide the overflow switch. */
        c->offline_n = 0;
        for (int i = 0; i < 8; i++) {
            uint8_t m = (uint8_t)(1 << i);
            if ((sw & m) == (c->last & m)) { if (c->n[i] < 255) c->n[i]++; }
            else c->n[i] = 1;
            if (c->n[i] >= TWT_CTL_DEBOUNCE_POLLS) c->stable = (uint8_t)((c->stable & ~m) | (sw & m));
        }
        c->last = sw;
    } else if (c->offline_n < 255) {
        c->offline_n++;              /* one dropped frame must not chatter the relay */
    }
    uint8_t s = c->stable;
    if (c->offline_n >= TWT_CTL_DEBOUNCE_POLLS) { *why = TCTL_HOLD_OFFLINE; return false; }
    /* Overflow first and undebounced: stopping is the safe direction, and it must
     * win over "implausible" - a dead high switch reads exactly that at overflow. */
    if ((s & SW_OVERFLOW) || (online && (sw & (sw >> 4) & SW_OVERFLOW))) {
        c->want_run = false; *why = TCTL_HOLD_OVERFLOW; return false;
    }
    if ((s >> 4) != 0x0F || !switches_plausible(s)) { c->want_run = false; *why = TCTL_HOLD_SWITCHES; return false; }
    bool quiet = tctl_quiet(hour, q_start, q_end);
    if (c->want_run) {
        if (s & (quiet ? SW_LOW : SW_HIGH)) c->want_run = false;
    } else {
        if (!(s & (quiet ? SW_DEAD_LOW : SW_LOW))) c->want_run = true;
    }
    *why = c->want_run ? TCTL_FILLING : quiet ? TCTL_QUIET : TCTL_IDLE;
    return c->want_run;
}
/* Manual RUN needs the overflow switch to be readable: a silent node (same
 * poll tolerance as auto) cancels it like a wet, fitted overflow switch does. */
static bool man_run_cancel(uint8_t *miss, bool online, uint8_t sw)
{
    *miss = online ? 0 : (*miss < 255 ? *miss + 1 : 255);
    return *miss >= TWT_CTL_DEBOUNCE_POLLS || (online && (sw & (sw >> 4) & SW_OVERFLOW));
}
/* TWT_CTL_END */

static tctl_t s_tctl;
/* ms of the poll loop's last permit decision; 32-bit so the timer task reads it whole. */
static volatile uint32_t s_tctl_fed_ms;

/* Runs on the esp_timer task, independent of the poll loop. A crash or reset
 * drops the relay by itself; a HUNG poll loop would leave the permit latched
 * with nobody reading the overflow switch. This closes that gap. */
static void tctl_guard(void *arg)
{
    (void)arg;
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    if (s_tctl_fed_ms != 0 && now - s_tctl_fed_ms > TWT_CTL_STALL_MS) relay_set(0, false);
}

const char *tctl_word(uint8_t why, bool quiet)
{
    switch ((tctl_why_t)why) {
        case TCTL_OFF:           return "off";
        case TCTL_FILLING:       return quiet ? "filling to low" : "filling to high";
        case TCTL_IDLE:          return "idle";
        case TCTL_QUIET:         return "holding: quiet hours";
        case TCTL_HOLD_OFFLINE:  return "holding: node offline";
        case TCTL_HOLD_SWITCHES: return "holding: switches fault";
        case TCTL_HOLD_OVERFLOW: return "holding: OVERFLOW";
        case TCTL_MANUAL_RUN:    return "manual: run";
        case TCTL_MANUAL_STOP:   return "manual: stop";
    }
    return "?";
}

/* Where the water is, in words, for a tank read by switches alone (RWT until
 * its transducer). Shared by the alert text, the app and the console. */
static const char *tank_switch_word(const tank_state_t *t)
{
    if (t->sw & SW_OVERFLOW) return "overflowing";
    if (t->sw & SW_DEAD_LOW) return "above dead low";
    return "below dead low";
}

/* A tank for alert text: "62%", the switch word, or why there is neither.
 * Printing pct raw put "RWT -1%" in every plant-start notification. */
static const char *tank_txt(const tank_state_t *t, bool online, char *buf, size_t n)
{
    if (!online)                    return "offline";
    if (t->pct >= 0)                { snprintf(buf, n, "%d%%", t->pct); return buf; }
    if (t->sensor == SENSOR_NONE)   return tank_switch_word(t);
    return "no reading";
}

/* repeat_ms == 0 keeps the original behaviour: one notification per trip, ever.
 * A non-zero value re-notifies on that interval for as long as the condition
 * holds, and is for the small number of faults that stay true until a person
 * physically intervenes. Everything else passes 0 on purpose. */
/*
 * `confirm` is how many CONSECUTIVE cycles the condition must hold before it is
 * believed. 1 means "trust the first sample".
 *
 * Added 2026-09-02 after four "dosing chemical low" notifications in forty
 * minutes at 15%, 19%, 13% and 0%, from an unmounted sensor on a bench swinging
 * between a nearby object and the far wall. Hysteresis alone could not damp it:
 * the readings crossed BOTH the trip and the clear threshold, so each swing was
 * a genuine new trip, and the rearm floor only silences trips inside five
 * minutes. What was missing is the idea the over-current path already had - a
 * condition is not a fault until it has persisted.
 *
 * This costs nothing real. A dosing barrel drains over days; a minute of
 * confirmation is invisible against that, and no flapping sensor holds one side
 * of a threshold for thirty cycles running.
 */
static void alert_eval(alert_t *a, bool tripped, const char *msg,
                       uint32_t repeat_ms, uint16_t confirm)
{
    int64_t now = esp_timer_get_time();

    if (!tripped) {
        a->latched = false;
        a->streak = 0;
        return;
    }
    if (a->streak < 0xFFFF) {
        a->streak++;
    }
    if (a->streak < confirm) {
        return;                    /* real, perhaps, but not yet believable */
    }
    /* One notification per trip, unless this alert asked for reminders.
     * Re-notifying about a fault somebody already knows about is how people
     * learn to mute the app, and the dashboard and the app's own parameter both
     * still show the live state - so the default is silence after the first.
     *
     * ALERT_REARM_MS is NOT the repeat interval; it is the floor between
     * separate TRIPS. repeat_ms is the reminder interval within one trip. */
    if (a->latched) {
        if (repeat_ms == 0) {
            return;
        }
        if ((now - a->last_fired_us) < (int64_t)repeat_ms * 1000) {
            return;
        }
        /* Due for a reminder: fall through and fire again. The rearm floor below
         * is skipped deliberately - it guards against a flapping sensor raising
         * a NEW trip too soon, which is not what this is. */
        ESP_LOGW(TAG, "ALERT (still active): %s", msg);
        if (!s_cloud_up) {
            return;
        }
        a->last_fired_us = now;
        esp_rmaker_raise_alert(msg);
        return;
    }

    /* A floor between separate TRIPS, which is what ALERT_REARM_MS is actually
     * for. The latch alone cannot damp a flapping sensor: the condition going
     * false clears the latch, so the next trip notifies immediately. Observed
     * 2026-08-28 - an unmounted dosing sensor bouncing 0 -> 86 -> 0 raised the
     * same "chemical low" twice inside ninety seconds. Latch it here without
     * notifying, so the flap is remembered and silent. */
    if (a->last_fired_us != 0 &&
        (now - a->last_fired_us) < (int64_t)ALERT_REARM_MS * 1000) {
        a->latched = true;
        return;
    }

    /* Throttled, because an alert that cannot be delivered yet is retried every
     * cycle by design (see below) and was therefore printing every two seconds.
     * With Wi-Fi down that is forever, and it buries the sensor summaries that
     * are the whole reason the console exists during commissioning. The RETRY is
     * right; repeating the line is not. */
    if (a->last_log_us == 0 ||
        (now - a->last_log_us) >= (int64_t)ALERT_LOG_QUIET_MS * 1000) {
        a->last_log_us = now;
        ESP_LOGW(TAG, "ALERT: %s", msg);
    }

    /* Only latch if it could actually be delivered. Latching an alert raised
     * before MQTT is up means the cloud never hears about it and the latch
     * suppresses every retry - so a fault already present at boot, which is the
     * likeliest kind, would be logged to a serial port nobody is watching and
     * never pushed. Seen on the first cloud boot: the dosing-low alert fired at
     * 1.5 s, well before MQTT connected at 7.4 s. Leaving it unlatched costs one
     * repeated log line per cycle until the link comes up, which is the right
     * trade against a silently dropped alert. */
    if (!s_cloud_up) {
        return;
    }
    a->latched = true;
    a->last_fired_us = now;
    esp_rmaker_raise_alert(msg);
}

/* SHORT_CYCLE_BEGIN - lifted and compiled by docs/check_short_cycle.py.
 *
 * True while the last SHORT_CYCLE_STARTS starts all fall inside
 * SHORT_CYCLE_WINDOW_MS. A ring of start times: after the push, the slot at
 * head is the oldest of the last N, so one comparison answers it. */
static bool hpp_short_cycling(bool running, int64_t now_us)
{
    static int64_t starts_us[SHORT_CYCLE_STARTS];
    static uint8_t head;
    static bool    was_running;
    if (running && !was_running) {
        starts_us[head] = now_us;
        head = (head + 1) % SHORT_CYCLE_STARTS;
    }
    was_running = running;
    int64_t oldest = starts_us[head];
    return oldest != 0 && (now_us - oldest) <= (int64_t)SHORT_CYCLE_WINDOW_MS * 1000;
}
/* SHORT_CYCLE_END */

/* Overflow and dead low come straight from the switch, whatever the continuous
 * sensor says: the switches are its backstop. Implausible switches raise neither -
 * read_tank_node() logs them instead. */
static void tank_switch_alerts(const tank_state_t *t, bool online, const char *name,
                               alert_t *over, alert_t *dry)
{
    char msg[96];
    uint8_t fitted = (online && switches_plausible(t->sw)) ? (t->sw >> 4) : 0;
    snprintf(msg, sizeof(msg), "%s water tank OVERFLOWING: water at the overflow switch.", name);
    alert_eval(over, (fitted & SW_OVERFLOW) && (t->sw & SW_OVERFLOW), msg,
               ALERT_REPEAT_MS, ALERT_OVERFLOW_CONFIRM);
    snprintf(msg, sizeof(msg), "%s water tank nearly empty: below the dead-low switch.", name);
    alert_eval(dry, (fitted & SW_DEAD_LOW) && !(t->sw & SW_DEAD_LOW), msg, 0, ALERT_LEVEL_CONFIRM);
}

static void evaluate_alerts(const hub_state_t *s)
{
    char msg[128];

    if (s->twt.pct >= 0 && s->twt_online) {
        bool full = s->twt.pct > ALERT_TANK_FULL_PCT;
        if (s->twt.pct < ALERT_TANK_FULL_PCT - ALERT_HYST_PCT) full = false;
        snprintf(msg, sizeof(msg), "Treated water tank full (%d%%). RO plant entering standby.", s->twt.pct);
        alert_eval(&s_al_twt_full, full, msg, 0, ALERT_LEVEL_CONFIRM);
    }

    if (s->rwt.pct >= 0 && s->rwt_online) {
        bool full = s->rwt.pct > ALERT_TANK_FULL_PCT;
        if (s->rwt.pct < ALERT_TANK_FULL_PCT - ALERT_HYST_PCT) full = false;
        snprintf(msg, sizeof(msg), "Raw water tank full (%d%%). Check the float and the sump motor.", s->rwt.pct);
        alert_eval(&s_al_rwt_full, full, msg, 0, ALERT_LEVEL_CONFIRM);
    }

    tank_switch_alerts(&s->twt, s->twt_online, "Treated", &s_al_twt_over, &s_al_twt_dry);
    tank_switch_alerts(&s->rwt, s->rwt_online, "Raw", &s_al_rwt_over, &s_al_rwt_dry);

    /* Hub control holding the plant off for a safety reason - not quiet hours,
     * which is the plan working. Once per hold. */
    {
        bool hold = s->twt_ctl_why == TCTL_HOLD_OFFLINE || s->twt_ctl_why == TCTL_HOLD_SWITCHES ||
                    s->twt_ctl_why == TCTL_HOLD_OVERFLOW;
        snprintf(msg, sizeof(msg), "RO plant held off by the hub: %s.",
                 tctl_word(s->twt_ctl_why, s->twt_ctl_quiet));
        alert_eval(&s_al_ctl_hold, hold, msg, 0, ALERT_LEVEL_CONFIRM);
        hold = s->sump_ctl_why == TCTL_HOLD_OFFLINE || s->sump_ctl_why == TCTL_HOLD_SWITCHES ||
               s->sump_ctl_why == TCTL_HOLD_OVERFLOW;
        snprintf(msg, sizeof(msg), "Sump held off by the hub: %s.", tctl_word(s->sump_ctl_why, false));
        alert_eval(&s_al_sumpc_hold, hold, msg, 0, ALERT_LEVEL_CONFIRM);
    }

    if (s->dosing.pct >= 0) {
        bool low = s->dosing.pct < ALERT_DOSING_LOW_PCT;
        if (s->dosing.pct > ALERT_DOSING_LOW_PCT + ALERT_HYST_PCT) low = false;
        snprintf(msg, sizeof(msg), "Dosing chemical below the level sensor. Replenish the anti-scalant.");
        alert_eval(&s_al_dos_low, low, msg, 0, ALERT_LEVEL_CONFIRM);
    }

    if (!s->battery_room.fault && s->battery_online) {
        /* The fan starting is the thermostat working, not news. Tripping at
         * fan_on made every fan cycle a new trip: a room hovering on the band
         * cycled the fan every 4-8 min and notified each time, 2026-11-09.
         * Alert only when the room runs ALERT_BAT_HOT_MARGIN past fan_on - the
         * fan is not coping or not running - and clear once back under fan_on. */
        int16_t t  = s->battery_room.temp_deci_c;
        int16_t on = (int16_t)cal_fan_on_deci_c();
        bool hot = t >= on + ALERT_BAT_HOT_MARGIN_DECI_C ||
                   (s_al_bat_hot.streak > 0 && t > on);
        snprintf(msg, sizeof(msg), "Battery room %d.%d C. %s",
                 t / 10, abs(t % 10),
                 s->fan_on ? "Still heating with the exhaust fan ON: check the fan and the room."
                           : "Exhaust fan not running.");
        alert_eval(&s_al_bat_hot, hot, msg, 0, ALERT_LEVEL_CONFIRM);
    }

    /* The Aster multiplexes every fault condition onto the one AUX OP contact, so
     * on its own this can say something tripped but never which — WIRING.md §6.3.
     * LPS is tapped separately for exactly that reason: closed at the same time,
     * low feed pressure IS the cause and the alert can name it instead of sending
     * someone to read the panel. That is what the channel was spent on. */
    /* The one alert that reminds. A tripped Aster stops making water and stays
     * stopped until somebody walks over and resets it, so silence after the
     * first notification is silence about a plant that is down. Every other
     * alert here clears itself when the condition does; this one does not. */
    if (s->alarm_active && s->lps_active) {
        alert_eval(&s_al_fault, true,
                   "RO controller fault: LOW FEED PRESSURE. Check the feed pump, "
                   "the filters and the LPS setting.", ALERT_REPEAT_MS, 1);
    } else {
        alert_eval(&s_al_fault, s->alarm_active,
                   "RO controller fault, cause unknown. Check panel: dosing, "
                   "pump overload, interlocks.", ALERT_REPEAT_MS, 1);
    }

    if (s->overcurrent) {
        snprintf(msg, sizeof(msg), "Motor over-current. HPP %d.%d A, RWP %d.%d A. Check for a seized pump or lost phase.",
                 s->hpp.deci_amps < 0 ? 0 : s->hpp.deci_amps / 10,
                 s->hpp.deci_amps < 0 ? 0 : s->hpp.deci_amps % 10,
                 s->rwp.deci_amps < 0 ? 0 : s->rwp.deci_amps / 10,
                 s->rwp.deci_amps < 0 ? 0 : s->rwp.deci_amps % 10);
        alert_eval(&s_al_overcurrent, true, msg, 0, 1);
    } else {
        alert_eval(&s_al_overcurrent, false, NULL, 0, 1);
    }

    /* The plant is idle while the treated water tank still has room for water.
     * TWT FLOTY is a C/NC contact: CLOSED is the healthy "not full" state
     * (WIRING.md 6.1), so closed-and-not-producing means the plant should be
     * making water and is not. The tank being full opens the contact and this
     * goes quiet, which is why it does not fire every night in standby.
     *
     * Two guards, both earned:
     *   - IDLE_HOLD_MS, because the Aster flushes and backwashes and the HPP
     *     drops out legitimately for a few minutes at a time. Alerting on the
     *     instant it stops would notify on every normal cycle.
     *   - ac_floating, because a broken wire at the opto module reads exactly
     *     like a stopped pump, and that has already happened once on this
     *     build. Without this, one loose wire produces an hourly notification
     *     about a plant that is running perfectly.
     *
     * The message names MANUAL mode specifically because that is the observed
     * cause: maintenance leaves the Aster in manual and forgets to put it back,
     * and the plant then sits there making nothing until somebody notices the
     * taps running dry. The hub cannot see the AUTO/MANUAL switch - it is not
     * wired anywhere - so the alert names the likeliest reason rather than
     * asking for a general look at the panel. The nagging is the feature. */
    static int64_t hpp_last_seen_running_us = 0;
    int64_t now_us = esp_timer_get_time();
    /* Seed from boot, not from the first time the pump is seen running. A hub
     * that reboots while the plant is already down would otherwise stay silent
     * forever - and a reboot during a fault is exactly when it must not. */
    if (hpp_last_seen_running_us == 0 || s->hpp.running) {
        hpp_last_seen_running_us = now_us;
    }
    bool idle_long_enough =
        (now_us - hpp_last_seen_running_us) >= (int64_t)ALERT_IDLE_HOLD_MS * 1000;
    bool should_be_producing = !s->hpp.running && !s->hpp.ac_floating &&
                               s->twt_float_closed && idle_long_enough;
    alert_eval(&s_al_idle, should_be_producing,
               "RO idle 15 min, treated water tank has room. "
               "Is the Aster still in MANUAL?", ALERT_REPEAT_MS, 1);

    /* The pump is drawing power and the product tank is not moving: membranes
     * blocked, reject valve wide open, feed starved, or a closed outlet. This is
     * the fault that costs membranes if it runs for a day, so it repeats. */
    snprintf(msg, sizeof(msg), "RO producing nothing: HPP on %d min, TWT stuck at %d%%. "
             "Check membranes, reject valve and feed.", NOPROD_WINDOW_MIN, s->twt.pct);
    alert_eval(&s_al_noprod, s->no_production, msg, ALERT_REPEAT_MS, 3);

    /* Starved feed: the LPS stops the HPP, the Aster restarts it, forever. Each
     * start is a dry-ish start on the pump and a hit on the contactor, so it
     * repeats hourly like no-production. The N starts ARE the confirmation.
     * Floating cycles count as stopped: a wandering pin dipping under the
     * active threshold would otherwise invent starts. */
    snprintf(msg, sizeof(msg), "HPP short-cycling: %d starts in %d min. Low feed pressure? "
             "Check pre-filter, media filter, RWT.", SHORT_CYCLE_STARTS, SHORT_CYCLE_WINDOW_MS / 60000);
    alert_eval(&s_al_short_cycle,
               hpp_short_cycling(s->hpp.running && !s->hpp.ac_floating, now_us),
               msg, ALERT_REPEAT_MS, 1);

    /*
     * TEMPORARY backstop for the overflow of 2026-09-13 - remove with
     * ALERT_RUN_HOLD_MS when WIRING.md 5.3 is resolved.
     *
     * A stop shorter than ALERT_RUN_GAP_MS does not end the run. The Aster
     * flushes and backwashes and the HPP drops out for a few minutes doing it,
     * so a clock reset by every gap would never reach two hours - which is
     * precisely the run this needs to catch.
     *
     * confirm is 1 because the two-hour timer IS the confirmation. A flapping
     * CT cannot raise this; the only thing it can do is reset the clock, and
     * the gap tolerance above is what stops that too.
     */
    {
        static int64_t run_start_us = 0, off_since_us = 0;
        if (s->hpp.running) {
            off_since_us = 0;
            if (run_start_us == 0) {
                run_start_us = now_us;
            }
        } else {
            if (off_since_us == 0) {
                off_since_us = now_us;
            }
            if (now_us - off_since_us >= (int64_t)ALERT_RUN_GAP_MS * 1000) {
                run_start_us = 0;
            }
        }
        bool run_too_long = run_start_us != 0 &&
                            (now_us - run_start_us) >= (int64_t)ALERT_RUN_HOLD_MS * 1000;
        char twt_b[8];
        snprintf(msg, sizeof(msg),
                 "RO running %d h nonstop, TWT %s. Check the TWT switches and /cal Relay 1.",
                 (int)((now_us - (run_start_us ? run_start_us : now_us)) / 3600000000LL),
                 tank_txt(&s->twt, s->twt_online, twt_b, sizeof(twt_b)));
        alert_eval(&s_al_longrun, run_too_long, msg, ALERT_REPEAT_MS, 1);
    }

    /* Plant on / off. The RWP is the pump that runs the whole cycle - the HPP
     * drops out for flushes and backwashes - so its contactor is "plant on"
     * and "plant off", and the off message carries the run length so a
     * ninety-second run and a six-hour one read differently in the app.
     * seen_run stops a hub booting beside an idle plant from announcing a stop
     * that happened before it was watching. */
    {
        static bool seen_run = false;
        if (s->rwp_acct_on) seen_run = true;
        char rwt_b[8], twt_b[8];
        const char *rwt_t = tank_txt(&s->rwt, s->rwt_online, rwt_b, sizeof(rwt_b));
        const char *twt_t = tank_txt(&s->twt, s->twt_online, twt_b, sizeof(twt_b));
        snprintf(msg, sizeof(msg), "RO plant started. RWT %s, TWT %s.", rwt_t, twt_t);
        alert_eval(&s_al_plant_on, s->rwp_acct_on, msg, 0, 3);
        snprintf(msg, sizeof(msg), "RO plant stopped after %u h %02u min. TWT %s.",
                 (unsigned)(s->rwp_run_s / 3600), (unsigned)(s->rwp_run_s % 3600 / 60), twt_t);
        alert_eval(&s_al_plant_off, seen_run && !s->rwp_acct_on, msg, 0, 3);

        /* Every start with the drum below its sensor, once per start: judged
         * on the start edge, so a drum that goes low mid-run is left to the
         * dosing-low alert above instead of raising both. */
        static bool was_on = false, low_at_start = false;
        if (s->rwp_acct_on && !was_on) low_at_start = (s->dosing.sensor == SENSOR_BELOW);
        if (!s->rwp_acct_on) low_at_start = false;
        was_on = s->rwp_acct_on;
        alert_eval(&s_al_dos_start, low_at_start,
                   "RO started with dosing chemical LOW. Refill the anti-scalant now.", 0, 3);
    }

    /* Utility-node pump-control flags. The node does the detecting and the
     * stopping (firmware/gf_node/main/ctl.c); the hub only tells people.
     * Evaluated ONLY while the node is online: offline zeroes ctl.flags, and
     * evaluating that would read as "cleared" and re-notify on reconnect with
     * the flag still set. Skipping the calls holds each latch across the gap.
     * confirm 1 and no reminders: the node already debounced, and a dry rest
     * lasts 30 min - an hourly repeat would only nag. Texts are measured by
     * docs/check_alerts.py. */
    if (s->utility_online) {
        static uint16_t prev = 0;
        static bool phase_alert_only, hold_alert_only;
        const uint16_t f = s->ctl.flags, rose = f & ~prev;
        prev = f;
        if (rose & GF_CTL_F_SINGLE_PHASE) phase_alert_only = !s->ctl.bore_act;
        if (rose & GF_CTL_F_SUMP_HOLD)    hold_alert_only  = !s->ctl.sump_act;
        const int bore_da = s->borewell.deci_amps > 0 ? s->borewell.deci_amps : 0;
        const int sump_da = s->sump_motor.deci_amps > 0 ? s->sump_motor.deci_amps : 0;

        alert_eval(&s_al_bore_start, f & GF_CTL_F_START_FAILED,
                   "Borewell was started but draws no current. Check the starter and the supply.", 0, 1);

        char ph[32];            /* "L1 6.1 / L2 6.0 / L3 0.0 A", each phase clamped to 99.9 */
        int pd[3];
        for (int i = 0; i < 3; i++) {
            pd[i] = s->borewell.phase_da[i] < 0 ? 0 : s->borewell.phase_da[i] > 999 ? 999 : s->borewell.phase_da[i];
        }
        snprintf(ph, sizeof(ph), "L1 %d.%d / L2 %d.%d / L3 %d.%d A",
                 pd[0] / 10, pd[0] % 10, pd[1] / 10, pd[1] % 10, pd[2] / 10, pd[2] % 10);
        if (phase_alert_only) {
            snprintf(msg, sizeof(msg), "Borewell lost a phase (%s). Not stopped (alert only).", ph);
        } else {
            snprintf(msg, sizeof(msg), "Borewell lost a phase (%s). Stopped: press Start once supply is fixed.", ph);
        }
        alert_eval(&s_al_bore_phase, f & GF_CTL_F_SINGLE_PHASE, msg, 0, 1);

        snprintf(msg, sizeof(msg), "Borewell running dry (%d.%d A). Resting 30 min before retry.",
                 bore_da / 10, bore_da % 10);
        alert_eval(&s_al_bore_dry, f & GF_CTL_F_BORE_DRY, msg, 0, 1);
        alert_eval(&s_al_bore_latch, f & GF_CTL_F_BORE_DRY_LATCH,
                   "Borewell dry 3 times. Stopped until you press Start.", 0, 1);

        snprintf(msg, sizeof(msg), "Borewell has run %u min and the sump float has not risen.",
                 (unsigned)s->bore_run_min);
        alert_eval(&s_al_bore_maxrun, f & GF_CTL_F_MAX_RUN, msg, 0, 1);

        alert_eval(&s_al_sump_hold, f & GF_CTL_F_SUMP_HOLD,
                   hold_alert_only ? "Sump draining with the borewell down. Sump motor NOT stopped (alert only)."
                                   : "Sump draining with the borewell down. Sump motor held off.", 0, 1);

        snprintf(msg, sizeof(msg), "Sump motor running dry (%d.%d A).", sump_da / 10, sump_da % 10);
        alert_eval(&s_al_sump_dry, f & GF_CTL_F_SUMP_DRY, msg, 0, 1);
        alert_eval(&s_al_sump_cap, f & GF_CTL_F_CAP_SUSPECT,
                   "Sump motor Start winding draws nothing. Check the start capacitor.", 0, 1);
    }

    bool any_lost = !s->rwt_online || !s->twt_online || !s->battery_online ||
                    (s->sump_configured && !s->sump_online) ||
                    (s->utility_configured && !s->utility_online);
    snprintf(msg, sizeof(msg), "Node offline: %s%s%s%s%s. Check bus or LAN.",
             s->rwt_online ? "" : "0x02 RWT ",
             s->twt_online ? "" : "0x03 TWT ",
             s->battery_online ? "" : "0x04 Battery ",
             (s->sump_configured && !s->sump_online) ? "0x05 Sump " : "",
             (s->utility_configured && !s->utility_online) ? "0x06 Utility " : "");
    alert_eval(&s_al_node_lost, any_lost, msg, 0, 1);
}

/* ------------------------------------------------------------- event stamps */

/*
 * Wall clock, or 0 if we do not have one yet.
 *
 * Recording an event before SNTP has synchronised would stamp it in 1970, and a
 * plant that "last ran in 1970" is worse than one that has never run: the first
 * is a bug someone has to chase, the second is a fact. The threshold is simply a
 * date safely in the past - anything below it is the epoch default, not a time.
 */
static uint32_t now_epoch(void)
{
    time_t now = time(NULL);
    return (now > 1700000000) ? (uint32_t)now : 0;
}

static void stamp_text(char *out, size_t len, uint32_t epoch)
{
    if (epoch == 0) {
        snprintf(out, len, "--");
        return;
    }
    time_t t = (time_t)epoch;
    struct tm tm;
    localtime_r(&t, &tm);
    if (strftime(out, len, "%d %b %H:%M", &tm) == 0) {
        snprintf(out, len, "--");
    }
}

/* Record on the RISING edge only. `prev` is the caller's memory of last cycle. */
static void stamp_on_rise(bool now_true, int *prev, cal_event_t e, uint32_t *dst)
{
    if (now_true && *prev != 1) {
        uint32_t t = now_epoch();
        if (t != 0 && cal_event_set(e, t) == ESP_OK) {
            *dst = t;
        }
    }
    *prev = now_true ? 1 : 0;
}

/* Publishes only when the stamp actually changes - which is a few times a day,
 * not every cycle. `sent` is the caller's memory of what the cloud already has. */
static void report_stamp(esp_rmaker_device_t *dev, const char *name,
                         uint32_t epoch, uint32_t *sent)
{
    if (epoch == *sent) {
        return;
    }
    char text[24];
    stamp_text(text, sizeof(text), epoch);
    esp_rmaker_param_t *p = esp_rmaker_device_get_param_by_name(dev, name);
    if (p) {
        esp_rmaker_param_update_and_report(p, esp_rmaker_str(text));
        *sent = epoch;
    }
}

/* -------------------------------------------------------------- fan policy */

/*
 * The hub owns the thresholds so they can be changed from a phone instead of
 * with a programmer on a ladder. The node keeps a deliberately hotter backstop
 * for when this hub stops talking, so the two never fight: this is policy, that
 * is a floor under it.
 *
 * Re-assert periodically even when nothing changes. Silence is not the same as
 * "leave it as is" — after five quiet minutes the node stops believing us and
 * falls back to its own thresholds.
 */

static volatile int8_t s_relay_man[RELAY_MAN_SUMP];    /* RELAY_MAN_*, all AUTO at boot; last = sump */

/* Latched from /cal and held until changed or the hub reboots. Applied by the
 * poll task on its next cycle, which is the only thing that drives the relays. */
bool relay_manual_set(int n, int mode)
{
    if (n < 1 || n > RELAY_MAN_SUMP || mode < RELAY_MAN_AUTO || mode > RELAY_MAN_ON) return false;
    s_relay_man[n - 1] = (int8_t)mode;
    ESP_LOGW(TAG, "RELAY %d (%s) manual: %s", n, n == RELAY_MAN_SUMP ? "sump" : relay_name(n - 1),
             mode == RELAY_MAN_AUTO ? "AUTO" : mode == RELAY_MAN_ON ? "ON (energised)" : "OFF");
    return true;
}

int relay_manual_get(int n)
{
    return (n >= 1 && n <= RELAY_MAN_SUMP) ? s_relay_man[n - 1] : RELAY_MAN_AUTO;
}

static int64_t s_fan_mode_set_us = 0;

static const char *fan_mode_str(fan_mode_t m)
{
    return (m == FAN_MODE_ON) ? "On" : (m == FAN_MODE_OFF) ? "Off" : "Auto";
}

static void report_fan_mode(fan_mode_t m)
{
    esp_rmaker_param_t *p = esp_rmaker_device_get_param_by_name(s_dev_battery, PARAM_FAN_MODE);
    if (p) {
        esp_rmaker_param_update_and_report(p, esp_rmaker_str(fan_mode_str(m)));
    }
}

static void command_fan(hub_state_t *s)
{
    static int64_t last_cmd_us = 0;

    if (!s->battery_online || s->battery_room.fault) {
        return;   /* no trustworthy temperature; the node's own fail-safe covers this */
    }

    /* A manual mode is a temporary instruction, not a new policy: it expires back
     * to Auto so that a hub left in Force Off by somebody who has gone home does
     * not quietly become the ventilation strategy for a battery room. */
    if (s->fan_mode != FAN_MODE_AUTO &&
        (esp_timer_get_time() - s_fan_mode_set_us) > (int64_t)FAN_FORCE_MS * 1000) {
        ESP_LOGI(TAG, "fan override expired — back to Auto");
        s->fan_mode = FAN_MODE_AUTO;
        report_fan_mode(s->fan_mode);
    }

    bool want = s->fan_on;
    if (s->fan_mode == FAN_MODE_ON) {
        want = true;                       /* always allowed: ventilating is the safe direction */
    } else if (s->fan_mode == FAN_MODE_OFF &&
               s->battery_room.temp_deci_c < FAN_FORCE_OFF_CEILING_DECI) {
        want = false;
    } else {
        /* Auto, or Force Off overridden because the room is too hot for it to be
         * a convenience any more. See FAN_FORCE_OFF_CEILING_DECI. */
        if (s->fan_mode == FAN_MODE_OFF) {
            ESP_LOGW(TAG, "Force Off ignored at %d.%d C — reverting to Auto",
                     s->battery_room.temp_deci_c / 10, abs(s->battery_room.temp_deci_c % 10));
            s->fan_mode = FAN_MODE_AUTO;
            report_fan_mode(s->fan_mode);
        }
        if (!s->fan_on && s->battery_room.temp_deci_c >= (int16_t)cal_fan_on_deci_c())  want = true;
        if (s->fan_on  && s->battery_room.temp_deci_c <= (int16_t)cal_fan_off_deci_c()) want = false;
    }

    bool changed = (want != s->fan_on);
    int64_t now = esp_timer_get_time();
    if (!changed && (now - last_cmd_us) < (int64_t)FAN_REFRESH_MS * 1000) {
        return;
    }

    uint8_t req = want ? 1 : 0, ack[RS485_MAX_PAYLOAD];
    int len = rs485_poll(NODE_ADDR_BATTERY, CMD_SET_FAN_RELAY, &req, 1, ack);
    last_cmd_us = now;

    if (len != 1) {
        ESP_LOGW(TAG, "fan command not acknowledged — node keeps its own backstop");
        return;
    }
    if (changed) {
        ESP_LOGI(TAG, "fan: %d.%d C -> %s (on %u.%u / off %u.%u)",
                 s->battery_room.temp_deci_c / 10, abs(s->battery_room.temp_deci_c % 10),
                 ack[0] ? "ON" : "OFF",
                 cal_fan_on_deci_c() / 10, cal_fan_on_deci_c() % 10,
                 cal_fan_off_deci_c() / 10, cal_fan_off_deci_c() % 10);
    }
    s->fan_on = (ack[0] != 0);
}

/* ------------------------------------------------------------ console summary */

static const char *status_word(sensor_status_t s)
{
    switch (s) {
        case SENSOR_OK:       return "OK";
        case SENSOR_BLIND:    return "BLIND";
        case SENSOR_NO_ECHO:  return "NO_ECHO";
        case SENSOR_HW_FAULT: return "HW_FAULT";
        case SENSOR_NONE:     return "SWITCHES";
        default:              return "?";
    }
}

/* One water-quality pair as "2494 ppm 28.4 C", or "--" when it is not usable.
 * TDS_INVALID is 0xFFFF, and printing it with %u reads as "65535 ppm" - a
 * sentinel wearing the clothes of a measurement, which is how it came to be
 * believed on 2026-09-04. */
static void wq_word(char *out, size_t n, const wq_state_t *wq)
{
    if (!wq->fitted || wq->ppm == TDS_INVALID) {
        snprintf(out, n, "--");
        return;
    }
    snprintf(out, n, "%u ppm %d.%d C", wq->ppm,
             wq->temp_deci_c / 10, abs(wq->temp_deci_c % 10));
}

/* One tank as "2304 mm q100 OK -> 0%", or why there is no level. The distance
 * comes first on purpose: it is the measurement, and the percentage is an
 * interpretation of it through a calibration that may well be wrong. */
static void fmt_tank(char *out, size_t n, const tank_state_t *t, bool online, bool has_q)
{
    if (!online) {
        snprintf(out, n, "%-28s", "OFFLINE - not answering");
        return;
    }
    char pct[8];
    if (t->pct < 0) {
        snprintf(pct, sizeof(pct), "--");
    } else {
        snprintf(pct, sizeof(pct), "%d%%", t->pct);
    }
    if (has_q) {
        snprintf(out, n, "%5u mm q%-3u %-8s -> %-4s",
                 t->distance_mm, t->quality, status_word(t->sensor), pct);
    } else {
        snprintf(out, n, "%5u mm      %-8s -> %-4s",
                 t->distance_mm, status_word(t->sensor), pct);
    }
    if (t->sw >> 4) {                    /* fitted / wet, e.g. "sw F/7" = up to high */
        size_t len = strlen(out);
        snprintf(out + len, n - len, " sw %X/%X", t->sw >> 4, t->sw & 0x0F);
    }
}

static void log_summary(const hub_state_t *s)
{
    char rwt[48], twt[48], dos[48];
    fmt_tank(rwt, sizeof(rwt), &s->rwt, s->rwt_online, true);
    fmt_tank(twt, sizeof(twt), &s->twt, s->twt_online, true);
    fmt_tank(dos, sizeof(dos), &s->dosing, true, false);

    ESP_LOGI(TAG, "tanks   RWT %s | TWT %s | DOS %s", rwt, twt, dos);

    ESP_LOGI(TAG, "climate RO %d.%d C %d.%d %%RH%s | BAT %d.%d C %d.%d %%RH fan %s%s",
             s->ro_room.temp_deci_c / 10, abs(s->ro_room.temp_deci_c % 10),
             s->ro_room.hum_deci_pct / 10, s->ro_room.hum_deci_pct % 10,
             s->ro_room.fault ? " SHT30 FAULT" : "",
             s->battery_room.temp_deci_c / 10, abs(s->battery_room.temp_deci_c % 10),
             s->battery_room.hum_deci_pct / 10, s->battery_room.hum_deci_pct % 10,
             s->fan_on ? "ON " : "OFF",
             !s->battery_online ? " NODE 0x04 OFFLINE" : (s->battery_room.fault ? " SHT30 FAULT" : ""));

    /* Millivolts, not just the booleans they resolve to. On these two channels a
     * floating pin and an idle opto both read "off", and only the spread tells
     * them apart - which is the whole reason ac_probe() measures rather than
     * samples. Same for the clamps: the pedestal proves the breakout exists. */
    /* The mV window is the 240 V OPTO pin (GPIO 34/35), not the clamp: idle reads
     * ~3134 because the module's 47k pull-up sits at the rail. Read as "opto
     * idle", not "CT saturated" - that misread cost a bench hour 2026-09-06. */
    char hpp_ct[12], rwp_ct[12];
    if (s->hpp.deci_amps < 0) snprintf(hpp_ct, sizeof hpp_ct, "CT --");
    else snprintf(hpp_ct, sizeof hpp_ct, "CT %d.%d A", s->hpp.deci_amps / 10, s->hpp.deci_amps % 10);
    if (s->rwp.deci_amps < 0) snprintf(rwp_ct, sizeof rwp_ct, "CT --");
    else snprintf(rwp_ct, sizeof rwp_ct, "CT %d.%d A", s->rwp.deci_amps / 10, s->rwp.deci_amps % 10);
    ESP_LOGI(TAG, "motors  HPP %s ac %4lu-%4lu mV %s | RWP %s ac %4lu-%4lu mV %s%s",
             s->hpp.running ? "RUN " : "idle",
             (unsigned long)s->hpp.mv_lo, (unsigned long)s->hpp.mv_hi, hpp_ct,
             s->rwp.running ? "RUN " : "idle",
             (unsigned long)s->rwp.mv_lo, (unsigned long)s->rwp.mv_hi, rwp_ct,
             s->overcurrent ? "  OVER CURRENT" : "");

    /* Printed only when a probe is actually fitted - every node reads "not
     * fitted" until the hardware goes in, and a permanent "TDS --" line is noise
     * in a log somebody has to read at 3 am. */
    if (s->rwt_wq.fitted || s->twt_wq.fitted) {
        /* TDS_INVALID is a sentinel, not a reading. Printed as a number it reads
         * as "65535 ppm", which is how a sentinel ends up being believed. */
        char rej[8];
        if (s->rejection_pct < 0) {
            snprintf(rej, sizeof(rej), "--");
        } else {
            snprintf(rej, sizeof(rej), "%d%%", s->rejection_pct);
        }
        char rwtq[28], twtq[28];
        wq_word(rwtq, sizeof(rwtq), &s->rwt_wq);
        wq_word(twtq, sizeof(twtq), &s->twt_wq);
        ESP_LOGI(TAG, "quality RWT %s | TWT %s | rejection %s", rwtq, twtq, rej);
    }

    ESP_LOGI(TAG, "aster   TWT_FLOT %s | RL1 %s | RL2 %s | LPS %s | ALARM %s   rs485 err %lu",
             s->twt_float_closed ? "CLOSED" : "open  ",
             s->rl1_active ? "ACTIVE" : "idle  ",
             s->rl2_active ? "ACTIVE" : "idle  ",
             s->lps_active ? "LOW   " : "normal",
             s->alarm_active ? "FAULT" : "clear",
             (unsigned long)s->rs485_errors);
}

/* ------------------------------------------------------------- node reading */

/*
 * Log a node's state only when it CHANGES. The bench sketch printed a line per
 * node per cycle, which was right for a thing you sit and watch; this runs for
 * months and a per-cycle line is noise that hides everything else. But logging
 * nothing was worse: a node that stops answering produced total silence, and the
 * only symptom was a parameter that quietly stopped being reported. That is how
 * "why am I not getting RWT readings" became a question with no answer in the log
 * (2026-08-28).
 */
/*
 * Ask a node what firmware it is running, once, when it comes online.
 *
 * Nothing in this system could answer "is that node running what I think it is".
 * That gap cost three wrong hypotheses: nodes 0x02 and 0x03 answered CMD_READ_LEVEL
 * perfectly while ignoring CMD_READ_WQ 57 times out of 57, and the explanation was
 * simply a deployed build older than that command - which ro_node.ino's
 * `default: break;` turns into silence rather than an error. One PING says so.
 *
 * Not fatal, and deliberately not gating anything: a version mismatch is a thing
 * to tell somebody about, not a reason to refuse a node that is working.
 */
static void log_node_firmware(uint8_t addr)
{
    uint8_t p[RS485_MAX_PAYLOAD];
    int len = rs485_poll(addr, CMD_PING, NULL, 0, p);

    if (len != LEN_PING_REPLY) {
        ESP_LOGW(TAG, "node 0x%02X answers but will not say what firmware it runs "
                      "(CMD_PING %s) - assume it is older than this hub",
                 addr, len < 0 ? "timeout" : "bad payload length");
        return;
    }

    uint16_t fw = ((uint16_t)p[1] << 8) | p[2];
    if (fw == NODE_FW_EXPECTED) {
        ESP_LOGI(TAG, "node 0x%02X firmware %u.%02u, status 0x%02X",
                 addr, fw >> 8, fw & 0xFF, p[0]);
    } else {
        ESP_LOGW(TAG, "node 0x%02X firmware %u.%02u but this hub expects %u.%02u - "
                      "commands added since its build get no reply at all, not an "
                      "error. Reflash the node.",
                 addr, fw >> 8, fw & 0xFF,
                 NODE_FW_EXPECTED >> 8, NODE_FW_EXPECTED & 0xFF);
    }
}

static void read_tank_node(uint8_t addr, tank_state_t *t, bool *online, cal_tank_t which)
{
    bool was_online = *online;
    uint8_t p[RS485_MAX_PAYLOAD];
    int len = rs485_poll(addr, CMD_READ_LEVEL, NULL, 0, p);

    if (len != LEN_LEVEL_REPLY) {
        if (was_online) {
            ESP_LOGW(TAG, "node 0x%02X stopped answering (%s) - check the bus, the "
                          "terminators and its power", addr,
                     len < 0 ? "timeout" : "bad payload length");
        }
        *online = false;
        return;
    }
    if (!was_online) {
        ESP_LOGI(TAG, "node 0x%02X answering again", addr);
        log_node_firmware(addr);
    }
    *online = true;

    t->distance_mm = ((uint16_t)p[0] << 8) | p[1];
    t->raw_mm      = ((uint16_t)p[2] << 8) | p[3];
    /* p[4] is the node's level byte, always 255: percentage is the hub's job so
     * the geometry can be re-calibrated over Wi-Fi (RS485_PROTOCOL.md §4.2). */
    t->quality     = p[5];
    t->sensor      = (sensor_status_t)p[6];
    t->last_ok_us  = esp_timer_get_time();

    uint8_t was_sw = t->sw;
    t->sw = p[7];                        /* 0 from a node older than 1.03: nothing fitted */
    if (!switches_plausible(t->sw) && switches_plausible(was_sw)) {
        ESP_LOGW(TAG, "node 0x%02X level switches impossible: fitted 0x%X wet 0x%X - a wet "
                      "switch above a dry one. Check the wiring, the black mode wire and "
                      "water on the outside of the pipe", addr, t->sw >> 4, t->sw & 0x0F);
    }

    const cal_tank_cfg_t *c = cal_tank(which);
    uint8_t pct = levelPercent(t->distance_mm, c->full_mm, c->empty_mm);

    /* Agreement gate. levelPercent() only sees a distance, so it cannot know the
     * node had to disagree with itself four times out of five to produce it. A
     * reading nobody can reproduce is not a level, whatever it converts to. */
    if (pct != 255 && t->quality < MIN_LEVEL_QUALITY) {
        pct = 255;
    }

    /* The switches stand in only when nothing continuous gave a level: TWT
     * before its transducer is plumbed, or that transducer failing. A failing
     * transducer keeps its fault status so the dashboard still says so. */
    t->sw_level = false;
    if (pct == 255) {
        int16_t sp = tank_switch_pct(t->sw);
        if (sp >= 0) {
            pct = (uint8_t)sp;
            t->sw_level = true;
            if (t->sensor == SENSOR_NONE) t->sensor = SENSOR_OK;
        }
    }
    /* Switches only, but none fitted or they contradict each other: a fault. */
    if (t->sensor == SENSOR_NONE && (!(t->sw >> 4) || !switches_plausible(t->sw))) {
        t->sensor = SENSOR_HW_FAULT;
    }

    int16_t was = t->pct;
    t->pct = (pct == 255) ? -1 : (int16_t)pct;

    /* A node that answers but cannot yield a level is the confusing case: the
     * bus is healthy, the parameter simply never appears. Say why, once, on the
     * transition - and say which of the three reasons it was. The old message
     * blamed calibration for everything, which sent a whole evening looking at
     * calibration on 2026-09-03 when the reading was inside the blind zone. */
    if (t->pct < 0 && was >= 0 && t->distance_mm == 0 && (t->sw >> 4)) {
        ESP_LOGW(TAG, "node 0x%02X has no level: no transducer reading and %s",
                 addr, t->sensor == SENSOR_NONE ? "only two switches - see the switch state"
                                                : "the switches disagree");
    } else if (t->pct < 0 && was >= 0) {
        if (t->quality < MIN_LEVEL_QUALITY) {
            ESP_LOGW(TAG, "node 0x%02X level rejected: %u mm agreed by only q%u, "
                          "minimum is q%u. A sensor with nothing solid in front of "
                          "it looks like this, and so do two nodes on one address",
                     addr, t->distance_mm, t->quality, MIN_LEVEL_QUALITY);
        } else if (t->distance_mm < BLIND_ZONE_MM) {
            ESP_LOGW(TAG, "node 0x%02X level rejected: %u mm is inside the %u mm "
                          "blind zone - fouling, splash, or aimed at something close",
                     addr, t->distance_mm, BLIND_ZONE_MM);
        } else {
            ESP_LOGW(TAG, "node 0x%02X answers but gives no level: %u mm is outside "
                          "its calibration (full %u / empty %u), sensor status %d",
                     addr, t->distance_mm, c->full_mm, c->empty_mm, (int)t->sensor);
        }
    } else if (t->pct >= 0 && was < 0) {
        ESP_LOGI(TAG, "node 0x%02X level readable again: %u mm -> %d%%",
                 addr, t->distance_mm, t->pct);
    }
}

/*
 * TDS and water temperature, polled only from a node that has the pair fitted.
 *
 * Cheap to ask and cheap to ignore: a node with nothing fitted answers with its
 * status byte set and we mark it unfitted, so this costs one extra frame per
 * cycle per tank and never invents a reading. Note that a poll failure here does
 * NOT mark the node offline - the level is what decides that, and a working tank
 * level with a dead TDS probe is a node that is very much alive.
 */
static void read_water_quality(uint8_t addr, wq_state_t *wq, cal_tank_t which)
{
    uint8_t p[RS485_MAX_PAYLOAD];
    int len = rs485_poll(addr, CMD_READ_WQ, NULL, 0, p);

    if (len != LEN_WQ_REPLY) {
        wq->fitted = false;
        wq->ppm = TDS_INVALID;
        return;
    }

    uint8_t status = p[4];
    if (status != 0) {
        /* The node sets both flags together on purpose: TDS without a water
         * temperature is uncompensated and drifts ~2 %/degC, so it declines to
         * report either. See sampleWaterQuality() in ro_node.ino. */
        if (wq->fitted) {
            ESP_LOGW(TAG, "node 0x%02X water quality went unreadable (status 0x%02X) "
                          "- check the DS18B20 pullup and the probe lead", addr, status);
        }
        wq->fitted = false;
        wq->ppm = TDS_INVALID;
        return;
    }

    bool was = wq->fitted;
    wq->tds_mv      = ((uint16_t)p[0] << 8) | p[1];
    wq->temp_deci_c = (int16_t)(((uint16_t)p[2] << 8) | p[3]);

    /* The node is supposed to refuse TDS and temperature together, because TDS
     * without a temperature is uncompensated and drifts ~2 %/degC. On 2026-09-04
     * it sent status 0 with 0.0 C anyway, and 2494 ppm plus a 21% salt rejection
     * reached the cloud on the strength of it. Enforce here what the node
     * intends: an implausible temperature makes the whole pair unusable, not
     * just the temperature. */
    if (wq->temp_deci_c < WATER_TEMP_MIN_DECI_C ||
        wq->temp_deci_c > WATER_TEMP_MAX_DECI_C) {
        if (was) {
            ESP_LOGW(TAG, "node 0x%02X water quality unusable: %d.%d C is outside "
                          "%d-%d C, so its %u mV cannot be compensated - check the "
                          "DS18B20 and its pullup",
                     addr, wq->temp_deci_c / 10, abs(wq->temp_deci_c % 10),
                     WATER_TEMP_MIN_DECI_C / 10, WATER_TEMP_MAX_DECI_C / 10,
                     wq->tds_mv);
        }
        wq->fitted = false;
        wq->ppm = TDS_INVALID;
        return;
    }

    wq->fitted      = true;
    wq->last_ok_us  = esp_timer_get_time();

    const cal_tank_cfg_t *c = cal_tank(which);
    wq->ppm = tdsPPM(wq->tds_mv, wq->temp_deci_c, c->tds_k_x100);

    if (!was) {
        ESP_LOGI(TAG, "node 0x%02X water quality online: %u mV at %d.%d C -> %u ppm",
                 addr, wq->tds_mv, wq->temp_deci_c / 10, abs(wq->temp_deci_c % 10),
                 wq->ppm);
    }
}

/*
 * Ambient light from the OPT3004 on the RWT node. The node ships the raw result
 * register - E[15:12] R[11:0], lux = 0.01 * 2^E * R - and the arithmetic is done
 * here, like TDS. A bad or absent reply marks the sensor unfitted, never the
 * node offline: the level decides that.
 */
static void read_light_node(hub_state_t *s)
{
    uint8_t p[RS485_MAX_PAYLOAD];
    int len = rs485_poll(NODE_ADDR_RWT, CMD_READ_LIGHT, NULL, 0, p);

    if (len != LEN_LIGHT_REPLY || p[2] != 0) {
        if (s->roof_light.fitted) {
            ESP_LOGW(TAG, "node 0x%02X ambient light went unreadable - check the OPT3004 on A4/A5",
                     NODE_ADDR_RWT);
        }
        s->roof_light.fitted = false;
        return;
    }
    uint16_t raw = ((uint16_t)p[0] << 8) | p[1];
    bool was = s->roof_light.fitted;
    s->roof_light.lux        = ((uint32_t)(raw & 0x0FFF) << (raw >> 12)) / 100;
    s->roof_light.fitted     = true;
    s->roof_light.last_ok_us = esp_timer_get_time();
    if (!was) {
        ESP_LOGI(TAG, "node 0x%02X ambient light online: %lu lux", NODE_ADDR_RWT,
                 (unsigned long)s->roof_light.lux);
    }
}

/* Dark trips below the threshold and clears at double it, so a cloud passing
 * at dusk does not toggle the building's lights. No reading holds the last
 * decision: an unreadable sensor is not evidence of daylight. */
static void dark_update(hub_state_t *s)
{
    if (!s->roof_light.fitted) {
        return;
    }
    uint32_t thr = cal_dark_lux();
    if (!s->dark_outside && s->roof_light.lux < thr) {
        s->dark_outside = true;
    } else if (s->dark_outside && s->roof_light.lux >= thr * 2) {
        s->dark_outside = false;
    }
}

static void read_climate_node(hub_state_t *s)
{
    uint8_t p[RS485_MAX_PAYLOAD];
    int len = rs485_poll(NODE_ADDR_BATTERY, CMD_READ_CLIMATE, NULL, 0, p);

    if (len != LEN_CLIMATE_REPLY) {
        s->battery_online = false;
        return;
    }
    const bool was_online = s->battery_online;
    s->battery_online = true;
    if (!was_online) {
        log_node_firmware(NODE_ADDR_BATTERY);
    }
    s->battery_room.temp_deci_c  = (int16_t)(((uint16_t)p[0] << 8) | p[1]);
    s->battery_room.hum_deci_pct = ((uint16_t)p[2] << 8) | p[3];
    s->fan_on                    = (p[4] != 0);
    s->battery_room.fault        = (p[5] != 0);
    if (!s->battery_room.fault) {
        s->battery_room.last_ok_us = esp_timer_get_time();
    }
}

/*
 * Ground floor. The gf task keeps its own snapshot; this copies it into the
 * cycle's state and applies calibration, so everything downstream (telemetry,
 * history, events, cloud, alerts) sees ordinary hub_state_t fields.
 */
static void gf_apply(hub_state_t *s)
{
    gf_sump_t gs; gf_util_t gu;
    gf_snapshot(&gs, &gu);

    /* ---- sump 0x05 ---- */
    s->sump_configured = cal_gf_ip(CAL_GF_SUMP)[0] != '\0';
    /* Freshness, not just l->online: that flag only falls after three failed
     * polls, and gf_poll_one() deliberately does not poll at all while the
     * hub's own station has no IP - so it never counts the misses and the node
     * stayed ONLINE for the whole Wi-Fi outage, with age_s climbing into the
     * thousands. Skipping a poll must not mean keeping a reading: a stale
     * percentage on the page and stale run minutes in the ledger are worse
     * than an absent one, because they get acted on. Same test link_word()
     * already applies to the RS485 nodes, and it lives here rather than in the
     * poll so a poll task stalled for any other reason is covered too.
     * NODE_OFFLINE_MS is 30 s against a 5 s poll, so a healthy node is never
     * aged out and three real misses still trip first. */
    s->sump_online     = s->sump_configured && gs.link.online &&
                         (esp_timer_get_time() - gs.link.last_ok_us) < (int64_t)NODE_OFFLINE_MS * 1000;
    s->sump_last_us    = gs.link.last_ok_us;
    strncpy(s->sump_fw, gs.link.fw, sizeof(s->sump_fw) - 1);
    if (s->sump_configured && gs.link.valid) {
        const cal_tank_cfg_t *c = cal_tank(CAL_TANK_SUMP);
        s->sump_pressure = gs.pressure;
        uint16_t dist = gs.pressure ? gfLoopDistanceMM(gs.loop_ua, c->press_range_mm) : gs.distance_mm;
        s->sump.distance_mm = dist;
        s->sump.raw_mm      = dist;
        s->sump.quality     = gs.pressure ? 100 : gs.quality;
        s->sump.sensor      = gs.sensor;
        s->sump.last_ok_us  = gs.link.last_ok_us;
        uint8_t pct = (dist == 0) ? 255 : levelPercent(dist, c->full_mm, c->empty_mm);
        if (pct != 255 && !gs.pressure && gs.quality < MIN_LEVEL_QUALITY) pct = 255;
        /* quality alone is not enough: a loop fault is not a quality problem
         * at all (gs.quality is not even meaningful in pressure mode - see
         * the "gs.pressure ? 100" line above), and trusting quality alone
         * made a node that ever latched a stale-but-confident reading
         * invisible to this gate (task 10 fix round 1 - fixed at the source
         * in sensors_sump.c, but the node's own verdict is the more direct
         * signal and a future regression there should not silently produce
         * a percentage just because quality happens to still read
         * acceptable). */
        if (pct != 255 && (gs.sensor == SENSOR_NO_ECHO || gs.sensor == SENSOR_HW_FAULT)) pct = 255;
        s->sump.pct = (pct == 255) ? -1 : (int16_t)pct;
    } else {
        s->sump.pct = -1;
        s->sump.distance_mm = 0;
    }

    /* ---- utility 0x06 ---- */
    s->utility_configured = cal_gf_ip(CAL_GF_UTIL)[0] != '\0';
    /* Freshness too - see the sump above. This one also gates run_account():
     * gf_seen is utility_configured && utility_online, so without the age test
     * a borewell that was running when the router rebooted booked run minutes
     * for the entire outage. */
    s->utility_online     = s->utility_configured && gu.link.online &&
                            (esp_timer_get_time() - gu.link.last_ok_us) < (int64_t)NODE_OFFLINE_MS * 1000;
    s->utility_last_us    = gu.link.last_ok_us;
    strncpy(s->utility_fw, gu.link.fw, sizeof(s->utility_fw) - 1);

    gf_motor_state_t *bm = &s->borewell, *sm = &s->sump_motor;
    if (s->utility_configured && gu.link.valid) {
        const cal_ct_cfg_t *bc = cal_ct(CAL_CT_BORE), *sc = cal_ct(CAL_CT_SUMP);
        bm->deci_amps = sm->deci_amps = -1;
        for (int i = 0; i < 3; i++) {
            bm->phase_da[i] = gfPhaseDeciAmps(gu.bore_mv[i], bc->amps_per_volt_x100, bc->turns);
            sm->phase_da[i] = gfPhaseDeciAmps(gu.sump_mv[i], sc->amps_per_volt_x100, sc->turns);
            if (bm->phase_da[i] > bm->deci_amps) bm->deci_amps = bm->phase_da[i];
            if (sm->phase_da[i] > sm->deci_amps) sm->deci_amps = sm->phase_da[i];
        }
        bm->imbalance_pct = gfImbalancePct(bm->phase_da);
        /* The sump motor is single-phase, 3-wire (Common / Start / Run, panel
         * B / R / Y, B tied to neutral - WIRING.md 11.3). Those three currents
         * are never equal, so an imbalance figure would always look alarming
         * and mean nothing. deci_amps = highest channel = Common = motor total. */
        sm->imbalance_pct = 0;
        /* Borewell has no contact of its own: running = drawing current. The
         * sump motor has the Astero PUMP ON contact, which cannot be fooled by
         * a floating channel, so the clamps there are for amps only.
         *
         * Hysteresis, not a single threshold: a real clamp on a real motor
         * dithers by a count or two around run_deci_amps, and report_bool()
         * has no deadband of its own, so a bare >= toggled PARAM_BORE_ON every
         * 2 s cycle and would have re-run the MQTT budget exhaustion this
         * session's first commit fixed for the tank levels. bm->running on
         * entry is last cycle's value (bm points into hub_state_t), so
         * holding it in the band between the two thresholds is free. */
        if (!s->utility_online) {
            bm->running = false;
        } else if (bm->deci_amps >= (int16_t)bc->run_deci_amps) {
            bm->running = true;
        } else {
            int16_t off_thresh = (int16_t)bc->run_deci_amps - RUN_HYST_DECI;
            if (off_thresh < 0) off_thresh = 0;
            if (bm->deci_amps < off_thresh) bm->running = false;
            /* else: in the band - hold whatever bm->running already was */
        }
        sm->running = s->utility_online && gu.sump_on;

        s->utility_room.fault        = !gu.sht_ok;
        s->utility_room.temp_deci_c  = gu.temp_deci_c;
        s->utility_room.hum_deci_pct = gu.hum_deci_pct;
        s->utility_room.last_ok_us   = gu.link.last_ok_us;
        s->rwt_floty = gu.rwt_floty;
        s->ctl.float_low = gu.float_low;
        s->ctl.ctrl_node = gu.ctrl_node; s->ctl.bore_act = gu.bore_act; s->ctl.sump_act = gu.sump_act;
        s->ctl.flags = gu.flags;
        memcpy(s->ctl.relays, gu.relays, sizeof(s->ctl.relays));
        strncpy(s->ctl.last_cmd, gu.last_cmd, sizeof(s->ctl.last_cmd) - 1);
        s->ctl.last_cmd[sizeof(s->ctl.last_cmd) - 1] = '\0';
    } else {
        bm->running = sm->running = false;
        bm->deci_amps = sm->deci_amps = -1;
        for (int i = 0; i < 3; i++) bm->phase_da[i] = sm->phase_da[i] = -1;
        bm->imbalance_pct = sm->imbalance_pct = 0;
        s->utility_room.fault = true;
        s->rwt_floty = -1;
    }
    /* offline (or never heard): no stale control state */
    if (!s->utility_online) {
        memset(&s->ctl, 0, sizeof(s->ctl));
        s->ctl.float_low = -1;
    }
}

/* ------------------------------------------------------------- the poll task */

static void poll_task(void *arg)
{
    {
        static esp_timer_handle_t guard;
        const esp_timer_create_args_t ga = { .callback = tctl_guard, .name = "tctl_guard" };
        ESP_ERROR_CHECK(esp_timer_create(&ga, &guard));
        ESP_ERROR_CHECK(esp_timer_start_periodic(guard, 5000000));
    }
    /* Deadbands, remembered per parameter so report_*() can skip no-op updates. */
    int   last_rwt = INT32_MIN, last_twt = INT32_MIN, last_dos = INT32_MIN;
    int   last_hpp_on = -1, last_rwp_on = -1, last_fan = -1, last_alarm = -1, last_oc = -1, last_noprod = -1;
    int   last_twt_float = -1, last_rl1 = -1, last_rl2 = -1;
    int   last_rwt_tds = -1, last_twt_tds = -1, last_rejection = -1;
    /* -1 rather than 0: "not seen yet" must differ from "seen, and it was off",
     * or the first cycle records a rising edge that never happened. */
    int   prev_hpp_run = -1, prev_rwp_run = -1, prev_fan_run = -1, prev_twt_full = -1;
    uint32_t sent_hpp_t = 0, sent_rwp_t = 0, sent_twt_t = 0, sent_fan_t = 0;
    int   last_lps = -1;
    char  last_status[64] = "";
    float last_ro_t = -9999, last_ro_h = -9999, last_bat_t = -9999, last_bat_h = -9999;
    float last_hpp_a = -9999, last_rwp_a = -9999;
    float last_rwt_wt = -9999, last_twt_wt = -9999;
    int   last_sump = INT32_MIN, last_bore_on = -1, last_smot_on = -1, last_rwt_float = -1;
    float last_bore_a = -9999, last_smot_a = -9999, last_util_t = -9999, last_util_h = -9999;
    int   last_lux = INT32_MIN, last_dark = -1;

    /* Survives a power cut: without this the first thing a returning hub reports
     * is that the plant has never run. */
    hub_state_lock();
    s_state.hpp_last_on   = cal_event_get(CAL_EVT_HPP_ON);
    s_state.rwp_last_on   = cal_event_get(CAL_EVT_RWP_ON);
    s_state.twt_last_full = cal_event_get(CAL_EVT_TWT_FULL);
    s_state.fan_last_on   = cal_event_get(CAL_EVT_FAN_ON);
    hub_state_unlock();

    uint8_t dos_flip = 0;          /* cycles the dosing sensor has disagreed */

    run_acct_t hpp_acct = { .which = CAL_CT_HPP }, rwp_acct = { .which = CAL_CT_RWP };
    run_acct_t bore_acct = { .which = CAL_CT_BORE }, smot_acct = { .which = CAL_CT_SUMP };
    uint32_t acct_midnight = local_midnight();
    int64_t  day_saved_us = 0;
    int64_t  hist_last_us = 0;
    bool     today_restored = false;

    int  ct_turn = 0;              /* round-robin: one clamp per cycle */
    int  wq_turn = WQ_POLL_CYCLES; /* poll water quality on the first cycle, then every Nth */
    int  light_turn = LIGHT_POLL_CYCLES;
    int  oc_streak = 0;

    while (true) {
        int64_t cycle_start = esp_timer_get_time();
        gpio_set_level(GPIO_LED_STATUS, 1);

        hub_state_t local;
        hub_state_lock();
        local = s_state;
        hub_state_unlock();

        /* --- RS485 nodes, by address, not in cable order --- */
        read_tank_node(NODE_ADDR_RWT, &local.rwt, &local.rwt_online, CAL_TANK_RWT);
        read_tank_node(NODE_ADDR_TWT, &local.twt, &local.twt_online, CAL_TANK_TWT);
        read_climate_node(&local);
        gf_apply(&local);

        /* Water quality is two extra frames per tank, and the node only refreshes
         * it every 10 s anyway - so asking every 2 s cycle would spend bus time to
         * re-read the same number. Once every WQ_POLL_CYCLES keeps the chain quiet
         * for the levels, which are what people actually watch. */
        if (++wq_turn >= WQ_POLL_CYCLES) {
            wq_turn = 0;
            /* An offline node has no water quality either. Without this the last
             * good reading sits in the app looking current, which is the failure
             * the tank levels already refuse. */
            /* The probe leads only reach the water near the top of the tank
             * (WIRING.md 9.5), so a reading taken with the level below
             * tds_min_pct is a reading of air, or of half-wet electrodes - which
             * is worse, because it is a plausible low number. Poll only when the
             * probe is under water; otherwise HOLD the last good pair and let the
             * page show its age. An offline node holds too: the water has not
             * changed because the bus dropped. */
            /* A switch-read tank: the probe hangs below the dead-low switch, so dead
             * low wet means it is under water. Otherwise the calibrated level. */
            #define WQ_SUBMERGED(t, c) (((t).sw_level || (t).sensor == SENSOR_NONE)                 ? ((t).sw & ((t).sw >> 4) & SW_DEAD_LOW) != 0                 : ((t).pct >= 0 && (t).pct >= (int16_t)cal_tank(c)->tds_min_pct))
            if (local.rwt_online && WQ_SUBMERGED(local.rwt, CAL_TANK_RWT)) {
                read_water_quality(NODE_ADDR_RWT, &local.rwt_wq, CAL_TANK_RWT);
                local.rwt_wq.live = local.rwt_wq.fitted;
            } else {
                local.rwt_wq.live = false;
            }
            if (local.twt_online && WQ_SUBMERGED(local.twt, CAL_TANK_TWT)) {
                read_water_quality(NODE_ADDR_TWT, &local.twt_wq, CAL_TANK_TWT);
                local.twt_wq.live = local.twt_wq.fitted;
            } else {
                local.twt_wq.live = false;
            }
            #undef WQ_SUBMERGED
            /* Feed and permeate of the same plant. The ratio is the membrane's
             * health; either number alone mostly tracks the source water. */
            local.rejection_pct = rejectionPercent(local.rwt_wq.ppm, local.twt_wq.ppm);
        }
        if (++light_turn >= LIGHT_POLL_CYCLES) {
            light_turn = 0;
            if (local.rwt_online) {
                read_light_node(&local);
            } else {
                local.roof_light.fitted = false;
            }
            dark_update(&local);
        }
        {
            /* Hub RO run permit on Relay 1 (COM/NO, WIRING.md 7.3), unless /cal has
             * latched it. Manual RUN skips the level rules and quiet hours but not
             * the overflow switch: that cancels it back to AUTO. */
            int hour = -1;
            time_t now = (time_t)now_epoch();
            if (now) { struct tm tm; localtime_r(&now, &tm); hour = tm.tm_hour; }
            tctl_why_t why;
            bool on = twt_ctl_step(&s_tctl, cal_twtc_enabled(), local.twt_online, local.twt.sw,
                                   hour, cal_twtc_quiet_start(), cal_twtc_quiet_end(), &why);
            static uint8_t man_miss;
            if (man_run_cancel(&man_miss, local.twt_online, local.twt.sw) &&
                s_relay_man[0] == RELAY_MAN_ON) {
                s_relay_man[0] = RELAY_MAN_AUTO;
                ESP_LOGW(TAG, "RELAY 1 manual RUN cancelled: %s",
                         man_miss ? "TWT node offline" : "TWT overflow switch wet");
            }
            if (s_relay_man[0] != RELAY_MAN_AUTO) {
                on = s_relay_man[0] == RELAY_MAN_ON;
                why = on ? TCTL_MANUAL_RUN : TCTL_MANUAL_STOP;
            }
            relay_set(0, on);
            for (int i = 1; i < RELAY_HUB_COUNT; i++) relay_set(i, s_relay_man[i] == RELAY_MAN_ON);
            local.twt_ctl_why = (uint8_t)why;
            local.twt_ctl_quiet = tctl_quiet(hour, cal_twtc_quiet_start(), cal_twtc_quiet_end());
            s_tctl_fed_ms = (uint32_t)(esp_timer_get_time() / 1000) | 1;   /* never 0 = "not yet" */

            /* Sump permit on the RWT node's relay (WIRING.md 9.8): same state machine,
             * no quiet hours. The node drops it after 30 s without this command. Only
             * sent when it can matter, so a 1.03 node that ignores 0x07 costs nothing. */
            static tctl_t s_sctl;
            static uint8_t sump_miss;
            volatile int8_t *sm = &s_relay_man[RELAY_MAN_SUMP - 1];
            bool son = twt_ctl_step(&s_sctl, cal_sumpc_enabled(), local.rwt_online, local.rwt.sw,
                                    hour, 0, 0, &why);
            if (man_run_cancel(&sump_miss, local.rwt_online, local.rwt.sw) && *sm == RELAY_MAN_ON) {
                *sm = RELAY_MAN_AUTO;
                ESP_LOGW(TAG, "SUMP manual RUN cancelled: %s",
                         sump_miss ? "RWT node offline" : "RWT overflow switch wet");
            }
            if (*sm != RELAY_MAN_AUTO) {
                son = *sm == RELAY_MAN_ON;
                why = son ? TCTL_MANUAL_RUN : TCTL_MANUAL_STOP;
            }
            if (cal_sumpc_enabled() || *sm != RELAY_MAN_AUTO || local.sump_on) {
                uint8_t req = son ? 1 : 0, ack[RS485_MAX_PAYLOAD];
                int len = rs485_poll(NODE_ADDR_RWT, CMD_SET_FAN_RELAY, &req, 1, ack);
                bool was = local.sump_on;
                local.sump_on = (len == 1 && ack[0]);
                if (was != local.sump_on) ESP_LOGI(TAG, "SUMP relay %s", local.sump_on ? "ON" : "OFF");
            }
            local.sump_ctl_why = (uint8_t)why;
        }
        command_fan(&local);

        /* --- hub-local sensing, with the bus now idle for the rest of the cycle --- */
        int16_t t = 0;
        uint16_t h = 0;
        if (sht30_read(&t, &h)) {
            local.ro_room.temp_deci_c = t;
            local.ro_room.hum_deci_pct = h;
            local.ro_room.fault = false;
            local.ro_room.last_ok_us = esp_timer_get_time();
        } else {
            local.ro_room.fault = true;
        }

        /* Point sensor, not a level: 100 above it, 0 below, so the tank
         * graphic, the app's Dosing Level and the low alert work unchanged and
         * the sensor word says which it is. A flip has to hold DOS_FLIP_CYCLES
         * running - a refill splashing past the sensor is not two refills.
         * The first read is taken as-is, so a hub booting beside a low drum
         * already knows when the plant starts. */
        {
            bool wet = dosing_wet();
            bool now_wet = (local.dosing.pct == 100);
            if (local.dosing.pct < 0 || wet == now_wet) {
                dos_flip = 0;
                if (local.dosing.pct < 0) now_wet = wet;
            } else if (++dos_flip >= DOS_FLIP_CYCLES) {
                dos_flip = 0;
                now_wet = wet;
            }
            local.dosing.pct = now_wet ? 100 : 0;
            local.dosing.sensor = now_wet ? SENSOR_OK : SENSOR_BELOW;
            local.dosing.raw_mm = local.dosing.distance_mm = 0;
            local.dosing.last_ok_us = esp_timer_get_time();
        }

        local.twt_float_closed = opto_twt_float_closed();
        local.rl1_active = opto_rl1_active();
        local.rl2_active = opto_rl2_active();
        local.alarm_active = alarm_active();
        local.lps_active = opto_lps_active();

        ac_probe(GPIO_IN_HPP_AC, &local.hpp.running, &local.hpp.ac_floating,
                 &local.hpp.mv_lo, &local.hpp.mv_hi);
        if (local.hpp.ac_floating) {
            ESP_LOGW(TAG, "HPP AC channel floating (%lu-%lu mV) — check VCC and OUT at the module",
                     (unsigned long)local.hpp.mv_lo, (unsigned long)local.hpp.mv_hi);
        }
        ac_probe(GPIO_IN_RWP_AC, &local.rwp.running, &local.rwp.ac_floating,
                 &local.rwp.mv_lo, &local.rwp.mv_hi);
        if (local.rwp.ac_floating) {
            ESP_LOGW(TAG, "RWP AC channel floating (%lu-%lu mV) — check VCC and OUT at the module",
                     (unsigned long)local.rwp.mv_lo, (unsigned long)local.rwp.mv_hi);
        }

        /* One clamp per cycle: each RMS read blocks ~200 ms, and every channel
         * still refreshes inside 4 s — far faster than any thermal failure
         * develops. Start and stop are caught by the contactor optos, which are
         * instant, so nothing is lost by sampling current slowly (spec §7.3). */
        if (ct_turn == 0) {
            local.hpp.deci_amps = ct_read_deci_amps(GPIO_IN_HPP_CT, CAL_CT_HPP, &local.hpp.ct_mid_mv);
        } else {
            local.rwp.deci_amps = ct_read_deci_amps(GPIO_IN_RWP_CT, CAL_CT_RWP, &local.rwp.ct_mid_mv);
        }
        ct_turn ^= 1;

        /* Over-current has to persist. A single bad RMS read — a contactor
         * closing mid-window, a loose 3.5 mm plug — is not a fault, and a
         * notification for one is how people learn to ignore them. */
        /* Gated on the motor actually RUNNING, which is the check that was
         * missing. Observed 2026-09-02: "Motor over-current. HPP 0.0 A, RWP
         * 24.7 A" on a bench hub with no CT breakout fitted and neither pump
         * energised. GPIO 39 is a floating input-only pin; ct_read_deci_amps()
         * rejects it by testing the bias pedestal, but a floating pin WANDERS,
         * and when it drifted through the 1250-2050 mV window the RMS of its own
         * pickup came out as 24.7 A and held for the three cycles OC_CONFIRM
         * asks for.
         *
         * The pedestal test is a good check and stays. This is the one that
         * cannot be fooled: current only flows when the contactor is closed, and
         * that comes from the AC opto, not from the ADC. */
        bool oc_now =
            (local.hpp.running && local.hpp.deci_amps > 0 &&
             local.hpp.deci_amps > (int16_t)cal_ct(CAL_CT_HPP)->oc_deci_amps) ||
            (local.rwp.running && local.rwp.deci_amps > 0 &&
             local.rwp.deci_amps > (int16_t)cal_ct(CAL_CT_RWP)->oc_deci_amps);
        oc_streak = oc_now ? (oc_streak + 1) : 0;
        local.overcurrent = (oc_streak >= OC_CONFIRM_CYCLES);

        local.rs485_errors = rs485_error_count();
        local.last_cycle_ms = (uint32_t)((esp_timer_get_time() - cycle_start) / 1000);

        /* --- run hours, and the day boundary --- */
        {
            uint32_t mid = local_midnight();
            /* Once the clock is real, pick today's minutes back up from the
             * ledger so a reboot at 15:00 does not report a morning of nothing. */
            if (mid != 0 && !today_restored) {
                today_restored = true;
                acct_midnight = mid;
                const cal_day_t *d; uint16_t n = cal_days(&d);
                if (n > 0 && d[n - 1].midnight == mid) {
                    hpp_acct.run_ms  = (uint32_t)d[n - 1].hpp_min  * 60000;
                    rwp_acct.run_ms  = (uint32_t)d[n - 1].rwp_min  * 60000;
                    bore_acct.run_ms = (uint32_t)d[n - 1].bore_min * 60000;
                    smot_acct.run_ms = (uint32_t)d[n - 1].smot_min * 60000;
                }
            }
            if (mid != 0 && mid != acct_midnight) {
                /* close yesterday */
                day_ledger_save(acct_midnight, &hpp_acct, &rwp_acct, &bore_acct, &smot_acct);
                acct_midnight = mid;
                hpp_acct.run_ms = rwp_acct.run_ms = bore_acct.run_ms = smot_acct.run_ms = 0;
                local.hpp_starts_today = local.rwp_starts_today = 0;
                local.bore_starts_today = local.smot_starts_today = 0;
            }
            int64_t now_us = esp_timer_get_time();
            bool hpp_was = hpp_acct.was_running, rwp_was = rwp_acct.was_running;
            bool bore_was = bore_acct.was_running, smot_was = smot_acct.was_running;
            /* An opto with a broken wire reads "not running" and means nothing;
             * do not book that as idle time either way - hold the last state. */
            run_account(&hpp_acct, true, local.hpp.ac_floating ? hpp_acct.was_running : local.hpp.running,
                        local.hpp.deci_amps, now_us,
                        &local.hpp_run_today_s, &local.hpp_starts_today, &local.hpp_run_total_s);
            run_account(&rwp_acct, true, local.rwp.ac_floating ? rwp_acct.was_running : local.rwp.running,
                        local.rwp.deci_amps, now_us,
                        &local.rwp_run_today_s, &local.rwp_starts_today, &local.rwp_run_total_s);
            local.rwp_acct_on = rwp_acct.was_running;
            local.rwp_run_s   = rwp_acct.run_since_start_ms / 1000;
            /* Node 0x06 answering IS "these two are observable". An unfitted
             * node counts as unobservable too - it has no motors to report
             * idle, and a hub that has never had one must not accrue idle days
             * that read as a motor sitting still. */
            bool gf_seen = local.utility_configured && local.utility_online;
            run_account(&bore_acct, gf_seen, local.borewell.running,
                        local.borewell.deci_amps, now_us,
                        &local.bore_run_today_s, &local.bore_starts_today, &local.bore_run_total_s);
            run_account(&smot_acct, gf_seen, local.sump_motor.running,
                        local.sump_motor.deci_amps, now_us,
                        &local.smot_run_today_s, &local.smot_starts_today, &local.smot_run_total_s);

            bool stopped = (hpp_was && !hpp_acct.was_running) || (rwp_was && !rwp_acct.was_running) ||
                           (bore_was && !bore_acct.was_running) || (smot_was && !smot_acct.was_running);
            bool running = hpp_acct.was_running || rwp_acct.was_running ||
                           bore_acct.was_running || smot_acct.was_running;
            if (mid != 0 && (stopped || (running && now_us - day_saved_us >= (int64_t)DAY_SAVE_S * 1000000))) {
                day_saved_us = now_us;
                day_ledger_save(mid, &hpp_acct, &rwp_acct, &bore_acct, &smot_acct);
            }
        }

        local.no_production = no_production_now(&local);

        /* The node detects dry running (ctl.c); the hub only mirrors it, so the
         * dashboard keys and EVT_BORE_DRY_* keep working. Offline = false. */
        local.bore_dry = local.utility_online && (local.ctl.flags & GF_CTL_F_BORE_DRY);
        local.bore_dry_why = local.bore_dry ? BORE_DRY_BY_AMPS : 0;
        local.bore_run_min = bore_acct.was_running ? (uint16_t)(bore_acct.run_since_start_ms / 60000) : 0;

        hub_state_lock();
        diff_events(&s_state, &local);
        s_state = local;
        if (esp_timer_get_time() - hist_last_us >= (int64_t)HIST_PERIOD_S * 1000000) {
            hist_last_us = esp_timer_get_time();
            history_push(&s_state, now_epoch());
        }
        hub_state_unlock();

        /* --- cloud --- */
        /* 3 %, not 1: the ultrasonic jitters a few mm, and at a 1 % deadband a
         * level sitting on a boundary published 41/43/41/43 every 2 s cycle,
         * twice each (value + time series). RainMaker refills the MQTT budget
         * at one message per 5 s, so that alone drained it - "Out of MQTT
         * Budget. Dropping publish message." within hours, 2026-09-07. */
        if (local.rwt.pct >= 0) report_int(s_dev_tanks, PARAM_RWT_PCT, local.rwt.pct, &last_rwt, 3);
        /* RWT on two switches has no percentage; this is the app's only view of it. */
        if (local.rwt_online && local.rwt.sensor == SENSOR_NONE) {
            static char last_rwt_state[16];
            report_str(s_dev_tanks, PARAM_RWT_STATE, tank_switch_word(&local.rwt),
                       last_rwt_state, sizeof(last_rwt_state));
        }
        if (local.twt.pct >= 0) report_int(s_dev_tanks, PARAM_TWT_PCT, local.twt.pct, &last_twt, 3);
        if (local.dosing.pct >= 0) report_int(s_dev_tanks, PARAM_DOS_PCT, local.dosing.pct, &last_dos, 3);
        if (local.sump_online && local.sump.pct >= 0) report_int(s_dev_tanks, PARAM_SUMP_PCT, local.sump.pct, &last_sump, 3);
        if (local.utility_online && local.rwt_floty >= 0) report_bool(s_dev_tanks, PARAM_RWT_FLOAT, local.rwt_floty == 1, &last_rwt_float);
        if (local.utility_online) {
            report_bool(s_dev_ground, PARAM_BORE_ON, local.borewell.running, &last_bore_on);
            report_bool(s_dev_ground, PARAM_SMOT_ON, local.sump_motor.running, &last_smot_on);
            if (local.borewell.deci_amps >= 0)
                report_float(s_dev_ground, PARAM_BORE_AMPS, local.borewell.deci_amps / 10.0f, &last_bore_a, 0.3f);
            if (local.sump_motor.deci_amps >= 0)
                report_float(s_dev_ground, PARAM_SMOT_AMPS, local.sump_motor.deci_amps / 10.0f, &last_smot_a, 0.3f);
            if (!local.utility_room.fault) {
                report_float(s_dev_ground, PARAM_UTIL_TEMP, local.utility_room.temp_deci_c / 10.0f, &last_util_t, 0.3f);
                report_float(s_dev_ground, PARAM_UTIL_HUM,  local.utility_room.hum_deci_pct / 10.0f, &last_util_h, 1.0f);
            }
            /* What the NODE holds, not what the app last wrote: a refused or
             * not-yet-pushed config shows as the setting still in force. */
            report_bool(s_dev_ground, PARAM_BORE_ACT, local.ctl.bore_act, &s_last_ctl[0]);
            report_bool(s_dev_ground, PARAM_SUMP_ACT, local.ctl.sump_act, &s_last_ctl[1]);
        }

        report_bool(s_dev_ro_room, PARAM_HPP_ON, local.hpp.running, &last_hpp_on);
        report_bool(s_dev_ro_room, PARAM_RWP_ON, local.rwp.running, &last_rwp_on);
        if (local.hpp.deci_amps >= 0) {
            report_float(s_dev_ro_room, PARAM_HPP_AMPS, local.hpp.deci_amps / 10.0f, &last_hpp_a, 0.3f);
        }
        if (local.rwp.deci_amps >= 0) {
            report_float(s_dev_ro_room, PARAM_RWP_AMPS, local.rwp.deci_amps / 10.0f, &last_rwp_a, 0.3f);
        }
        report_bool(s_dev_ro_room, PARAM_OVERCURRENT, local.overcurrent, &last_oc);
        report_bool(s_dev_ro_room, PARAM_NO_PRODUCTION, local.no_production, &last_noprod);

        if (!local.ro_room.fault) {
            report_float(s_dev_ro_room, PARAM_RO_TEMP, local.ro_room.temp_deci_c / 10.0f, &last_ro_t, 0.3f);
            report_float(s_dev_ro_room, PARAM_RO_HUM, local.ro_room.hum_deci_pct / 10.0f, &last_ro_h, 1.0f);
        }
        if (local.battery_online && !local.battery_room.fault) {
            report_float(s_dev_battery, PARAM_BAT_TEMP, local.battery_room.temp_deci_c / 10.0f, &last_bat_t, 0.3f);
            report_float(s_dev_battery, PARAM_BAT_HUM, local.battery_room.hum_deci_pct / 10.0f, &last_bat_h, 1.0f);
        }
        report_bool(s_dev_battery, PARAM_FAN_ON, local.fan_on, &last_fan);
        report_bool(s_dev_ro_room, PARAM_ALARM, local.alarm_active, &last_alarm);
        report_bool(s_dev_ro_room, PARAM_LPS, local.lps_active, &last_lps);
        report_bool(s_dev_tanks, PARAM_TWT_FLOAT, local.twt_float_closed, &last_twt_float);

        /* Only when there is something to say. An unfitted or faulty probe
         * reports nothing rather than 0 ppm - same rule as the tank levels and
         * the CT currents: a missing sensor must not look like clean water. */
        if (local.rwt_wq.fitted && local.rwt_wq.ppm != TDS_INVALID) {
            report_int(s_dev_tanks, PARAM_RWT_TDS, local.rwt_wq.ppm, &last_rwt_tds, 5);
            report_float(s_dev_tanks, PARAM_RWT_WTEMP, local.rwt_wq.temp_deci_c / 10.0f,
                         &last_rwt_wt, 0.3f);
        }
        if (local.twt_wq.fitted && local.twt_wq.ppm != TDS_INVALID) {
            report_int(s_dev_tanks, PARAM_TWT_TDS, local.twt_wq.ppm, &last_twt_tds, 5);
            report_float(s_dev_tanks, PARAM_TWT_WTEMP, local.twt_wq.temp_deci_c / 10.0f,
                         &last_twt_wt, 0.3f);
        }
        if (local.rejection_pct >= 0) {
            report_int(s_dev_tanks, PARAM_REJECTION, local.rejection_pct, &last_rejection, 1);
        }
        /* Lux spans five decades, so the deadband is a tenth of the reading:
         * 5 lux matters at dusk and is noise at noon. */
        if (local.roof_light.fitted) {
            report_int(s_dev_outdoor, PARAM_LUX, (int)local.roof_light.lux, &last_lux,
                       (int)(local.roof_light.lux / 10) + 5);
            report_bool(s_dev_outdoor, PARAM_DARK, local.dark_outside, &last_dark);
        }
        /* --- when things last happened ---
         *
         * Rising edges only, and only once the clock is real. TWT "full" is taken
         * from the LEVEL, not from the Aster float: TWT FLOTY is a C/NC contact
         * whose OPEN state means full, and an unwired input reads open (WIRING.md
         * 0.3.2) - so trusting the float would stamp "tank full" at every boot of
         * every hub that has not been wired to the panel yet. */
        stamp_on_rise(local.hpp.running, &prev_hpp_run, CAL_EVT_HPP_ON, &local.hpp_last_on);
        stamp_on_rise(local.rwp.running, &prev_rwp_run, CAL_EVT_RWP_ON, &local.rwp_last_on);
        stamp_on_rise(local.fan_on,      &prev_fan_run, CAL_EVT_FAN_ON, &local.fan_last_on);
        stamp_on_rise(local.twt.pct >= ALERT_TANK_FULL_PCT, &prev_twt_full,
                      CAL_EVT_TWT_FULL, &local.twt_last_full);

        report_stamp(s_dev_ro_room, PARAM_HPP_LAST_ON,   local.hpp_last_on,   &sent_hpp_t);
        report_stamp(s_dev_ro_room, PARAM_RWP_LAST_ON,   local.rwp_last_on,   &sent_rwp_t);
        report_stamp(s_dev_ro_room, PARAM_TWT_LAST_FULL, local.twt_last_full, &sent_twt_t);
        report_stamp(s_dev_battery, PARAM_FAN_LAST_ON,   local.fan_last_on,   &sent_fan_t);

        report_bool(s_dev_ro_room, PARAM_RL1, local.rl1_active, &last_rl1);
        report_bool(s_dev_ro_room, PARAM_RL2, local.rl2_active, &last_rl2);

        /* A one-line summary is what the app shows without opening anything. */
        char status[64];
        if (local.alarm_active) {
            snprintf(status, sizeof(status), local.lps_active ? "Fault - low pressure"
                                                              : "Controller fault");
        } else if (local.overcurrent) {
            snprintf(status, sizeof(status), "Over-current");
        } else if (!local.rwt_online || !local.twt_online || !local.battery_online) {
            /* NAME them. "Node offline" was ambiguous when this device was called
             * "RO Plant" and is actively wrong now it is called "RO Room": read
             * on that card it says the hub is down, which is the one thing it
             * cannot mean - the hub is what published the message. Say which
             * remote nodes are missing, which is also the actionable part. */
            snprintf(status, sizeof(status), "Waiting for%s%s%s",
                     local.rwt_online ? "" : " RWT",
                     local.twt_online ? "" : " TWT",
                     local.battery_online ? "" : " Battery");
        } else {
            /* "0%" and "no reading" are different facts and must not print the
             * same. pct < 0 means levelPercent() refused to compute one - no
             * echo, an uncalibrated tank, or a distance outside the calibration -
             * and rendering that as 0% claims the tank is empty. Same rule as the
             * amps field reporting null rather than 0.0 when no clamp is fitted. */
            char twt[12];
            if (local.twt.pct < 0) {
                snprintf(twt, sizeof(twt), "--");
            } else {
                /* The deadbanded value, not the raw one, or the string flickers
                 * on every 1 % of jitter the tank report itself suppresses. */
                snprintf(twt, sizeof(twt), "%d%%", last_twt);
            }
            snprintf(status, sizeof(status), "%s - TWT %s",
                     local.hpp.running ? "Producing" : "Idle", twt);
        }
        report_str(s_dev_ro_room, PARAM_STATUS, status, last_status, sizeof(last_status));

        /* Re-read every cycle rather than latching it at boot: DHCP can move the
         * hub on a lease renewal or a router reboot, and a stale address in the
         * app is worse than none. report_str() only sends on change. */
        {
            static char last_sump[32];
            report_str(s_dev_ro_room, PARAM_SUMP_CONTROL, tctl_word(local.sump_ctl_why, false),
                       last_sump, sizeof(last_sump));
            static char last_ctl[32];
            report_str(s_dev_ro_room, PARAM_RO_CONTROL,
                       tctl_word(local.twt_ctl_why, local.twt_ctl_quiet), last_ctl, sizeof(last_ctl));
            static char last_ip[16];
            char ip_s[16] = "-";
            esp_netif_ip_info_t ip;
            esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
            if (sta && esp_netif_get_ip_info(sta, &ip) == ESP_OK && ip.ip.addr != 0) {
                snprintf(ip_s, sizeof(ip_s), IPSTR, IP2STR(&ip.ip));
            }
            report_str(s_dev_ro_room, PARAM_HUB_IP, ip_s, last_ip, sizeof(last_ip));
        }

        evaluate_alerts(&local);
        cloud_watchdog();

        /* Periodic console summary. Deliberately AFTER the state is committed and
         * the cloud updated, so a slow console never delays either. */
        static int64_t last_summary_us = 0;
        int64_t now_us = esp_timer_get_time();
        if (last_summary_us == 0 ||
            now_us - last_summary_us >= (int64_t)LOG_SUMMARY_MS * 1000) {
            last_summary_us = now_us;
            log_summary(&local);

            /* Attribution, printed only when the aggregate actually moved. On a
             * healthy bus this is silent; when something is failing it names the
             * node and the command and gives the ratio, which is what "err 300"
             * could never do. A count that rises at a perfectly regular rate is
             * a scheduling collision, not a cable - but you cannot see that in
             * one number, which is why this line exists. */
            static uint32_t last_err_total = 0;
            uint32_t err_total = rs485_error_count();
            if (err_total != last_err_total) {
                last_err_total = err_total;
                char report[160];
                if (rs485_error_report(report, sizeof(report)) > 0) {
                    ESP_LOGW(TAG, "rs485 failures by node/command: %s", report);
                }
            }
        }

        gpio_set_level(GPIO_LED_STATUS, 0);

        int64_t elapsed_ms = (esp_timer_get_time() - cycle_start) / 1000;
        int64_t remain = POLL_CYCLE_MS - elapsed_ms;
        vTaskDelay(pdMS_TO_TICKS(remain > 50 ? remain : 50));
    }
}

/* -------------------------------------------------- RainMaker node assembly */

typedef struct { int which; bool v; } ctl_toggle_t;
static void apply_ctl_toggle(cal_ctl_t *k, void *arg)
{
    const ctl_toggle_t *t = (const ctl_toggle_t *)arg;
    if (t->which == 0) k->bore_act = t->v;
    else               k->sump_act = t->v;
}

static esp_err_t write_cb(const esp_rmaker_device_t *device, const esp_rmaker_param_t *param,
                          const esp_rmaker_param_val_t val, void *priv, esp_rmaker_write_ctx_t *ctx)
{
    const char *name = esp_rmaker_param_get_name(param);
    ESP_LOGI(TAG, "write %s from %s", name, ctx ? esp_rmaker_device_cb_src_to_str(ctx->src) : "?");

    /* Writable: the fan (switch, mode, threshold), Dark Below, and on the
     * ground floor the pump Start/Stop triggers and the two protection toggles.
     * Everything else this hub publishes is a measurement, and a measurement
     * is not a control.
     * Calibration deliberately lives on /cal rather than in the app: it needs a
     * live distance reading next to the tank, which a phone notification cannot
     * give you. */
    /* The toggle is a shortcut into the same mode machinery below - never a
     * fourth opinion about the relay. Note it can be REFUSED: Force Off above
     * the ceiling is not a thing this hub will do (FAN_FORCE_OFF_CEILING_DECI),
     * and command_fan() will revert it on the next cycle and say so. */
    if (strcmp(name, PARAM_FAN_ON) == 0) {
        fan_mode_t m = val.val.b ? FAN_MODE_ON : FAN_MODE_OFF;
        hub_state_lock();
        s_state.fan_mode = m;
        hub_state_unlock();
        s_fan_mode_set_us = esp_timer_get_time();
        ESP_LOGI(TAG, "fan switched %s from the app (expires to Auto in %lu min)",
                 val.val.b ? "ON" : "OFF", (unsigned long)(FAN_FORCE_MS / 60000));
        esp_rmaker_param_update_and_report(param, val);
        report_fan_mode(m);
        return ESP_OK;
    }

    if (strcmp(name, PARAM_FAN_MODE) == 0) {
        const char *v = val.val.s ? val.val.s : "Auto";
        fan_mode_t m = FAN_MODE_AUTO;
        if (strcmp(v, "On") == 0)       m = FAN_MODE_ON;
        else if (strcmp(v, "Off") == 0) m = FAN_MODE_OFF;
        else if (strcmp(v, "Auto") != 0) {
            ESP_LOGW(TAG, "unknown fan mode %s", v);
            return ESP_ERR_INVALID_ARG;
        }
        hub_state_lock();
        s_state.fan_mode = m;
        hub_state_unlock();
        s_fan_mode_set_us = esp_timer_get_time();
        /* Take effect on the next cycle rather than commanding the relay here:
         * the poll task owns the bus, and a write callback runs on the RainMaker
         * work queue. Two tasks driving one RS485 chain is a race, and the cycle
         * is 2 s away. */
        ESP_LOGI(TAG, "fan mode -> %s (expires to Auto in %lu min)",
                 v, (unsigned long)(FAN_FORCE_MS / 60000));
        esp_rmaker_param_update_and_report(param, val);
        return ESP_OK;
    }

    if (strcmp(name, PARAM_DARK_BELOW) == 0) {
        if (val.val.i < 0 || cal_set_dark_lux((uint16_t)val.val.i) != ESP_OK) {
            ESP_LOGW(TAG, "rejected dark threshold %d lux", val.val.i);
            return ESP_ERR_INVALID_ARG;
        }
        esp_rmaker_param_update_and_report(param, val);
        return ESP_OK;
    }

    /* Pump Start/Stop: queued for gf_task, which owns the HTTP client. A
     * trigger is momentary, so nothing is reported back - the node's answer
     * arrives as the next telemetry's last_cmd and an EVT_MOTOR_CMD. */
    static const struct { const char *name; uint8_t motor, cmd; } trig[] = {
        { PARAM_BORE_START, GF_MOTOR_BORE, GF_CMD_START }, { PARAM_BORE_STOP, GF_MOTOR_BORE, GF_CMD_STOP },
        { PARAM_SMOT_START, GF_MOTOR_SUMP, GF_CMD_START }, { PARAM_SMOT_STOP, GF_MOTOR_SUMP, GF_CMD_STOP },
    };
    for (size_t i = 0; i < sizeof(trig) / sizeof(trig[0]); i++) {
        if (strcmp(name, trig[i].name) != 0) continue;
        if (!val.val.b) return ESP_OK;
        gf_cmd_t c = { trig[i].motor, trig[i].cmd, GF_SRC_APP };
        if (!gf_cmd_post(&c)) {
            ESP_LOGW(TAG, "%s dropped: command queue full", name);
            return ESP_FAIL;
        }
        return ESP_OK;
    }

    /* Control toggles: write the hub cal and push it, then report what is in
     * force NOW - the node's value while it is online (the push lands within
     * a poll and the poll task reports the change), the hub's cal while it is
     * not. Never the bare write: a refused push would leave the app wrong. */
    static const char *const tog[] = { PARAM_BORE_ACT, PARAM_SUMP_ACT };
    for (int i = 0; i < 2; i++) {
        if (strcmp(name, tog[i]) != 0) continue;
        ctl_toggle_t t = { i, val.val.b };
        esp_err_t err = cal_update_ctl(apply_ctl_toggle, &t);
        if (err != ESP_OK) ESP_LOGW(TAG, "could not store %s", name);
        else gf_cfg_push();
        cal_ctl_t k;
        cal_ctl_get(&k);
        hub_state_lock();
        const hub_state_t *st = hub_state();
        bool on = st->utility_online;
        bool now = (i == 0) ? (on ? st->ctl.bore_act : k.bore_act)
                            : (on ? st->ctl.sump_act : k.sump_act);
        hub_state_unlock();
        esp_rmaker_param_update_and_report(param, esp_rmaker_bool(now));
        s_last_ctl[i] = now ? 1 : 0;
        return err == ESP_OK ? ESP_OK : ESP_FAIL;
    }

    if (strcmp(name, PARAM_FAN_THRESHOLD) == 0) {
        uint16_t on_deci = (uint16_t)(val.val.i * 10);
        uint16_t off_deci = (on_deci > FAN_MIN_HYST_DECI + 10) ? (uint16_t)(on_deci - 20) : on_deci;
        if (cal_set_fan(on_deci, off_deci) != ESP_OK) {
            ESP_LOGW(TAG, "rejected fan threshold %d C", val.val.i);
            return ESP_ERR_INVALID_ARG;
        }
        esp_rmaker_param_update_and_report(param, val);
        return ESP_OK;
    }
    return ESP_OK;
}

static esp_rmaker_param_t *ro_param(const char *name, const char *type,
                                    esp_rmaker_param_val_t val, const char *ui)
{
    /* Time series on every numeric/bool param: the cloud keeps what report_*()
     * already sends on change, so pump start/stop, tank %, amps and temps become
     * charts in the app and exportable via GET /v1/user/nodes/tsdata. Strings
     * (status text, last-run stamps) are not chartable and stay plain. */
    uint8_t flags = PROP_FLAG_READ;
    if (val.type != RMAKER_VAL_TYPE_STRING) {
        flags |= PROP_FLAG_TIME_SERIES;
    }
    esp_rmaker_param_t *p = esp_rmaker_param_create(name, type, val, flags);
    if (p && ui) {
        esp_rmaker_param_add_ui_type(p, ui);
    }
    return p;
}

static void build_node(esp_rmaker_node_t *node)
{
    /* ================================ RO ROOM ================================
     * Everything in the room on one screen: what the plant is doing, what the
     * Aster contacts say, what the pumps are drawing, and the air around them.
     * Split by signal type it was three screens for one physical place. */
    s_dev_ro_room = esp_rmaker_device_create(DEV_RO_ROOM, "esp.device.other", NULL);

    esp_rmaker_param_t *st = ro_param(PARAM_STATUS, "esp.param.status",
                                      esp_rmaker_str("Starting"), ESP_RMAKER_UI_TEXT);
    esp_rmaker_device_add_param(s_dev_ro_room, st);
    esp_rmaker_device_assign_primary_param(s_dev_ro_room, st);

    /* The hub's LAN address, so /cal and the dashboard can be found from the app
     * instead of from the router's DHCP table. It is the only place the address
     * is published: the hub sets an mDNS name but never a DHCP hostname, so in a
     * client list it is an anonymous ESP_xxxxxx among the nodes. */
    esp_rmaker_device_add_param(s_dev_ro_room, ro_param(PARAM_RO_CONTROL, "esp.param.status",
                                                        esp_rmaker_str("-"), ESP_RMAKER_UI_TEXT));
    esp_rmaker_device_add_param(s_dev_ro_room, ro_param(PARAM_SUMP_CONTROL, "esp.param.status",
                                                        esp_rmaker_str("-"), ESP_RMAKER_UI_TEXT));
    esp_rmaker_device_add_param(s_dev_ro_room, ro_param(PARAM_HUB_IP, "esp.param.status",
                                                        esp_rmaker_str("-"), ESP_RMAKER_UI_TEXT));

    esp_rmaker_device_add_param(s_dev_ro_room, ro_param(PARAM_ALARM, "esp.param.alert",
                                                        esp_rmaker_bool(false), ESP_RMAKER_UI_TOGGLE));
    esp_rmaker_device_add_param(s_dev_ro_room, ro_param(PARAM_LPS, "esp.param.alert",
                                                        esp_rmaker_bool(false), ESP_RMAKER_UI_TOGGLE));
    /* Not alerts - the multiport valve position, which is how you tell
     * "producing" from "backwashing" without standing in the room. */
    esp_rmaker_device_add_param(s_dev_ro_room, ro_param(PARAM_RL1, "esp.param.toggle",
                                                        esp_rmaker_bool(false), ESP_RMAKER_UI_TOGGLE));
    esp_rmaker_device_add_param(s_dev_ro_room, ro_param(PARAM_RL2, "esp.param.toggle",
                                                        esp_rmaker_bool(false), ESP_RMAKER_UI_TOGGLE));

    esp_rmaker_device_add_param(s_dev_ro_room, ro_param(PARAM_HPP_ON, ESP_RMAKER_PARAM_POWER,
                                                        esp_rmaker_bool(false), ESP_RMAKER_UI_TOGGLE));
    esp_rmaker_device_add_param(s_dev_ro_room, ro_param(PARAM_RWP_ON, ESP_RMAKER_PARAM_POWER,
                                                        esp_rmaker_bool(false), ESP_RMAKER_UI_TOGGLE));
    /* A pump with no clamp fitted reports nothing, so these show the sentinel
     * until one is: 0.0 A is exactly what an idle pump reads. */
    esp_rmaker_device_add_param(s_dev_ro_room, ro_param(PARAM_HPP_AMPS, "esp.param.current",
                                                        esp_rmaker_float(VAL_NO_READING_FLOAT), ESP_RMAKER_UI_TEXT));
    esp_rmaker_device_add_param(s_dev_ro_room, ro_param(PARAM_RWP_AMPS, "esp.param.current",
                                                        esp_rmaker_float(VAL_NO_READING_FLOAT), ESP_RMAKER_UI_TEXT));
    esp_rmaker_device_add_param(s_dev_ro_room, ro_param(PARAM_OVERCURRENT, "esp.param.alert",
                                                        esp_rmaker_bool(false), ESP_RMAKER_UI_TOGGLE));
    esp_rmaker_device_add_param(s_dev_ro_room, ro_param(PARAM_NO_PRODUCTION, "esp.param.alert",
                                                        esp_rmaker_bool(false), ESP_RMAKER_UI_TOGGLE));

    esp_rmaker_device_add_param(s_dev_ro_room, ro_param(PARAM_RO_TEMP, ESP_RMAKER_PARAM_TEMPERATURE,
                                                        esp_rmaker_float(VAL_NO_READING_FLOAT), ESP_RMAKER_UI_TEXT));
    esp_rmaker_device_add_param(s_dev_ro_room, ro_param(PARAM_RO_HUM, "esp.param.humidity",
                                                        esp_rmaker_float(VAL_NO_READING_FLOAT), ESP_RMAKER_UI_TEXT));

    /* "When did it last run" answers the question people open the app to ask,
     * and a live boolean cannot: a pump that is off right now tells you nothing
     * about whether the plant has been working today. */
    esp_rmaker_device_add_param(s_dev_ro_room, ro_param(PARAM_HPP_LAST_ON, "esp.param.status",
                                                        esp_rmaker_str("--"), ESP_RMAKER_UI_TEXT));
    esp_rmaker_device_add_param(s_dev_ro_room, ro_param(PARAM_RWP_LAST_ON, "esp.param.status",
                                                        esp_rmaker_str("--"), ESP_RMAKER_UI_TEXT));
    esp_rmaker_device_add_param(s_dev_ro_room, ro_param(PARAM_TWT_LAST_FULL, "esp.param.status",
                                                        esp_rmaker_str("--"), ESP_RMAKER_UI_TEXT));
    esp_rmaker_node_add_device(node, s_dev_ro_room);

    /* ============================= BATTERY ROOM ============================= */
    s_dev_battery = esp_rmaker_device_create(DEV_BATTERY_ROOM, ESP_RMAKER_DEVICE_TEMP_SENSOR, NULL);
    esp_rmaker_device_add_cb(s_dev_battery, write_cb, NULL);

    esp_rmaker_param_t *bt = ro_param(PARAM_BAT_TEMP, ESP_RMAKER_PARAM_TEMPERATURE,
                                      esp_rmaker_float(VAL_NO_READING_FLOAT), ESP_RMAKER_UI_TEXT);
    esp_rmaker_device_add_param(s_dev_battery, bt);
    esp_rmaker_device_assign_primary_param(s_dev_battery, bt);
    esp_rmaker_device_add_param(s_dev_battery, ro_param(PARAM_BAT_HUM, "esp.param.humidity",
                                                        esp_rmaker_float(VAL_NO_READING_FLOAT), ESP_RMAKER_UI_TEXT));
    /* Writable: this is the switch, and tapping it is what people will actually
     * do. It sets the mode underneath - on means Force On, off means Force Off -
     * so there is still only ONE opinion about the relay at any moment, and it
     * still expires back to Auto rather than becoming permanent policy. */
    esp_rmaker_param_t *fan = esp_rmaker_param_create(PARAM_FAN_ON, ESP_RMAKER_PARAM_POWER,
                                                      esp_rmaker_bool(false),
                                                      PROP_FLAG_READ | PROP_FLAG_WRITE);
    esp_rmaker_param_add_ui_type(fan, ESP_RMAKER_UI_TOGGLE);
    esp_rmaker_device_add_param(s_dev_battery, fan);

    /* The mode beside it, so the toggle is never ambiguous: it says whether the
     * fan is where it is because a thermostat put it there or because a person
     * did, and how long that will last. A plain toggle beside a thermostat
     * is two opinions about one relay with no way to say which wins; a mode says
     * outright who is in charge. Auto is the resting state and both overrides
     * expire back to it - FAN_FORCE_MS and FAN_FORCE_OFF_CEILING_DECI. */
    esp_rmaker_param_t *fm = esp_rmaker_param_create(PARAM_FAN_MODE, "esp.param.mode",
                                                     esp_rmaker_str("Auto"),
                                                     PROP_FLAG_READ | PROP_FLAG_WRITE);
    esp_rmaker_param_add_ui_type(fm, ESP_RMAKER_UI_DROPDOWN);
    static const char *fan_modes[] = { "Auto", "On", "Off" };
    esp_rmaker_param_add_valid_str_list(fm, fan_modes, 3);
    esp_rmaker_device_add_param(s_dev_battery, fm);

    esp_rmaker_param_t *thr = esp_rmaker_param_create(PARAM_FAN_THRESHOLD, "esp.param.temperature",
                                                      esp_rmaker_int(cal_fan_on_deci_c() / 10),
                                                      PROP_FLAG_READ | PROP_FLAG_WRITE);
    esp_rmaker_param_add_ui_type(thr, ESP_RMAKER_UI_SLIDER);
    esp_rmaker_param_add_bounds(thr, esp_rmaker_int(FAN_LIMIT_LOW_DECI / 10),
                                esp_rmaker_int(FAN_LIMIT_HIGH_DECI / 10), esp_rmaker_int(1));
    esp_rmaker_device_add_param(s_dev_battery, thr);

    esp_rmaker_device_add_param(s_dev_battery, ro_param(PARAM_FAN_LAST_ON, "esp.param.status",
                                                        esp_rmaker_str("--"), ESP_RMAKER_UI_TEXT));
    esp_rmaker_node_add_device(node, s_dev_battery);

    /* ============================== WATER TANKS ==============================
     * Levels, and the water in them. Every figure starts at the sentinel: 0 %
     * is an empty tank, 0 ppm is distilled water and 0 % rejection is a
     * destroyed membrane, so none of them may be what the app shows before
     * anything has been measured. */
    s_dev_tanks = esp_rmaker_device_create(DEV_TANKS, "esp.device.water-tank", NULL);
    esp_rmaker_param_t *twt = ro_param(PARAM_TWT_PCT, "esp.param.water-level",
                                       esp_rmaker_int(VAL_NO_READING_INT), ESP_RMAKER_UI_TEXT);
    esp_rmaker_device_add_param(s_dev_tanks, twt);
    esp_rmaker_device_assign_primary_param(s_dev_tanks, twt);
    esp_rmaker_device_add_param(s_dev_tanks, ro_param(PARAM_RWT_PCT, "esp.param.water-level",
                                                      esp_rmaker_int(VAL_NO_READING_INT), ESP_RMAKER_UI_TEXT));
    esp_rmaker_device_add_param(s_dev_tanks, ro_param(PARAM_DOS_PCT, "esp.param.water-level",
                                                      esp_rmaker_int(VAL_NO_READING_INT), ESP_RMAKER_UI_TEXT));
    /* The Aster own TWT float, next to our ultrasonic reading of the same tank,
     * because the useful thing is the DISAGREEMENT: float closed with the level
     * reading low means one of the two is lying. */
    esp_rmaker_device_add_param(s_dev_tanks, ro_param(PARAM_TWT_FLOAT, "esp.param.toggle",
                                                      esp_rmaker_bool(false), ESP_RMAKER_UI_TOGGLE));
    esp_rmaker_device_add_param(s_dev_tanks, ro_param(PARAM_SUMP_PCT, "esp.param.water-level",
                                                      esp_rmaker_int(VAL_NO_READING_INT), ESP_RMAKER_UI_TEXT));
    esp_rmaker_device_add_param(s_dev_tanks, ro_param(PARAM_RWT_STATE, "esp.param.status",
                                                      esp_rmaker_str("-"), ESP_RMAKER_UI_TEXT));
    esp_rmaker_device_add_param(s_dev_tanks, ro_param(PARAM_RWT_FLOAT, "esp.param.toggle",
                                                      esp_rmaker_bool(false), ESP_RMAKER_UI_TOGGLE));
    esp_rmaker_device_add_param(s_dev_tanks, ro_param(PARAM_RWT_TDS, "esp.param.concentration",
                                                      esp_rmaker_int(VAL_NO_READING_INT), ESP_RMAKER_UI_TEXT));
    esp_rmaker_device_add_param(s_dev_tanks, ro_param(PARAM_TWT_TDS, "esp.param.concentration",
                                                      esp_rmaker_int(VAL_NO_READING_INT), ESP_RMAKER_UI_TEXT));
    esp_rmaker_device_add_param(s_dev_tanks, ro_param(PARAM_RWT_WTEMP, ESP_RMAKER_PARAM_TEMPERATURE,
                                                      esp_rmaker_float(VAL_NO_READING_FLOAT), ESP_RMAKER_UI_TEXT));
    esp_rmaker_device_add_param(s_dev_tanks, ro_param(PARAM_TWT_WTEMP, ESP_RMAKER_PARAM_TEMPERATURE,
                                                      esp_rmaker_float(VAL_NO_READING_FLOAT), ESP_RMAKER_UI_TEXT));
    esp_rmaker_device_add_param(s_dev_tanks, ro_param(PARAM_REJECTION, "esp.param.percentage",
                                                      esp_rmaker_int(VAL_NO_READING_INT), ESP_RMAKER_UI_TEXT));
    esp_rmaker_node_add_device(node, s_dev_tanks);

    /* ============================== GROUND FLOOR ==============================
     * Node 0x06 in the starter panel: what the two motors are doing and the
     * air around them. The sump level itself sits with the other tanks. */
    s_dev_ground = esp_rmaker_device_create(DEV_GROUND, "esp.device.other", NULL);
    esp_rmaker_device_add_cb(s_dev_ground, write_cb, NULL);
    esp_rmaker_param_t *bo = ro_param(PARAM_BORE_ON, ESP_RMAKER_PARAM_POWER,
                                      esp_rmaker_bool(false), ESP_RMAKER_UI_TOGGLE);
    esp_rmaker_device_add_param(s_dev_ground, bo);
    esp_rmaker_device_assign_primary_param(s_dev_ground, bo);
    esp_rmaker_device_add_param(s_dev_ground, ro_param(PARAM_SMOT_ON, ESP_RMAKER_PARAM_POWER,
                                                       esp_rmaker_bool(false), ESP_RMAKER_UI_TOGGLE));
    esp_rmaker_device_add_param(s_dev_ground, ro_param(PARAM_BORE_AMPS, "esp.param.current",
                                                       esp_rmaker_float(VAL_NO_READING_FLOAT), ESP_RMAKER_UI_TEXT));
    esp_rmaker_device_add_param(s_dev_ground, ro_param(PARAM_SMOT_AMPS, "esp.param.current",
                                                       esp_rmaker_float(VAL_NO_READING_FLOAT), ESP_RMAKER_UI_TEXT));
    esp_rmaker_device_add_param(s_dev_ground, ro_param(PARAM_UTIL_TEMP, ESP_RMAKER_PARAM_TEMPERATURE,
                                                       esp_rmaker_float(VAL_NO_READING_FLOAT), ESP_RMAKER_UI_TEXT));
    esp_rmaker_device_add_param(s_dev_ground, ro_param(PARAM_UTIL_HUM, "esp.param.humidity",
                                                       esp_rmaker_float(VAL_NO_READING_FLOAT), ESP_RMAKER_UI_TEXT));
    /* Start/Stop buttons. The node decides whether a Start is allowed; these
     * only ask. Plain params, no time series: a button press is not a reading. */
    static const char *const trig[] = { PARAM_BORE_START, PARAM_BORE_STOP, PARAM_SMOT_START, PARAM_SMOT_STOP };
    for (size_t i = 0; i < sizeof(trig) / sizeof(trig[0]); i++) {
        esp_rmaker_param_t *t = esp_rmaker_param_create(trig[i], "esp.param.trigger", esp_rmaker_bool(false),
                                                        PROP_FLAG_READ | PROP_FLAG_WRITE);
        esp_rmaker_param_add_ui_type(t, ESP_RMAKER_UI_TRIGGER);
        esp_rmaker_device_add_param(s_dev_ground, t);
    }
    cal_ctl_t kc;
    cal_ctl_get(&kc);
    const cal_ctl_t *k = &kc;
    const struct { const char *name; bool v; } tog[] = {
        { PARAM_BORE_ACT, k->bore_act }, { PARAM_SUMP_ACT, k->sump_act },
    };
    for (size_t i = 0; i < sizeof(tog) / sizeof(tog[0]); i++) {
        esp_rmaker_param_t *t = esp_rmaker_param_create(tog[i].name, ESP_RMAKER_PARAM_TOGGLE, esp_rmaker_bool(tog[i].v),
                                                        PROP_FLAG_READ | PROP_FLAG_WRITE);
        esp_rmaker_param_add_ui_type(t, ESP_RMAKER_UI_TOGGLE);
        esp_rmaker_device_add_param(s_dev_ground, t);
    }
    esp_rmaker_node_add_device(node, s_dev_ground);

    /* ================================ OUTDOOR ================================
     * The OPT3004 on the roof, for the building lights. Alexa cannot read a lux
     * figure through RainMaker, but it can see a switch - so the device IS a
     * switch, whose power state is "Dark Outside", and an Alexa routine turns
     * the lights on when it comes on. The lux and the threshold sit beside it
     * for the person setting the threshold. */
    s_dev_outdoor = esp_rmaker_device_create(DEV_OUTDOOR, ESP_RMAKER_DEVICE_SWITCH, NULL);
    esp_rmaker_device_add_cb(s_dev_outdoor, write_cb, NULL);
    esp_rmaker_param_t *dk = ro_param(PARAM_DARK, ESP_RMAKER_PARAM_POWER,
                                      esp_rmaker_bool(false), ESP_RMAKER_UI_TOGGLE);
    esp_rmaker_device_add_param(s_dev_outdoor, dk);
    esp_rmaker_device_assign_primary_param(s_dev_outdoor, dk);
    esp_rmaker_device_add_param(s_dev_outdoor, ro_param(PARAM_LUX, "esp.param.illuminance",
                                                        esp_rmaker_int(VAL_NO_READING_INT), ESP_RMAKER_UI_TEXT));
    esp_rmaker_param_t *db = esp_rmaker_param_create(PARAM_DARK_BELOW, "esp.param.illuminance",
                                                     esp_rmaker_int(cal_dark_lux()),
                                                     PROP_FLAG_READ | PROP_FLAG_WRITE);
    esp_rmaker_param_add_ui_type(db, ESP_RMAKER_UI_SLIDER);
    esp_rmaker_param_add_bounds(db, esp_rmaker_int(DARK_LUX_MIN), esp_rmaker_int(DARK_LUX_MAX),
                                esp_rmaker_int(1));
    esp_rmaker_device_add_param(s_dev_outdoor, db);
    esp_rmaker_node_add_device(node, s_dev_outdoor);
}

/* ------------------------------------------------------------- connectivity */

static void rmaker_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    /* Edges only. The MQTT client raises DISCONNECTED on every failed reconnect
     * attempt, so a router that is down through a power cut fires it every few
     * seconds - and the event log filled with "Cloud disconnected" rows, ten
     * to a screen, with no "connected" between them (seen 2026-09-17). One row
     * per outage says the same thing; the log is for what happened, not for
     * how many times the client tried. */
    if (base == RMAKER_COMMON_EVENT && id == RMAKER_MQTT_EVENT_CONNECTED) {
        if (s_cloud_up) {
            return;
        }
        ESP_LOGI(TAG, "RainMaker cloud connected");
        s_cloud_up = true;
        /* Earn the next one back, so a hub that connects, runs for a month and
         * then wedges still gets its single reboot. */
        s_cloud_reboot_done = false;
        event_push(EVT_CLOUD_ON, 0, 0, 0);
    } else if (base == RMAKER_COMMON_EVENT && id == RMAKER_MQTT_EVENT_DISCONNECTED) {
        if (!s_cloud_up) {
            ESP_LOGD(TAG, "RainMaker cloud still disconnected");
            return;
        }
        ESP_LOGW(TAG, "RainMaker cloud disconnected");
        s_cloud_up = false;
        event_push(EVT_CLOUD_OFF, 0, 0, 0);
    }
}

/*
 * Bring up the hub's own AP alongside the station.
 *
 * Calibration happens standing next to a tank on a roof, which is exactly where
 * the house Wi-Fi is least reliable — and it is also what you need when the
 * router is the thing that has failed. Provisioning is over BLE, not SoftAP, so
 * this AP does not contend with it.
 */
#if CONFIG_ESP_WIFI_SOFTAP_SUPPORT && AP_MODE_ENABLED
static void start_softap(void)
{
    esp_netif_create_default_wifi_ap();

    wifi_config_t ap = { 0 };
    snprintf((char *)ap.ap.ssid, sizeof(ap.ap.ssid), "%s", AP_SSID);
    /* Not AP_PASS: that is only the default now, and a hub that has been given
     * its own passphrase at /cal must come back up on that one. */
    snprintf((char *)ap.ap.password, sizeof(ap.ap.password), "%s", cal_ap_password());
    ap.ap.ssid_len = strlen(AP_SSID);
    ap.ap.channel = 1;
    ap.ap.max_connection = 4;
    ap.ap.authmode = WIFI_AUTH_WPA2_PSK;

    /* Not ESP_ERROR_CHECK. The AP is a convenience - it makes /cal reachable
     * without a router - and it must not be able to abort the firmware. A hub
     * that polls the plant and talks to the cloud but has no local AP is running
     * degraded; a hub that panics on boot is not running at all. */
    wifi_mode_t mode = WIFI_MODE_NULL;
    esp_wifi_get_mode(&mode);
    if (mode == WIFI_MODE_STA || mode == WIFI_MODE_NULL) {
        esp_err_t err = esp_wifi_set_mode(WIFI_MODE_APSTA);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "could not enter AP+STA (%s) - continuing without the local AP",
                     esp_err_to_name(err));
            return;
        }
    }
    esp_err_t cfg_err = esp_wifi_set_config(WIFI_IF_AP, &ap);
    if (cfg_err != ESP_OK) {
        ESP_LOGW(TAG, "AP config rejected (%s) - continuing without the local AP",
                 esp_err_to_name(cfg_err));
        return;
    }

    ESP_LOGI(TAG, "AP up: SSID %s -> http://192.168.4.1/", AP_SSID);
}
#else
/* AP off, by AP_MODE_ENABLED or because SoftAP is not compiled in. Provisioning
 * is BLE so pairing still works; what is lost is reaching the dashboard and /cal
 * without a working router. Logged at boot rather than left silent, because "I
 * cannot find RO-HUB" is otherwise indistinguishable from a broken radio. */
static void start_softap(void)
{
    ESP_LOGW(TAG, "local AP disabled (AP_MODE_ENABLED=%d) - dashboard and /cal are LAN only",
             AP_MODE_ENABLED);
}
#endif

static void start_mdns(void)
{
    if (mdns_init() != ESP_OK) {
        ESP_LOGW(TAG, "mDNS init failed — use the IP address");
        return;
    }
    mdns_hostname_set(MDNS_HOSTNAME);
    mdns_instance_name_set("RO Monitor Hub");
    mdns_service_add(NULL, "_http", "_tcp", WEB_PORT, NULL, 0);
    ESP_LOGI(TAG, "mDNS: http://%s.local/", MDNS_HOSTNAME);
}

/* Boot button: hold to re-provision, hold longer for a factory reset. Polled in
 * its own tiny task rather than pulling in the button component for one GPIO. */
static void button_task(void *arg)
{
    gpio_config_t cfg = {
        .pin_bit_mask = 1ULL << GPIO_BOOT_BUTTON,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&cfg);

    /*
     * A press must be a NEW press.
     *
     * The flash sequence is "hold BOOT, tap EN, release BOOT", and idf.py then
     * hard-resets the board over RTS when it finishes. If BOOT is still down
     * three seconds into that reboot - which is simply someone not having let go
     * yet - releasing it used to read as a deliberate Wi-Fi reset and wipe the
     * credentials. Observed 2026-09-02: a hub came back from a reflash
     * advertising over BLE with its provisioning gone, which on a roof means a
     * trip with a phone.
     *
     * So the button is not armed until it has been seen UP at least once. That
     * is exactly the property wanted - a press has to have a beginning - and it
     * costs nothing to a person deliberately pressing it later.
     */
    bool armed = false;

    int held = 0;
    while (true) {
        if (!armed) {
            if (gpio_get_level(GPIO_BOOT_BUTTON) != 0) {
                armed = true;
            }
            held = 0;
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        if (gpio_get_level(GPIO_BOOT_BUTTON) == 0) {
            held++;
            if (held == WIFI_RESET_HOLD_SEC) {
                ESP_LOGW(TAG, "BOOT held %ds — Wi-Fi reset queued, release to apply", held);
            }
            if (held >= FACTORY_RESET_HOLD_SEC) {
                ESP_LOGW(TAG, "BOOT held %ds — factory reset", held);
                esp_rmaker_factory_reset(2, 2);
            }
        } else {
            if (held >= WIFI_RESET_HOLD_SEC && held < FACTORY_RESET_HOLD_SEC) {
                ESP_LOGW(TAG, "Wi-Fi reset — re-provision from the RainMaker app");
                esp_rmaker_wifi_reset(2, 2);
            }
            held = 0;
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

/* ------------------------------------------------------------------ app_main */

/* --------------------------------------------------------------- console tap */

/*
 * A copy of everything that goes to the console, kept in RAM so /logs can show it.
 *
 * The hub is on a terrace. Reading its console today means carrying a laptop and
 * a USB lead up there and resetting the board to catch the boot messages, by
 * which time whatever you were chasing has usually happened again unobserved.
 * Four kilobytes of RAM turns that into opening a page.
 *
 * A byte ring rather than a ring of lines: a line ring needs a maximum line
 * length decided in advance, and rs485_failures alone runs past any number that
 * looks reasonable.
 */
#define LOG_TAP_BYTES 4096

static char           s_log_buf[LOG_TAP_BYTES];
static size_t         s_log_head;
static bool           s_log_wrapped;
static portMUX_TYPE   s_log_mux = portMUX_INITIALIZER_UNLOCKED;
static vprintf_like_t s_log_next;

static int log_tap(const char *fmt, va_list ap)
{
    /* Formatted twice - once for the ring, once for whoever was printing before
     * us. Hence the copy: the first pass consumes the va_list, and reusing it is
     * undefined behaviour that shows up as garbage on the serial line. */
    char line[192];
    va_list copy;
    va_copy(copy, ap);
    int n = vsnprintf(line, sizeof(line), fmt, copy);
    va_end(copy);

    if (n > 0) {
        size_t len = ((size_t)n < sizeof(line)) ? (size_t)n : sizeof(line) - 1;
        /* A spinlock, not a mutex. This runs inside the logging path, which is
         * reached from tasks that may already hold something, and blocking here
         * would deadlock the firmware rather than lose one log line. Interrupts
         * are off for a copy of at most 192 bytes. */
        portENTER_CRITICAL(&s_log_mux);
        for (size_t i = 0; i < len; i++) {
            char c = line[i];
            /* Drop the ANSI colour runs IDF wraps each line in; they are noise
             * in a browser. Everything else unprintable goes too, except the
             * newline that makes the page readable at all. */
            if (c == '\033') {
                while (i < len && line[i] != 'm') i++;
                continue;
            }
            if (c != '\n' && (c < 0x20 || c > 0x7e)) {
                continue;
            }
            s_log_buf[s_log_head] = c;
            if (++s_log_head == LOG_TAP_BYTES) {
                s_log_head = 0;
                s_log_wrapped = true;
            }
        }
        portEXIT_CRITICAL(&s_log_mux);
    }

    return s_log_next ? s_log_next(fmt, ap) : 0;
}

/*
 * Oldest to newest into `out`, returning how much was written.
 *
 * Snapshotted under the lock and handed back flat, because the caller writes it
 * to a socket and holding a spinlock across that would be far worse than one
 * copy of at most 4 kB.
 */
size_t log_tap_snapshot(char *out, size_t out_len)
{
    size_t n = 0;
    portENTER_CRITICAL(&s_log_mux);
    if (s_log_wrapped) {
        for (size_t i = s_log_head; i < LOG_TAP_BYTES && n < out_len; i++) {
            out[n++] = s_log_buf[i];
        }
    }
    for (size_t i = 0; i < s_log_head && n < out_len; i++) {
        out[n++] = s_log_buf[i];
    }
    portEXIT_CRITICAL(&s_log_mux);
    return n;
}

void app_main(void)
{
    /* Before the banner, so the banner is in it. */
    s_log_next = esp_log_set_vprintf(log_tap);

    ESP_LOGI(TAG, "==========================================");
    ESP_LOGI(TAG, "  RO Monitor — Central Hub  fw %s", esp_app_get_description()->version);
    ESP_LOGI(TAG, "==========================================");
    event_push(EVT_BOOT, (uint8_t)esp_reset_reason(), 0, 0);

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS full or outdated — erasing and re-initialising");
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    s_state_mux = xSemaphoreCreateMutex();
    ESP_ERROR_CHECK(s_state_mux ? ESP_OK : ESP_FAIL);

    /* Sensible starting state: nothing is online until something answers, and no
     * level is known until a calibrated reading arrives. -1 rather than 0, so a
     * tank that has never reported does not render as empty. */
    memset(&s_state, 0, sizeof(s_state));
    s_state.rwt.pct = s_state.twt.pct = s_state.dosing.pct = -1;
    s_state.hpp.deci_amps = s_state.rwp.deci_amps = -1;
    s_state.ro_room.fault = s_state.battery_room.fault = true;
    s_state.sump.pct = -1;
    s_state.borewell.deci_amps = s_state.sump_motor.deci_amps = -1;
    for (int i = 0; i < 3; i++) s_state.borewell.phase_da[i] = s_state.sump_motor.phase_da[i] = -1;
    s_state.utility_room.fault = true;
    s_state.rwt_floty = -1;

    ESP_ERROR_CHECK(cal_init());
    ESP_ERROR_CHECK(sensors_init());
    ESP_ERROR_CHECK(rs485_init());
    /* gf_init() is NOT here. It starts a task that immediately does a
     * getaddrinfo, and app_network_init() is what brings up esp_netif and the
     * lwIP thread - so from here it asserts "Invalid mbox" in
     * tcpip_send_msg_wait_sem() and panics the hub. It is started below,
     * with the rest of the network-dependent startup. */

    app_network_init();

    esp_event_handler_register(RMAKER_COMMON_EVENT, ESP_EVENT_ANY_ID, &rmaker_event_handler, NULL);

    esp_rmaker_config_t rainmaker_cfg = { .enable_time_sync = true };

    /* MAC-suffixed names, the same trick the gate controllers use, so a second
     * hub on the same account is distinguishable without a reflash. */
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    char node_name[40];
    snprintf(node_name, sizeof(node_name), "RO Plant Monitor - %02X%02X", mac[4], mac[5]);

    esp_rmaker_node_t *node = esp_rmaker_node_init(&rainmaker_cfg, node_name, NODE_TYPE);
    if (node == NULL) {
        ESP_LOGE(TAG, "RainMaker node init failed — aborting");
        abort();
    }
    esp_rmaker_node_add_attribute(node, "Project", NODE_PROJECT);
    esp_rmaker_node_add_attribute(node, "Device Type", NODE_TYPE);
    esp_rmaker_node_add_attribute(node, "Firmware", esp_app_get_description()->version);

    build_node(node);

    /* OTA from the RainMaker dashboard, into whichever of the two app slots is
     * not running. Same mechanism, same dashboard, same workflow as the gates. */
    esp_rmaker_ota_enable_default();
    /* A Reboot control in the app, and nothing else from the system service:
     * a factory or Wi-Fi reset from a phone strands a hub on a roof. Needed
     * because an OTA into 5368ad3 failed for heap (DASHBOARD_AND_RAINMAKER
     * 4.10) and the only reboot available was a walk to the RO room. */
    esp_rmaker_system_serv_config_t sys_cfg = {
        .flags = SYSTEM_SERV_FLAG_REBOOT,
        .reboot_seconds = 2,
    };
    esp_rmaker_system_service_enable(&sys_cfg);
    esp_rmaker_schedule_enable();
    esp_rmaker_timezone_service_enable();
    esp_rmaker_scenes_enable();

    ESP_ERROR_CHECK(esp_rmaker_start());

    /* Static PoP so pairing does not need the serial console. */
    app_network_set_custom_pop("rohub1234");
    err = app_network_start(POP_TYPE_CUSTOM);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "app_network_start failed: %s", esp_err_to_name(err));
    }

    /* The AP and the web server do not depend on the station connecting — that is
     * the whole point of running both. Start them regardless. */
    /* These run BEFORE nothing and AFTER app_network_start() only because that
     * call no longer blocks - see CONFIG_APP_NETWORK_ASYNCHRONOUS_CONNECTION in
     * sdkconfig.defaults. Without it, provisioning parked app_main here forever
     * and none of the following ever started. */
    start_softap();
    start_mdns();
    /* Here, not up with rs485_init(), and the position is load-bearing: the gf
     * task resolves a hostname on its first tick, and doing that before
     * app_network_init() has created the lwIP mailbox asserts inside
     * tcpip_send_msg_wait_sem() and reboots the hub. It was invisible until a
     * node address was actually stored - gf_poll_one() returns early on an
     * empty address - and then it is a boot loop for exactly the sites that
     * have the feature configured. gf_poll_one() also refuses to touch the
     * network without a station IP, so this ordering is belt AND braces. */
    ESP_ERROR_CHECK(gf_init());
    if (web_start() != ESP_OK) {
        /* Same reasoning as the AP: losing the local dashboard is degraded
         * operation, not a reason to stop monitoring the plant. RainMaker
         * telemetry and the alerts are unaffected. */
        ESP_LOGE(TAG, "local web server failed to start - cloud path unaffected");
    }

    xTaskCreate(poll_task, "poll", 6144, NULL, 5, NULL);
    xTaskCreate(button_task, "button", 2560, NULL, 3, NULL);

    ESP_LOGI(TAG, "==========================================");
    ESP_LOGI(TAG, "  Dashboard : http://%s.local/", MDNS_HOSTNAME);
#if CONFIG_ESP_WIFI_SOFTAP_SUPPORT && AP_MODE_ENABLED
    ESP_LOGI(TAG, "  Fallback  : SSID %s -> http://192.168.4.1/", AP_SSID);
#else
    /* Printed, not omitted. "There is no fallback" is the single most useful
     * thing this banner can say to somebody standing in front of a hub whose
     * router is down, and a missing line says nothing at all. */
    ESP_LOGI(TAG, "  Fallback  : none - LAN only, AP_MODE_ENABLED=0");
#endif
    ESP_LOGI(TAG, "  Calibrate : /cal  (user %s)", CAL_USER);
    ESP_LOGI(TAG, "  Pairing   : RainMaker app, PoP rohub1234");
    ESP_LOGI(TAG, "==========================================");
}
