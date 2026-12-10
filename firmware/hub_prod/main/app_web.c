/*
 * app_web.c — esp_http_server: dashboard, telemetry, calibration
 *
 * The telemetry JSON shape is not invented here. firmware/hub/data/dashboard.html
 * already existed, already polls /api/telemetry once a second, and its built-in
 * demo object documents the exact contract — including the tank state vocabulary
 * (ONLINE / STALE / OFFLINE / SENSOR_ERROR) and the fact that it computes its own
 * alert list client-side. This file's job is to produce that shape faithfully;
 * changing a key here breaks a working 1400-line dashboard.
 *
 * Fields the hub cannot know are reported as OFFLINE rather than as zeros: the
 * ground sump, the borewell and the sump motor live on nodes 0x05 and 0x06 over
 * Wi-Fi, and a node with no IP typed on /cal is not fitted at all. The dashboard
 * already renders an offline node correctly, so an honest OFFLINE draws hatching
 * and no liquid, where a zero would draw an empty tank that looks measured.
 */

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include <esp_app_desc.h>
#include <esp_netif.h>
#include <esp_system.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "mbedtls/base64.h"

#include "app_cal.h"
#include "app_gf.h"
#include "app_priv.h"
#include "app_rs485.h"
#include "app_sensors.h"
#include "app_web.h"

/* Implemented in app_main.c: the poll task owns the relays and the RS485 bus,
 * so a web handler asks rather than drives. */

/* Also app_main.c: the console ring is filled from the logging path, which runs
 * long before this file has a server to serve it from. */
size_t log_tap_snapshot(char *out, size_t out_len);

static const char *TAG = "web";

/* dashboard.html is gzipped and embedded at build time - see main/CMakeLists.txt.
 * Serving it from flash rather than SPIFFS means one less partition, one less
 * mount to fail, and no way for the page and the firmware to be different ages.
 * Embedded as BINARY, so there is no trailing NUL and the length is exactly
 * end - start. */
extern const uint8_t dashboard_gz_start[] asm("_binary_dashboard_html_gz_start");
extern const uint8_t dashboard_gz_end[]   asm("_binary_dashboard_html_gz_end");

/* ---------------------------------------------------------------- helpers */

/* Both of these were literals in the format string - 0 and "Power on" - written
 * as placeholders and never replaced, so the page confidently reported a signal
 * strength of 0 dBm and a clean power-on after every crash. The reset reason is
 * the one that costs you: PANIC and BROWNOUT are exactly what you want to see on
 * a board whose supply has already killed one chip, and "Power on" hid them. */
static int wifi_rssi(void)
{
    wifi_ap_record_t ap;
    /* 0 dBm is not a possible reading, so it doubles as "not associated". */
    return (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) ? ap.rssi : 0;
}

static const char *reset_word(void)
{
    switch (esp_reset_reason()) {
    case ESP_RST_POWERON:   return "Power on";
    case ESP_RST_EXT:       return "External";
    case ESP_RST_SW:        return "Software";
    case ESP_RST_PANIC:     return "Panic";
    case ESP_RST_INT_WDT:   return "Interrupt WDT";
    case ESP_RST_TASK_WDT:  return "Task WDT";
    case ESP_RST_WDT:       return "Watchdog";
    case ESP_RST_DEEPSLEEP: return "Deep sleep";
    case ESP_RST_BROWNOUT:  return "Brownout";
    case ESP_RST_SDIO:      return "SDIO";
    default:                return "Unknown";
    }
}

static const char *link_word(int64_t last_ok_us, bool ever)
{
    if (!ever || last_ok_us == 0) {
        return "OFFLINE";
    }
    int64_t age_ms = (esp_timer_get_time() - last_ok_us) / 1000;
    if (age_ms > NODE_OFFLINE_MS) return "OFFLINE";
    if (age_ms > NODE_STALE_MS)   return "STALE";
    return "ONLINE";
}

static int age_s(int64_t last_ok_us)
{
    if (last_ok_us == 0) {
        return 9999;
    }
    return (int)((esp_timer_get_time() - last_ok_us) / 1000000);
}

/* The dashboard's own vocabulary for the sensor sub-label. "OK" makes it show
 * "Reading"; anything else is surfaced verbatim as a warning, so these strings
 * are user-facing. */
static const char *sensor_word(sensor_status_t s)
{
    switch (s) {
        case SENSOR_OK:       return "OK";
        case SENSOR_BLIND:    return "Blind zone";
        case SENSOR_NO_ECHO:  return "No echo";
        case SENSOR_HW_FAULT: return "Sensor fault";
        case SENSOR_BELOW:    return "Below sensor";
        default:              return "Unknown";
    }
}

/* sensor_word(), but a switch-only tank (SENSOR_NONE) says where the water is. */
static const char *tank_sensor_word(const tank_state_t *t)
{
    if (t->sensor != SENSOR_NONE) return sensor_word(t->sensor);
    if (t->sw & SW_OVERFLOW) return "Overflowing";       /* capitalised: the dashboard */
    if (t->sw & SW_DEAD_LOW) return "Above dead low";    /* matches on these exactly */
    return "Below dead low";
}

static const char *tank_state_word(const tank_state_t *t, bool online)
{
    /* The node not answering outranks anything its last reading said. Checking
     * pct first reported SENSOR_ERROR for a tank whose node is simply offline,
     * which points the finger at the transducer when the fault is on the bus -
     * and it printed alongside "sensor":"OK", which is a contradiction on its
     * face. The dosing tank is wired to the hub and has no node, so it passes
     * true: there is no link for it to lose. */
    if (!online) {
        return "OFFLINE";
    }
    if (t->sensor == SENSOR_HW_FAULT) {
        return "SENSOR_ERROR";
    }
    /* Read by two level switches alone (RWT until its transducer): no percentage,
     * so no gauge - the sensor word says which side of the switches it is. */
    if (t->sensor == SENSOR_NONE) {
        return "SWITCHES";
    }
    /* A tank that answers but cannot produce a level - uncalibrated, or reading
     * outside its calibration - is not ONLINE for display purposes. Showing a
     * gauge for it would be showing a number we refused to compute. */
    if (t->pct < 0) {
        return "SENSOR_ERROR";
    }
    return link_word(t->last_ok_us, true);
}

/* The sump is the same question as tank_state_word() with a different link.
 * gf_node_state() below answers "is the node answering", which is right for the
 * nodes[] list and wrong here: a node that answers but cannot produce a level -
 * a pressure transducer fitted while press_range_mm on /cal is still 0, or
 * ultrasonic quality below MIN_LEVEL_QUALITY in a shaft holding a ladder, a
 * riser and a foaming surface - would report ONLINE beside the pct field's
 * 0-for-negative, which draws a confidently-measured empty tank with a green
 * "Reading" chip. The dashboard's dead-state check only looks for OFFLINE and
 * SENSOR_ERROR, so the absence has to be said in this word or it is not said. */
static const char *sump_state_word(const tank_state_t *t, bool configured, bool online)
{
    if (!configured || !online)        return "OFFLINE";
    if (t->sensor == SENSOR_HW_FAULT)  return "SENSOR_ERROR";
    if (t->pct < 0)                    return "SENSOR_ERROR";
    return "ONLINE";
}

/* ------------------------------------------------------------ Basic auth */

/* WEB_PURE_BEGIN */
/* Pure, host-tested by docs/check_gf.py. Does an Origin ("http://h:p") or
 * Referer ("http://h:p/path") name the same host[:port] as the Host header?
 * Anything without a scheme - including the literal "null" a sandboxed or
 * file: page sends - is refused. Case-insensitive, port must match exactly. */
static bool same_origin(const char *host, const char *hdr)
{
    if (host == NULL || hdr == NULL || host[0] == '\0') return false;
    const char *a = strstr(hdr, "://");
    if (a == NULL) return false;
    a += 3;
    size_t alen = strcspn(a, "/?#");
    return alen == strlen(host) && strncasecmp(a, host, alen) == 0;
}
/* WEB_PURE_END */

static bool authorised(httpd_req_t *req)
{
    char hdr[128];
    if (httpd_req_get_hdr_value_str(req, "Authorization", hdr, sizeof(hdr)) != ESP_OK) {
        return false;
    }
    if (strncmp(hdr, "Basic ", 6) != 0) {
        return false;
    }

    unsigned char decoded[96];
    size_t out_len = 0;
    if (mbedtls_base64_decode(decoded, sizeof(decoded) - 1, &out_len,
                              (const unsigned char *)hdr + 6, strlen(hdr + 6)) != 0) {
        return false;
    }
    decoded[out_len] = '\0';

    char *colon = strchr((char *)decoded, ':');
    if (colon == NULL) {
        return false;
    }
    *colon = '\0';
    return cal_password_matches((char *)decoded, colon + 1);
}

