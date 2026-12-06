#!/usr/bin/env python3
# =============================================================================
#  iforest_pipeline.py  -  version 2, 27 September 2026
#
#  The Isolation Forest for LifeSense: build a normal routine, learn it, set
#  the alert lines, test it against staged anomalies, and export the model for
#  the panel.
#
#  WHAT CHANGED FROM VERSION 1 (git history has it), AND WHY
#    Version 1 simulated four rooms (bedroom, kitchen, bathroom, living) and
#    events of its own invention. The system that was built has ONE ceiling
#    unit and the wall panel, and it writes an 18-column CSV. So:
#      - 3 features instead of 14, each compared with its usual value for
#        that hour of the day. Rooms cannot exist on this hardware (E1), and
#        section 5 records how measurement cut the rest down to three.
#      - Features come from the panel's own CSV, and the generator produces
#        the SAME minute-by-minute table that the CSV reader produces, so a
#        generated day and a real day go through identical code.
#      - All three alert lines and the 24 hourly norms are exported with the
#        trees (E3), with an assert on array bounds (E6), and the export is
#        checked against sklearn before it is written (E2).
#
#  THE ORDER OF THINGS
#    1. Resident routine (Gerald, 27 Sept) -> a minute table for each day.
#    2. Minute table -> the hour's readings -> 3 features against usual.
#    3. 28 normal days -> the usual values, and the forest (200 trees).
#    4. 168 more normal days it never saw -> the alert lines, with a safety
#       margin, so that at most one false alert happens every two weeks;
#       then checked on 224 fresh days.
#    5. Staged anomalies (the four the actor will perform) -> how many are
#       caught, and in which hour.
#    6. Export to iforest_model.h, and prove the exported arrays give exactly
#       sklearn's scores.
#
#  RUN IT WITH:   python iforest_pipeline.py              (build and export)
#                 python iforest_pipeline.py logs/*.csv   (also read real days)
#  REQUIRES:      pip install numpy scikit-learn
# =============================================================================

import csv                                   # the panel's day files
import math                                  # log, sin, cos
import sys                                   # command-line file names
from datetime import date, timedelta         # calendar arithmetic

import numpy as np                           # arrays
from sklearn.ensemble import IsolationForest  # the algorithm itself

SEED = 42                                    # one seed, so every run is identical


# =============================================================================
#  SECTION 1 - WHAT THE HARDWARE PRODUCES, MEASURED (27 Sept, 21-25 Sept logs)
#
#  The generator must produce numbers that look like THIS panel's, or the
#  actor's real hours would look strange to a model that learned from
#  invented ones. Measured per full hour from the card:
#      present almost all hour : ~290 motion reports, intensity ~4.9
#      present part of the hour: ~95 motion reports, intensity ~1.0
#      room empty              : ~0 motion reports, intensity 0
#  Each STATE below is one minute of a kind of behaviour. "motion" is the
#  average number of motion reports in that minute, "level" the radar's
#  movement intensity, "present" whether the radar sees somebody.
# =============================================================================

STATES = {
    #            present  motion/min  level
    "sleep":    (1,       0.05,       0.2),   # asleep: an occasional twitch
    "still":    (1,       0.3,        0.5),   # nap, praying, sitting quietly
    "calm":     (1,       1.6,        1.0),   # TV, meals, radio - about 95 an hour
    "active":   (1,       4.8,        4.9),   # chores, cooking - about 290 an hour
    "out":      (0,       0.0,        0.0),   # not in the radar's view
}

COOK_AMPS = 3.6      # rice cooker / hot plate, measured 3.8-4.7 A on the rig
KETTLE_AMPS = 5.2    # merienda kettle, short and high
AMP_FLOOR = 0.5      # ac.min_amps: below this nothing is "in use"


