#!/usr/bin/env python3
# =============================================================================
#  panel_learning.py - the PANEL'S OWN trainer, ported line for line, and a
#  month of learning simulated before it is trusted on the hardware.
#
#  WHY THIS FILE EXISTS
#  From item 3 the panel learns its own household: it keeps the last 28 days
#  in memory and re-fits the Isolation Forest itself, every night at 03:00.
#  scikit-learn does not run on the panel, so the panel has its own trainer
#  (LifeSense_Main/IsolationForest.h and Learn.h). This file is that trainer
#  again, in Python, step for step and with the SAME random-number generator:
#
#    1. PROOF. Given the same memory, the PC and the panel must build the
#       same forest: the same number of nodes, the same path lengths to the
#       last bit. This file exports what the panel must get (iforest_learn.h),
#       and the panel checks itself against it at every start-up - the same
#       kind of proof as the scorer's parity check.
#    2. EVIDENCE. Before any of it runs in a real house, a month of learning
#       is simulated: does the panel adapt to a resident whose day is not the
#       one written down, and is a staged bad day still caught afterwards?
#
#  THE RULES OF LEARNING (Gerald, 27 Sept 2026, second version - see below)
#    - Memory starts as the 28 days the PC model was trained on (the routine).
#      Each learned day replaces the OLDEST; after 28 the memory is all this
#      household.
#    - WARM-UP, the first 14 learned days: every scored hour is learned, and
#      the model's warnings are not sent.
#    - After warm-up: every scored hour is learned EXCEPT a critical hour or an
#      hour with an alarm - a sharp change must not become the new normal.
#    - A day with fewer than 12 learnable hours is not learned at all.
#    - Every night at 03:00, or on "Retrain now", the panel re-computes the
#      usual values and re-fits the forest from its memory.
#    - The ALERT LINES stay the PC's, which were set on 168 unseen days.
#
#  WHY THE FIRST VERSION WAS CHANGED - measured here on 27 Sept 2026.
#  Three simulated residents: as written, and 60 and 120 minutes later. A
#  month of learning with four staged bad days mixed in, then 112 fresh days
#  (limit: 8 false alerts) and 20 staged days of each anomaly:
#
#    rules                                        false/112   late still lunch night
#    first version: never learn a warning hour;   16 - 430    (does not adapt)
#      lines set by the panel from its 28 days
#    learn usual values only, PC forest + lines    3 - 59     poor
#    THIS VERSION                                  0 - 1      17   20  19-20  20
#
#  Two reasons. (1) Refusing every warning hour refuses exactly the hours in
#  which this resident differs from the written routine, so they are never
#  learned; and removing odd hours narrows the learned spread, which flags
#  more hours - the model grows stricter every night. (2) "One false alert in
#  two weeks" is an event seen about twice in 28 days: too rare to set a line
#  from. The PC had 168 separate days; the panel keeps the PC's line.
#  Warm-up 14, not 7: false alerts per week while learning were ~15, ~4, 0.
#
#  THE COST, STATED: a decline that creeps in over weeks can be learned as
#  normal, because only a sharp (critical) change is refused.
#
#  RUN IT WITH:   python panel_learning.py             (proof values + export)
#                 python panel_learning.py --simulate  (also the month of learning)
# =============================================================================

import os
import re
import sys
from datetime import date, timedelta

import numpy as np

import iforest_pipeline as P

M32 = 0xFFFFFFFF
N_FEAT = 3
N_TREES = 200               # as the PC model
PSI_MAX = 256               # points per tree, as the PC model
MEM_DAYS = 28               # the rolling memory
WARMUP_DAYS = 14            # learned days before the model's warnings go live
MIN_LEARN_HOURS = 12        # a day with fewer learnable hours is not learned
MIN_TRAIN_ROWS = 168        # fewer hours than a week and the panel will not re-fit
MIN_NORM = (5, 2)           # values needed for an hour's usual: weekday, Sunday
LEARN_SEED = 42             # the same memory always gives the same forest


def f32(x):
    """Round to single precision - where the panel stores a float."""
    return float(np.float32(x))


# c(n) for n = 0..256, rounded to float once, here. The panel reads this table
# instead of computing log() itself, which two maths libraries may round
# differently in the last place.
CN = [f32(P.c_factor(n)) for n in range(PSI_MAX + 1)]


class Rng:
    """xorshift32 (Marsaglia 2003): three shifts and three XORs, identical in
    C and Python. Not cryptographic, and does not need to be."""
    def __init__(self, seed):
        self.s = seed & M32 or 1

    def next(self):
        s = self.s
        s ^= (s << 13) & M32
        s ^= s >> 17
        s ^= (s << 5) & M32
        self.s = s
        return s


