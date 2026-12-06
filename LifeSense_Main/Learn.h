// =============================================================================
//  Learn.h - the panel learns its own household.
//
//  THE RULES (Gerald, 27 Sept 2026; measured in docs/panel_learning.py, which
//  is this file's twin - the ML Technical Manual, chapter 11, has the numbers)
//    - MEMORY: 28 days. It starts as the 28 days the PC model learned - the
//      written routine - and each learned day replaces the OLDEST.
//    - WARM-UP: the first 14 learned days. Every scored hour is learned, and
//      the model's warnings are not sent (Anomaly.h asks learnLiveReady()).
//    - AFTER WARM-UP: every scored hour is learned EXCEPT a critical hour or an
//      hour with an alarm, so that a sharp change never becomes the new normal.
//    - A DAY with fewer than 12 learnable hours is not learned at all.
//    - RE-FIT every night at 03:00 when something new was learned, or at once
//      on "Retrain now": new usual values, and a new forest grown on the panel.
//    - The ALERT LINES stay the PC's, set on 168 days the panel cannot have.
//    - OFF unless model.learning is on. With it off, days are not learned.
//
//  WHERE THINGS LIVE
//    /learn.bin        the memory: a header and 28 days (about 8 KB), FFat
//    /learn_today.bin  today's hours so far, so a restart loses nothing
//    PSRAM             the grown forest (up to 0.9 MB) and the training rows
//  Everything here runs in taskNet, which owns FFat - the one-owner rule.
//
//  THE MODEL IS A FUNCTION OF THE MEMORY. The same memory always grows the
//  same forest (fixed seed), so nothing but the memory is saved: after a
//  restart the panel simply grows it again.
// =============================================================================

#pragma once
#include "IsolationForest.h"

#define LEARN_FILE      "/learn.bin"
#define LEARN_TODAY     "/learn_today.bin"
#define LEARN_MAGIC     0x4E52454CUL           // "LERN"
#define LEARN_VERSION   1

// One day of memory: its type, which hours may be learned, and their readings.
struct LearnDay {
  uint8_t  dt;                                 // 1 = Sunday
  uint8_t  pad[3];
  uint32_t valid;                              // bit h = hour h is learnable
  float    raw[24][IF_N_FEATURES];             // motion, stillness, cooking
};

struct LearnHead {
  uint32_t magic;
  uint16_t version;
  uint8_t  head;                               // the OLDEST day's slot
  uint8_t  panelModel;                         // 1 = a panel-grown forest is in use
  uint16_t learned;                            // real days learned since reset
  uint8_t  dirty;                              // learned something since the last fit
  uint8_t  pad;
};

struct LearnTodayFile {
  uint32_t magic;
  int16_t  year, yday;                         // which day these hours belong to
  LearnDay day;
};

static LearnHead lHead;
static LearnDay  lMem[LEARN_MEM_DAYS];         // ring: lMem[(head + i) % 28], oldest first
static LearnDay  lToday;                       // the day being counted
static int16_t   lTodayYear = -1, lTodayYday = -1;

static IfBuf     lBuf;                         // the grown forest's storage
static IfModel   lPanel;                       // the panel-grown model
static const IfModel *lActive = nullptr;       // what Anomaly.h scores with
static float   (*lX)[IF_N_FEATURES] = nullptr; // training rows, PSRAM
static uint16_t *lIdx = nullptr;               // scratch for the trainer
static bool      lStarted = false;             // learnBegin() has run
static bool      lUsable = false;              // PSRAM there, trainer proved
static uint32_t  lLastFitMs = 0;               // how long the last fit took

volatile bool learnRetrainReq = false;         // "Retrain now", from the API
volatile bool learnResetReq = false;           // "Reset learning"

#define LEARN_MAX_ROWS (LEARN_MEM_DAYS * 24)