# =============================================================================
#  SECTION 2 - THE RESIDENT'S ROUTINE (Gerald, 27 September 2026)
#
#  Sleeps at 21:00 and wakes at 05:00, waking once or twice in the night.
#  Breakfast 08:00, out to a neighbour 08:30-09:00, lunch 12:00, siesta until
#  about 13:00, merienda 15:00, dinner 18:00-19:00. Added as typical of a
#  Filipino household and agreed: morning prayer, sweeping and watering the
#  plants, radio and TV, and Mass on Sunday morning.
#
#  Each entry is (start "HH:MM", end "HH:MM", state, appliance amps or 0,
#  jitter in minutes). Every day moves each boundary by a random amount up to
#  its jitter, so the model learns a ROUTINE, not one fixed script.
# =============================================================================

def weekday_plan():
    return [
        ("00:00", "05:00", "sleep",  0,           0),
        ("05:00", "05:20", "active", 0,          10),   # wakes, washes
        ("05:20", "05:50", "still",  0,          10),   # morning prayer
        ("05:50", "06:30", "calm",   0,          10),   # coffee, radio
        ("06:30", "06:50", "out",    0,          10),   # watering the plants outside
        ("06:50", "07:30", "active", 0,          10),   # sweeping
        ("07:30", "08:00", "active", COOK_AMPS,  10),   # prepares breakfast
        ("08:00", "08:30", "calm",   0,          10),   # breakfast
        ("08:30", "09:00", "out",    0,          10),   # visits the neighbour
        ("09:00", "11:00", "mixed",  0,          15),   # chores, radio
        ("11:00", "12:00", "active", COOK_AMPS,  10),   # cooks lunch
        ("12:00", "12:30", "calm",   0,          10),   # lunch
        ("12:30", "13:00", "still",  0,          10),   # siesta
        ("13:00", "15:00", "calm",   0,          15),   # TV, telenovela
        ("15:00", "15:10", "calm",   KETTLE_AMPS, 10),  # merienda
        ("15:10", "17:30", "mixed",  0,          15),   # light activity
        ("17:30", "18:00", "active", COOK_AMPS,  10),   # cooks dinner
        ("18:00", "19:00", "calm",   0,          15),   # dinner
        ("19:00", "20:40", "calm",   0,          15),   # TV
        ("20:40", "21:00", "still",  0,          10),   # evening prayer
        ("21:00", "24:00", "sleep",  0,          10),
    ]


def sunday_plan():
    """The weekday, with 06:30-09:00 replaced by Mass and a later breakfast -
    no plants, no sweeping and no neighbour on a Sunday morning."""
    plan = [p for p in weekday_plan() if not hm("06:30") <= hm(p[0]) < hm("09:00")]
    plan += [("06:30", "08:00", "out",    0,         10),   # Mass
             ("08:00", "08:30", "active", COOK_AMPS, 10),   # breakfast after
             ("08:30", "09:00", "calm",   0,         10)]
    return sorted(plan, key=lambda p: hm(p[0]))


def hm(s):
    """'HH:MM' -> minute of the day."""
    h, m = s.split(":")
    return int(h) * 60 + int(m)


# =============================================================================
#  SECTION 3 - THE MINUTE TABLE, AND THE DAY GENERATOR
#
#  One row per minute of the day, whether generated or read from the card:
#      recorded  : 1 if the panel was running that minute
#      present   : the radar sees somebody
#      motion    : motion reports in that minute
#      level     : movement intensity
#      amps      : appliance current
#      door      : 1 if the door OPENED in that minute
# =============================================================================

def empty_day():
    z = lambda dt: np.zeros(1440, dtype=dt)
    return {"recorded": np.ones(1440, dtype=np.int8), "present": z(np.int8),
            "motion": z(np.float32), "level": z(np.float32),
            "amps": z(np.float32), "door": z(np.int8)}


def fill(day, rng, a, b, state, amps=0.0):
    """Minutes a..b-1 in one state, drawn from that state's measured numbers."""
    a, b = max(0, a), min(1440, b)
    if b <= a:
        return
    present, motion, level = STATES[state]
    n = b - a
    day["present"][a:b] = present
    day["motion"][a:b] = rng.poisson(motion, n)
    day["level"][a:b] = np.clip(rng.normal(level, 0.4 * level + 0.2, n), 0, 100) * present
    if amps:
        day["amps"][a:b] = np.clip(rng.normal(amps, 0.25, n), 0, None)