static esp_err_t deny(httpd_req_t *req)
{
    /* The realm string is what the browser shows in its password box. */
    httpd_resp_set_status(req, "401 Unauthorized");
    httpd_resp_set_hdr(req, "WWW-Authenticate", "Basic realm=\"RO Hub\"");
    httpd_resp_send(req, "This page needs the hub password.", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

/* CSRF guard for every POST (all of them change state: /api/cal/..., /api/motor).
 * A browser that has the Basic credentials cached will send them with a form
 * posted from any other site; it also sends Origin (or at least Referer), and
 * that must name this hub. No Origin and no Referer = not a browser form
 * (curl, scripts), allowed - the password still applies. A Referer longer
 * than the buffer arrives truncated, which still holds its host. */
static bool post_same_origin(httpd_req_t *req)
{
    char host[64], from[160];
    esp_err_t e = httpd_req_get_hdr_value_str(req, "Origin", from, sizeof(from));
    if (e == ESP_ERR_NOT_FOUND) e = httpd_req_get_hdr_value_str(req, "Referer", from, sizeof(from));
    if (e == ESP_ERR_NOT_FOUND) return true;
    if (e != ESP_OK && e != ESP_ERR_HTTPD_RESULT_TRUNC) return false;
    if (httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) != ESP_OK) return false;
    if (same_origin(host, from)) return true;
    ESP_LOGW(TAG, "refused %s from %s (host %s)", req->uri, from, host);
    return false;
}

typedef struct {
    const char      *uri;
    httpd_method_t   method;
    esp_err_t      (*fn)(httpd_req_t *);
    bool             open;      /* true = reachable without the password */
} route_t;

/* Every request lands here first. Nothing reaches a handler without passing
 * this, so "protected" is the default and "open" is a decision someone had to
 * write down. */
static esp_err_t gate(httpd_req_t *req)
{
    const route_t *r = (const route_t *)req->user_ctx;
    if (!r->open && !authorised(req)) {
        return deny(req);
    }
    if (req->method == HTTP_POST && !post_same_origin(req)) {
        httpd_resp_set_status(req, "403 Forbidden");
        return httpd_resp_sendstr(req, "cross-site request refused");
    }
    return r->fn(req);
}

/* Basic auth sends the password base64-encoded, which is encoding and not
 * encryption. Over plain HTTP on a house LAN that is a deliberate, bounded
 * choice: the thing being protected is a calibration constant, the alternative
 * is a TLS certificate to provision and renew on an embedded box, and nothing
 * here could start a motor when this was written. It is documented rather
 * than hidden.
 * Now /api/motor starts one and /api/cal/ctl decides what the utility node's
 * protections do, so every POST also passes post_same_origin() in gate()
 * (a cross-site form carrying cached credentials is refused) and /api/motor
 * takes only Content-Type: application/json (no plain HTML form can send it).
 * ponytail: Basic over HTTP on the LAN plus an Origin check. Anyone on the LAN
 * who sniffs the password can still drive the pumps; HTTPS or the RainMaker
 * cloud path is the upgrade if that LAN is ever shared. */

/* -------------------------------------------------------------- handlers */

static esp_err_t dashboard_get(httpd_req_t *req)
{
    /* Only the compressed copy is in flash - that is the whole point - so a
     * client that cannot accept gzip gets an honest refusal rather than a
     * screenful of binary. Every browser sends this header; curl does not
     * unless asked, and someone debugging with curl deserves to be told why
     * rather than left staring at garbage. */
    char enc[64];
    bool gzip_ok = (httpd_req_get_hdr_value_str(req, "Accept-Encoding", enc, sizeof(enc)) == ESP_OK)
                   && (strstr(enc, "gzip") != NULL);
    if (!gzip_ok) {
        httpd_resp_set_status(req, "406 Not Acceptable");
        httpd_resp_set_type(req, "text/plain");
        return httpd_resp_send(req,
            "The dashboard is stored gzip-compressed to save flash, and this "
            "client did not send Accept-Encoding: gzip.\n"
            "Use a browser, or curl --compressed.\n"
            "Telemetry is uncompressed either way: GET /api/telemetry\n",
            HTTPD_RESP_USE_STRLEN);
    }

    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    return httpd_resp_send(req, (const char *)dashboard_gz_start,
                           dashboard_gz_end - dashboard_gz_start);
}

/* ppm and water temperature as JSON, or null. Both or neither: the node sets
 * its two fault bits together because TDS without a temperature is
 * uncompensated (RS485_PROTOCOL.md 4.5), so half a reading is never emitted. */
static void wq_json(char *ppm, size_t ppm_len, char *temp, size_t temp_len,
                    const wq_state_t *wq)
{
    if (!wq->fitted || wq->ppm == TDS_INVALID) {
        snprintf(ppm, ppm_len, "null");
        snprintf(temp, temp_len, "null");
        return;
    }
    snprintf(ppm, ppm_len, "%u", wq->ppm);
    snprintf(temp, temp_len, "%d.%d", wq->temp_deci_c / 10, abs(wq->temp_deci_c % 10));
}

/* The same pair as one line of English, for /cal.
 *
 * The dashboard gets ppm or nothing, which is right for a page you read at a
 * glance. Calibrating is the opposite job: every way this can fail lands as the
 * same "no reading", and telling them apart needs the RAW millivolts - the one
 * number the conversion refuses on and nothing had ever shown. Two probes in two
 * glasses of water read null for four different reasons here, and separating
 * them cost a bench session, a glass swap and a guess.
 *
 * So the mV and the water temperature print whenever the node has given them,
 * INCLUDING when the ppm was refused. That is the whole point of the line. */
static void wq_reading(char *out, size_t len, const wq_state_t *wq, bool online)
{
    char when[32] = "";
    if (wq->last_ok_us != 0) {
        snprintf(when, sizeof when, ", %ds ago", age_s(wq->last_ok_us));
    }

    if (wq->last_ok_us == 0 && !wq->fitted) {
        snprintf(out, len, online
            ? "no reading yet. Either the level is below the threshold below - the hub "
              "does not ask at all until it is - or no DS18B20 answered its presence "
              "pulse, which needs the 4k7 pullup on the node's D4"
            : "node offline");
        return;
    }
    if (!wq->fitted) {
        snprintf(out, len, "the node reports no usable pair%s: no DS18B20 presence pulse, "
                           "a failed scratchpad CRC, or exactly 85.0 C. TDS is refused with "
                           "it on purpose - it cannot be temperature compensated", when);
        return;
    }

    char t[16];
    snprintf(t, sizeof t, "%d.%d", wq->temp_deci_c / 10, abs(wq->temp_deci_c % 10));

    const char *why = "";
    if (wq->tds_mv == 0) {
        why = " - 0 mV is an absent probe or a power pin that is not driving, not pure water";
    } else if (wq->tds_mv > TDS_MV_MAX) {
        why = " - over the mV ceiling, too conductive to convert";
    } else if (wq->ppm == TDS_INVALID) {
        why = " - past the ppm ceiling, so the cubic would be arithmetic rather than a measurement";
    }

    char ppm[24];
    if (wq->ppm == TDS_INVALID) snprintf(ppm, sizeof ppm, "no ppm");
    else                        snprintf(ppm, sizeof ppm, "%u ppm", wq->ppm);

    snprintf(out, len, "%u mV at %s C &rarr; %s%s%s%s", wq->tds_mv, t, ppm, why, when,
             online ? (wq->live ? ", polling" : ", HELD - not being polled now") : ", node offline");
}

/* Deci-amps as JSON. Same rule as the pump amps: a channel with no clamp is -1
 * and must reach the page as null, not as 0.0. */
static void da_json(char *out, size_t n, int16_t da)
{
    if (da < 0) snprintf(out, n, "null");
    else        snprintf(out, n, "%d.%d", da / 10, da % 10);
}

/* [4.1,4.0,null] - the three clamp channels of a remote motor. */
static void phases_json(char *out, size_t n, const int16_t da[3])
{
    char a[12], b[12], c[12];
    da_json(a, sizeof a, da[0]); da_json(b, sizeof b, da[1]); da_json(c, sizeof c, da[2]);
    snprintf(out, n, "[%s,%s,%s]", a, b, c);
}

/* A node's firmware string is text from another device, and it lands both in
 * this JSON and in /cal's HTML. One quote in it breaks the document and the
 * dashboard silently drops to its demo simulator, so keep it to the characters a
 * version string actually uses. */
static void fw_word(char *out, size_t n, const char *fw)
{
    size_t o = 0;
    for (; fw[o] && o + 1 < n; o++) {
        char c = fw[o];
        out[o] = (c > 0x20 && c < 0x7f && !strchr("\"\\<>&'", c)) ? c : '?';
    }
    out[o] = '\0';
}

/* A node with no IP typed on /cal is not fitted; a node that has one and is not
 * answering is offline. The dashboard draws both as hatching and no value, which
 * is the honest rendering - a zero would look measured. */
static const char *gf_node_state(bool configured, bool online)
{
    return (configured && online) ? "ONLINE" : "OFFLINE";
}

/* Every browser asks for /favicon.ico on every page, unprompted, and an ESP-IDF
 * http server logs a warning for each miss:
 *
 *     W httpd_uri: URI '/favicon.ico' not found
 *     W httpd_txrx: httpd_resp_send_err: 404 Not Found
 *
 * Two warnings per page load, in a log whose whole value is that a warning in it
 * means something. Answering costs less than filtering: an inline SVG needs no
 * file, no SPIFFS, no binary blob in flash, and one route covers the dashboard,
 * /cal and anything added later - which a <link rel="icon"> in each page would
 * not.
 *
 * A drop, in the treated-water blue the dashboard already uses for permeate.
 */
static esp_err_t favicon_get(httpd_req_t *req)
{
    static const char ICON[] =
        "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 32 32'>"
        "<path d='M16 3C10 12 7 16 7 20a9 9 0 0 0 18 0c0-4-3-8-9-17z' fill='#2B8FD4'/>"
        "</svg>";
    httpd_resp_set_type(req, "image/svg+xml");
    /* A day: it never changes between reboots, and re-fetching it on every poll
     * of a page that refreshes once a second would be absurd. */
    httpd_resp_set_hdr(req, "Cache-Control", "max-age=86400");
    return httpd_resp_send(req, ICON, sizeof(ICON) - 1);
}

/*
 * 24 h of one-minute rows, oldest first, as a compact array-of-arrays:
 *   [t, rwt%, twt%, dos%, flags, hpp_dA, rwp_dA, ro_dC, bat_dC, sump%, bore_dA, smot_dA, util_dC]
 * -1 / null where there was no reading. ~60 KB at full depth, so it goes out in
 * chunks rather than through a static buffer. Read-only, no password, same as
 * /api/telemetry - this is what the dashboard draws its trend strip from.
 */
static esp_err_t history_get(httpd_req_t *req)
{
    char buf[1400];
    int n = snprintf(buf, sizeof(buf), "{\"period_s\":%d,\"rows\":[", HIST_PERIOD_S);
    httpd_resp_set_type(req, "application/json");

    hub_state_lock();
    uint16_t count = history_count();
    for (uint16_t i = 0; i < count; i++) {
        const hist_rec_t *r = history_at(i);
        char ro[8], bat[8], ut[8];
        if (r->ro_t == INT16_MIN) snprintf(ro, sizeof ro, "null"); else snprintf(ro, sizeof ro, "%d", r->ro_t);
        if (r->bat_t == INT16_MIN) snprintf(bat, sizeof bat, "null"); else snprintf(bat, sizeof bat, "%d", r->bat_t);
        if (r->util_t == INT16_MIN) snprintf(ut, sizeof ut, "null"); else snprintf(ut, sizeof ut, "%d", r->util_t);
        n += snprintf(buf + n, sizeof(buf) - n, "%s[%lu,%d,%d,%d,%u,%d,%d,%s,%s,%d,%d,%d,%s]",
                      i ? "," : "", (unsigned long)r->t, r->rwt, r->twt, r->dos, r->flags,
                      r->hpp_da, r->rwp_da, ro, bat, r->sump, r->bore_da, r->smot_da, ut);
        if (n > (int)sizeof(buf) - 100) {
            hub_state_unlock();
            if (httpd_resp_send_chunk(req, buf, n) != ESP_OK) return ESP_FAIL;
            n = 0;
            hub_state_lock();
            /* The ring may have advanced by one during the unlock; count is
             * re-read so we never run past the end, and one duplicated or
             * skipped minute is invisible on a 24 h strip. */
            count = history_count();
        }
    }
    hub_state_unlock();
    /* The day ledger rides along: [local_midnight, hpp_min, rwp_min, bore_min,
     * smot_min], oldest first, up to CAL_DAYS entries. Week and month totals
     * are sums over it. Positional, so the two ground-floor motors are
     * APPENDED - inserting them would silently redate every existing row. */
    n += snprintf(buf + n, sizeof(buf) - n, "],\"days\":[");
    const cal_day_t *d; uint16_t nd = cal_days(&d);
    for (uint16_t i = 0; i < nd; i++) {
        n += snprintf(buf + n, sizeof(buf) - n, "%s[%lu,%u,%u,%u,%u]", i ? "," : "",
                      (unsigned long)d[i].midnight, d[i].hpp_min, d[i].rwp_min,
                      d[i].bore_min, d[i].smot_min);
        if (n > (int)sizeof(buf) - 100) {   /* a five-field ledger row is ~30 chars */
            if (httpd_resp_send_chunk(req, buf, n) != ESP_OK) return ESP_FAIL;
            n = 0;
        }
    }
    n += snprintf(buf + n, sizeof(buf) - n, "]}");
    if (httpd_resp_send_chunk(req, buf, n) != ESP_OK) return ESP_FAIL;
    return httpd_resp_send_chunk(req, NULL, 0);
}

/* [up_s, kind, arg, a, b], oldest first. The dashboard turns kind into words and
 * up_s into a wall-clock time from the telemetry's uptime. */
static esp_err_t events_get(httpd_req_t *req)
{
    static char buf[EVENTS_N * 32 + 64];
    int n = snprintf(buf, sizeof(buf), "{\"events\":[");
    hub_state_lock();
    uint16_t count = events_count();
    for (uint16_t i = 0; i < count && n < (int)sizeof(buf) - 40; i++) {
        const event_t *e = event_at(i);
        n += snprintf(buf + n, sizeof(buf) - n, "%s[%lu,%u,%u,%u,%u]", i ? "," : "",
                      (unsigned long)e->up_s, e->kind, e->arg, e->a, e->b);
    }
    hub_state_unlock();
    n += snprintf(buf + n, sizeof(buf) - n, "]}");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, buf, n);
}

