"""Pin twt_ctl_step() and tctl_quiet() in app_main.c: the hub's RO run permit.

Relay 1 on the Aster TWT FLOTY input is wired COM/NO (WIRING.md 7.3): energised
permits production, so this function is the only thing that can start the plant.
Day fills low -> high, quiet hours dead low -> low, and every safety hold drops
the relay. Lifted from between TWT_CTL_BEGIN/END (and SWITCH_PCT, which it uses)
and built with gcc, so what is tested is what ships.

    python docs/check_twt_ctl.py    # from the repo root
"""
import io
import os
import subprocess
import sys
import tempfile

MAIN = 'firmware/hub_prod/main/app_main.c'
PRIV = 'firmware/hub_prod/main/app_priv.h'
BLOCKS = [('/* SWITCH_PCT_BEGIN', '/* SWITCH_PCT_END */'),
          ('/* TWT_CTL_BEGIN', '/* TWT_CTL_END */')]

HARNESS = r'''
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
%s
%s
static int bad;
static tctl_why_t why;
static bool on;
/* n polls, enabled, online, quiet 22 -> 6 */
static bool run(tctl_t *c, int n, uint8_t sw, int hour) {
    for (int i = 0; i < n; i++) on = twt_ctl_step(c, true, true, sw, hour, 22, 6, &why);
    return on;
}
#define CHECK(name, cond) do { if (!(cond)) { printf("FAIL %%s (why=%%d)\n", name, (int)why); bad++; } } while (0)
int main(void) {
    tctl_t c = {0};
    on = twt_ctl_step(&c, false, true, 0xF0, 12, 22, 6, &why);
    CHECK("off_by_default", !on && why == TCTL_OFF);

    c = (tctl_t){0};
    CHECK("day_start_low", run(&c, 5, 0xF1, 12) && why == TCTL_FILLING);
    CHECK("day_stop_high", !run(&c, 5, 0xF7, 12) && why == TCTL_IDLE);
    CHECK("day_no_restart_above_low", !run(&c, 5, 0xF3, 12));

    c = (tctl_t){0};
    CHECK("night_waits_dead_low", !run(&c, 5, 0xF1, 23) && why == TCTL_QUIET);
    CHECK("night_starts_dead_low", run(&c, 5, 0xF0, 23));
    CHECK("night_stops_low", !run(&c, 5, 0xF3, 23));

    c = (tctl_t){0};
    run(&c, 5, 0xF0, 23);
    CHECK("night_run_continues_at_6", run(&c, 5, 0xF3, 6));
    CHECK("day_run_stops_high_after_6", !run(&c, 5, 0xF7, 6));

    c = (tctl_t){0};
    CHECK("unknown_clock_is_day", run(&c, 5, 0xF1, -1));

    c = (tctl_t){0};
    CHECK("boot_between_low_high_stays_off", !run(&c, 5, 0xF3, 12));

    c = (tctl_t){0};
    run(&c, 5, 0xF1, 12); run(&c, 5, 0xF3, 12);
    run(&c, 1, 0xF7, 12);
    CHECK("blip_ignored", run(&c, 5, 0xF3, 12));

    on = twt_ctl_step(&c, true, false, 0xF3, 12, 22, 6, &why);
    CHECK("offline_blip_keeps_running", on);
    run(&c, 1, 0xF3, 12);
    for (int i = 0; i < 5; i++) on = twt_ctl_step(&c, true, false, 0xF3, 12, 22, 6, &why);
    CHECK("offline_holds", !on && why == TCTL_HOLD_OFFLINE);
    CHECK("offline_resume", run(&c, 5, 0xF3, 12));

    CHECK("overflow_holds", !run(&c, 5, 0xFF, 12) && why == TCTL_HOLD_OVERFLOW);
    CHECK("overflow_clears_want", !run(&c, 5, 0xF7, 12) && why == TCTL_IDLE);

    c = (tctl_t){0};
    CHECK("implausible_holds", !run(&c, 5, 0xF4, 12) && why == TCTL_HOLD_SWITCHES);
    c = (tctl_t){0};
    CHECK("two_switches_holds", !run(&c, 5, 0x91, 12) && why == TCTL_HOLD_SWITCHES);

    /* Review 2026-12-08 #1: a flickering dead-low must not freeze the high or
     * overflow decisions (the old whole-byte debounce never settled). */
    c = (tctl_t){0};
    run(&c, 5, 0xF1, 12); run(&c, 5, 0xF3, 12);
    for (int i = 0; i < 6; i++) run(&c, 1, (i & 1) ? 0xF6 : 0xF7, 12);
    CHECK("flicker_high_stops", !on);
    c = (tctl_t){0};
    run(&c, 5, 0xF1, 12); run(&c, 5, 0xF3, 12);
    run(&c, 1, 0xFF, 12);
    CHECK("overflow_raw_stops_at_once", !on && why == TCTL_HOLD_OVERFLOW);
    for (int i = 0; i < 6; i++) run(&c, 1, (i & 1) ? 0xFE : 0xFF, 12);
    CHECK("flicker_overflow_holds", !on && why == TCTL_HOLD_OVERFLOW);
    /* Review #2: high switch dead (dry) - overflow must stop and NOT restart
     * once the level falls back under the overflow switch. */
    c = (tctl_t){0};
    run(&c, 5, 0xF1, 12); run(&c, 5, 0xF3, 12);
    CHECK("dead_high_overflow_holds", !run(&c, 5, 0xFB, 12) && why == TCTL_HOLD_OVERFLOW);
    CHECK("dead_high_no_restart", !run(&c, 5, 0xF3, 12));

    /* Final review #5: a switch-fault hold must end the run, or a dead-dry low
     * switch short-cycles the motor around the high switch. */
    c = (tctl_t){0};
    run(&c, 5, 0xF1, 12); run(&c, 5, 0xF3, 12);
    CHECK("switch_fault_holds", !run(&c, 5, 0xF5, 12) && why == TCTL_HOLD_SWITCHES);
    CHECK("switch_fault_no_restart", !run(&c, 5, 0xF3, 12));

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

    CHECK("quiet_wrap", tctl_quiet(23, 22, 6) && tctl_quiet(3, 22, 6) &&
                        !tctl_quiet(6, 22, 6) && !tctl_quiet(12, 22, 6) &&
                        !tctl_quiet(21, 22, 6) && !tctl_quiet(3, 5, 5) &&
                        !tctl_quiet(-1, 22, 6) && tctl_quiet(13, 13, 15));
    puts(bad ? "twt-ctl: FAILED" : "twt-ctl: ok");
    return bad != 0;
}
'''


def main():
    src = io.open(MAIN, encoding='utf-8').read()
    body = ''
    for begin, end in BLOCKS:
        if begin not in src:
            print('FAIL: marker %s not found in %s' % (begin, MAIN))
            return 1
        body += src[src.index(begin):src.index(end)] + '\n'
    defs = ''.join(l for l in io.open(PRIV, encoding='utf-8')
                   if l.startswith(('#define SW_', '#define TWT_CTL_')))
    with tempfile.TemporaryDirectory() as d:
        c, exe = os.path.join(d, 't.c'), os.path.join(d, 't.exe')
        io.open(c, 'w', encoding='utf-8').write(HARNESS % (defs, body))
        subprocess.check_call(['gcc', '-Wall', '-Werror', '-Wno-unused-function', '-o', exe, c])
        return subprocess.call([exe])


if __name__ == '__main__':
    sys.exit(main())
