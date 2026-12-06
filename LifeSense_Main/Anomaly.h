// =============================================================================
//  Anomaly.h - the Isolation Forest, run hour by hour on the panel.
//
//  WHAT IT DOES
//  Counts the finished hour the same way docs/iforest_pipeline.py counts the
//  card's CSV, turns the three readings into "how far from the usual for this
//  hour", scores them with the forest (IsolationForest.h), and records the
//  result: on serial and /diag, and one line per hour in /model/YYYY-MM-DD.csv.
//
//  WHICH MODEL: the PC's until the panel has grown its own from its memory of
//  this household (Learn.h), then that one. Each finished hour is handed to
//  Learn.h with a yes/no: may it be learned?
//
//  THE WARNING (item 4). Two unusual hours in a row, or one critical hour,
//  send a LEVEL-2 WARNING - Telegram and SMS, orange in the app, never resent -
//  but only once the warm-up is over (learnLiveReady). Before that the rule is
//  worked out and printed as "WOULD ALERT", and nothing leaves the panel.
//
//  DEMO MODE (item 4). For showing the model at a defense in minutes rather
//  than days: one virtual hour lasts IF_DEMO_HOUR_S real seconds, starting at
//  an hour the app chooses. The radar does not speed up with the clock, so a
//  compressed hour is compared with a COMPRESSED normal hour - usual values
//  and lines made by docs/demo_calibration.py from the same routine, squeezed
//  the same way (iforest_demo.h). The forest is the same. While the demo runs
//  the real hour is not counted, so an actor's performance is never learned.
//
//  ONE MINUTE AT A TIME, JUST LIKE THE PIPELINE
//      a minute the panel was running  = a "recorded" minute
//      motion reports in that minute   = EV_MOTION packets from ceiling nodes
//                                        (one CSV "motion" row each)
//      appliance current               = one reading, as the gateway row takes
//
//  Runs entirely in taskNet: anNoteMotion() is called from handleMeshEvent()
//  and anomalyTick() from the taskNet loop, so nothing here needs a lock -
//  except anModelJson(), which taskIO reads for the status document.
// =============================================================================

#pragma once
#include "Learn.h"                // the memory, the trainer, the active model
#include "iforest_demo.h"         // demo mode's compressed usual values and lines

// Defined in the sketch, further down; declared here so a warning can be sent.
static void broadcastAll(Level lvl, const String &text);

// -----------------------------------------------------------------------------
//  The hour being counted.
// -----------------------------------------------------------------------------
struct AnHour {
  uint16_t recorded;     // minutes the panel was running (virtual minutes in a demo)
  uint16_t motion;       // motion reports from the ceiling node(s)
  uint16_t run;          // current run of motionless minutes
  uint16_t longest;      // longest run inside this hour
  float    ampMin;       // ampere-minutes at or above IF_AMP_FLOOR
  uint16_t presentMin;   // minutes somebody was in view (shown, not a feature)
  uint32_t doorsAtStart; // doorOpenCount when the hour began
  bool     alarm;        // an alarm was open at some minute - never learned
};

// One finished hour, kept for the app and Telegram.
struct AnResult {
  bool     scored;       // false: too little of the hour was recorded
  uint16_t recorded;     // minutes
  float    raw[IF_N_FEATURES];   // motion /60 min, stillness min, cooking A-min
  float    z[IF_N_FEATURES];     // the same, in spreads from the usual
  float    usual[IF_N_FEATURES]; // what this hour usually is, for the app
  float    score;        // 0..1; about 0.5 is ordinary
  uint8_t  presence;     // % of recorded minutes somebody was in view
  uint16_t doors;        // door openings
};

// The two-in-a-row rule's memory: one for real hours, one for the demo.
struct AnRule {
  bool     prevUnusual;
  uint32_t prevKey;
  bool     alerted;
};

static AnHour   anCur;                   // the real hour in progress
static uint16_t anMinMotion = 0;         // motion reports in the current minute
static int      anMinute = -1;           // minute of the day being counted, -1 = not started
static int      anHourNow = -1;          // its hour
static int      anYday = -1;             // its day of the year
static uint8_t  anDayType = 0;           // 1 = Sunday
static uint32_t anHourKey = 0;           // hours since 1970 - "consecutive" test