static esp_err_t telemetry_get(httpd_req_t *req)
{
    static char json[4900];   /* +200 quality, +420 run block, +900 ground floor, +100 light, +300 pump control */

    hub_state_lock();
    const hub_state_t *s = hub_state();

    /* A clamp that is not fitted, or a bias pedestal that is not there, gives
     * deci_amps < 0. That has to reach the page as null, not as 0.0: zero amps
     * is what an idle pump reads, so conflating "idle" with "not measured" would
     * make a missing clamp look like a stopped motor. Same rule as an
     * uncalibrated tank refusing to report a percentage. */
    char hpp_amps[12], rwp_amps[12];
    if (s->hpp.deci_amps < 0) {
        snprintf(hpp_amps, sizeof(hpp_amps), "null");
    } else {
        snprintf(hpp_amps, sizeof(hpp_amps), "%d.%d", s->hpp.deci_amps / 10, s->hpp.deci_amps % 10);
    }
    if (s->rwp.deci_amps < 0) {
        snprintf(rwp_amps, sizeof(rwp_amps), "null");
    } else {
        snprintf(rwp_amps, sizeof(rwp_amps), "%d.%d", s->rwp.deci_amps / 10, s->rwp.deci_amps % 10);
    }

    /* Same rule as the amps above, and it matters more here: 0 ppm is what
     * distilled water reads, so an unfitted or faulty probe reporting 0 would
     * look like the cleanest water the plant has ever made. null, not zero. */
    char rwt_ppm[12], twt_ppm[12], rwt_wt[12], twt_wt[12], rejection[12];
    wq_json(rwt_ppm, sizeof(rwt_ppm), rwt_wt, sizeof(rwt_wt), &s->rwt_wq);
    wq_json(twt_ppm, sizeof(twt_ppm), twt_wt, sizeof(twt_wt), &s->twt_wq);
    if (s->rejection_pct < 0) {
        snprintf(rejection, sizeof(rejection), "null");
    } else {
        snprintf(rejection, sizeof(rejection), "%d", s->rejection_pct);
    }

    /* Safe to interpolate into JSON unescaped: rs485_error_report() emits only
     * hex addresses, fixed command mnemonics, digits, '/' and spaces. If a new
     * command name ever contains a quote or a backslash, escape it here. */
    char rs485_failures[160];
    rs485_error_report(rs485_failures, sizeof(rs485_failures));

    /* null, not 0: 0 lux is a real reading (a moonless roof), and an absent
     * sensor must not look like the darkest night of the year. */
    char lux[12];
    bool light_live = s->rwt_online && s->roof_light.fitted;
    if (light_live) {
        snprintf(lux, sizeof(lux), "%lu", (unsigned long)s->roof_light.lux);
    } else {
        snprintf(lux, sizeof(lux), "null");
    }

    /* gf_apply() recomputes both motors' currents from the last good millivolts
     * on every cycle - its branch tests "the node ever answered", not "the node
     * is answering now", and motors.borewell has no state field of its own. So
     * an offline utility node kept publishing hours-old amps rendered exactly
     * like live ones, beside an "Offline" chip. Filtered here rather than in
     * gf_apply() because /cal deliberately wants the retained values. */
    bool util_live = s->utility_configured && s->utility_online;
    char bore_amps[12], smot_amps[12], bore_ph[40], smot_ph[40];
    char bore_imb[8], smot_imb[8];
    if (util_live) {
        da_json(bore_amps, sizeof bore_amps, s->borewell.deci_amps);
        da_json(smot_amps, sizeof smot_amps, s->sump_motor.deci_amps);
        phases_json(bore_ph, sizeof bore_ph, s->borewell.phase_da);
        phases_json(smot_ph, sizeof smot_ph, s->sump_motor.phase_da);
        snprintf(bore_imb, sizeof bore_imb, "%u", (unsigned)s->borewell.imbalance_pct);
        snprintf(smot_imb, sizeof smot_imb, "%u", (unsigned)s->sump_motor.imbalance_pct);
    } else {
        strcpy(bore_amps, "null"); strcpy(smot_amps, "null");
        strcpy(bore_ph,   "null"); strcpy(smot_ph,   "null");
        strcpy(bore_imb,  "null"); strcpy(smot_imb,  "null");
    }

    /* gf_apply() clears only pct and distance when the sump node stops
     * answering, so sump_pressure and sensor still hold what it last said. This
     * is the first field to read them, so the staleness is filtered here rather
     * than published: no node, no source. */
    bool sump_live = s->sump_configured && s->sump_online;
    const char *sump_sensor = !s->sump_configured ? "Not configured"
                            : (!s->sump_online ? "Offline" : sensor_word(s->sump.sensor));
    const char *sump_source = !sump_live ? "none" : (s->sump_pressure ? "pressure" : "ultrasonic");

    /* Pump-control view of the utility node: all defaults while it is not
     * answering, like the amps above. last_cmd came off the LAN, so it is
     * copied through a whitelist that cannot break the JSON. */
    uint16_t cf = util_live ? s->ctl.flags : 0;
    bool bore_act = util_live && s->ctl.bore_act, sump_act = util_live && s->ctl.sump_act;
    bool ctrl_node = util_live && s->ctl.ctrl_node;
    char last_cmd[sizeof s->ctl.last_cmd] = "";
    if (util_live) {
        size_t o = 0;
        for (const char *c = s->ctl.last_cmd; *c && o < sizeof last_cmd - 1; c++)
            if (isalnum((unsigned char)*c) || *c == ':' || *c == '_' || *c == '-') last_cmd[o++] = *c;
        last_cmd[o] = '\0';
    }
    const char *float_low = (!util_live || s->ctl.float_low < 0) ? "null" : (s->ctl.float_low ? "true" : "false");

    char sump_fw[16], util_fw[16];
    fw_word(sump_fw, sizeof sump_fw, s->sump_fw);
    fw_word(util_fw, sizeof util_fw, s->utility_fw);

    int n = snprintf(json, sizeof(json),
        "{"
        "\"sys\":{\"uptime_s\":%lld,\"epoch\":%lu,\"rssi\":%d,\"fw\":\"%s\",\"reset_reason\":\"%s\",\"heap_free\":%u,\"heap_min\":%u},"
        "\"rs485\":{\"online\":%d,\"total\":3,\"errors\":%lu,\"last_poll_ms\":%lu,"
          "\"failures\":\"%s\"},"
        "\"tanks\":{"
          "\"sump\":{\"pct\":%d,\"distance_mm\":%u,\"state\":\"%s\",\"sensor\":\"%s\",\"source\":\"%s\"},"
          "\"rwt\":{\"pct\":%d,\"distance_mm\":%u,\"state\":\"%s\",\"sensor\":\"%s\"},"
          "\"dosing\":{\"pct\":%d,\"distance_mm\":%u,\"state\":\"%s\",\"sensor\":\"%s\"},"
          "\"twt\":{\"pct\":%d,\"distance_mm\":%u,\"state\":\"%s\",\"sensor\":\"%s\"}"
        "},"
        "\"pumps\":{"
          "\"borewell\":{\"on\":%s,\"state\":\"%s\"},"
          "\"sump_motor\":{\"on\":%s,\"state\":\"%s\"},"
          "\"rwp\":{\"on\":%s,\"state\":\"ONLINE\"},"
          "\"hpp\":{\"on\":%s,\"state\":\"ONLINE\"}"
        "},"
        "\"quality\":{"
          "\"rwt\":{\"ppm\":%s,\"t\":%s,\"fitted\":%s,\"live\":%s,\"age_s\":%d},"
          "\"twt\":{\"ppm\":%s,\"t\":%s,\"fitted\":%s,\"live\":%s,\"age_s\":%d},"
          "\"rejection\":%s"
        "},"
        /* sump_floty and dos_lvl are null, not false. Neither contact is landed
         * on anything yet - the sump float is still on the NEC-49 and the
         * dosing level comes from the ultrasonic, not a float - and false
         * rendered as "Open" on the dashboard for both. That is the thing
         * WIRING.md 11.2 warns about in as many words: "Open" for a contact
         * nothing reads is a claim about the plant. null renders "No data".
         * When sump_floty is wired to node 0x06 (metered first, 11.4), this
         * becomes the %s the other two floats already use. */
        "\"aster\":{\"twt_floty\":%s,\"rwt_floty\":%s,\"sump_floty\":null,"
                   "\"dos_lvl\":null,\"rl1\":%s,\"rl2\":%s,\"alarm\":%s,\"lps\":%s,\"ro_control\":\"%s\",\"sump_control\":\"%s\"},"
        "\"env\":{"
          "\"ro_room\":{\"t\":%d.%d,\"rh\":%d.%d,\"state\":\"%s\",\"src\":\"SHT30 . I2C 0x44\",\"age_s\":%d},"
          "\"battery_room\":{\"t\":%d.%d,\"rh\":%d.%d,\"fan\":%s,\"state\":\"%s\",\"src\":\"SHT30 . Node 0x04\",\"age_s\":%d},"
          "\"utility_room\":{\"t\":%d.%d,\"rh\":%d.%d,\"state\":\"%s\",\"src\":\"SHT30 . Node 0x06\",\"age_s\":%d}"
        "},"
        "\"light\":{\"lux\":%s,\"dark\":%s,\"dark_below\":%u,\"state\":\"%s\","
                   "\"src\":\"OPT3004 . Node 0x02\",\"age_s\":%d},"
        "\"motors\":{"
          "\"hpp\":{\"amps\":%s,\"mv_lo\":%lu,\"mv_hi\":%lu},"
          "\"rwp\":{\"amps\":%s,\"mv_lo\":%lu,\"mv_hi\":%lu},"
          "\"borewell\":{\"amps\":%s,\"phases\":%s,\"imbalance_pct\":%s,\"running\":%s,"
                        "\"dry\":%s,\"dry_why\":%u,\"dry_at_deci_a\":%u,"
                        "\"ctl\":{\"flags\":%u,\"act\":%s,\"user_stop\":%s,\"last_cmd\":\"%s\"}},"
          "\"sump_motor\":{\"amps\":%s,\"phases\":%s,\"imbalance_pct\":%s,\"running\":%s,"
                        "\"ctl\":{\"flags\":%u,\"act\":%s,\"user_stop\":%s,\"last_cmd\":\"%s\"}},"
          "\"overcurrent\":%s,\"no_production\":%s"
        "},"
        "\"ground\":{\"float_low\":%s,\"ctrl_node\":%s},"
        "\"run\":{"
          "\"hpp\":{\"today_s\":%lu,\"starts\":%u,\"total_s\":%lu},"
          "\"rwp\":{\"today_s\":%lu,\"starts\":%u,\"total_s\":%lu},"
          "\"borewell\":{\"today_s\":%lu,\"starts\":%u,\"total_s\":%lu},"
          "\"sump_motor\":{\"today_s\":%lu,\"starts\":%u,\"total_s\":%lu},"
          "\"plant_lph\":%u,\"hpp_w\":%u,\"rwp_w\":%u,\"tariff_paise\":%u"
        "},"
        "\"nodes\":["
          "{\"id\":\"0x02\",\"role\":\"Raw Water\",\"link\":\"RS485\",\"state\":\"%s\",\"age_s\":%d},"
          "{\"id\":\"0x03\",\"role\":\"Treated Water\",\"link\":\"RS485\",\"state\":\"%s\",\"age_s\":%d},"
          "{\"id\":\"0x04\",\"role\":\"Battery Room\",\"link\":\"RS485\",\"state\":\"%s\",\"age_s\":%d},"
          "{\"id\":\"0x05\",\"role\":\"Sump\",\"link\":\"Wi-Fi\",\"state\":\"%s\",\"age_s\":%d,\"ip\":\"%s\",\"fw\":\"%s\"},"
          "{\"id\":\"0x06\",\"role\":\"Utility\",\"link\":\"Wi-Fi\",\"state\":\"%s\",\"age_s\":%d,\"ip\":\"%s\",\"fw\":\"%s\"}"
        "]"
        "}",
        esp_timer_get_time() / 1000000,
        /* 0 until SNTP has set the clock - same threshold as now_epoch(). */
        (unsigned long)(time(NULL) > 1700000000 ? time(NULL) : 0), wifi_rssi(),
        esp_app_get_description()->version, reset_word(),
        /* Both, because they answer different questions. free_heap bounces with
         * every HTTP response and says almost nothing on its own; the minimum
         * EVER seen since boot only moves one way, so a slow leak shows there
         * long before it shows as a reboot - which is the failure this hub would
         * otherwise announce by simply restarting one night. */
        (unsigned)esp_get_free_heap_size(), (unsigned)esp_get_minimum_free_heap_size(),
        (s->rwt_online ? 1 : 0) + (s->twt_online ? 1 : 0) + (s->battery_online ? 1 : 0),
        (unsigned long)rs485_error_count(), (unsigned long)s->last_cycle_ms,
        /* Empty string on a healthy bus. A plain string rather than nested JSON
         * on purpose: it is a diagnostic to read, not a series to chart, and the
         * dashboard shows it verbatim. */
        rs485_failures,

        s->sump.pct < 0 ? 0 : s->sump.pct, s->sump.distance_mm,
        sump_state_word(&s->sump, s->sump_configured, s->sump_online), sump_sensor, sump_source,
        s->rwt.pct < 0 ? 0 : s->rwt.pct, s->rwt.distance_mm,
        tank_state_word(&s->rwt, s->rwt_online), tank_sensor_word(&s->rwt),
        s->dosing.pct < 0 ? 0 : s->dosing.pct, s->dosing.distance_mm,
        tank_state_word(&s->dosing, true), sensor_word(s->dosing.sensor),
        s->twt.pct < 0 ? 0 : s->twt.pct, s->twt.distance_mm,
        tank_state_word(&s->twt, s->twt_online), tank_sensor_word(&s->twt),

        s->borewell.running ? "true" : "false",
        gf_node_state(s->utility_configured, s->utility_online),
        s->sump_motor.running ? "true" : "false",
        gf_node_state(s->utility_configured, s->utility_online),
        s->rwp.running ? "true" : "false",
        s->hpp.running ? "true" : "false",

        rwt_ppm, rwt_wt, s->rwt_wq.fitted ? "true" : "false",
        s->rwt_wq.live ? "true" : "false", age_s(s->rwt_wq.last_ok_us),
        twt_ppm, twt_wt, s->twt_wq.fitted ? "true" : "false",
        s->twt_wq.live ? "true" : "false", age_s(s->twt_wq.last_ok_us),
        rejection,

        s->twt_float_closed ? "true" : "false",
        /* true closed, false open, null NOT WIRED. The node's optocoupler is
         * unfitted by default, so flattening the -1 to false shipped "Open" -
         * a definite statement about a contact nothing is reading. */
        s->rwt_floty < 0 ? "null" : (s->rwt_floty ? "true" : "false"),
        s->rl1_active ? "true" : "false",
        s->rl2_active ? "true" : "false",
        s->alarm_active ? "true" : "false",
        s->lps_active ? "true" : "false",
        tctl_word(s->twt_ctl_why, s->twt_ctl_quiet),
        tctl_word(s->sump_ctl_why, false),

        s->ro_room.temp_deci_c / 10, abs(s->ro_room.temp_deci_c % 10),
        s->ro_room.hum_deci_pct / 10, s->ro_room.hum_deci_pct % 10,
        s->ro_room.fault ? "SENSOR_ERROR" : link_word(s->ro_room.last_ok_us, true),
        age_s(s->ro_room.last_ok_us),

        s->battery_room.temp_deci_c / 10, abs(s->battery_room.temp_deci_c % 10),
        s->battery_room.hum_deci_pct / 10, s->battery_room.hum_deci_pct % 10,
        s->fan_on ? "true" : "false",
        !s->battery_online ? "OFFLINE"
                           : (s->battery_room.fault ? "SENSOR_ERROR"
                                                    : link_word(s->battery_room.last_ok_us, true)),
        age_s(s->battery_room.last_ok_us),

        s->utility_room.temp_deci_c / 10, abs(s->utility_room.temp_deci_c % 10),
        s->utility_room.hum_deci_pct / 10, s->utility_room.hum_deci_pct % 10,
        !s->utility_online ? "OFFLINE"
                           : (s->utility_room.fault ? "SENSOR_ERROR" : "ONLINE"),
        age_s(s->utility_room.last_ok_us),

        lux, light_live && s->dark_outside ? "true" : "false",
        (unsigned)cal_dark_lux(),
        !s->rwt_online ? "OFFLINE" : (s->roof_light.fitted ? "ONLINE" : "SENSOR_ERROR"),
        age_s(s->roof_light.last_ok_us),

        hpp_amps, (unsigned long)s->hpp.mv_lo, (unsigned long)s->hpp.mv_hi,
        rwp_amps, (unsigned long)s->rwp.mv_lo, (unsigned long)s->rwp.mv_hi,
        bore_amps, bore_ph, bore_imb,
        s->borewell.running ? "true" : "false",
        /* dry_at_deci_a is the configured threshold, not the reading: it is 0
         * when the detector is off, which is how the dashboard tells "not dry"
         * from "never armed". The reading is already in "amps" above. */
        s->bore_dry ? "true" : "false",
        (unsigned)s->bore_dry_why,
        (unsigned)cal_ct(CAL_CT_BORE)->dry_deci_amps,
        (unsigned)cf, bore_act ? "true" : "false",
        (cf & GF_CTL_F_USER_STOP_BORE) ? "true" : "false", last_cmd,
        smot_amps, smot_ph, smot_imb,
        s->sump_motor.running ? "true" : "false",
        (unsigned)cf, sump_act ? "true" : "false",
        (cf & GF_CTL_F_USER_STOP_SUMP) ? "true" : "false", last_cmd,
        s->overcurrent ? "true" : "false",
        s->no_production ? "true" : "false",
        float_low, ctrl_node ? "true" : "false",

        (unsigned long)s->hpp_run_today_s, (unsigned)s->hpp_starts_today, (unsigned long)s->hpp_run_total_s,
        (unsigned long)s->rwp_run_today_s, (unsigned)s->rwp_starts_today, (unsigned long)s->rwp_run_total_s,
        (unsigned long)s->bore_run_today_s, (unsigned)s->bore_starts_today, (unsigned long)s->bore_run_total_s,
        (unsigned long)s->smot_run_today_s, (unsigned)s->smot_starts_today, (unsigned long)s->smot_run_total_s,
        (unsigned)cal_plant_lph(), (unsigned)cal_motor_w(CAL_CT_HPP), (unsigned)cal_motor_w(CAL_CT_RWP),
        (unsigned)cal_tariff_paise(),

        link_word(s->rwt.last_ok_us, s->rwt_online), age_s(s->rwt.last_ok_us),
        link_word(s->twt.last_ok_us, s->twt_online), age_s(s->twt.last_ok_us),
        link_word(s->battery_room.last_ok_us, s->battery_online), age_s(s->battery_room.last_ok_us),

        gf_node_state(s->sump_configured, s->sump_online),
        age_s(s->sump_last_us), cal_gf_ip(CAL_GF_SUMP), sump_fw,
        gf_node_state(s->utility_configured, s->utility_online),
        age_s(s->utility_last_us), cal_gf_ip(CAL_GF_UTIL), util_fw);

    hub_state_unlock();

    if (n < 0 || n >= (int)sizeof(json)) {
        ESP_LOGE(TAG, "telemetry buffer too small (%d)", n);
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, json, n);
}