// -----------------------------------------------------------------------------
//  The written routine's 28 days, as memory. Where learning starts, and where
//  "Reset learning" returns to.
// -----------------------------------------------------------------------------
static void learnSeedInto(LearnDay *mem) {
  for (uint8_t d = 0; d < LEARN_MEM_DAYS; d++) {
    memset(&mem[d], 0, sizeof(LearnDay));
    mem[d].dt = LEARN_SEED_DT[d];
    mem[d].valid = 0xFFFFFFUL;                   // every generated hour is usable
    memcpy(mem[d].raw, LEARN_SEED_RAW[d], sizeof(mem[d].raw));
  }
}


// -----------------------------------------------------------------------------
//  learn_norms(): usual = median, spread = 1.4826 x median absolute deviation,
//  floored; Sunday spread never below weekday. Too few values for an hour:
//  a Sunday borrows this memory's weekday, anything else the PC's.
// -----------------------------------------------------------------------------
static int learnCmp(const void *a, const void *b) {
  const double x = *(const double *)a, y = *(const double *)b;
  return (x > y) - (x < y);
}

static double learnMedian(double *v, uint8_t n) {
  qsort(v, n, sizeof(double), learnCmp);
  return (n % 2) ? v[n / 2] : (v[n / 2 - 1] + v[n / 2]) / 2.0;
}

static void learnNorms(const LearnDay *mem, uint8_t head, IfModel &m) {
  static const uint8_t minN[2] = { LEARN_MIN_WEEKDAY, LEARN_MIN_SUNDAY };
  double v[LEARN_MEM_DAYS], dev[LEARN_MEM_DAYS];
  for (uint8_t k = 0; k < IF_N_FEATURES; k++) {
    bool own[24] = { false };                    // weekday norm came from this memory
    for (uint8_t t = 0; t < 2; t++) {
      for (uint8_t h = 0; h < 24; h++) {
        uint8_t n = 0;
        for (uint8_t i = 0; i < LEARN_MEM_DAYS; i++) {
          const LearnDay &d = mem[(head + i) % LEARN_MEM_DAYS];
          if (d.dt == t && (d.valid >> h & 1)) v[n++] = d.raw[h][k];
        }
        if (n < minN[t]) {
          if (t == 1 && own[h]) {
            m.usual[k][1][h] = m.usual[k][0][h];
            m.spread[k][1][h] = m.spread[k][0][h];
          } else {
            m.usual[k][t][h] = IF_USUAL[k][t][h];
            m.spread[k][t][h] = IF_SPREAD[k][t][h];
          }
          continue;
        }
        if (t == 0) own[h] = true;
        const float u = (float)learnMedian(v, n);
        for (uint8_t i = 0; i < n; i++) dev[i] = fabs(v[i] - (double)u);
        const double s = 1.4826 * learnMedian(dev, n);
        m.usual[k][t][h] = u;
        m.spread[k][t][h] = (float)(s > (double)LEARN_FLOOR[k] ? s : (double)LEARN_FLOOR[k]);
      }
    }
    for (uint8_t h = 0; h < 24; h++) {
      if (m.spread[k][0][h] > m.spread[k][1][h]) m.spread[k][1][h] = m.spread[k][0][h];
    }
  }
}


// -----------------------------------------------------------------------------
//  learn_retrain(): usual values, then every learnable hour as features, then
//  the forest. Into `m`, using lBuf. Returns false (and changes nothing the
//  caller relies on) if there are too few hours to learn from.
// -----------------------------------------------------------------------------
static bool learnFit(const LearnDay *mem, uint8_t head, IfModel &m) {
  learnNorms(mem, head, m);
  uint16_t n = 0;
  for (uint8_t i = 0; i < LEARN_MEM_DAYS; i++) {
    const LearnDay &d = mem[(head + i) % LEARN_MEM_DAYS];
    for (uint8_t h = 0; h < 24; h++) {
      if (d.valid >> h & 1) ifFeatures(m, d.raw[h], d.dt, h, lX[n++]);
    }
  }
  if (n < LEARN_MIN_ROWS) return false;
  m.cNorm = ifFit(lBuf, lX, n, lIdx, LEARN_SEED);
  m.feat = lBuf.feat; m.thr = lBuf.thr; m.left = lBuf.left; m.right = lBuf.right;
  m.offs = lBuf.offs; m.nTrees = IF_N_TREES; m.nNodes = lBuf.n;
  m.lines[0] = IF_THRESH_NOTICE;                 // the PC's lines, always
  m.lines[1] = IF_THRESH_WARNING;
  m.lines[2] = IF_THRESH_CRITICAL;
  m.fromPanel = true;
  return true;
}