static float    anAmpByHour[24];         // this day's ampere-minutes per hour
static AnResult anToday[24];             // this day's results, by hour
static bool     anHave[24];              // which of them exist
static int      anLastHour = -1;         // the most recent finished hour
static AnRule   anRule = { false, 0, false };
static bool     anModelOk = false;       // the boot parity check passed

// ---- demo mode ----
static bool     anDemoOn = false;
static uint8_t  anDemoHour = 0, anDemoMin = 0;   // the virtual clock
static uint32_t anDemoTickMs = 0;        // when the current virtual minute began
static uint32_t anDemoKey = 0;           // virtual hours since the demo began
static AnHour   anDemoCur;
static uint16_t anDemoMinMotion = 0;
static float    anDemoAmpByHour[24];
static AnResult anDemoToday[24];
static bool     anDemoHave[24];
static int      anDemoLastHour = -1;
static AnRule   anDemoRule = { false, 0, false };

// ---- the warning, as the app shows it ----
static bool     anWarnActive = false;
static bool     anWarnDemo = false;
static int8_t   anWarnHour = -1;
static char     anWarnReason[64] = "";

// ---- what taskIO puts in the status document ----
static String            anJson;
static SemaphoreHandle_t anJsonLock = nullptr;

// The model scoring now: the panel's own once grown, the PC's until then.
static const IfModel &anModel() { return lActive ? *lActive : ifPc; }


// -----------------------------------------------------------------------------
//  A motion report from a ceiling node. Called from handleMeshEvent(), the
//  same place the CSV "motion" row is written - one report, one count.
// -----------------------------------------------------------------------------
static void anNoteMotion() {
  if (anDemoOn) { if (anDemoMinMotion < 0xFFFF) anDemoMinMotion++; }
  else          { if (anMinMotion < 0xFFFF) anMinMotion++; }
}


// -----------------------------------------------------------------------------
//  The verdict words, used on serial, the card and the app.
// -----------------------------------------------------------------------------
static const char *anVerdict(float s, const float lines[3]) {
  if (s >= lines[2]) return "critical";
  if (s >= lines[1]) return "warning";
  if (s >= lines[0]) return "notice";
  return "normal";
}


// -----------------------------------------------------------------------------
//  Close one minute: pipeline hour_raw(), one row of its minute table.
// -----------------------------------------------------------------------------
static void anCloseMinuteOf(AnHour &h, uint16_t &minMotion) {
  h.recorded++;
  h.motion += minMotion;
  if (minMotion == 0) {                            // a motionless minute
    h.run++;
    if (h.run > h.longest) h.longest = h.run;
  } else {
    h.run = 0;                                     // movement ends the run
  }
  minMotion = 0;

  const float a = acCurrent();                     // one reading a minute
  if (a >= IF_AMP_FLOOR) h.ampMin += a;            // pipeline: amps >= AMP_FLOOR

  for (uint8_t i = 0; i < MAX_NODES; i++) {        // anybody in view?
    if (nodes[i].used && nodes[i].online && nodes[i].present) { h.presentMin++; break; }
  }
  if (activeAlarm.active) h.alarm = true;          // this hour will not be learned
}


// -----------------------------------------------------------------------------
//  The plain-words reason for a warning: the feature furthest from usual.
// -----------------------------------------------------------------------------
static void anReason(const AnResult &r, char *out, size_t n) {
  uint8_t k = 0;
  for (uint8_t i = 1; i < IF_N_FEATURES; i++) if (fabsf(r.z[i]) > fabsf(r.z[k])) k = i;
  const bool up = r.z[k] > 0;
  const char *w =
      k == 0 ? (up ? "more movement than usual for this time" : "much less movement than usual for this time") :
      k == 1 ? (up ? "still for longer than usual" : "less rest than usual") :
               (up ? "cooking at an unusual time" : "no cooking when there usually is");
  strncpy(out, w, n - 1);
  out[n - 1] = '\0';
}