/* ------------------------------------------------------- calibration page */

/* ----------------------------------------------------------------- console */

/*
 * One scratch buffer, shared by /cal and /logs.
 *
 * They had 18 kB and 4 kB of their own, which is 4 kB of DRAM held for the life
 * of the hub so that two pages which cannot run at the same time could each have
 * their own. esp_http_server dispatches one handler at a time - logs_get()
 * already depended on that for its snapshot - so the second buffer bought
 * nothing. On a board whose measured heap_min at first provisioning was 11,148
 * bytes, 4 kB is not a rounding error.
 *
 * If that config ever gains a second worker task, these two need separating
 * again, or a lock.
 */
#define WEB_SCRATCH_BYTES 18432
static char s_scratch[WEB_SCRATCH_BYTES];

/*
 * The console, in a browser, refreshing itself.
 *
 * Its own page rather than a panel on /cal: making it live means a meta refresh,
 * and a page that reloads every three seconds is a page you cannot type a
 * password into. /cal links here instead, which costs one tap and keeps both
 * pages doing one thing.
 *
 * Behind the password. A console prints SSIDs, addresses and the node's own
 * diagnostics, which is exactly the reconnaissance the AP passphrase is there to
 * withhold.
 */
static esp_err_t logs_get(httpd_req_t *req)
{
    /* Static, not on the stack: httpd gets 6 kB and this is 4. Safe as a single
     * buffer because esp_http_server runs one handler at a time - if that config
     * ever gains a second worker task, this needs a lock. */
    char *const snap = s_scratch;
    size_t n = log_tap_snapshot(snap, WEB_SCRATCH_BYTES);

    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_sendstr_chunk(req,
        "<!doctype html><meta charset=utf-8>"
        "<meta name=viewport content='width=device-width,initial-scale=1'>"
        "<meta http-equiv=refresh content=3>"
        "<title>RO Hub console</title>"
        "<style>body{font:12px/1.45 ui-monospace,Menlo,Consolas,monospace;margin:0;"
        "padding:10px;background:#101418;color:#dde}a{color:#7cf}"
        "pre{white-space:pre-wrap;overflow-wrap:anywhere;margin:8px 0 0}"
        "</style>"
        "<a href='/cal'>&larr; back to /cal</a> &middot; reloading every 3 s "
        "&middot; newest at the bottom<pre>");

    /* Escaped on the way out rather than into a second buffer: 4 kB of log is
     * 20 kB once every character becomes an entity, and none of that needs to
     * exist at once. Inside <pre> only these three matter. */
    char chunk[257];
    size_t c = 0;
    for (size_t i = 0; i < n; i++) {
        const char *e;
        switch (snap[i]) {
            case '<': e = "&lt;";  break;
            case '>': e = "&gt;";  break;
            case '&': e = "&amp;"; break;
            default:  e = NULL;    break;
        }
        size_t need = e ? strlen(e) : 1;
        if (c + need >= sizeof(chunk)) {
            chunk[c] = '\0';
            httpd_resp_sendstr_chunk(req, chunk);
            c = 0;
        }
        if (e) {
            memcpy(chunk + c, e, need);
            c += need;
        } else {
            chunk[c++] = snap[i];
        }
    }
    if (c > 0) {
        chunk[c] = '\0';
        httpd_resp_sendstr_chunk(req, chunk);
    }

    if (n == 0) {
        httpd_resp_sendstr_chunk(req, "(nothing logged yet)");
    }
    httpd_resp_sendstr_chunk(req, "</pre>");
    return httpd_resp_sendstr_chunk(req, NULL);   /* NULL ends a chunked response */
}

/* ------------------------------------------------------------ Wi-Fi scan */

/*
 * What the radio last heard, strongest first.
 *
 * Cached rather than scanned on every /cal load, because a blocking all-channel
 * scan costs a few seconds and /cal is the page somebody reloads twenty times
 * while calibrating a tank. It refreshes only when the Scan button is pressed,
 * so the common path pays nothing and the list carries its own age.
 */
#define SCAN_MAX 12

typedef struct {
    char   ssid[33];
    int8_t rssi;
    bool   open;
} scan_ap_t;

static scan_ap_t s_scan[SCAN_MAX];
static int       s_scan_n;
static int64_t   s_scan_us;

static void wifi_scan_refresh(void)
{
    /* Blocking. This runs on the httpd task and will hold it for a few seconds,
     * which is why it is behind a button and not the page load. Scanning also
     * hops the radio off the AP's channel, so anybody reading this over RO-HUB
     * sees the page stall - said so in the help text rather than left to
     * surprise somebody on a roof. */
    wifi_scan_config_t cfg = { .show_hidden = false };
    if (esp_wifi_scan_start(&cfg, true) != ESP_OK) {
        return;                       /* keep the previous list rather than blanking it */
    }

    uint16_t got = 0;
    esp_wifi_scan_get_ap_num(&got);
    s_scan_n = 0;
    s_scan_us = esp_timer_get_time();
    if (got == 0) {
        return;
    }
    if (got > 24) got = 24;

    /* Heap for the few milliseconds this takes, not 2 kB of BSS held for the
     * life of a hub to serve a button pressed about twice a year. */
    wifi_ap_record_t *recs = calloc(got, sizeof(*recs));
    if (recs == NULL) {
        return;
    }
    if (esp_wifi_scan_get_ap_records(&got, recs) != ESP_OK) {
        free(recs);
        return;
    }

    for (uint16_t i = 0; i < got && s_scan_n < SCAN_MAX; i++) {
        if (recs[i].ssid[0] == '\0') {
            continue;                 /* hidden, and show_hidden is off anyway */
        }
        char ssid[33];
        snprintf(ssid, sizeof(ssid), "%.32s", (const char *)recs[i].ssid);

        /* One name on several APs and both bands is the normal case in this
         * building - eight access points, most of them sharing an SSID. Keep the
         * strongest sighting; a list with the same name six times is useless on
         * a phone. */
        int dup = -1;
        for (int j = 0; j < s_scan_n; j++) {
            if (strcmp(s_scan[j].ssid, ssid) == 0) { dup = j; break; }
        }
        if (dup >= 0) {
            if (recs[i].rssi > s_scan[dup].rssi) s_scan[dup].rssi = recs[i].rssi;
            continue;
        }

        snprintf(s_scan[s_scan_n].ssid, sizeof(s_scan[s_scan_n].ssid), "%s", ssid);
        s_scan[s_scan_n].rssi = recs[i].rssi;
        s_scan[s_scan_n].open = (recs[i].authmode == WIFI_AUTH_OPEN);
        s_scan_n++;
    }
    free(recs);

    /* Sorted here rather than trusted from the driver. IDF does return records
     * by descending RSSI, and the ceiling of relying on that is the SCAN_MAX cut
     * above: if it ever stopped, a strong AP sitting past the first twelve
     * unique names would be dropped before this sort ever saw it. Twelve slots
     * against eight access points, so that is a ceiling nothing here reaches.
     *
     * Insertion sort because s_scan_n is at most 12 and qsort plus a comparator
     * costs more to read than it saves. */
    for (int i = 1; i < s_scan_n; i++) {
        scan_ap_t k = s_scan[i];
        int j = i - 1;
        while (j >= 0 && s_scan[j].rssi < k.rssi) {
            s_scan[j + 1] = s_scan[j];
            j--;
        }
        s_scan[j + 1] = k;
    }

    ESP_LOGI(TAG, "Wi-Fi scan: %d network%s", s_scan_n, s_scan_n == 1 ? "" : "s");
}

/*
 * Escape into HTML text content.
 *
 * Exactly one string on this page is written by somebody who is not already
 * holding the /cal password: the stored SSID. It has two writers and they are
 * not equally trusted - cal_wifi_post() is behind gate(), but BLE provisioning
 * takes the hardcoded PoP in app_main.c instead. So an SSID is attacker-supplied
 * text as far as this page is concerned, and an SSID of "<script>..." would run
 * in the origin that can POST to /api/cal/relay. An energised relay is a stopped
 * plant (WIRING.md 7.2), so this is not a cosmetic escape.
 *
 * Everything else interpolated here is firmware-generated - link state, an IP
 * built with IPSTR, labels from string literals - and none of it can carry a
 * '<'. The GF addresses go through cal_set_gf_ip(), which accepts only
 * a.b.c.d[:port] and so cannot contain a quote to break out of an attribute.
 *
 * Not fw_word(), which is the other sanitiser in this file and was considered
 * first: it substitutes '?' for anything outside a narrow ASCII set. Correct for
 * a version string, wrong here - an SSID legitimately contains spaces, quotes
 * and UTF-8, and "Vamsi?s WiFi" on the one page you reach when the network is
 * down defeats the purpose of printing the SSID at all. Lossy there, lossless
 * here, and both are needed.
 */
static void html_escape(char *out, size_t out_len, const char *in)
{
    size_t o = 0;
    for (; *in && o + 1 < out_len; in++) {
        const char *rep;
        switch (*in) {
            case '<':  rep = "&lt;";   break;
            case '>':  rep = "&gt;";   break;
            case '&':  rep = "&amp;";  break;
            case '"':  rep = "&quot;"; break;
            case '\'': rep = "&#39;";  break;
            default:   rep = NULL;     break;
        }
        if (rep == NULL) {
            out[o++] = *in;
            continue;
        }
        size_t l = strlen(rep);
        /* Stop on a whole entity rather than emitting half of one - a trailing
         * "&lt" would swallow the markup that follows it. */
        if (o + l + 1 > out_len) {
            break;
        }
        memcpy(out + o, rep, l);
        o += l;
    }
    out[o] = '\0';
}

/* Append to the /cal page. On truncation n sticks at WEB_SCRATCH_BYTES, so
 * every later append is handed size 0 and the end-of-page guard sends a 500. */
#define PAGE_APPEND(...) do {                                                   \
        int w_ = snprintf(page + n, WEB_SCRATCH_BYTES - n, __VA_ARGS__);       \
        n = (w_ < 0 || n + w_ >= (int)WEB_SCRATCH_BYTES) ? (int)WEB_SCRATCH_BYTES : n + w_; \
    } while (0)