// -----------------------------------------------------------------------------
//  Saving and loading. Small files, written whole.
// -----------------------------------------------------------------------------
static void learnSave() {
  File f = FS_TARGET.open(LEARN_FILE, "w");
  if (!f) { diagLog("[LEARN] could not save the memory"); return; }
  f.write((const uint8_t *)&lHead, sizeof(lHead));
  f.write((const uint8_t *)lMem, sizeof(lMem));
  f.close();
}

static bool learnLoad() {
  File f = FS_TARGET.open(LEARN_FILE, "r");
  if (!f) return false;
  bool ok = f.size() == sizeof(lHead) + sizeof(lMem) &&
            f.read((uint8_t *)&lHead, sizeof(lHead)) == sizeof(lHead) &&
            lHead.magic == LEARN_MAGIC && lHead.version == LEARN_VERSION &&
            lHead.head < LEARN_MEM_DAYS &&
            f.read((uint8_t *)lMem, sizeof(lMem)) == sizeof(lMem);
  f.close();
  return ok;
}

static void learnSaveToday() {
  LearnTodayFile t;
  t.magic = LEARN_MAGIC; t.year = lTodayYear; t.yday = lTodayYday; t.day = lToday;
  File f = FS_TARGET.open(LEARN_TODAY, "w");
  if (!f) return;
  f.write((const uint8_t *)&t, sizeof(t));
  f.close();
}

static void learnLoadToday() {
  File f = FS_TARGET.open(LEARN_TODAY, "r");
  if (!f) return;
  LearnTodayFile t;
  if (f.size() == sizeof(t) && f.read((uint8_t *)&t, sizeof(t)) == sizeof(t) &&
      t.magic == LEARN_MAGIC) {
    lToday = t.day; lTodayYear = t.year; lTodayYday = t.yday;
  }
  f.close();
}

static void learnResetMemory() {
  memset(&lHead, 0, sizeof(lHead));
  lHead.magic = LEARN_MAGIC;
  lHead.version = LEARN_VERSION;
  learnSeedInto(lMem);
}


// -----------------------------------------------------------------------------
//  Health line: one of the component register's rows (SelfTest.h).
// -----------------------------------------------------------------------------
static void learnHealth() {
  if (!lUsable) return;                          // learnBegin() already said why
  char d[24];
  if (lActive == &lPanel) snprintf(d, sizeof(d), "learned %u d, ok", lHead.learned);
  else                    snprintf(d, sizeof(d), "PC model, parity ok");
  stSet(ST_MODEL, ST_OK, d);
}


// -----------------------------------------------------------------------------
//  Re-fit from the memory, and switch to the result.
// -----------------------------------------------------------------------------
static bool learnRetrain(const char *why) {
  if (!lUsable) return false;
  const uint32_t t0 = millis();
  if (!learnFit(lMem, lHead.head, lPanel)) {
    diagLog("[LEARN] %s: too few hours in memory - model unchanged", why);
    return false;
  }
  lLastFitMs = millis() - t0;
  lActive = &lPanel;
  lHead.panelModel = 1;
  lHead.dirty = 0;
  learnSave();
  diagLog("[LEARN] %s: %lu nodes grown in %lu ms, %u days learned",
          why, (unsigned long)lPanel.nNodes, (unsigned long)lLastFitMs, lHead.learned);
  learnHealth();
  return true;
}