static void anSendWarning(int hr, const AnResult &r, bool demo) {
  anReason(r, anWarnReason, sizeof(anWarnReason));
  anWarnActive = true;
  anWarnDemo = demo;
  anWarnHour = hr;
  const String who = cfgStr("system.person_name", "the resident");
  const String site = cfgStr("system.site_name", "Home");
  char hh[16];
  snprintf(hh, sizeof(hh), "%02d:00", hr);
  String m = demo ? "[DEMO] " : "";
  m += "*Unusual routine* - " + who + " at " + site + "\n";
  m += "The hours up to " + String(hh) + " were unlike " + who + "'s usual day: ";
  m += String(anWarnReason) + ".\n";
  m += "This is not an emergency. LifeSense learned this household's routine, and ";
  m += "today looks different. A phone call to check is enough.";
  if (demo) m += "\n_Demo mode: a compressed hour, not the real clock._";
  broadcastAll(L_WARNING, m);
  diagLog("[MODEL] %sWARNING SENT: %s", demo ? "DEMO " : "", anWarnReason);
}


// -----------------------------------------------------------------------------
//  Score one finished hour and apply the rule. Shared by real hours and the
//  demo; `demo` picks the usual values, the lines and the rule's memory.
//  Returns true if the rule fires (a new run of unusual hours).
// -----------------------------------------------------------------------------
static bool anScore(AnHour &h, int hr, uint8_t dt, float *ampByHour, bool demo,
                    uint32_t key, AnRule &rule, AnResult &r, const float *&lines) {
  memset(&r, 0, sizeof(r));
  r.recorded = h.recorded;
  r.doors = (uint16_t)(doorOpenCount - h.doorsAtStart);
  r.presence = h.recorded ? (uint8_t)(100UL * h.presentMin / h.recorded) : 0;
  const IfModel &m = anModel();
  lines = demo ? IF_DEMO_LINES : m.lines;

  if (h.recorded < IF_MIN_RECORDED) {              // half an hour off is not "vanished"
    ampByHour[hr] = 0;                             // pipeline: an unscored hour adds nothing
    rule.prevUnusual = false;                      // a gap breaks the run
    return false;
  }

  ampByHour[hr] = h.ampMin;
  float cooking = 0;                               // this hour and the two before, same day
  for (int k = hr - IF_COOK_WINDOW + 1; k <= hr; k++) if (k >= 0) cooking += ampByHour[k];

  r.scored = true;
  // A demo hour of IF_DEMO_HOUR_S seconds sees that share of a real hour's
  // reports; scaled back to "per real hour", as demo_calibration.py does.
  r.raw[0] = demo ? (float)(h.motion * 3600.0 / IF_DEMO_HOUR_S)
                  : (float)(h.motion * 60.0 / h.recorded);
  r.raw[1] = (float)(h.longest > 60 ? 60 : h.longest);
  r.raw[2] = cooking;
  for (uint8_t k = 0; k < IF_N_FEATURES; k++) {
    const double u = demo ? IF_DEMO_USUAL[k][hr] : m.usual[k][dt][hr];
    const double s = demo ? IF_DEMO_SPREAD[k][hr] : m.spread[k][dt][hr];
    r.usual[k] = (float)u;
    r.z[k] = (float)(((double)r.raw[k] - u) / s);
  }
  r.score = anModelOk ? ifScore(m, r.z) : 0;       // a model that failed its check says nothing

  // The panel's rule: two CONSECUTIVE hours at or above the warning line, or
  // one hour at or above the critical line. A run counts once.
  const bool unusual = r.score >= lines[1];
  const bool consecutive = rule.prevKey != 0 && key == rule.prevKey + 1;
  bool fire = false;
  if (r.score >= lines[2] || (unusual && rule.prevUnusual && consecutive)) {
    fire = !rule.alerted;
    rule.alerted = true;
  }
  if (!unusual) rule.alerted = false;
  rule.prevUnusual = unusual;
  rule.prevKey = key;
  return fire;
}