def simulate_day(d, rng, anomaly=None, shift=0):
    """One day's minute table for date d. `anomaly` names a staged one.
    `shift` moves the whole routine later by that many minutes - a resident
    whose day differs from the one written down (panel_learning.py). 0, the
    default, leaves every random draw exactly as before."""
    day = empty_day()
    plan = sunday_plan() if d.weekday() == 6 else weekday_plan()

    # Move each boundary by its jitter, keeping the day in order.
    starts = []
    for s, e, state, amps, jit in plan:
        starts.append(hm(s) + shift + (int(rng.integers(-jit, jit + 1)) if jit else 0))
    starts[0] = 0
    ends = starts[1:] + [1440]

    prev_state = None
    for (s, e, state, amps, jit), a, b in zip(plan, starts, ends):
        if state == "mixed":                      # alternate calm and active
            t = a
            while t < b:
                k = int(rng.integers(15, 35))
                fill(day, rng, t, min(b, t + k), rng.choice(["calm", "active", "calm"]))
                t += k
        else:
            fill(day, rng, a, b, state, amps)
        if state == "out" and prev_state != "out":
            day["door"][a] = 1                    # leaves: the door opens
        if prev_state == "out" and state != "out":
            day["door"][a] = 1                    # comes back: it opens again
        prev_state = state

    # One or two night wakings: up for a few minutes, out to the bathroom.
    for _ in range(int(rng.integers(1, 3))):
        t = int(rng.integers(30, 270))            # 00:30-04:30
        fill(day, rng, t, t + 2, "active")
        fill(day, rng, t + 2, t + 2 + int(rng.integers(3, 7)), "out")
        fill(day, rng, t + 8, t + 10, "active")

    # ---- Staged anomalies - EVALUATION ONLY, never in training -------------
    # The windows move with the routine (`shift`), so a staged "skipped lunch"
    # still falls on THIS resident's lunch. Night wandering stays at 01:00.
    a = shift
    if anomaly == "late_wake":                    # asleep until 08:30
        fill(day, rng, 300 + a, 510 + a, "sleep")
        day["amps"][300 + a:510 + a] = 0
        day["door"][300 + a:540 + a] = 0
        fill(day, rng, 510 + a, 540 + a, "calm")
    elif anomaly == "afternoon_still":            # lies motionless 13:00-17:00 -
        fill(day, rng, 780 + a, 1020 + a, "sleep")  # what the actor performs
        day["amps"][780 + a:1020 + a] = 0
    elif anomaly == "skipped_lunch":              # no cooking, sits instead
        fill(day, rng, 650 + a, 740 + a, "calm")
        day["amps"][650 + a:740 + a] = 0
    elif anomaly == "night_wandering":            # up and about at 01:00-03:00
        fill(day, rng, 60, 180, "active")
        day["door"][120] = 1
        day["door"][135] = 1
    return day


# =============================================================================
#  SECTION 4 - READING THE PANEL'S CSV INTO THE SAME MINUTE TABLE
#
#  The panel writes several kinds of row (KNOWN_ISSUES E5 - two rows can
#  describe the same minute). Each fact is taken from ONE kind only:
#      presence, intensity : the ceiling unit's per-minute "snapshot" row
#      motion              : count of the ceiling unit's "motion" rows
#      appliance current   : the panel's own per-minute "gateway" row
#      door                : "door" rows (firmware from 27 Sept), else a 0->1
#                            change in the door column
# =============================================================================