def read_header():
    """The PC model's usual values, spreads and lines, exactly as the panel
    holds them (parsed from iforest_model.h)."""
    path = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                        "..", "LifeSense_Main", "iforest_model.h")
    text = open(path).read()
    num = r"-?[0-9.]+(?:e[-+]?[0-9]+)?(?=f)"
    tables = []
    for name in ("IF_USUAL", "IF_SPREAD"):
        body = text[text.index("static const float " + name):]
        body = body[body.index("= {") + 3: body.index("};")]
        v = [f32(float(x)) for x in re.findall(num, body)]
        assert len(v) == N_FEAT * 2 * 24
        tables.append(np.array(v).reshape(N_FEAT, 2, 24).tolist())
    lines = [f32(float(re.search(r"#define %s\s+(%s)" % (n, num), text).group(1)))
             for n in ("IF_THRESH_NOTICE", "IF_THRESH_WARNING", "IF_THRESH_CRITICAL")]
    return tables[0], tables[1], lines


PC_USUAL, PC_SPREAD, PC_LINES = read_header()


# =============================================================================
#  THE MEMORY - one entry per day: day type, which hours are usable, readings
# =============================================================================

class Day:
    def __init__(self, dt):
        self.dt = dt                                   # 1 = Sunday
        self.valid = [False] * 24                      # learnable hours
        self.raw = [[0.0] * N_FEAT for _ in range(24)] # float32 readings


def seed_memory():
    """The 28 days the PC model was trained on - where learning starts."""
    rng = np.random.default_rng(P.SEED)
    mem = []
    for k in range(MEM_DAYS):
        d = date(2026, 9, 1) + timedelta(days=k)
        day = Day(P.day_type(d))
        for _, h, r in P.day_rows(P.simulate_day(d, rng), d):
            day.valid[h] = True
            day.raw[h] = [f32(r[name]) for name, _ in P.SIGNALS]
        mem.append(day)
    return mem


# =============================================================================
#  THE TRAINER - each function has a twin of the same name on the panel
# =============================================================================