// -----------------------------------------------------------------------------
//  A real hour closes.
// -----------------------------------------------------------------------------
static void anCloseHour(int hr) {
  AnResult r;
  const float *lines;
  const bool fire = anScore(anCur, hr, anDayType, anAmpByHour, false, anHourKey, anRule, r, lines);
  anToday[hr] = r; anHave[hr] = true; anLastHour = hr;

  if (!r.scored) {
    diagLog("[MODEL] %02d:00 not scored - %u of 60 min recorded", hr, r.recorded);
    return;
  }

  // May this hour be learned? Everything in warm-up; after it, not a critical
  // hour and not an hour with an alarm (Learn.h has the reasons).
  const bool learnable = anModelOk && learnHourLearnable(r.score, anCur.alarm);
  learnNoteHour(hr, r.raw, learnable);

  const bool live = fire && learnLiveReady();
  if (live) anSendWarning(hr, r, false);
  if (r.score < lines[1] && anWarnActive && !anWarnDemo) anWarnActive = false;  // a usual hour again

  // Kept under DIAG_LEN (92): mv motion, st stillness, ck cooking, with
  // how many spreads each is from the usual in brackets; "nl" = not learned.
  diagLog("[MODEL] %02d:00 %.3f %s mv %.0f(%+.1f) st %.0f(%+.1f) ck %.0f(%+.1f)%s%s",
          hr, r.score, anVerdict(r.score, lines), r.raw[0], r.z[0], r.raw[1], r.z[1],
          r.raw[2], r.z[2], learnable ? "" : " nl",
          fire ? (live ? " SENT" : " WOULD ALERT") : "");

  char line[LOG_ROW_MAX];
  snprintf(line, sizeof(line), "%02d:00,%u,%.1f,%.0f,%.1f,%.3f,%.3f,%.3f,%.4f,%s,%d,%s",
           hr, r.recorded, r.raw[0], r.raw[1], r.raw[2],
           r.z[0], r.z[1], r.z[2], r.score, anVerdict(r.score, lines),
           learnable ? 1 : 0, anModel().fromPanel ? "panel" : "pc");
  modelLogLine(line);
}


// -----------------------------------------------------------------------------
//  Demo mode: the virtual clock. A virtual minute is IF_DEMO_HOUR_S / 60 real
//  seconds; each one is closed exactly like a real minute.
// -----------------------------------------------------------------------------
static void anDemoStart() {
  anDemoOn = true;
  int h = cfgInt("model.demo_start_hour", 6);
  anDemoHour = (uint8_t)(h < 0 ? 0 : h > 23 ? 23 : h);
  anDemoMin = 0;
  anDemoTickMs = millis();
  anDemoKey = 1;
  memset(&anDemoCur, 0, sizeof(anDemoCur));
  anDemoCur.doorsAtStart = doorOpenCount;
  anDemoMinMotion = 0;
  memset(anDemoAmpByHour, 0, sizeof(anDemoAmpByHour));
  memset(anDemoHave, 0, sizeof(anDemoHave));
  anDemoLastHour = -1;
  anDemoRule = { false, 0, false };
  if (anWarnDemo) anWarnActive = false;
  diagLog("[MODEL] DEMO started at %02d:00, one hour = %d s", anDemoHour, IF_DEMO_HOUR_S);
}

static void anDemoStop() {
  anDemoOn = false;
  if (anWarnDemo) { anWarnActive = false; anWarnDemo = false; }
  diagLog("[MODEL] DEMO ended");
}

static void anDemoTick() {
  const uint32_t vmMs = (uint32_t)IF_DEMO_HOUR_S * 1000UL / 60UL;   // one virtual minute
  while (millis() - anDemoTickMs >= vmMs) {
    anDemoTickMs += vmMs;
    anCloseMinuteOf(anDemoCur, anDemoMinMotion);
    if (++anDemoMin < 60) continue;

    // The virtual hour is over.
    const int hr = anDemoHour;
    AnResult r;
    const float *lines;
    const bool fire = anScore(anDemoCur, hr, 0, anDemoAmpByHour, true, anDemoKey, anDemoRule, r, lines);
    anDemoToday[hr] = r; anDemoHave[hr] = true; anDemoLastHour = hr;
    if (fire) anSendWarning(hr, r, true);
    if (r.score < lines[1] && anWarnActive && anWarnDemo) anWarnActive = false;
    diagLog("[MODEL] DEMO %02d:00 %.3f %s mv %.0f(%+.1f) st %.0f(%+.1f) ck %.0f(%+.1f)%s",
            hr, r.score, anVerdict(r.score, lines), r.raw[0], r.z[0], r.raw[1], r.z[1],
            r.raw[2], r.z[2], fire ? " SENT" : "");

    anDemoMin = 0;
    anDemoKey++;
    anDemoHour = (anDemoHour + 1) % 24;
    if (anDemoHour == 0) {                         // a new virtual day
      memset(anDemoAmpByHour, 0, sizeof(anDemoAmpByHour));
      memset(anDemoHave, 0, sizeof(anDemoHave));
    }
    memset(&anDemoCur, 0, sizeof(anDemoCur));
    anDemoCur.doorsAtStart = doorOpenCount;
  }
}