def read_csv_day(path):
    day = empty_day()
    day["recorded"][:] = 0
    last_door = 0
    first_ts = None
    with open(path, newline="") as f:
        for r in csv.DictReader(f):
            try:
                ts = int(r["ts"])
                hour = int(r["hour"])
            except (ValueError, KeyError):
                continue
            if hour < 0:
                continue                           # no real clock yet
            minute = hour * 60 + (ts // 60) % 60
            if not 0 <= minute < 1440:
                continue
            ev, node = r.get("event", ""), r.get("node", "")
            if node == "0" and ev == "gateway":
                day["recorded"][minute] = 1
                day["amps"][minute] = float(r["amps"] or 0)
            elif node != "0" and ev == "snapshot":
                day["recorded"][minute] = 1
                day["present"][minute] = int(r["present"] == "1")
                day["level"][minute] = float(r["level"] or 0)
            elif node != "0" and ev == "motion":
                day["motion"][minute] += 1
            door = int(r.get("door", "0") == "1")
            if ev == "door" or (door and not last_door):
                day["door"][minute] = 1
            last_door = door
    return day


# =============================================================================
#  SECTION 5 - ONE HOUR -> THREE FEATURES
#
#  HOW THE FEATURE LIST WAS CHOSEN - measured, 27 September 2026. Each step
#  below was a run of this file on the staged anomalies:
#
#    11 raw features (the Sept register's list)   late wake-up caught  0/20
#    + deviations measured in each hour's spread   still weak: normal hours
#                                                  scored higher than anomalies
#    deviations only, Sundays kept apart           late 20/20, night 20/20
#    three deviations: motion, stillness, cooking  best balance across four
#    over the last 3 hours                         independent runs (below)
#
#  WHY FEWER FEATURES WORK BETTER HERE. The forest isolates an hour with
#  random questions, each about ONE randomly chosen feature. With 13 features
#  a skipped lunch - unusual in one feature only - got asked about the right
#  one in 1 question in 13, and scored like an ordinary hour. And raw
#  readings differ so much from hour to hour (asleep at 03:00, cooking at
#  11:00) that "normal" was really 24 different shapes, among which a late
#  sleeper at 06:00 looked like an ordinary 04:00. Compared with each hour's
#  OWN usual, every normal hour looks alike - close to "as usual" - and an
#  hour that is off stands out wherever it falls in the day.
#
#  The hour of day is not a feature at all: it is carried by the usual values
#  themselves, which are kept for each hour (and separately for Sundays).
#
#  The ORDER is a contract between three files: this one, iforest_model.h
#  and the vector the panel builds. Wrong order gives plausible, meaningless
#  scores - the first thing to suspect if the panel and the PC disagree.
# =============================================================================

MIN_RECORDED = 45        # minutes; an hour with less is not scored at all
COOK_WINDOW = 3          # cooking is judged over this hour and the two before

# The three signals, each compared with its usual value for this hour of the
# day. (name, smallest spread allowed) - the floor stops an hour that never
# varied in training turning a tiny difference into an enormous one.
SIGNALS = [
    ("motion",   10.0),  # motion reports in the hour, per 60 recorded minutes
    ("still",     3.0),  # longest run of motionless minutes INSIDE the hour
    ("cooking",  10.0),  # ampere-minutes above the floor, this hour + 2 before
]
FEATURE_NAMES = [n + "_vs_usual" for n, _ in SIGNALS]
N_FEATURES = len(FEATURE_NAMES)


def hour_raw(day, h):
    """The hour's own readings, or None if too little of it was recorded.

    A half-recorded hour is NOT scored: with the panel off for thirty minutes
    it would look like the resident vanished (measured: the card has such
    hours wherever the panel restarted).

    Returns motion, stillness and this hour's ampere-minutes, plus presence
    and door openings - the last two are not model features, but the app
    shows them beside the score."""
    sl = slice(h * 60, h * 60 + 60)
    rec = day["recorded"][sl].astype(bool)
    n = int(rec.sum())
    if n < MIN_RECORDED:
        return None
    motion = day["motion"][sl][rec]
    amps = day["amps"][sl][rec]

    longest = run = 0                     # longest stretch of motionless minutes
    for m in motion:
        run = run + 1 if m == 0 else 0
        longest = max(longest, run)

    return {
        "motion": float(motion.sum()) * 60.0 / n,
        "still": float(min(longest, 60)),
        "amp_minutes": float(amps[amps >= AMP_FLOOR].sum()),
        "presence": float(day["present"][sl][rec].mean()),
        "doors": float(day["door"][sl].sum()),
    }


def day_rows(day, d):
    """All scorable hours of one day: [(date, hour, readings)], with the
    3-hour cooking total filled in from the hours before."""
    per_hour = {h: hour_raw(day, h) for h in range(24)}
    out = []
    for h in range(24):
        r = per_hour[h]
        if r is None:
            continue
        r["cooking"] = sum(per_hour[k]["amp_minutes"]
                           for k in range(h - COOK_WINDOW + 1, h + 1)
                           if k >= 0 and per_hour[k] is not None)
        out.append((d, h, r))
    return out


def day_type(d):
    """0 for Monday-Saturday, 1 for Sunday - Mass changes the morning."""
    return 1 if d.weekday() == 6 else 0


def hourly_norms(rows):
    """The usual value and usual spread of each signal, for each hour of the
    day and each day type.

    usual  = the MEDIAN across the training days (shrugs off one odd day)
    spread = the median absolute deviation, scaled to match a standard
             deviation, never below the signal's floor

    SUNDAYS ARE KEPT APART, and learned the hard way: pooled with the
    weekdays, an ordinary Sunday at Mass looked like a disappearance and
    was the "most unusual" hour in the data. But 28 days hold only four
    Sundays, and a spread worked out from four values can be tiny by chance -
    so a Sunday's spread is never allowed below the same hour's weekday
    spread."""
    usual, spread = {}, {}
    for name, floor in SIGNALS:
        for t in (0, 1):
            for h in range(24):
                v = np.array([r[name] for d, hh, r in rows
                              if hh == h and day_type(d) == t] or [0.0])
                m = float(np.median(v))
                usual[(name, t, h)] = m
                spread[(name, t, h)] = max(1.4826 * float(np.median(np.abs(v - m))), floor)
        for h in range(24):
            spread[(name, 1, h)] = max(spread[(name, 1, h)], spread[(name, 0, h)])
    return usual, spread


def to_matrix(rows, usual, spread):
    """Each signal as (reading - usual) / spread: how many times further from
    normal than this hour usually strays. float32 - the type the forest, and
    the panel, compare in."""
    X = np.zeros((len(rows), N_FEATURES), dtype=np.float32)
    for i, (d, h, r) in enumerate(rows):
        t = day_type(d)
        for k, (name, _) in enumerate(SIGNALS):
            X[i, k] = (r[name] - usual[(name, t, h)]) / spread[(name, t, h)]
    return X


# =============================================================================
#  SECTION 6 - THE FOREST, THE SCORE, AND THE ALERT LINES
# =============================================================================

N_TREES = 200          # 200, not the paper's 100: scores are steadier, which
                       # measurably steadied the false-alert rate between runs
MAX_SAMPLES = 256      # rows each tree sees (Liu, Ting & Zhou 2008); also caps
                       # a tree's depth at 8
FALSE_ALERTS_PER_DAY = 1 / 14   # Gerald: at most one false alert every two weeks
SAFETY = 0.6           # the line is set to give only 60 % of that on the
                       # validation days. Set exactly AT the limit, fresh days
                       # came in over it about half the time.
VALID_DAYS = 168       # 24 weeks of normal days to set the line on


def c_factor(n):
    """Average path length of an unsuccessful search in a binary tree of n
    points - the yardstick a path length is divided by."""
    if n <= 1:
        return 0.0
    if n == 2:
        return 1.0
    return 2.0 * (math.log(n - 1) + 0.5772156649015329) - 2.0 * (n - 1) / n


def fit(X):
    return IsolationForest(n_estimators=N_TREES, max_samples=MAX_SAMPLES,
                           max_features=1.0, bootstrap=False,
                           random_state=SEED).fit(X)


def score(model, X):
    """0 to 1: about 0.5 for an ordinary hour, towards 1 the more unusual.
    sklearn returns the negative, so it is turned round here."""
    return -model.score_samples(X)


def alerts(scores, keys, t_warn, t_crit):
    """How many alerts these hours would raise, by the panel's rule:
       - two CONSECUTIVE hours at or above the warning line, or
       - one hour at or above the critical line.
    A run of unusual hours is one alert, not one per hour."""
    n = 0
    prev_unusual = False
    prev_key = None
    alerted = False
    for s, k in zip(scores, keys):
        consecutive = prev_key is not None and k == prev_key + 1
        unusual = s >= t_warn
        if s >= t_crit or (unusual and prev_unusual and consecutive):
            if not alerted:
                n += 1
                alerted = True
        if not unusual:
            alerted = False
        prev_unusual, prev_key = unusual, k
    return n


def choose_lines(scores, keys, days):
    """WARNING: the lowest line whose false alerts on these normal days stay
    within SAFETY x the budget. NOTICE (yellow in the app, no message): the
    95th percentile of normal hours. CRITICAL: just above any normal hour."""
    budget = days * FALSE_ALERTS_PER_DAY * SAFETY
    t_crit = float(np.max(scores)) + 0.005
    t_warn = t_crit
    for t in np.arange(0.50, t_crit, 0.001):
        if alerts(scores, keys, t, t_crit) <= budget:
            t_warn = float(t)
            break
    t_note = float(min(np.percentile(scores, 95), t_warn))
    return t_note, t_warn, t_crit


def keyed(rows):
    """A running hour number across days, so 'consecutive' survives midnight."""
    base = rows[0][0]
    return [((d - base).days) * 24 + h for d, h, r in rows]


# =============================================================================
#  SECTION 7 - EXPORT, AND THE PROOF THAT THE EXPORT IS THE MODEL
#
#  Every tree becomes flat arrays. A node is either a SPLIT (feature,
#  threshold, left child, right child) or a LEAF, marked feature = -1, whose
#  threshold slot carries c(samples in the leaf) - the correction sklearn
#  adds for points that shared a leaf. Walking these arrays must give
#  sklearn's scores exactly: that is checked here before anything is written.
# =============================================================================

def flatten(model):
    feat, thr, left, right, offs = [], [], [], [], []
    for est in model.estimators_:
        t = est.tree_
        offs.append(len(feat))
        for i in range(t.node_count):
            if t.children_left[i] == -1:
                feat.append(-1)
                thr.append(c_factor(int(t.n_node_samples[i])))
                left.append(-1)
                right.append(-1)
            else:
                feat.append(int(t.feature[i]))
                # ROUNDED DOWN to single precision, not to the nearest. sklearn
                # compares a float32 reading with a float64 threshold; the
                # panel compares in float32. With the threshold rounded down,
                # "x <= t" gives the same answer in both for EVERY float32 x -
                # rounded to nearest, a reading equal to the rounded-up value
                # would go left on the panel and right in sklearn.
                t32 = np.float32(t.threshold[i])
                if float(t32) > t.threshold[i]:
                    t32 = np.nextafter(t32, np.float32(-np.inf))
                thr.append(float(t32))
                left.append(int(t.children_left[i]))
                right.append(int(t.children_right[i]))
    # KNOWN_ISSUES E6: child indices are int16 on the panel and tree offsets
    # uint16. A retrain on different data must not overflow them silently.
    assert max(left + right) <= 32767, "child index overflows int16"
    assert offs[-1] + 1 <= 65535, "tree offset overflows uint16"
    return feat, thr, left, right, offs


def walk_score(flat, X, max_samples):
    """Score X by walking the flattened arrays, the way the panel will."""
    feat, thr, left, right, offs = flat
    cn = c_factor(max_samples)
    out = np.zeros(len(X))
    for r, x in enumerate(X.astype(np.float32)):
        total = 0.0
        for o in offs:
            i, depth = 0, 0
            while feat[o + i] != -1:
                i = left[o + i] if x[feat[o + i]] <= np.float32(thr[o + i]) else right[o + i]
                depth += 1
            total += depth + thr[o + i]
        out[r] = 2.0 ** (-(total / len(offs)) / cn)
    return out


def export(model, flat, lines, usual, spread, test_x, test_score, path=None):
    import os
    if path is None:        # beside the firmware, wherever this is run from
        path = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                            "..", "LifeSense_Main", "iforest_model.h")
    feat, thr, left, right, offs = flat

    def arr(v, fmt):
        return ",\n".join("  " + ", ".join(fmt(x) for x in v[i:i + 12])
                          for i in range(0, len(v), 12))
    def f(x):              # a C float literal: 3 -> "3.0f", never "3f" (a
        t = "%.9g" % x     # compile error the Python check cannot see)
        return (t if any(c in t for c in ".en") else t + ".0") + "f"
    i = lambda x: "%d" % x

    def table(d):          # [signal][day type][hour]
        return ",\n".join(
            " { " + ",\n   ".join("{" + arr([d[(n, t, h)] for h in range(24)], f).strip() + "}"
                                  for t in (0, 1)) + " }"
            for n, _ in SIGNALS)

    with open(path, "w", newline="\n") as h:
        h.write("// iforest_model.h - GENERATED by docs/iforest_pipeline.py. Do not edit.\n")
        h.write("// Regenerate the model, never this file: the trees, the usual values and\n")
        h.write("// the alert lines were fitted together and only mean anything together.\n\n")
        h.write("#pragma once\n#include <stdint.h>\n\n")
        h.write("#define IF_N_TREES      %d\n" % len(offs))
        h.write("#define IF_N_NODES      %d\n" % len(feat))
        h.write("#define IF_N_FEATURES   %d\n" % N_FEATURES)
        h.write("#define IF_MAX_SAMPLES  %d\n" % model.max_samples_)
        h.write("#define IF_C_NORM       %s   // c(max_samples)\n" % f(c_factor(model.max_samples_)))
        h.write("#define IF_AMP_FLOOR    %s\n" % f(AMP_FLOOR))
        h.write("#define IF_MIN_RECORDED %d    // minutes; less and the hour is not scored\n" % MIN_RECORDED)
        h.write("#define IF_COOK_WINDOW  %d    // hours summed for the cooking signal\n\n" % COOK_WINDOW)
        h.write("// The alert lines, set on %d normal days the model never trained on.\n" % VALID_DAYS)
        h.write("#define IF_THRESH_NOTICE   %s   // shown in the app only\n" % f(lines[0]))
        h.write("#define IF_THRESH_WARNING  %s   // two consecutive hours -> alert\n" % f(lines[1]))
        h.write("#define IF_THRESH_CRITICAL %s   // one hour -> alert\n\n" % f(lines[2]))
        h.write("// Feature k = (signal k - IF_USUAL[k][daytype][hour]) / IF_SPREAD[k][daytype][hour]\n")
        h.write("// Signals: 0 motion reports per 60 min, 1 longest stillness (min),\n")
        h.write("// 2 cooking ampere-minutes over IF_COOK_WINDOW hours. daytype 1 = Sunday.\n")
        h.write("static const char *const IF_NAMES[IF_N_FEATURES] = { %s };\n"
                % ", ".join('"%s"' % n for n in FEATURE_NAMES))
        h.write("static const float IF_USUAL[IF_N_FEATURES][2][24] = {\n%s };\n" % table(usual))
        h.write("static const float IF_SPREAD[IF_N_FEATURES][2][24] = {\n%s };\n\n" % table(spread))
        h.write("// The panel's own parity check: this vector must score IF_TEST_SCORE.\n")
        h.write("static const float IF_TEST_X[IF_N_FEATURES] = { %s };\n" % ", ".join(f(x) for x in test_x))
        h.write("#define IF_TEST_SCORE %s\n\n" % f(test_score))
        h.write("static const int8_t   if_feature[IF_N_NODES] = {\n%s };\n" % arr(feat, i))
        h.write("static const float    if_threshold[IF_N_NODES] = {\n%s };\n" % arr(thr, f))
        h.write("static const int16_t  if_left[IF_N_NODES] = {\n%s };\n" % arr(left, i))
        h.write("static const int16_t  if_right[IF_N_NODES] = {\n%s };\n" % arr(right, i))
        h.write("static const uint16_t if_tree_offset[IF_N_TREES] = {\n%s };\n" % arr(offs, i))
    return path