static esp_err_t cal_get(httpd_req_t *req)
{
    /* 8 K, not 4 K. The page was 4027 bytes against a 4096 buffer before the relay
     * test was added - 69 bytes of headroom, and one more sentence anywhere would
     * have tipped it. The guard at the end catches only the FIRST truncation and
     * only after the fact: `n` is snprintf's would-have-written length, so once
     * it passed WEB_SCRATCH_BYTES the `WEB_SCRATCH_BYTES - n` argument to every later call
     * underflowed to a huge size_t and those writes ran past the end of the
     * buffer. PAGE_APPEND now pins n at WEB_SCRATCH_BYTES on overflow, so later
     * appends get size 0 and write nothing, and the guard turns it into a 500.
     * Keep the headroom anyway - a 500 is still a broken page. Static, so BSS
     * rather than stack. */
    char *const page = s_scratch;   /* shared with /logs - see WEB_SCRATCH_BYTES */
    int n = 0;

    PAGE_APPEND(
        "<!doctype html><meta charset=utf-8>"
        "<meta name=viewport content='width=device-width,initial-scale=1'>"
        "<title>RO Hub calibration</title>"
        "<style>body{font:15px/1.5 system-ui,sans-serif;margin:0 auto;padding:16px;max-width:44rem}"
        "h2{margin:0 0 4px}h3{margin:20px 0 6px}input{padding:4px;font:inherit}"
        "form{margin:6px 0}small{color:#666}fieldset{border:1px solid #ccc;border-radius:6px;margin:10px 0}fieldset{scroll-margin-top:12px}"
        "</style>"
        "<h2>RO Hub calibration</h2>"
        "<p><small>Distances are transducer face to liquid surface, in millimetres. "
        "Fill or empty the tank, read the live figure, then save it. Every value is "
        "range-checked before it is stored. "
        "<a href='/logs'>Console log</a> &mdash; live, for when something is wrong "
        "and the answer is not on this page.</small></p>");

    /*
     * Wi-Fi first on the page, deliberately.
     *
     * The one time this fieldset matters you are standing on a roof holding a
     * phone joined to RO-HUB, because the router is exactly what you cannot
     * reach. Scrolling past four calibration sections to find the control that
     * gets the hub back on the LAN is the wrong default, and calibration is the
     * thing you came up here with time for.
     */
    {
        wifi_ap_record_t ap;
        bool linked = (esp_wifi_sta_get_ap_info(&ap) == ESP_OK);

        /* sta.ssid is a 32-byte field that need not be NUL-terminated, hence
         * the precision. */
        wifi_config_t wc = { 0 };
        char ssid[40] = "none stored";
        if (esp_wifi_get_config(WIFI_IF_STA, &wc) == ESP_OK && wc.sta.ssid[0]) {
            snprintf(ssid, sizeof(ssid), "%.32s", (const char *)wc.sta.ssid);
        }

        char ip_s[16] = "-";
        esp_netif_ip_info_t ipi;
        esp_netif_t *sta_if = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
        if (sta_if && esp_netif_get_ip_info(sta_if, &ipi) == ESP_OK && ipi.ip.addr != 0) {
            snprintf(ip_s, sizeof(ip_s), IPSTR, IP2STR(&ipi.ip));
        }

        /* Worst case is every one of 32 characters becoming "&quot;": 6x + NUL. */
        char ssid_html[200];
        html_escape(ssid_html, sizeof(ssid_html), ssid);

        /* Said out loud on the page rather than left to be remembered: the
         * shipped passphrase is in the repository, so "still the default" is a
         * fact worth reading off the screen. */
        bool ap_default = (strcmp(cal_ap_password(), AP_PASS) == 0);

        char link_s[48];
        if (linked) {
            snprintf(link_s, sizeof(link_s), "connected, %d dBm", ap.rssi);
        } else {
            snprintf(link_s, sizeof(link_s), "NOT connected");
        }

        PAGE_APPEND(
            "<fieldset id=wifi><legend>Wi-Fi</legend>"
            "<p><b>%s</b> &middot; SSID <code>%s</code> &middot; IP <code>%s</code></p>"
            "<form method=post action='/api/cal/wifi' style='display:inline'>"
            "<input type=hidden name=go value=1><button>Reconnect</button></form> "
            "<form method=post action='/api/cal/scan' style='display:inline'>"
            "<input type=hidden name=go value=1><button>Scan</button></form>",
            link_s, ssid_html, ip_s);

        PAGE_APPEND(
            "<form method=post action='/api/cal/wifi'>");
        if (s_scan_n > 0) {
            PAGE_APPEND(
                "<select name=ssid><option value=''>&mdash; pick a network &mdash;</option>");
            for (int i = 0; i < s_scan_n; i++) {
                /* A scanned SSID is a string a stranger within radio range chose,
                 * and it goes into an attribute as well as into text. html_escape()
                 * turns the quote into &#39; so it cannot close value='...'. */
                char e[200];
                html_escape(e, sizeof(e), s_scan[i].ssid);
                PAGE_APPEND(
                    "<option value='%s'>%s &middot; %d dBm%s</option>",
                    e, e, s_scan[i].rssi, s_scan[i].open ? " &middot; OPEN" : "");
            }
            PAGE_APPEND( "</select> or type ");
        } else {
            PAGE_APPEND( "SSID ");
        }
        PAGE_APPEND(
            "<input name=ssid_other size=14 maxlength=32> "
            "password <input name=pass type=password size=16 maxlength=63> "
            "<button>Join</button></form>");

        if (s_scan_n > 0) {
            PAGE_APPEND(
                "<p><small>%d network%s, strongest first, scanned %lu s ago. A typed "
                "name wins over the list, which is how you reach a hidden one."
                "</small></p>",
                s_scan_n, s_scan_n == 1 ? "" : "s",
                (unsigned long)((esp_timer_get_time() - s_scan_us) / 1000000));
        }

        PAGE_APPEND(
            "<p><small><b>Reconnect</b> retries the credentials already stored and "
            "changes nothing else. That is the fix for the failure this page exists "
            "for: the hub boots faster than the access point, finds no network, "
            "gives up, and never tries again &mdash; so the SSID is fine and "
            "nothing needs retyping. Try it before you touch anything else."
            "<br><b>Scan</b> takes a few seconds and the page will sit there while "
            "it runs; the radio leaves the AP's channel to sweep, so over "
            "<code>%s</code> expect a stall and possibly one reload."
            "<br><b>Join</b> replaces the stored credentials and connects. They "
            "persist across a reboot. Neither button re-provisions over BLE, which "
            "wipes the credentials and the pairing to fix a hub that had merely "
            "stopped retrying."
            "<br>If you are reading this over <code>%s</code>, expect the page to "
            "drop for a few seconds after a successful join: the hub's own AP "
            "follows the station onto the router's channel. Rejoin "
            "<code>%s</code> and reload.</small></p>"
            "<h3>Hub AP password</h3>"
            "<form method=post action='/api/cal/ap_pass'>"
            "new <input name=ap_pass type=password size=18 minlength=8 maxlength=63> "
            "<button>Change</button></form>"
            "<p><small>The passphrase for <code>%s</code>, the hub's own network &mdash; "
            "not the password for this page. <b>%s</b> 8&ndash;63 characters, WPA2. "
            "It applies immediately, so if you are reading this over <code>%s</code> "
            "you will be dropped the moment you press Change: rejoin with the new "
            "one. It is stored in NVS and survives a reflash.</small></p></fieldset>",
            AP_SSID, AP_SSID, AP_SSID,
            AP_SSID,
            ap_default ? "Currently the shipped default, which is published in the "
                         "firmware source - change it."
                       : "Changed from the shipped default.",
            AP_SSID);
    }

    hub_state_lock();
    const hub_state_t *s = hub_state();
    uint16_t live[CAL_TANK_COUNT]     = { s->rwt.distance_mm, s->twt.distance_mm, s->dosing.distance_mm, s->sump.distance_mm };
    int16_t  live_pct[CAL_TANK_COUNT] = { s->rwt.pct, s->twt.pct, s->dosing.pct, s->sump.pct };
    /* The CLAMP's bias midpoint, from the guard inside ct_read_deci_amps(). This
     * used to be s->hpp.mv_lo/mv_hi, which is the 240 V opto window off a
     * different pin - so an idle pump made this page print "pedestal 3129 mV"
     * beside help text saying anything but ~1650 mV means the breakout is wrong.
     * It accused a healthy board every time nothing was running, and said
     * "reading live" on the same line while doing it. */
    uint32_t ct_mid[CAL_CT_COUNT] = { s->hpp.ct_mid_mv, s->rwp.ct_mid_mv, 0, 0 };
    int16_t  ct_a[CAL_CT_COUNT]  = { s->hpp.deci_amps, s->rwp.deci_amps, s->borewell.deci_amps, s->sump_motor.deci_amps };
    int16_t  ct_ph[CAL_CT_COUNT][3] = {{0}};
    memcpy(ct_ph[CAL_CT_BORE], s->borewell.phase_da, sizeof(ct_ph[0]));
    memcpy(ct_ph[CAL_CT_SUMP], s->sump_motor.phase_da, sizeof(ct_ph[0]));
    bool sump_pressure = s->sump_pressure, sump_online = s->sump_online, util_online = s->utility_online;
    /* By value, for the same reason as the firmware strings below: the lock goes
     * away before the water-quality fieldset is built. */
    wq_state_t wq[2]    = { s->rwt_wq, s->twt_wq };
    bool       wq_up[2] = { s->rwt_online, s->twt_online };
    /* Copied, not pointed at: the lock is released two lines down and the poll
     * task rewrites these strings on every cycle. */
    char s_sump_fw[16], s_util_fw[16];
    fw_word(s_sump_fw, sizeof s_sump_fw, s->sump_fw);
    fw_word(s_util_fw, sizeof s_util_fw, s->utility_fw);
    hub_state_unlock();

    PAGE_APPEND( "<fieldset id=tanks><legend>Tank levels</legend>");
    for (int i = 0; i < CAL_TANK_COUNT; i++) {
        const cal_tank_cfg_t *c = cal_tank(i);

        /* Show the percentage the CURRENT calibration produces, not just whether
         * one exists. Calibrating means typing two numbers while looking at a
         * tank, and the only useful feedback is "does that percentage match what
         * I can see". "measured" told you nothing. */
        char pctbuf[24];
        if (live[i] == 0) {
            snprintf(pctbuf, sizeof(pctbuf), "no echo");
        } else if (live_pct[i] < 0) {
            snprintf(pctbuf, sizeof(pctbuf), "no level - out of range");
        } else {
            snprintf(pctbuf, sizeof(pctbuf), "%d %%", live_pct[i]);
        }

        /* The sump has two possible sources and the shunt that picks one is on
         * the node, not here - so say which one the reading came from rather
         * than leaving somebody on a roof to guess. */
        const char *src = "";
        if (i == CAL_TANK_SUMP) {
            src = !sump_online ? " (node offline)" : (sump_pressure ? " (4-20 mA loop)" : " (ultrasonic)");
        }

        PAGE_APPEND(
            "<h3>%s</h3><p>live <b>%u mm</b> &rarr; <b>%s</b>%s"
            "<br><small>full and empty are both distances from the transducer FACE "
            "to the water. Measure straight down. <b>full</b> must be at least "
            "%d mm or the top of the scale is inside the blind zone.</small></p>"
            "<form method=post action='/api/cal/tank'>"
            "<input type=hidden name=tank value='%s'>"
            "full <input name=full size=6 value='%u'> "
            "empty <input name=empty size=6 value='%u'> ",
            cal_tank_label(i), live[i], pctbuf, src, BLIND_ZONE_MM,
            cal_tank_key(i), c->full_mm, c->empty_mm);
        if (i == CAL_TANK_SUMP) {
            PAGE_APPEND(
                "transducer range mm <input name=range size=6 value='%u'> ", c->press_range_mm);
        }
        PAGE_APPEND( "<button>Save</button></form>");
    }
    PAGE_APPEND(
        "<p><small>Empty must be a longer distance than full, and full must be "
        "outside the %d mm blind zone. Sump: transducer range is the 4-20 mA "
        "sensor's full scale in mm, 0 when the ultrasonic is fitted; the node's "
        "J-PRESS shunt decides which one it reads.</small></p></fieldset>", BLIND_ZONE_MM);

    PAGE_APPEND( "<fieldset id=clamps><legend>Current clamps</legend>");
    for (int i = 0; i < CAL_CT_COUNT; i++) {
        const cal_ct_cfg_t *c = cal_ct(i);

        /* The hub's own clamps read one conductor off an ADC it owns, so the
         * useful feedback there is the bias pedestal. The remote pair has three
         * channels on another board: the per-phase amps are what tells you a
         * clamp is on backwards or not on at all. */
        /* 160, not 64: the pedestal line now names the band it failed against
         * instead of just saying "none", and that sentence does not fit in 64.
         * -Werror=format-truncation catches this at build time - it is why the
         * figure is sized against the longest branch rather than the typical
         * one, since %lu alone can be 10 digits. */
        char reading[160];
        if (i >= CAL_CT_BORE) {
            char p[40], a[3][8];
            for (int k = 0; k < 3; k++) {
                if (ct_ph[i][k] < 0) snprintf(a[k], sizeof a[k], "--");
                else snprintf(a[k], sizeof a[k], "%d.%d", ct_ph[i][k] / 10, ct_ph[i][k] % 10);
            }
            snprintf(p, sizeof p, "%s / %s / %s A", a[0], a[1], a[2]);
            snprintf(reading, sizeof reading, "%s%s%s", util_online ? "" : "node offline; last ",
                     i == CAL_CT_SUMP ? "common / start / run " : "phases ", p);
        } else {
            if (ct_mid[i] == 0) {
                snprintf(reading, sizeof reading,
                         "pedestal not sampled yet &mdash; one clamp is read per poll cycle");
            } else {
                snprintf(reading, sizeof reading, "pedestal %lu mV, reading %s",
                         (unsigned long)ct_mid[i],
                         ct_a[i] < 0 ? "none &mdash; that pedestal is outside "
                                       "1250-2050 mV, so no current can be trusted" : "live");
            }
        }

        PAGE_APPEND(
            "<h3>%s</h3><p>%s</p>"
            "<form method=post action='/api/cal/ct'>"
            "<input type=hidden name=ct value='%s'>"
            "A per V <input name=apv size=6 value='%u.%02u'> "
            "turns <input name=turns size=3 value='%u'> "
            "run A <input name=run size=5 value='%u.%u'> "
            "trip A <input name=oc size=5 value='%u.%u'> "
            "<button>Save</button></form>",
            cal_ct_label(i), reading, cal_ct_key(i),
            c->amps_per_volt_x100 / 100, c->amps_per_volt_x100 % 100, c->turns,
            c->run_deci_amps / 10, c->run_deci_amps % 10,
            c->oc_deci_amps / 10, c->oc_deci_amps % 10);

        /* Only the borewell has a dry threshold: it is the one motor here that
         * can be energised with nothing to lift. Its own form, because the
         * figure comes from a different observation than the other four - you
         * cannot derive it from a nameplate, only from watching the bore fail. */
        if (i == CAL_CT_BORE) {
            PAGE_APPEND(
                "<form method=post action='/api/cal/ct_dry'>"
                "dry below A <input name=dry size=5 value='%u.%u'> "
                "<button>Save</button> "
                "<small>%s</small></form>"
                "<p><small>A submersible with no water to lift draws far less "
                "current than a loaded one, and that drop is how a dry bore is "
                "caught in seconds. There is no default worth shipping &mdash; "
                "<b>0 switches it off</b>, which is how it leaves the factory. "
                "Set it to roughly 70%% of the loaded current you see above "
                "while the bore is healthy; it must sit between run A and trip "
                "A. Dry-run detection now runs on the utility node, and the dry "
                "threshold set here is pushed to it. When it trips, the event log "
                "records the exact current &mdash; that is the number to put here.</small></p>",
                c->dry_deci_amps / 10, c->dry_deci_amps % 10,
                c->dry_deci_amps == 0 ? "off" : "armed");
        }
    }
    PAGE_APPEND(
        "<p><small>An SCT-013-030 is nominally 30 A per volt, but two-point "
        "calibrate against a clamp meter: this is a trend instrument and "
        "consistency matters more than absolute accuracy. <b>Turns</b> is how many "
        "times the conductor passes through the jaws &mdash; the reading divides by "
        "it. A pedestal that is not ~1650 mV means the breakout is not right, and "
        "no current will be reported at all. <b>Run A</b>: the borewell has no "
        "contact of its own, so it is running when its highest phase is above "
        "this. Borewell and sump motor share one calibration across their three "
        "channels.</small></p></fieldset>");

    PAGE_APPEND(
        "<fieldset id=fan><legend>Battery room fan</legend>"
        "<form method=post action='/api/cal/fan'>"
        "on above <input name=on size=5 value='%u.%u'> &deg;C, "
        "off below <input name=off size=5 value='%u.%u'> &deg;C "
        "<button>Save</button></form>"
        "<p><small>%d.%d&ndash;%d.%d &deg;C, and ON must be at least %d.%d &deg;C "
        "above OFF. If this hub goes quiet for five minutes the node falls back to "
        "its own hotter backstop.</small></p></fieldset>",
        cal_fan_on_deci_c() / 10, cal_fan_on_deci_c() % 10,
        cal_fan_off_deci_c() / 10, cal_fan_off_deci_c() % 10,
        FAN_LIMIT_LOW_DECI / 10, FAN_LIMIT_LOW_DECI % 10,
        FAN_LIMIT_HIGH_DECI / 10, FAN_LIMIT_HIGH_DECI % 10,
        FAN_MIN_HYST_DECI / 10, FAN_MIN_HYST_DECI % 10);

    PAGE_APPEND(
        "<fieldset id=twtc><legend>RO control (TWT)</legend>"
        "<p>Now: <b>%s</b></p>"
        "<form method=post action='/api/cal/twtc'>"
        "<label><input type=checkbox name=en value=1%s> hub controls RO production</label><br>"
        "quiet hours from <input name=qs size=3 value='%u'> to <input name=qe size=3 value='%u'> h "
        "<button>Save</button></form>"
        "<p><small>Day: start at the low switch, stop at high. Quiet hours: start only at "
        "dead low, stop at low. Relay 1 must be wired COM/NO on TWT FLOTY with the float "
        "lifted. With control OFF the plant cannot run - put the float back to bypass the "
        "hub (WIRING.md 7.2).</small></p></fieldset>",
        tctl_word(s->twt_ctl_why, s->twt_ctl_quiet),
        cal_twtc_enabled() ? " checked" : "",
        (unsigned)cal_twtc_quiet_start(), (unsigned)cal_twtc_quiet_end());

    PAGE_APPEND(
        "<fieldset id=sumpc><legend>Sump control (RWT)</legend>"
        "<p>Now: <b>%s</b>, relay <b>%s</b></p>"
        "<form method=post action='/api/cal/sumpc'>"
        "<label><input type=checkbox name=en value=1%s> hub controls the sump motor</label> "
        "<button>Save</button></form>"
        "<p><small>Start at the RWT low switch, stop at high; overflow stops it at once. "
        "Needs RWT node fw 1.04, all four RWT switches, and the node's D9 relay on the sump "
        "panel's TWT FLOTY with the float lifted. Put the float back to bypass the hub "
        "(WIRING.md 9.8).</small></p></fieldset>",
        tctl_word(s->sump_ctl_why, false), s->sump_on ? "ON" : "OFF",
        cal_sumpc_enabled() ? " checked" : "");

    PAGE_APPEND( "<fieldset id=wq><legend>Water quality probes</legend>");
    for (int i = 0; i < 2; i++) {          /* RWT, TWT - dosing and sump have no TDS probe */
        const cal_tank_cfg_t *c = cal_tank(i);
        char reading[360];
        wq_reading(reading, sizeof reading, &wq[i], wq_up[i]);
        PAGE_APPEND(
            "<h3>%s</h3><p>%s</p>"
            "<form method=post action='/api/cal/wq'><input type=hidden name=tank value=%d>"
            "k <input name=k size=5 value='%u.%02u'> &nbsp; "
            "probe under water at or above <input name=min size=3 value='%u'> %% "
            "<button>Save</button></form>",
            i == CAL_TANK_RWT ? "RWT" : "TWT", reading, i,
            c->tds_k_x100 / 100, c->tds_k_x100 % 100, c->tds_min_pct);
    }
    PAGE_APPEND(
        "<p><small><b>k</b> scales the TDS reading: a 707 ppm sachet reading 640 wants "
        "707/640 = 1.10. Re-do it after extending a probe lead. <b>Under water at</b> is "
        "the level where the probe tip goes dry: below it the hub keeps the last good "
        "reading and the dashboard shows its age, instead of believing a probe in air. "
        "0.50&ndash;2.00 and 0&ndash;100.</small></p></fieldset>");

    PAGE_APPEND(
        "<fieldset id=plant><legend>Plant output</legend>"
        "<form method=post action='/api/cal/plant'>"
        "rated permeate <input name=lph size=5 value='%u'> L/h &nbsp; "
        "HPP <input name=hpp_w size=5 value='%u'> W &nbsp; "
        "RWP <input name=rwp_w size=5 value='%u'> W &nbsp; "
        "tariff <input name=tariff size=5 value='%u'> paise/kWh <button>Save</button></form>"
        "<p><small>Multiplies HPP run hours into \"litres today\" on the dashboard. "
        "Nameplate is 1200; read the skid's flow meter while producing and put that "
        "here instead &mdash; it falls as the membranes age. %d&ndash;%d. "
        "The watts multiply run hours into the kWh column: nameplate input power, or "
        "better, the meter's reading with one pump running. %d&ndash;%d. The tariff "
        "turns that into rupees, flat: 1015 = Rs 10.15 per unit, the top LT-II A "
        "slab.</small></p></fieldset>",
        cal_plant_lph(), cal_motor_w(CAL_CT_HPP), cal_motor_w(CAL_CT_RWP), cal_tariff_paise(),
        PLANT_LPH_MIN, PLANT_LPH_MAX, MOTOR_W_MIN, MOTOR_W_MAX);

    PAGE_APPEND(
        "<fieldset id=gf><legend>Ground floor nodes</legend>"
        "<p><small>Wi-Fi nodes the hub polls every %d s. Give each a fixed address on the "
        "router (or in its firmware) and type it here. Empty = not fitted: nothing is polled "
        "and nothing alerts. <code>a.b.c.d</code>, or <code>a.b.c.d:port</code> for a bench "
        "node.</small></p>", GF_POLL_MS / 1000);
    static const char *gf_label[CAL_GF_COUNT] = { "Sump level node 0x05", "Utility room node 0x06" };
    bool gf_on[CAL_GF_COUNT] = { sump_online, util_online };
    const char *gf_fw[CAL_GF_COUNT] = { s_sump_fw, s_util_fw };
    for (int i = 0; i < CAL_GF_COUNT; i++) {
        const char *ip = cal_gf_ip(i);
        PAGE_APPEND(
            "<h3>%s</h3><p>%s</p>"
            "<form method=post action='/api/cal/gf'>"
            "<input type=hidden name=node value='%s'>"
            "IP <input name=ip size=21 value='%s' placeholder='192.168.1.50'> "
            "<button>Save</button></form>",
            gf_label[i],
            ip[0] == '\0' ? "not fitted" : (gf_on[i] ? "online" : "configured, not answering"),
            cal_gf_key(i), ip);
        if (ip[0] && gf_on[i] && gf_fw[i][0]) {
            PAGE_APPEND( "<p><small>fw %s</small></p>", gf_fw[i]);
        }
    }
    PAGE_APPEND( "</fieldset>");

    cal_ctl_t kc;
    cal_ctl_get(&kc);
    const cal_ctl_t *k = &kc;
    PAGE_APPEND(
        "<fieldset id=ctl><legend>Ground-floor control</legend>"
        "<form method=post action='/api/cal/ctl'>"
        "token <input type=password name=token maxlength=%d size=14 autocomplete=off placeholder='%s'> "
        "sump dry below A <input name=noload size=5 value='%u.%u'> "
        "borewell max run <input name=maxrun size=5 value='%u'> min<br>"
        "<label><input type=checkbox name=node value=1%s> node controls borewell</label> "
        "<label><input type=checkbox name=bact value=1%s> borewell protection acts</label> "
        "<label><input type=checkbox name=sact value=1%s> sump protection acts</label> "
        "<button>Save</button></form>"
        "<p><small>The token must match the utility node's GF_CTL_TOKEN; blank keeps the stored one, and there is no way to clear it here. "
        "These and the borewell / sump motor clamp figures are sent to the node when saved and each "
        "time it comes back online. 0 switches a check off; an unticked protection only alerts.</small></p>"
        "</fieldset>",
        CAL_CTL_TOKEN_MAX, k->token[0] ? "set" : "not set",
        k->sump_noload_da / 10, k->sump_noload_da % 10, k->max_run_min,
        k->ctrl_node ? " checked" : "", k->bore_act ? " checked" : "", k->sump_act ? " checked" : "");

    PAGE_APPEND(
        "<fieldset id=relays><legend>Relays (manual)</legend>");
    for (int i = 0; i < RELAY_MAN_SUMP; i++) {
        static const char *m_word[] = { "AUTO", "OFF", "ON" };
        bool run_stop = i == 0 || i == RELAY_MAN_SUMP - 1;   /* permits, not fault lines */
        static const char *mode_val[] = { "auto", "on", "off" };
        int m = relay_manual_get(i + 1);
        PAGE_APPEND("<p>%d &middot; %s: <b>%s</b> ", i + 1,
                    i == RELAY_MAN_SUMP - 1 ? "Sump (RWT node)" : relay_name(i),
                    run_stop && m == RELAY_MAN_ON ? "RUN" : run_stop && m == RELAY_MAN_OFF ? "STOP" : m_word[m]);
        for (int k = 0; k < 3; k++) {
            const char *label = k == 0 ? "Auto" : run_stop ? (k == 1 ? "Run" : "Stop") : (k == 1 ? "On" : "Off");
            PAGE_APPEND(
                "<form method=post action='/api/cal/relay' style='display:inline'>"
                "<input type=hidden name=n value='%d'><input type=hidden name=mode value='%s'>"
                "<button>%s</button></form> ", i + 1, mode_val[k], label);
        }
        PAGE_APPEND("</p>");
    }
    PAGE_APPEND(
        "<p><small>Buttons <b>latch</b> until changed; a hub reboot returns every relay to "
        "Auto. <b>Relay 1</b> is the RO run permit (COM/NO on TWT FLOTY, WIRING.md &sect;7.3): "
        "Auto = level control, Run = plant may run whatever the level or the hour, Stop = "
        "plant held. A wet TWT overflow switch, or the TWT node offline ~10 s, cancels Run back to Auto. <b>Relays 2&ndash;4</b> "
        "energised tell the Aster RWT empty / dosing low / the spare fault (&sect;7.2), which "
        "stops the plant; Auto = released. Sump Run fills the RWT whatever the level; a wet "
        "RWT overflow or the RWT node offline cancels it. The battery fan is under Fan Mode in the app."
        "</small></p></fieldset>");

    PAGE_APPEND(
        "<fieldset><legend>This page's password</legend>"
        "<form method=post action='/api/cal/pass'>"
        "new password <input name=pass type=password size=20> <button>Change</button></form>"
        "<p><small>8&ndash;32 characters. User is <code>%s</code>. Served over plain "
        "HTTP on the local network &mdash; adequate for a calibration constant, not "
        "for anything that moves water.</small></p></fieldset>", CAL_USER);

    /* Kept short: the page sits close to WEB_SCRATCH_BYTES. */
    PAGE_APPEND(
        "<form method=post action='/api/cal/reboot' onsubmit=\"return confirm('Reboot hub?')\">"
        "<input type=hidden name=go value=1><button>Reboot hub</button></form>");

    if (n >= (int)WEB_SCRATCH_BYTES) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, page, n);
}