// -----------------------------------------------------------------------------
//  The model's part of the status document, for the app. Built here, in
//  taskNet, and handed to taskIO as text under a lock.
// -----------------------------------------------------------------------------
static void anPutHour(JsonObject o, int hr, const AnResult &r, const float *lines) {
  o["hour"] = hr;
  o["score"] = serialized(String(r.score, 3));
  o["verdict"] = anVerdict(r.score, lines);
  JsonArray raw = o["raw"].to<JsonArray>();
  JsonArray usual = o["usual"].to<JsonArray>();
  JsonArray z = o["z"].to<JsonArray>();
  for (uint8_t k = 0; k < IF_N_FEATURES; k++) {
    raw.add(serialized(String(r.raw[k], 1)));
    usual.add(serialized(String(r.usual[k], 1)));
    z.add(serialized(String(r.z[k], 2)));
  }
}

static void anBuildJson() {
  JsonDocument d;
  const IfModel &m = anModel();
  d["parity_ok"] = anModelOk;
  d["trainer_ok"] = lUsable;
  d["source"] = m.fromPanel ? "panel" : "pc";
  d["learning"] = cfgBool("model.learning", false);
  d["learned_days"] = lHead.learned;
  d["warmup_days"] = LEARN_WARMUP_DAYS;
  d["live"] = learnLiveReady();
  d["hour_now"] = anHourNow;

  const bool demo = anDemoOn;
  const float *lines = demo ? IF_DEMO_LINES : m.lines;
  JsonArray ln = d["lines"].to<JsonArray>();
  for (uint8_t i = 0; i < 3; i++) ln.add(serialized(String(lines[i], 4)));

  // The day's 24 scores; null for an hour not scored or not reached.
  JsonArray today = d["today"].to<JsonArray>();
  for (int h = 0; h < 24; h++) {
    if (anHave[h] && anToday[h].scored) today.add(serialized(String(anToday[h].score, 3)));
    else today.add(nullptr);
  }
  if (anLastHour >= 0 && anToday[anLastHour].scored)
    anPutHour(d["last"].to<JsonObject>(), anLastHour, anToday[anLastHour], m.lines);

  JsonObject w = d["warning"].to<JsonObject>();
  w["active"] = anWarnActive;
  w["demo"] = anWarnDemo;
  w["hour"] = anWarnHour;
  w["reason"] = anWarnReason;

  JsonObject dm = d["demo"].to<JsonObject>();
  dm["on"] = demo;
  dm["hour_s"] = IF_DEMO_HOUR_S;
  dm["start"] = cfgInt("model.demo_start_hour", 6);
  if (demo) {
    dm["hour"] = anDemoHour;
    dm["minute"] = anDemoMin;
    JsonArray dt = dm["today"].to<JsonArray>();
    for (int h = 0; h < 24; h++) {
      if (anDemoHave[h] && anDemoToday[h].scored) dt.add(serialized(String(anDemoToday[h].score, 3)));
      else dt.add(nullptr);
    }
    if (anDemoLastHour >= 0 && anDemoToday[anDemoLastHour].scored)
      anPutHour(dm["last"].to<JsonObject>(), anDemoLastHour, anDemoToday[anDemoLastHour], IF_DEMO_LINES);
  }

  String out;
  serializeJson(d, out);
  if (anJsonLock && xSemaphoreTake(anJsonLock, pdMS_TO_TICKS(20)) == pdTRUE) {
    anJson = out;
    xSemaphoreGive(anJsonLock);
  }
}

// For taskIO: a copy of the latest, or "{}" if it is being replaced this instant.
static String anModelJson() {
  String out = "{}";
  if (anJsonLock && xSemaphoreTake(anJsonLock, 0) == pdTRUE) {
    if (anJson.length()) out = anJson;
    xSemaphoreGive(anJsonLock);
  }
  return out;
}