def median(v):
    v = sorted(v)
    n = len(v)
    return v[n // 2] if n % 2 else (v[n // 2 - 1] + v[n // 2]) / 2.0


def learn_norms(mem):
    """usual = median, spread = 1.4826 x median absolute deviation, floored;
    Sunday spread never below weekday - as P.hourly_norms, rounded to float.
    An hour with too few values in memory falls back: a Sunday to this
    memory's weekday, anything else to the PC's."""
    usual = [[[0.0] * 24 for _ in range(2)] for _ in range(N_FEAT)]
    spread = [[[0.0] * 24 for _ in range(2)] for _ in range(N_FEAT)]
    for k, (_, floor) in enumerate(P.SIGNALS):
        own = [False] * 24                             # weekday norm from this memory
        for t in (0, 1):
            for h in range(24):
                v = [d.raw[h][k] for d in mem if d.dt == t and d.valid[h]]
                if len(v) < MIN_NORM[t]:
                    if t == 1 and own[h]:
                        usual[k][1][h] = usual[k][0][h]
                        spread[k][1][h] = spread[k][0][h]
                    else:
                        usual[k][t][h] = PC_USUAL[k][t][h]
                        spread[k][t][h] = PC_SPREAD[k][t][h]
                    continue
                if t == 0:
                    own[h] = True
                u = f32(median(v))
                mad = median([abs(x - u) for x in v])
                usual[k][t][h] = u
                spread[k][t][h] = f32(max(1.4826 * mad, floor))
        for h in range(24):
            spread[k][1][h] = max(spread[k][1][h], spread[k][0][h])
    return usual, spread


def z_of(raw, dt, h, usual, spread):
    return [f32((raw[k] - usual[k][dt][h]) / spread[k][dt][h]) for k in range(N_FEAT)]


def learn_rows(mem, usual, spread):
    """Every learnable hour, oldest day first."""
    return [z_of(d.raw[h], d.dt, h, usual, spread)
            for d in mem for h in range(24) if d.valid[h]]


class Forest:
    def __init__(self):
        self.feat, self.thr, self.left, self.right, self.offs = [], [], [], [], []
        self.cnorm = 0.0


def learn_fit(X, seed=LEARN_SEED):
    """Liu, Ting & Zhou's algorithm, exactly as the panel runs it."""
    rng = Rng(seed)
    n = len(X)
    fr = Forest()
    psi = min(PSI_MAX, n)
    limit = 0
    while (1 << limit) < psi:
        limit += 1                                     # ceil(log2(psi)): 8 for 256
    fr.cnorm = CN[psi]

    for _ in range(N_TREES):
        idx = list(range(n))
        for i in range(psi):                           # partial Fisher-Yates
            j = i + rng.next() % (n - i)
            idx[i], idx[j] = idx[j], idx[i]
        base = len(fr.feat)
        fr.offs.append(base)

        def build(rows, depth):
            me = len(fr.feat)
            fr.feat.append(-1); fr.thr.append(0.0); fr.left.append(-1); fr.right.append(-1)
            if depth >= limit or len(rows) <= 1:
                fr.thr[me] = CN[len(rows)]
                return me - base
            f0 = rng.next() % N_FEAT
            f = -1
            for k in range(N_FEAT):                    # first feature that varies here
                c = (f0 + k) % N_FEAT
                lo = min(X[r][c] for r in rows)
                hi = max(X[r][c] for r in rows)
                if hi > lo:
                    f = c
                    break
            if f < 0:                                  # all identical: a leaf
                fr.thr[me] = CN[len(rows)]
                return me - base
            u = rng.next() / 4294967296.0              # [0, 1)
            p = f32(lo + u * (hi - lo))
            if p >= hi:                                # rounding must not reach the top
                p = float(np.nextafter(np.float32(hi), np.float32(-np.inf)))
            fr.feat[me] = f
            fr.thr[me] = p
            fr.left[me] = build([r for r in rows if X[r][f] <= p], depth + 1)
            fr.right[me] = build([r for r in rows if X[r][f] > p], depth + 1)
            return me - base

        build(idx[:psi], 0)
    return fr


def path_sum(fr, x):
    total = 0.0
    for base in fr.offs:
        node, depth = 0, 0
        while fr.feat[base + node] >= 0:
            f = fr.feat[base + node]
            node = fr.left[base + node] if x[f] <= fr.thr[base + node] else fr.right[base + node]
            depth += 1
        total += depth + fr.thr[base + node]
    return total


class Model:
    """What the panel scores with: usual values, forest, and the PC's lines."""
    def __init__(self, usual, spread, fr):
        self.usual, self.spread, self.fr, self.lines = usual, spread, fr, PC_LINES

    def score_raw(self, raw, dt, h):
        x = z_of(raw, dt, h, self.usual, self.spread)
        return 2.0 ** (-(path_sum(self.fr, x) / N_TREES) / self.fr.cnorm)


def learn_retrain(mem):
    usual, spread = learn_norms(mem)
    X = learn_rows(mem, usual, spread)
    if len(X) < MIN_TRAIN_ROWS:
        return None                                    # keep the model it has
    return Model(usual, spread, learn_fit(X))


def learn_day(mem, day, learned):
    """End of day: add it to memory if enough of it is learnable. Returns the
    new memory and the new count of learned days."""
    if sum(day.valid) < MIN_LEARN_HOURS:
        return mem, learned
    return mem[1:] + [day], learned + 1


def learnable(score, alarm, learned, lines):
    """The rule for one hour: everything during warm-up; after it, not a
    critical hour and not an hour with an alarm."""
    if alarm:
        return False
    return learned < WARMUP_DAYS or score < lines[2]


# =============================================================================
#  THE PROOF VALUES, AND THE EXPORT
# =============================================================================

TEST_DAY, TEST_HOUR = 10, 14      # a memory hour whose path sum the panel must match


def c_float(x):
    t = "%.9g" % x
    return (t if any(c in t for c in ".en") else t + ".0") + "f"


def export(mem, model, path=None):
    if path is None:
        path = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                            "..", "LifeSense_Main", "iforest_learn.h")
    F = c_float
    with open(path, "w", newline="\n") as h:
        h.write("// iforest_learn.h - GENERATED by docs/panel_learning.py. Do not edit.\n")
        h.write("// Where the panel's learning starts, and what its trainer must reproduce.\n\n")
        h.write("#pragma once\n#include <stdint.h>\n\n")
        h.write("#define LEARN_MEM_DAYS     %d\n" % MEM_DAYS)
        h.write("#define LEARN_WARMUP_DAYS  %d    // learned days before warnings go live\n" % WARMUP_DAYS)
        h.write("#define LEARN_MIN_HOURS    %d    // learnable hours for a day to be learned\n" % MIN_LEARN_HOURS)
        h.write("#define LEARN_MIN_ROWS     %d   // hours needed to re-fit\n" % MIN_TRAIN_ROWS)
        h.write("#define LEARN_MIN_WEEKDAY  %d\n#define LEARN_MIN_SUNDAY   %d\n" % MIN_NORM)
        h.write("#define LEARN_SEED         %du\n" % LEARN_SEED)
        h.write("#define LEARN_PSI_MAX      %d\n" % PSI_MAX)
        h.write("static const float LEARN_FLOOR[3] = { %s };\n\n" % ", ".join(F(fl) for _, fl in P.SIGNALS))
        h.write("// c(n), n = 0..256, rounded once here so both sides use the same values.\n")
        h.write("static const float LEARN_CN[%d] = {\n" % len(CN))
        for i in range(0, len(CN), 8):
            h.write("  " + ", ".join(F(c) for c in CN[i:i + 8]) + ",\n")
        h.write("};\n\n")
        h.write("// The starting memory: the 28 days the PC model learned. raw = motion,\n")
        h.write("// stillness, cooking. Every hour of a generated day is scorable.\n")
        h.write("static const uint8_t LEARN_SEED_DT[%d] = { %s };\n"
                % (MEM_DAYS, ", ".join(str(d.dt) for d in mem)))
        h.write("static const float LEARN_SEED_RAW[%d][24][3] = {\n" % MEM_DAYS)
        for d in mem:
            h.write(" {" + ",\n  ".join("{%s}" % ", ".join(F(v) for v in d.raw[hh])
                                        for hh in range(24)) + "},\n")
        h.write("};\n\n")
        h.write("// The trainer's proof: fitted on the starting memory with LEARN_SEED,\n")
        h.write("// the panel must get exactly these.\n")
        h.write("#define LEARN_TEST_DAY     %d\n#define LEARN_TEST_HOUR    %d\n" % (TEST_DAY, TEST_HOUR))
        h.write("#define LEARN_TEST_NODES   %d\n" % len(model.fr.feat))
        x = z_of(mem[TEST_DAY].raw[TEST_HOUR], mem[TEST_DAY].dt, TEST_HOUR,
                 model.usual, model.spread)
        h.write("#define LEARN_TEST_PATHSUM %.17g   // exact, in double\n" % path_sum(model.fr, x))
        h.write("#define LEARN_TEST_Z0      %s   // and the first feature, exact\n" % F(x[0]))
    return path