/* ------------------------------------------------------------ POST plumbing */

static int hex_digit(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Read the body and pull one field out of an application/x-www-form-urlencoded
 * payload.
 *
 * %XX is decoded, because the node IP field carries a colon for "a.b.c.d:port"
 * and a browser sends that as %3A - undecoded it reaches gf_ip_valid() as three
 * characters and every bench address is rejected. '+' is deliberately left
 * alone: nothing on this page wants a leading or embedded space, and turning it
 * into one would change what an existing password means. %00 is left literal
 * too: decoded, it would end the value early and hand the caller a silently
 * truncated string.
 *
 * A value too long for `out` returns false, which every caller reads as "field
 * absent". Size the buffer for the longest ENCODED value a field can carry, or
 * a typo becomes a missing field rather than an error.
 * ponytail: %XX only, no '+'. Decode it too if a field ever needs a space. */
static bool form_field(const char *body, const char *name, char *out, size_t out_len)
{
    char needle[24];
    snprintf(needle, sizeof(needle), "%s=", name);

    const char *p = body;
    size_t nlen = strlen(needle);
    while (p) {
        if (strncmp(p, needle, nlen) == 0) {
            const char *v = p + nlen;
            const char *end = strchr(v, '&');
            size_t len = end ? (size_t)(end - v) : strlen(v);
            if (len >= out_len) {   /* decoding only shrinks, so this is safe */
                return false;
            }
            size_t o = 0;
            for (size_t i = 0; i < len; i++) {
                int hi, lo;
                if (v[i] == '%' && i + 2 < len &&
                    (hi = hex_digit(v[i + 1])) >= 0 && (lo = hex_digit(v[i + 2])) >= 0 &&
                    (hi | lo) != 0) {   /* %00 would end the string early, silently */
                    out[o++] = (char)(hi * 16 + lo);
                    i += 2;
                } else if (v[i] == '+') {
                    /* '+' is a space in application/x-www-form-urlencoded, and
                     * every browser sends it that way. Nothing here needed it
                     * while the fields were IP addresses and numbers; SSIDs and
                     * Wi-Fi passwords have spaces in them all the time. The /cal
                     * password is unaffected - it is compared over HTTP Basic in
                     * gate(), which is base64 and never passes through here. */
                    out[o++] = ' ';
                } else {
                    out[o++] = v[i];
                }
            }
            out[o] = '\0';
            return true;
        }
        p = strchr(p, '&');
        if (p) p++;
    }
    return false;
}

static esp_err_t read_body(httpd_req_t *req, char *buf, size_t len)
{
    if (req->content_len >= len) {
        return ESP_FAIL;
    }
    int got = httpd_req_recv(req, buf, req->content_len);
    if (got <= 0) {
        return ESP_FAIL;
    }
    buf[got] = '\0';
    return ESP_OK;
}

/*
 * Post/Redirect/Get, back to the SECTION the form was in rather than the top of
 * the page. Every form here reloads /cal, and without a fragment you land at the
 * top each time - worst for the relay test, where the whole point is pressing
 * several buttons in a row while listening for clicks.
 *
 * `location` must outlive the response: httpd_resp_set_hdr stores the pointer
 * rather than copying it. Every caller passes a string literal, so it does.
 */
static esp_err_t redirect_to(httpd_req_t *req, const char *location)
{
    httpd_resp_set_status(req, "303 See Other");
    httpd_resp_set_hdr(req, "Location", location);
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

static esp_err_t bad(httpd_req_t *req, const char *why)
{
    httpd_resp_set_status(req, "400 Bad Request");
    httpd_resp_send(req, why, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

/* Tenths of a unit from a decimal string, without dragging in strtod's locale
 * behaviour: "38.5" -> 385, "38" -> 380. */
static bool parse_deci(const char *s, uint16_t *out)
{
    unsigned whole = 0, frac = 0;
    char *end = NULL;
    whole = (unsigned)strtoul(s, &end, 10);
    if (end == s) {
        return false;
    }
    if (*end == '.' && end[1] >= '0' && end[1] <= '9') {
        frac = (unsigned)(end[1] - '0');
    }
    if (whole > 6000) {
        return false;
    }
    *out = (uint16_t)(whole * 10 + frac);
    return true;
}

static bool parse_x100(const char *s, uint16_t *out)
{
    unsigned whole = 0, frac = 0;
    char *end = NULL;
    whole = (unsigned)strtoul(s, &end, 10);
    if (end == s) {
        return false;
    }
    if (*end == '.') {
        if (end[1] >= '0' && end[1] <= '9') {
            frac = (unsigned)(end[1] - '0') * 10;
            if (end[2] >= '0' && end[2] <= '9') {
                frac += (unsigned)(end[2] - '0');
            }
        }
    }
    if (whole > 600) {
        return false;
    }
    *out = (uint16_t)(whole * 100 + frac);
    return true;
}

static int key_index(const char *v, const char *(*keyfn)(int), int count)
{
    for (int i = 0; i < count; i++) {
        if (strcmp(v, keyfn(i)) == 0) {
            return i;
        }
    }
    return -1;
}

static const char *tank_key_i(int i) { return cal_tank_key((cal_tank_t)i); }
static const char *ct_key_i(int i)   { return cal_ct_key((cal_ct_t)i); }

static esp_err_t cal_tank_post(httpd_req_t *req)
{
    char body[192], f[16];
    if (read_body(req, body, sizeof(body)) != ESP_OK) return bad(req, "body too long");

    if (!form_field(body, "tank", f, sizeof(f))) return bad(req, "need tank");
    int idx = key_index(f, tank_key_i, CAL_TANK_COUNT);
    if (idx < 0) return bad(req, "unknown tank");

    char fs[16], es[16];
    if (!form_field(body, "full", fs, sizeof(fs)) ||
        !form_field(body, "empty", es, sizeof(es))) {
        return bad(req, "need full and empty");
    }

    unsigned full = (unsigned)strtoul(fs, NULL, 10);
    unsigned empty = (unsigned)strtoul(es, NULL, 10);
    if (full > 6000 || empty > 6000) return bad(req, "distances are millimetres, max 6000");

    if (cal_set_tank((cal_tank_t)idx, (uint16_t)full, (uint16_t)empty) != ESP_OK) {
        return bad(req, "rejected: empty must exceed full, and full must clear the blind zone");
    }

    /* Only the sump form carries this one, so its absence is not an error - and
     * for the same reason rs[] is far wider than the five digits a legal range
     * needs. A value too long for it would read as absent, and the save would
     * quietly do nothing instead of saying no. */
    char rs[16];
    if (form_field(body, "range", rs, sizeof(rs))) {
        unsigned r = (unsigned)strtoul(rs, NULL, 10);
        if (cal_set_press_range((cal_tank_t)idx, (uint16_t)r) != ESP_OK) {
            return bad(req, "rejected: transducer range must be 0 (ultrasonic) or 500-10000 mm");
        }
    }
    return redirect_to(req, "/cal#tanks");
}

static esp_err_t cal_ct_post(httpd_req_t *req)
{
    char body[192], f[16];
    if (read_body(req, body, sizeof(body)) != ESP_OK) return bad(req, "body too long");

    if (!form_field(body, "ct", f, sizeof(f))) return bad(req, "need ct");
    int idx = key_index(f, ct_key_i, CAL_CT_COUNT);
    if (idx < 0) return bad(req, "unknown clamp");

    char apv[16], turns[8], oc[16], run[16];
    if (!form_field(body, "apv", apv, sizeof(apv)) ||
        !form_field(body, "turns", turns, sizeof(turns)) ||
        !form_field(body, "oc", oc, sizeof(oc)) ||
        !form_field(body, "run", run, sizeof(run))) {
        return bad(req, "need apv, turns, oc and run");
    }

    uint16_t apv_x100 = 0, oc_deci = 0, run_deci = 0;
    if (!parse_x100(apv, &apv_x100)) return bad(req, "amps per volt not a number");
    if (!parse_deci(oc, &oc_deci))   return bad(req, "trip current not a number");
    if (!parse_deci(run, &run_deci)) return bad(req, "run current not a number");
    unsigned t = (unsigned)strtoul(turns, NULL, 10);

    if (cal_set_ct((cal_ct_t)idx, apv_x100, (uint8_t)t, oc_deci, run_deci) != ESP_OK) {
        return bad(req, "rejected: check A/V (1-200), turns (1-10), run (>= 0.1 A) and trip (1.0-30.0 A, above run)");
    }
    if (idx == CAL_CT_BORE || idx == CAL_CT_SUMP) gf_cfg_push();   /* the utility node uses these too */
    return redirect_to(req, "/cal#clamps");
}

/* No ct field: the borewell is the only channel with a dry threshold, so the
 * form cannot address the wrong one. */
static esp_err_t cal_ct_dry_post(httpd_req_t *req)
{
    char body[192], dry[16];
    if (read_body(req, body, sizeof(body)) != ESP_OK) return bad(req, "body too long");
    if (!form_field(body, "dry", dry, sizeof(dry))) return bad(req, "need dry");

    uint16_t dry_deci = 0;
    if (!parse_deci(dry, &dry_deci)) return bad(req, "dry current not a number");

    if (cal_set_ct_dry(CAL_CT_BORE, dry_deci) != ESP_OK) {
        const cal_ct_cfg_t *c = cal_ct(CAL_CT_BORE);
        char m[128];
        snprintf(m, sizeof m, "rejected: use 0 to switch off, or a value between "
                 "run (%u.%u A) and trip (%u.%u A)",
                 c->run_deci_amps / 10, c->run_deci_amps % 10,
                 c->oc_deci_amps / 10, c->oc_deci_amps % 10);
        return bad(req, m);
    }
    gf_cfg_push();
    return redirect_to(req, "/cal#clamps");
}

static esp_err_t cal_fan_post(httpd_req_t *req)
{
    char body[192], on[16], off[16];
    if (read_body(req, body, sizeof(body)) != ESP_OK) return bad(req, "body too long");
    if (!form_field(body, "on", on, sizeof(on)) ||
        !form_field(body, "off", off, sizeof(off))) {
        return bad(req, "need on and off");
    }

    uint16_t on_deci = 0, off_deci = 0;
    if (!parse_deci(on, &on_deci) || !parse_deci(off, &off_deci)) {
        return bad(req, "thresholds not numbers");
    }
    if (cal_set_fan(on_deci, off_deci) != ESP_OK) {
        return bad(req, "rejected: 25.0-55.0 C, and ON at least 1.0 C above OFF");
    }
    return redirect_to(req, "/cal#fan");
}

static esp_err_t cal_wq_post(httpd_req_t *req)
{
    char body[128], f[8], k[12], mn[8];
    if (read_body(req, body, sizeof(body)) != ESP_OK) return bad(req, "body too long");
    if (!form_field(body, "tank", f, sizeof(f)) ||
        !form_field(body, "k", k, sizeof(k)) ||
        !form_field(body, "min", mn, sizeof(mn))) {
        return bad(req, "need tank, k and min");
    }
    int idx = atoi(f);
    if (idx < 0 || idx > 1) return bad(req, "tank must be 0 or 1");
    /* k arrives as "1.10"; store x100. Two decimals is the resolution that matters. */
    double kd = atof(k);
    int    mp = atoi(mn);
    if (kd <= 0 || mp < 0 || mp > 100) return bad(req, "k or min not a number in range");
    if (cal_set_tds((cal_tank_t)idx, (uint16_t)(kd * 100.0 + 0.5), (uint8_t)mp) != ESP_OK) {
        return bad(req, "rejected: k 0.50-2.00, level 0-100");
    }
    return redirect_to(req, "/cal#wq");
}

static const char *gf_key_i(int i) { return cal_gf_key((cal_gf_t)i); }

static esp_err_t cal_gf_post(httpd_req_t *req)
{
    /* ip[] is bigger than the 24 cal_set_gf_ip() will accept, on purpose. The
     * input has no maxlength, and form_field() reports a value that does not fit
     * as absent - which here means "clear the node". One digit too many would
     * then unconfigure it behind a 303 that reads as a successful save. With
     * room to spare, an over-long address reaches cal_set_gf_ip() and is
     * rejected out loud. */
    char body[128], f[8], ip[32];
    if (read_body(req, body, sizeof(body)) != ESP_OK) return bad(req, "body too long");
    if (!form_field(body, "node", f, sizeof(f))) return bad(req, "need node");
    int idx = key_index(f, gf_key_i, CAL_GF_COUNT);
    if (idx < 0) return bad(req, "unknown node");
    if (!form_field(body, "ip", ip, sizeof(ip))) ip[0] = '\0';   /* no field at all = clear */

    /* Trim the spaces a phone keyboard adds either side of a typed address. */
    char *q = ip; while (*q == ' ') q++;
    size_t l = strlen(q); while (l && q[l - 1] == ' ') q[--l] = '\0';

    if (cal_set_gf_ip((cal_gf_t)idx, q) != ESP_OK) {
        return bad(req, "rejected: a.b.c.d or a.b.c.d:port, or empty to remove");
    }
    if (idx == CAL_GF_UTIL) gf_cfg_push();   /* a new or moved node gets the control config */
    return redirect_to(req, "/cal#gf");
}

/* One form for the whole fieldset. Checkboxes send nothing when unticked, so
 * an absent box is false; an absent or blank token keeps the stored one. tok
 * holds 32 characters fully %XX-encoded, so an over-long token reaches the
 * length check instead of reading as absent. */
/* The form's values; token[0] == '\0' means "keep the stored one". Applied
 * inside cal_update_ctl() so it cannot interleave with an app toggle. */
static void apply_ctl_form(cal_ctl_t *k, void *arg)
{
    const cal_ctl_t *f = (const cal_ctl_t *)arg;
    char keep[sizeof(k->token)];
    memcpy(keep, k->token, sizeof(keep));
    *k = *f;
    if (f->token[0] == '\0') memcpy(k->token, keep, sizeof(keep));
}

static esp_err_t cal_ctl_post(httpd_req_t *req)
{
    char body[320], tok[3 * CAL_CTL_TOKEN_MAX + 8], nl[16], mr[12], box[4];
    if (read_body(req, body, sizeof(body)) != ESP_OK) return bad(req, "body too long");
    cal_ctl_t k = { 0 };
    if (form_field(body, "token", tok, sizeof(tok)) && tok[0]) {
        if (strlen(tok) > CAL_CTL_TOKEN_MAX) return bad(req, "rejected: token is at most 32 characters");
        memcpy(k.token, tok, strlen(tok) + 1);   /* length checked on the line above */
    }
    if (!form_field(body, "noload", nl, sizeof(nl)) || !form_field(body, "maxrun", mr, sizeof(mr))) {
        return bad(req, "need noload and maxrun");
    }
    uint16_t nld = 0;
    char *end = NULL;
    unsigned long m = strtoul(mr, &end, 10);
    if (!parse_deci(nl, &nld) || end == mr || *end != '\0') return bad(req, "sump dry or max run not a number");
    if (m > CAL_MAX_RUN_MIN_MAX) return bad(req, "rejected: max run 0-1440 min");
    k.sump_noload_da = nld;
    k.max_run_min = (uint16_t)m;
    k.ctrl_node = form_field(body, "node", box, sizeof(box));
    k.ctrl_node_set = true;   /* from here on the hub's value is pushed */
    k.bore_act  = form_field(body, "bact", box, sizeof(box));
    k.sump_act  = form_field(body, "sact", box, sizeof(box));
    if (cal_update_ctl(apply_ctl_form, &k) != ESP_OK) return bad(req, "rejected: sump dry 0-30.0 A, max run 0-1440 min");
    gf_cfg_push();
    return redirect_to(req, "/cal#ctl");
}

/* POST {"motor":"bore"|"sump","cmd":"start"|"stop"} from the dashboard. Only
 * queues: gf_task forwards it and logs the node's answer as EVT_MOTOR_CMD, and
 * a refusal shows up as the next telemetry's last_cmd. */
static esp_err_t motor_post(httpd_req_t *req)
{
    char body[96], ct[48] = "";
    gf_cmd_t c = { .src = GF_SRC_DASH };
    httpd_resp_set_type(req, "application/json");
    /* JSON only: an HTML form cannot send this type cross-site without a CORS
     * preflight, which this server never answers. Prefix, for "; charset=". */
    if (httpd_req_get_hdr_value_str(req, "Content-Type", ct, sizeof(ct)) == ESP_ERR_NOT_FOUND ||
        strncasecmp(ct, "application/json", 16) != 0) {
        httpd_resp_set_status(req, "415 Unsupported Media Type");
        return httpd_resp_sendstr(req, "{\"queued\":false}");
    }
    if (read_body(req, body, sizeof(body)) != ESP_OK || !gf_parse_motor_req(body, &c)) {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "{\"queued\":false}");
    }
    if (!gf_cmd_post(&c)) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        return httpd_resp_sendstr(req, "{\"queued\":false}");
    }
    httpd_resp_set_status(req, "202 Accepted");
    return httpd_resp_sendstr(req, "{\"queued\":true}");
}

static esp_err_t cal_sumpc_post(httpd_req_t *req)
{
    char body[32], en[4];
    if (read_body(req, body, sizeof(body)) != ESP_OK) return bad(req, "body too long");
    bool on = form_field(body, "en", en, sizeof(en)) && en[0] == '1';  /* unchecked = absent */
    if (cal_set_sumpc(on) != ESP_OK) return bad(req, "could not save");
    return redirect_to(req, "/cal#sumpc");
}

static esp_err_t cal_twtc_post(httpd_req_t *req)
{
    char body[96], en[4], qs[4], qe[4];
    if (read_body(req, body, sizeof(body)) != ESP_OK) return bad(req, "body too long");
    if (!form_field(body, "qs", qs, sizeof(qs)) || !form_field(body, "qe", qe, sizeof(qe))) {
        return bad(req, "need qs and qe");
    }
    bool on = form_field(body, "en", en, sizeof(en)) && en[0] == '1';  /* unchecked = absent */
    int a = atoi(qs), b = atoi(qe);
    if (a < 0 || a > 23 || b < 0 || b > 23 || cal_set_twtc(on, (uint8_t)a, (uint8_t)b) != ESP_OK) {
        return bad(req, "rejected: hours 0-23");
    }
    return redirect_to(req, "/cal#twtc");
}

static esp_err_t cal_plant_post(httpd_req_t *req)
{
    char body[96], val[8];
    if (read_body(req, body, sizeof(body)) != ESP_OK) return bad(req, "body too long");
    if (!form_field(body, "lph", val, sizeof(val))) return bad(req, "need lph");
    int v = atoi(val);
    if (v <= 0 || cal_set_plant_lph((uint16_t)v) != ESP_OK) {
        return bad(req, "rejected: 100-5000 L/h");
    }
    /* The rest are optional so an old bookmark posting lph alone still works. */
    static const struct { const char *name; cal_ct_t ct; } w[] = {
        { "hpp_w", CAL_CT_HPP }, { "rwp_w", CAL_CT_RWP },
    };
    for (size_t i = 0; i < sizeof(w) / sizeof(w[0]); i++) {
        if (!form_field(body, w[i].name, val, sizeof(val))) continue;
        v = atoi(val);
        if (v <= 0 || cal_set_motor_w(w[i].ct, (uint16_t)v) != ESP_OK) {
            return bad(req, "rejected: 50-20000 W");
        }
    }
    if (form_field(body, "tariff", val, sizeof(val))) {
        v = atoi(val);
        if (v <= 0 || cal_set_tariff_paise((uint16_t)v) != ESP_OK) {
            return bad(req, "rejected: 1-10000 paise/kWh");
        }
    }
    return redirect_to(req, "/cal#plant");
}

/* Latch one hub relay: n 1..4, mode auto|on|off. Behind the password like every
 * other POST - gate() refuses anything not marked .open. */
static esp_err_t cal_relay_post(httpd_req_t *req)
{
    char body[64], nbuf[8], mbuf[8];
    if (read_body(req, body, sizeof(body)) != ESP_OK) return bad(req, "body too long");
    if (!form_field(body, "n", nbuf, sizeof(nbuf)) || !form_field(body, "mode", mbuf, sizeof(mbuf))) {
        return bad(req, "need n and mode");
    }
    int mode = !strcmp(mbuf, "auto") ? RELAY_MAN_AUTO : !strcmp(mbuf, "on") ? RELAY_MAN_ON
             : !strcmp(mbuf, "off") ? RELAY_MAN_OFF : -1;
    if (!relay_manual_set(atoi(nbuf), mode)) return bad(req, "relay 1-5, mode auto/on/off");
    return redirect_to(req, "/cal#relays");
}

/*
 * Refresh the network list, and nothing else.
 *
 * The list is rendered by cal_get() out of the cache this fills, so the handler
 * is a button and a redirect. Separate from Join on purpose: scanning costs
 * seconds and interrupts the link, and it should happen when somebody asks for
 * it rather than as a side effect of saving credentials.
 */
static esp_err_t cal_scan_post(httpd_req_t *req)
{
    char body[32];
    if (read_body(req, body, sizeof(body)) != ESP_OK) return bad(req, "body too long");
    wifi_scan_refresh();
    return redirect_to(req, "/cal#wifi");
}

/*
 * Get back on the Wi-Fi, from the page the hub serves on its own AP.
 *
 * Two actions behind one endpoint, told apart by whether an ssid field arrived:
 *
 *   no ssid - Reconnect. Keep the stored credentials and just try again. That is
 *             the whole fix when the hub booted faster than its access point,
 *             ran out of retries and stopped - the fault that made this page
 *             necessary on 2026-09-13.
 *   ssid    - Join. Replace the credentials, then connect.
 *
 * Direct esp_wifi_* calls rather than handing the work to the poll task the way
 * relay_manual_set() does. That indirection exists because the poll task owns
 * the relays and the RS485 bus; nothing owns the radio and the driver takes its
 * own lock, so a hop through app_main.c would buy nothing but a queue.
 *
 * esp_wifi_set_config() writes the credentials to NVS, so a join survives the
 * reboot - and it is the same store app_network's BLE provisioning writes, not a
 * second copy that could later disagree with it.
 *
 * Behind the password like every other POST here. That matters more than usual:
 * the AP this is reachable over carries one shared passphrase, and this endpoint
 * can move the hub onto any network within earshot.
 */
static esp_err_t cal_wifi_post(httpd_req_t *req)
{
    /* Percent-encoding costs up to 3 bytes a character, so a 32-character SSID
     * and a 63-character passphrase of punctuation is about 300 bytes on the
     * wire. read_body() rejects what does not fit rather than truncating it. */
    char body[512], ssid[33] = "", other[33] = "", pass[64];
    if (read_body(req, body, sizeof(body)) != ESP_OK) return bad(req, "body too long");

    /* Two fields can carry a name: the scan list and the text box beside it.
     * The typed one wins - it is the only way to reach a hidden network, and
     * somebody who typed a name meant it. They cannot collide by accident:
     * form_field looks for "ssid=", which "ssid_other=" does not match. */
    form_field(body, "ssid", ssid, sizeof(ssid));
    form_field(body, "ssid_other", other, sizeof(other));
    const char *want = other[0] ? other : ssid;

    if (want[0]) {
        if (!form_field(body, "pass", pass, sizeof(pass))) pass[0] = '\0';   /* open network */

        wifi_config_t wc = { 0 };
        /* memcpy against a measured length, not a string copy: sta.ssid is 32
         * bytes and a 32-character SSID is legal, so there is no room for a
         * terminator and a strncpy-shaped copy would quietly drop the last
         * character of the longest names. */
        size_t sl = strnlen(want, sizeof(wc.sta.ssid));
        memcpy(wc.sta.ssid, want, sl);
        snprintf((char *)wc.sta.password, sizeof(wc.sta.password), "%s", pass);

        /* Disconnect BEFORE set_config. Setting it on a connected station is
         * accepted but does not take effect until the next association, which
         * reads as "Join did nothing" to somebody standing on a roof. */
        esp_wifi_disconnect();
        if (esp_wifi_set_config(WIFI_IF_STA, &wc) != ESP_OK) {
            return bad(req, "could not store credentials");
        }
        ESP_LOGW(TAG, "Wi-Fi credentials replaced from /cal: SSID %.32s",
                 (const char *)wc.sta.ssid);
    } else {
        esp_wifi_disconnect();
    }

    /* ESP_ERR_WIFI_CONN means a connect is already in flight, which is the
     * outcome that was asked for rather than a failure to report. */
    esp_err_t err = esp_wifi_connect();
    if (err != ESP_OK && err != ESP_ERR_WIFI_CONN) {
        return bad(req, esp_err_to_name(err));
    }
    return redirect_to(req, "/cal#wifi");
}

/*
 * Change the fallback AP's passphrase.
 *
 * AP_PASS is a default, not a secret - it is in the repository. The AP it
 * guards reaches /cal, and /cal can pulse the relays, so a site that leaves it
 * alone is relying on the /cal password by itself.
 *
 * Stored by cal_set_ap_password() and applied here to the AP that is already
 * running, because "it will work after you reboot the hub" is a poor answer to
 * somebody standing on a roof.
 */
static esp_err_t cal_ap_pass_post(httpd_req_t *req)
{
    char body[256], pass[64];
    if (read_body(req, body, sizeof(body)) != ESP_OK) return bad(req, "body too long");
    if (!form_field(body, "ap_pass", pass, sizeof(pass))) return bad(req, "need ap_pass");

    if (cal_set_ap_password(pass) != ESP_OK) {
        return bad(req, "rejected: 8-63 characters");
    }

    /* get-then-set rather than building a fresh config, so the SSID, channel and
     * client limit start_softap() chose all survive. Best effort on purpose: with
     * AP_MODE_ENABLED 0 there is no AP interface to reconfigure, and the stored
     * value is simply what the next one will come up on. */
    wifi_config_t ap = { 0 };
    if (esp_wifi_get_config(WIFI_IF_AP, &ap) == ESP_OK) {
        snprintf((char *)ap.ap.password, sizeof(ap.ap.password), "%s", pass);
        ap.ap.authmode = WIFI_AUTH_WPA2_PSK;
        esp_wifi_set_config(WIFI_IF_AP, &ap);
    }

    /* Deliberately not a redirect, same as cal_pass_post(): anybody reading this
     * over the hub's own AP has just been disconnected by the change, and a 303
     * they cannot follow reads as a broken page rather than a successful one. */
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req,
        "<p>Hub AP password changed. If you were connected to the hub's own network "
        "you have just been dropped &mdash; rejoin it with the new password, then "
        "reopen <a href='/cal#wifi'>/cal</a>.</p>", HTTPD_RESP_USE_STRLEN);
}

/* Same effect as the RainMaker app's Reboot: the trend strip and event log are
 * RAM-only and start again; run time is saved to NVS every DAY_SAVE_S. */
static esp_err_t cal_reboot_post(httpd_req_t *req)
{
    char body[32];
    if (read_body(req, body, sizeof(body)) != ESP_OK) return bad(req, "body too long");
    ESP_LOGW(TAG, "reboot requested from /cal");
    httpd_resp_set_hdr(req, "Refresh", "20;url=/cal");
    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, "<p>Rebooting &mdash; this page returns to /cal in 20 s.</p>",
                    HTTPD_RESP_USE_STRLEN);
    vTaskDelay(pdMS_TO_TICKS(500));   /* let the reply leave before the restart */
    esp_restart();
    return ESP_OK;
}