// For the OLED (taskIO): the demo's two lines. Plain numbers, read as they are.
static bool anDemoLines(char *l1, char *l2, size_t n) {
  if (!anDemoOn) return false;
  snprintf(l1, n, "DEMO %02u:%02u %us/hr", anDemoHour, anDemoMin, (unsigned)IF_DEMO_HOUR_S);
  const int h = anDemoLastHour;
  if (h >= 0 && anDemoToday[h].scored)
    snprintf(l2, n, "%02d:00 %.2f %s", h, anDemoToday[h].score,
             anVerdict(anDemoToday[h].score, IF_DEMO_LINES));
  else
    snprintf(l2, n, "first hour...");
  return true;
}


// -----------------------------------------------------------------------------
//  Called every taskNet pass. Cheap: one time() call and a comparison, until
//  the minute changes.
// -----------------------------------------------------------------------------
static void anomalyTick() {
  learnTick();                                     // start-up, and the app's buttons

  const bool wantDemo = cfgBool("model.demo", false);
  if (wantDemo && !anDemoOn) anDemoStart();
  if (!wantDemo && anDemoOn) anDemoStop();
  if (anDemoOn) anDemoTick();

  static uint32_t lastJson = 0;                    // the app's copy, every 2 s
  if (millis() - lastJson > 2000) { lastJson = millis(); anBuildJson(); }

  const time_t now = time(nullptr);
  if (now < 1700000000) return;                    // no real clock yet - nothing to count against
  struct tm t;
  localtime_r(&now, &t);
  const int minute = t.tm_hour * 60 + t.tm_min;

  if (anMinute < 0) {                              // first call with a real clock
    anMinute = minute; anHourNow = t.tm_hour; anYday = t.tm_yday;
    anDayType = (t.tm_wday == 0) ? 1 : 0;
    anHourKey = (uint32_t)(now / 3600);            // the Philippines is a whole-hour zone
    memset(&anCur, 0, sizeof(anCur));
    anCur.doorsAtStart = doorOpenCount;
    learnStartDay(t.tm_year, t.tm_yday, anDayType);  // or carry on after a restart
    return;
  }
  if (minute == anMinute && t.tm_yday == anYday) return;   // same minute

  // During a demo the real minute is not counted: the hour then falls short of
  // IF_MIN_RECORDED, is not scored, and is never learned.
  if (!anDemoOn) anCloseMinuteOf(anCur, anMinMotion);
  else anMinMotion = 0;

  if (t.tm_hour != anHourNow || t.tm_yday != anYday) {     // and with it the hour
    anCloseHour(anHourNow);
    const bool newDay = t.tm_yday != anYday;
    if (newDay) {                                  // a new day: cooking starts from zero
      memset(anAmpByHour, 0, sizeof(anAmpByHour));
      memset(anHave, 0, sizeof(anHave));
      anLastHour = -1;
    }
    memset(&anCur, 0, sizeof(anCur));
    anCur.doorsAtStart = doorOpenCount;
    anHourNow = t.tm_hour; anYday = t.tm_yday;
    anDayType = (t.tm_wday == 0) ? 1 : 0;
    anHourKey = (uint32_t)(now / 3600);
    if (newDay) {                                  // learn yesterday, start today
      learnEndDay();
      learnStartDay(t.tm_year, t.tm_yday, anDayType);
    }
    if (t.tm_hour == 3) learnNightly();            // 03:00: re-fit if something was learned
  }
  anMinute = minute;
}


// -----------------------------------------------------------------------------
//  At start-up: prove the panel runs the model that was trained, and say so on
//  /status.
// -----------------------------------------------------------------------------
static void anomalyBegin() {
  ifPcInit();                                      // the PC model, from flash
  anJsonLock = xSemaphoreCreateMutex();
  float s = 0;
  const uint32_t t0 = micros();
  const float diff = ifSelfTest(&s);
  const uint32_t us = micros() - t0;
  anModelOk = diff <= 1e-5f;
  diagLog("[MODEL] self-test %.6f vs PC %.6f, diff %.7f, %lu us: %s",
          s, IF_TEST_SCORE, diff, (unsigned long)us, anModelOk ? "PARITY OK" : "MISMATCH");
  if (anModelOk) {
    char d[24];
    snprintf(d, sizeof(d), "%d trees, parity ok", IF_N_TREES);
    stSet(ST_MODEL, ST_OK, d);
  } else {
    stSet(ST_MODEL, ST_FAIL, "parity mismatch");
  }
}
