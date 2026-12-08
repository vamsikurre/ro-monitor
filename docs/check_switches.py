"""Pin switches_plausible() and tank_switch_pct() in app_main.c.

Lifted from between the SWITCH_PCT_BEGIN/END markers and built with gcc, so what
is tested is what ships. TWT (0x03) has four XKC switches on its standpipe and
RWT (0x02) two; byte 7 of CMD_READ_LEVEL carries fitted (high nibble) and wet
(low nibble).

    python docs/check_switches.py    # from the repo root
"""
import io
import os
import subprocess
import sys
import tempfile

MAIN = 'firmware/hub_prod/main/app_main.c'
PRIV = 'firmware/hub_prod/main/app_priv.h'
BEGIN, END = '/* SWITCH_PCT_BEGIN', '/* SWITCH_PCT_END */'

HARNESS = r'''
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
%s
%s
static int bad;
static void pct(uint8_t sw, int want) {
    int got = tank_switch_pct(sw);
    if (got != want) { printf("FAIL pct(0x%%02X) = %%d, want %%d\n", sw, got, want); bad++; }
}
static void ok(uint8_t sw, bool want) {
    if (switches_plausible(sw) != want) { printf("FAIL plausible(0x%%02X) != %%d\n", sw, want); bad++; }
}
int main(void) {
    /* TWT, all four fitted: each step, bottom up. */
    pct(0xF0, 0);
    pct(0xF1, SW_PCT_DEAD_LOW);
    pct(0xF3, SW_PCT_LOW);
    pct(0xF7, SW_PCT_HIGH);
    pct(0xFF, SW_PCT_OVERFLOW);
    /* Wet above dry is a fault, not a level. */
    pct(0xF2, -1); pct(0xF4, -1); pct(0xF8, -1); pct(0xF5, -1); pct(0xFB, -1);
    /* Old node firmware (byte 7 = 0) and RWT's two switches give no step level. */
    pct(0x00, -1); pct(0x99, -1); pct(0x91, -1);
    /* RWT: dead low + overflow fitted. Unfitted bits never count. */
    ok(0x90, true); ok(0x91, true); ok(0x99, true);
    ok(0x98, false);                 /* overflow wet, dead low dry */
    ok(0x00, true);
    /* High tripped and alerts on: the high step must read as full. */
    if (!(SW_PCT_HIGH > ALERT_TANK_FULL_PCT)) { puts("FAIL SW_PCT_HIGH not above full"); bad++; }
    puts(bad ? "switches: FAILED" : "switches: ok");
    return bad != 0;
}
'''


def main():
    src = io.open(MAIN, encoding='utf-8').read()
    a, b = src.index(BEGIN), src.index(END)
    defs = ''.join(l for l in io.open(PRIV, encoding='utf-8')
                   if l.startswith(('#define SW_', '#define ALERT_TANK_FULL_PCT')))
    with tempfile.TemporaryDirectory() as d:
        c, exe = os.path.join(d, 't.c'), os.path.join(d, 't.exe')
        io.open(c, 'w', encoding='utf-8').write(HARNESS % (defs, src[a:b]))
        subprocess.check_call(['gcc', '-Wall', '-Werror', '-o', exe, c])
        return subprocess.call([exe])


if __name__ == '__main__':
    sys.exit(main())