# =============================================================================
#  THE MONTH OF LEARNING, SIMULATED
# =============================================================================

def raw_of(r):
    return [f32(r[name]) for name, _ in P.SIGNALS]


def evaluate(model, n, seed, shift=0):
    """False alerts over n fresh normal days, and staged anomalies caught."""
    rng = np.random.default_rng(seed)
    s, keys = [], []
    for k in range(n):
        d = date(2027, 6, 1) + timedelta(days=k)
        for _, h, r in P.day_rows(P.simulate_day(d, rng, shift=shift), d):
            s.append(model.score_raw(raw_of(r), P.day_type(d), h))
            keys.append(k * 24 + h)
    false = P.alerts(s, keys, model.lines[1], model.lines[2])
    caught = []
    rng = np.random.default_rng(seed + 1)
    for name in P.ANOMALIES:
        c = 0
        for k in range(20):
            d = date(2026, 12, 1) + timedelta(days=k)
            rows = P.day_rows(P.simulate_day(d, rng, name, shift), d)
            ss = [model.score_raw(raw_of(r), P.day_type(d), h) for _, h, r in rows]
            c += P.alerts(ss, [h for _, h, _ in rows], model.lines[1], model.lines[2]) > 0
        caught.append(c)
    return false, caught


def simulate_month(shift, days=35, anomaly_days=(8, 15, 22, 29)):
    """A resident whose routine runs `shift` minutes later than the written one.
    Every day: score its hours with the model of the moment, learn the day by
    the rules above, re-fit at 03:00. Staged bad days are mixed in."""
    mem = seed_memory()
    model = learn_retrain(mem)
    rng = np.random.default_rng(2026 + shift)
    learned = 0
    weekly = [0] * ((days + 6) // 7)
    kinds = iter(P.ANOMALIES * 3)
    for k in range(days):
        d = date(2027, 1, 4) + timedelta(days=k)
        anomaly = next(kinds) if k in anomaly_days else None
        dt = P.day_type(d)
        new = Day(dt)
        s, keys = [], []
        for _, h, r in P.day_rows(P.simulate_day(d, rng, anomaly, shift), d):
            raw = raw_of(r)
            sc = model.score_raw(raw, dt, h)
            s.append(sc); keys.append(h)
            if learnable(sc, False, learned, model.lines):
                new.valid[h] = True
                new.raw[h] = raw
        if anomaly is None:
            weekly[k // 7] += P.alerts(s, keys, model.lines[1], model.lines[2])
        mem, learned = learn_day(mem, new, learned)
        model = learn_retrain(mem) or model            # 03:00
    return weekly, model


def main(argv):
    mem = seed_memory()
    model = learn_retrain(mem)
    print("1. The panel's trainer on its starting memory: %d nodes" % len(model.fr.feat))
    print("   wrote %s" % export(mem, model))
    if "--simulate" not in argv:
        return
    print("2. A month of learning, then 112 fresh days (limit 8 false alerts):")
    for shift in (0, 60, 120):
        weekly, learned_model = simulate_month(shift)
        f, c = evaluate(learned_model, 112, 77, shift)
        print("   %3d min later than written: false alerts by week %s -> after: %d, caught %s of 20"
              % (shift, weekly, f, c), flush=True)


if __name__ == "__main__":
    main(sys.argv[1:])