// -----------------------------------------------------------------------------
//  The trainer's proof: grow a forest from the written routine and compare it
//  with what docs/panel_learning.py grew from the same days with the same
//  random numbers. Node count, one feature and one path length must match
//  EXACTLY. A mismatch means the panel's learning cannot be trusted, and it
//  stays on the PC model.
// -----------------------------------------------------------------------------
static bool learnTrainerTest() {
  LearnDay *seed = (LearnDay *)ps_malloc(sizeof(LearnDay) * LEARN_MEM_DAYS);
  if (!seed) return false;
  learnSeedInto(seed);
  static IfModel m;
  const uint32_t t0 = millis();
  bool ok = learnFit(seed, 0, m);
  const uint32_t ms = millis() - t0;
  float z[IF_N_FEATURES] = { 0 };
  double sum = 0;
  if (ok) {
    ifFeatures(m, seed[LEARN_TEST_DAY].raw[LEARN_TEST_HOUR], seed[LEARN_TEST_DAY].dt,
               LEARN_TEST_HOUR, z);
    sum = ifPathSum(m, z);
    ok = m.nNodes == LEARN_TEST_NODES && z[0] == LEARN_TEST_Z0 && sum == LEARN_TEST_PATHSUM;
  }
  free(seed);
  diagLog("[LEARN] trainer test: %lu nodes (PC %d), path %.6f, %lu ms: %s",
          (unsigned long)m.nNodes, LEARN_TEST_NODES, sum, (unsigned long)ms,
          ok ? "EXACT" : "MISMATCH");
  return ok;
}


// -----------------------------------------------------------------------------
//  Start-up, from taskNet's first pass (it writes FFat, which taskNet owns).
// -----------------------------------------------------------------------------
static void learnBegin() {
  lStarted = true;
  lActive = &ifPc;                               // until the panel has grown its own
  lX = (float (*)[IF_N_FEATURES])ps_malloc(LEARN_MAX_ROWS * sizeof(*lX));
  lIdx = (uint16_t *)ps_malloc(LEARN_MAX_ROWS * sizeof(uint16_t));
  if (!psramFound() || !lX || !lIdx || !ifBufAlloc(lBuf)) {
    diagLog("[LEARN] no PSRAM for the trainer - the PC model stays");
    return;
  }
  if (!learnLoad()) {                            // first start, or an old format
    learnResetMemory();
    learnSave();
    diagLog("[LEARN] memory started from the written routine");
  }
  learnLoadToday();
  lUsable = learnTrainerTest();
  if (!lUsable) {
    stSet(ST_MODEL, ST_FAIL, "trainer mismatch");
    return;
  }
  diagLog("[LEARN] memory: %u days learned, learning %s", lHead.learned,
          cfgBool("model.learning", false) ? "ON" : "off");
  if (lHead.panelModel) learnRetrain("start-up");  // grow it again: same memory, same forest
  learnHealth();
}


// -----------------------------------------------------------------------------
//  The rule for one hour (panel_learning.learnable).
// -----------------------------------------------------------------------------
static bool learnHourLearnable(float score, bool alarm) {
  if (alarm) return false;
  return lHead.learned < LEARN_WARMUP_DAYS || score < lActive->lines[2];
}

// Warm-up over: the model's warnings may go live (item 4 sends them).
static bool learnLiveReady() {
  return lActive == &lPanel && lHead.learned >= LEARN_WARMUP_DAYS;
}


// -----------------------------------------------------------------------------
//  The day being counted. Anomaly.h calls these.
// -----------------------------------------------------------------------------
static void learnStartDay(int year, int yday, uint8_t dt) {
  if (year == lTodayYear && yday == lTodayYday) return;   // a restart: carry on
  memset(&lToday, 0, sizeof(lToday));
  lToday.dt = dt;
  lTodayYear = year; lTodayYday = yday;
}

static void learnNoteHour(uint8_t hr, const float raw[IF_N_FEATURES], bool learnable) {
  memcpy(lToday.raw[hr], raw, sizeof(lToday.raw[hr]));
  if (learnable) lToday.valid |= (1UL << hr);
  else           lToday.valid &= ~(1UL << hr);
  if (lStarted) learnSaveToday();
}

