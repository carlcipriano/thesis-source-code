#!/usr/bin/env python3
# =============================================================================
#  demo_calibration.py - what a NORMAL hour looks like when it is squeezed
#  into two minutes, for the panel's demo mode.
#
#  WHY THIS EXISTS
#  Demo mode shows the model at a defense in minutes instead of days: one
#  virtual hour lasts DEMO_HOUR_S real seconds. The clock speeds up; the radar
#  does not. A busy person still sends a movement report about every 12 s, so
#  in two minutes a busy hour yields ~10 reports instead of ~290, and a
#  sleeper's occasional twitch (one in twenty minutes) is never seen at all.
#  Compared with a REAL hour's usual values, every compressed hour looks
#  strange - measured: 2 to 3 false alerts per normal demo day, whatever the
#  way of counting stillness, even with five-minute hours.
#
#  So in demo mode the panel compares a compressed hour with a compressed
#  NORMAL hour: the written routine's days, squeezed the same way. Each real
#  report survives with probability DEMO_HOUR_S / 3600 - exactly the share of
#  reports two minutes of a real hour contain. The forest is the PC's own;
#  only the usual values and the warning line are the demo's.
#
#  THE WARNING LINE (Gerald, 27 Sept 2026). Compressed hours are noisy - a TV
#  hour gives 3 reports, give or take 2 - so a line strict enough for the real
#  budget catches almost nothing (0.696: 0-1 of 20). Measured trade-off, 2-min
#  hours: 0.586 -> 0.33 false alerts per 24 virtual hours; 0.64 -> 0.03, with
#  late wake, afternoon and night caught 19-20/20 and skipped lunch 12/20.
#  0.64 chosen: a false alert in front of the panel is the worst outcome.
#
#  RUN IT WITH:   python demo_calibration.py     (writes iforest_demo.h)
# =============================================================================

import os
import sys
from datetime import date, timedelta

import numpy as np

import iforest_pipeline as P

DEMO_HOUR_S = 120            # one virtual hour, in real seconds
DEMO_WARNING = 0.64          # the demo's warning line (see above)
CAL_DAYS = 48                # compressed normal days for the usual values
SEED = 11


def longest(b):
    run = best = 0
    for x in b:
        run = run + 1 if x else 0
        best = max(best, run)
    return best


def compress(day, rng):
    """A real minute table -> one demo day's hourly readings, as the panel
    counts them: each virtual minute keeps each of its real minute's reports
    with probability DEMO_HOUR_S/3600; motion is scaled back to per real hour;
    a virtual minute with no report is a motionless one; the appliance is read
    once per virtual minute."""
    out = {}
    for h in range(24):
        sl = slice(h * 60, h * 60 + 60)
        n = rng.binomial(day["motion"][sl].astype(int), DEMO_HOUR_S / 3600.0)
        amps = day["amps"][sl]
        out[h] = {"motion": float(n.sum()) * 3600.0 / DEMO_HOUR_S,
                  "still": float(longest(n == 0)),
                  "amp_minutes": float(amps[amps >= P.AMP_FLOOR].sum())}
    for h in range(24):
        out[h]["cooking"] = sum(out[k]["amp_minutes"] for k in range(max(0, h - 2), h + 1))
    return out


def weekdays(start, n):
    """Demo mode compares with a weekday: Mass is not something one performs."""
    out, d = [], start
    while len(out) < n:
        if d.weekday() != 6:
            out.append(d)
        d += timedelta(days=1)
    return out


def main():
    train = P.days_of(date(2026, 9, 1), 28, np.random.default_rng(P.SEED))
    u0, s0 = P.hourly_norms(train)
    forest = P.fit(P.to_matrix(train, u0, s0))          # the PC's forest, exactly
    rng = np.random.default_rng(SEED)

    cal = [compress(P.simulate_day(d, rng), rng) for d in weekdays(date(2026, 9, 1), CAL_DAYS)]
    usual, spread = {}, {}
    for name, floor in P.SIGNALS:
        for h in range(24):
            v = np.array([c[h][name] for c in cal])
            m = float(np.median(v))
            usual[(name, h)] = m
            spread[(name, h)] = max(1.4826 * float(np.median(np.abs(v - m))), floor)

    def scores(rd):
        X = np.array([[np.float32((rd[h][n] - usual[(n, h)]) / spread[(n, h)]) for n, _ in P.SIGNALS]
                      for h in range(24)], dtype=np.float32)
        return list(-forest.score_samples(X))

    normal = [scores(compress(P.simulate_day(d, rng), rng)) for d in weekdays(date(2027, 6, 1), 60)]
    flat = np.concatenate(normal)
    crit = 0.736316771                                  # the PC's critical line, unchanged
    lines = [min(float(np.percentile(flat, 95)), DEMO_WARNING), DEMO_WARNING, crit]
    fa = sum(P.alerts(sc, list(range(24)), lines[1], lines[2]) for sc in normal) / len(normal)
    caught = []
    for an in P.ANOMALIES:
        caught.append(sum(P.alerts(scores(compress(P.simulate_day(d, rng, an), rng)),
                                   list(range(24)), lines[1], lines[2]) > 0
                          for d in weekdays(date(2026, 12, 1), 20)))
    print("demo: %d-s hours, lines %.4f / %.4f / %.4f" % (DEMO_HOUR_S, *lines))
    print("      false alerts per 24 virtual hours %.2f, caught of 20 %s" % (fa, caught))

    path = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                        "..", "LifeSense_Main", "iforest_demo.h")
    F = lambda x: (lambda t: (t if any(c in t for c in ".en") else t + ".0") + "f")("%.9g" % x)
    table = lambda d: ",\n".join(" {" + ", ".join(F(d[(n, h)]) for h in range(24)) + "}"
                                 for n, _ in P.SIGNALS)
    with open(path, "w", newline="\n") as f:
        f.write("// iforest_demo.h - GENERATED by docs/demo_calibration.py. Do not edit.\n")
        f.write("// Demo mode: a normal hour as it looks squeezed into IF_DEMO_HOUR_S seconds.\n\n")
        f.write("#pragma once\n\n")
        f.write("#define IF_DEMO_HOUR_S %d\n" % DEMO_HOUR_S)
        f.write("// Measured: %.2f false alerts per 24 virtual hours; caught of 20: %s\n"
                % (fa, ", ".join("%s %d" % (a, c) for a, c in zip(P.ANOMALIES, caught))))
        f.write("static const float IF_DEMO_LINES[3] = { %s };\n" % ", ".join(F(x) for x in lines))
        f.write("static const float IF_DEMO_USUAL[3][24] = {\n%s };\n" % table(usual))
        f.write("static const float IF_DEMO_SPREAD[3][24] = {\n%s };\n" % table(spread))
    print("      wrote %s" % path)


if __name__ == "__main__":
    main()