static esp_err_t cal_pass_post(httpd_req_t *req)
{
    char body[128], pass[48];
    if (read_body(req, body, sizeof(body)) != ESP_OK) return bad(req, "body too long");
    if (!form_field(body, "pass", pass, sizeof(pass))) return bad(req, "need pass");

    if (cal_set_password(pass) != ESP_OK) {
        return bad(req, "rejected: 8-32 characters");
    }
    /* Deliberately not a redirect: the browser still holds the old credentials
     * and would immediately fail auth, which reads as a broken page rather than
     * as a successful change. */
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req,
        "<p>Password changed. Close the browser or clear its saved credentials, "
        "then reopen <a href='/cal'>/cal</a>.</p>", HTTPD_RESP_USE_STRLEN);
}

/* ------------------------------------------------------------------- start */

esp_err_t web_start(void)
{
    /* PUBLIC is opt-in. Every route goes through gate(), so a handler added
     * later is password-protected unless whoever adds it deliberately writes
     * .open = true next to it. The old arrangement put the check inside each
     * handler, which protects exactly the handlers somebody remembered - and
     * the next thing to land here is a relay toggle. */
    static const route_t routes[] = {
        { "/",              HTTP_GET,  dashboard_get,  true  },  /* read-only, no password */
        { "/api/telemetry", HTTP_GET,  telemetry_get,  true  },  /* what the dashboard polls */
        { "/api/history",   HTTP_GET,  history_get,    true  },  /* 24 h trend strip */
        { "/api/events",    HTTP_GET,  events_get,     true  },  /* what happened, when */
        { "/favicon.ico",   HTTP_GET,  favicon_get,    true  },  /* asked for unprompted, by everyone */
        { "/logs",          HTTP_GET,  logs_get,       false },  /* the console, live */
        { "/cal",           HTTP_GET,  cal_get,        false },
        { "/api/cal/tank",  HTTP_POST, cal_tank_post,  false },
        { "/api/cal/ct",    HTTP_POST, cal_ct_post,    false },
        { "/api/cal/ct_dry", HTTP_POST, cal_ct_dry_post, false },
        { "/api/cal/fan",   HTTP_POST, cal_fan_post,   false },
        { "/api/cal/plant", HTTP_POST, cal_plant_post, false },
        { "/api/cal/twtc",  HTTP_POST, cal_twtc_post,  false },
        { "/api/cal/sumpc", HTTP_POST, cal_sumpc_post, false },
        { "/api/cal/wq",    HTTP_POST, cal_wq_post,    false },
        { "/api/cal/gf",    HTTP_POST, cal_gf_post,    false },
        { "/api/cal/ctl",   HTTP_POST, cal_ctl_post,   false },
        { "/api/motor",     HTTP_POST, motor_post,     false },  /* starts a motor: password, like /cal */
        { "/api/cal/relay", HTTP_POST, cal_relay_post, false },
        { "/api/cal/scan",  HTTP_POST, cal_scan_post,  false },  /* refresh the list */
        { "/api/cal/wifi",  HTTP_POST, cal_wifi_post,  false },  /* Reconnect / Join */
        { "/api/cal/ap_pass", HTTP_POST, cal_ap_pass_post, false },
        { "/api/cal/pass",  HTTP_POST, cal_pass_post,  false },
        { "/api/cal/reboot", HTTP_POST, cal_reboot_post, false },
    };

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = WEB_PORT;
    /* One slot per route, derived. This was a literal 10; 130c3dc added two
     * routes and the hub boot-looped on ESP_ERR_HTTPD_HANDLERS_FULL. */
    cfg.max_uri_handlers = sizeof(routes) / sizeof(routes[0]);
    cfg.lru_purge_enable = true;
    /* The dashboard polls once a second and a phone may be open at the same time
     * as a wall display. The default of 4 sockets runs out sooner than you would
     * think once keep-alives are in play. */
    cfg.max_open_sockets = 7;
    cfg.stack_size = 6144;

    httpd_handle_t server = NULL;
    esp_err_t err = httpd_start(&server, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(err));
        return err;
    }

    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); i++) {
        httpd_uri_t u = {
            .uri      = routes[i].uri,
            .method   = routes[i].method,
            .handler  = gate,
            .user_ctx = (void *)&routes[i],
        };
        ESP_ERROR_CHECK(httpd_register_uri_handler(server, &u));
    }

    ESP_LOGI(TAG, "dashboard on :%d, calibration at /cal", WEB_PORT);
    return ESP_OK;
}