# =============================================================================
#  SECTION 8 - RUN IT ALL
# =============================================================================

ANOMALIES = ["late_wake", "afternoon_still", "skipped_lunch", "night_wandering"]


def days_of(start, n, rng, anomaly=None):
    rows = []
    for k in range(n):
        d = start + timedelta(days=k)
        rows += day_rows(simulate_day(d, rng, anomaly), d)
    return rows


def main(real_files):
    print("1. Generating 28 normal days for training ...")
    train = days_of(date(2026, 9, 1), 28, np.random.default_rng(SEED))
    usual, spread = hourly_norms(train)
    model = fit(to_matrix(train, usual, spread))
    print("   fitted %d trees of %d hours each" % (N_TREES, MAX_SAMPLES))

    print("2. Setting the alert lines on %d normal days it never saw ..." % VALID_DAYS)
    valid = days_of(date(2026, 10, 1), VALID_DAYS, np.random.default_rng(SEED + 1))
    X_valid = to_matrix(valid, usual, spread)
    s_valid = score(model, X_valid)
    lines = choose_lines(s_valid, keyed(valid), VALID_DAYS)
    print("   notice %.4f   warning %.4f   critical %.4f" % lines)

    print("3. False alerts on 224 FRESH normal days (limit %d):" % round(224 * FALSE_ALERTS_PER_DAY))
    fresh = days_of(date(2027, 6, 1), 224, np.random.default_rng(SEED + 3))
    n_false = alerts(score(model, to_matrix(fresh, usual, spread)), keyed(fresh), lines[1], lines[2])
    print("   %d  -> about one every %.0f days" % (n_false, 224 / max(n_false, 1)))

    print("4. Staged anomalies - 20 days of each, never used in training:")
    rng = np.random.default_rng(SEED + 2)
    for name in ANOMALIES:
        caught = 0
        for k in range(20):
            d = date(2026, 12, 1) + timedelta(days=k)
            rows = day_rows(simulate_day(d, rng, name), d)
            s = score(model, to_matrix(rows, usual, spread))
            caught += alerts(s, [h for _, h, _ in rows], lines[1], lines[2]) > 0
        print("   %-16s caught %2d/20" % (name, caught))

    print("5. Exporting, and checking the export against sklearn ...")
    flat = flatten(model)
    X_check = X_valid[:300]
    diff = np.max(np.abs(walk_score(flat, X_check, model.max_samples_) - score(model, X_check)))
    print("   export check: max difference over 300 hours = %.6f" % diff)
    if diff > 1e-6:
        sys.exit("   EXPORT DOES NOT MATCH - nothing written.")
    test_x = X_valid[len(X_valid) // 2]
    test_score = float(score(model, test_x.reshape(1, -1))[0])
    path = export(model, flat, lines, usual, spread, test_x, test_score)
    print("   wrote %s: %d trees, %d nodes" % (path, len(flat[4]), len(flat[0])))

    if real_files:
        print("6. Scoring real days from the card:")
        for p in real_files:
            name = p.replace("\\", "/").split("/")[-1][:10]
            try:
                d = date.fromisoformat(name)
            except ValueError:
                continue
            rows = day_rows(read_csv_day(p), d)
            if not rows:
                print("   %s  no hour recorded well enough to score" % name)
                continue
            s = score(model, to_matrix(rows, usual, spread))
            print("   %s  %2d hours  %s" % (name, len(rows),
                  " ".join("%02d:%.2f" % (h, v) for (_, h, _), v in zip(rows, s))))


if __name__ == "__main__":
    main(sys.argv[1:])