// Midnight: learn the day just ended, if learning is on and enough of it is
// learnable. It replaces the oldest day in memory.
static void learnEndDay() {
  uint8_t n = 0;
  for (uint8_t h = 0; h < 24; h++) n += (lToday.valid >> h) & 1;
  if (!lUsable) return;
  if (!cfgBool("model.learning", false)) {
    diagLog("[LEARN] day ended, %u hours learnable - not learned: learning is off", n);
    return;
  }
  if (n < LEARN_MIN_HOURS) {
    diagLog("[LEARN] day ended, only %u hours learnable - not learned", n);
    return;
  }
  lMem[lHead.head] = lToday;
  lHead.head = (lHead.head + 1) % LEARN_MEM_DAYS;
  if (lHead.learned < 0xFFFF) lHead.learned++;
  lHead.dirty = 1;
  learnSave();
  diagLog("[LEARN] day learned: %u hours, %u days so far%s", n, lHead.learned,
          lHead.learned == LEARN_WARMUP_DAYS ? " - warm-up complete" : "");
}

// 03:00: re-fit if something new was learned.
static void learnNightly() {
  if (!lUsable || !lHead.dirty) return;
  learnRetrain("03:00 re-fit");
}


// -----------------------------------------------------------------------------
//  Every taskNet pass: start up once, then serve the app's two buttons.
// -----------------------------------------------------------------------------
static void learnTick() {
  if (!lStarted) learnBegin();
  if (learnResetReq) {
    learnResetReq = false;
    learnResetMemory();
    lToday.valid = 0;
    lActive = &ifPc;
    learnSave();
    learnSaveToday();
    diagLog("[LEARN] reset: back to the written routine and the PC model");
    learnHealth();
  }
  if (learnRetrainReq) {
    learnRetrainReq = false;
    learnRetrain("retrain now");
  }
}


// -----------------------------------------------------------------------------
//  For the app (item 4) and for checking it by hand: GET /api/model.
// -----------------------------------------------------------------------------
static String learnStatusJson() {
  JsonDocument d;
  d["source"] = (lActive == &lPanel) ? "panel" : "pc";
  d["learning"] = cfgBool("model.learning", false);
  d["trainer_ok"] = lUsable;
  d["learned_days"] = lHead.learned;
  d["warmup_days"] = LEARN_WARMUP_DAYS;
  d["live_ready"] = learnLiveReady();
  d["memory_days"] = LEARN_MEM_DAYS;
  d["pending_refit"] = lHead.dirty != 0;
  d["nodes"] = lActive ? lActive->nNodes : 0;
  d["last_fit_ms"] = lLastFitMs;
  uint8_t n = 0;
  for (uint8_t h = 0; h < 24; h++) n += (lToday.valid >> h) & 1;
  d["today_learnable_hours"] = n;
  String out;
  serializeJson(d, out);
  return out;
}


// -----------------------------------------------------------------------------
//  GET  /api/model                       the learning state, above
//  POST /api/model {"action":"retrain"}  re-fit now (administrator)
//  POST /api/model {"action":"reset"}    back to the written routine (administrator)
//
//  The POST only raises a flag: taskNet does the work on its next pass,
//  because it owns FFat and the model. The app reads GET to see the result.
//  Turning learning on or off is an ordinary setting, model.learning, through
//  POST /api/config - the app puts its password and warning in front of it.
// -----------------------------------------------------------------------------
static void learnHandleGet() {
  if (apiRefuseUnauthorised()) return;
  apiServer.send(200, "application/json", learnStatusJson());
}

static void learnHandlePost() {
  if (apiRefuseUnauthorised()) return;
  if (apiRefuseNotAdmin()) return;
  JsonDocument body;
  if (!apiReadBody(body)) return;
  String act = body["action"] | "";
  if (act == "retrain")    learnRetrainReq = true;
  else if (act == "reset") learnResetReq = true;
  else {
    apiServer.send(400, "application/json",
                   "{\"ok\":false,\"error\":\"action must be retrain or reset\"}");
    return;
  }
  apiServer.send(202, "application/json", "{\"ok\":true,\"queued\":\"" + act + "\"}");
}

static void learnApiBegin() {
  apiServer.on("/api/model", HTTP_GET,  learnHandleGet);
  apiServer.on("/api/model", HTTP_POST, learnHandlePost);
}
