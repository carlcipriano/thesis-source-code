// =============================================================================
//  Log.h - append-only event log on the SD card.
//
//  WHY A QUEUE:
//  An SD write blocks for tens of milliseconds and occasionally much longer when
//  the card does housekeeping. taskNet must never wait on it - a fall alert
//  queued behind a flash write is exactly the delay we spent step 1.1 removing.
//  Any task calls logLine(); taskIO alone owns the card, same as it owns the
//  WS2812 and the DFPlayer.
//
//  WHY BATCHED:
//  One row per second is 86,400 writes a day and would wear the card. Rows are
//  buffered in RAM and appended in blocks.
//
//  WIRING: CS 10, MOSI 11, SCK 12, MISO 13, VCC 5V, GND.
// =============================================================================

#pragma once                                       // include once per build
#include <Arduino.h>                               // core types
#include <SPI.h>                                   // the bus
#include <SD.h>                                    // card filesystem

#define SD_CS       10                             // chip select
#define SD_MOSI     11                             // ESP32 -> card
#define SD_SCK      12                             // clock
#define SD_MISO     13                             // card -> ESP32
#define LOG_DIR     "/log"                         // one file per day lives here

#define LOG_ROW_MAX 160                            // longest row; grew with humidity and heat index
#define LOG_QUEUE   24                             // rows held in RAM
#define LOG_BATCH   8                              // flush once this many are waiting
#define LOG_MAX_MS  60000UL                        // or at least this often

struct LogRow { char s[LOG_ROW_MAX]; };            // one CSV line

// THE MODEL'S OWN DAY FILE, /model/YYYY-MM-DD.csv: one line per scored hour
// (Anomaly.h). A folder of its own, so the app's list of days is not
// cluttered. taskNet produces the lines; like every card write, taskIO does
// the writing - the one-owner rule - so they travel through a queue too.
#define MODEL_DIR   "/model"
static QueueHandle_t qModel = NULL;                // taskNet -> taskIO

static QueueHandle_t qLog = NULL;                  // producers -> taskIO
static SemaphoreHandle_t sdLock = NULL;            // taskIO writes, taskNet reads
static bool logReady = false;                      // false if the card never mounted
static uint32_t logRows = 0;                       // rows written this session
static uint32_t logDropped = 0;                    // rows lost to a full queue
static uint32_t logLastFlush = 0;                  // millis() of the last write
static uint32_t logFailedAt = 0;                   // millis() when the card was lost
static bool logCardLost = false;                   // set once, for the capability alert


// -----------------------------------------------------------------------------
//  Today's file. Rows logged before the clock is set go to a separate file, so
//  they can be excluded from training rather than polluting a real day.
// -----------------------------------------------------------------------------
static String logPathNow() {
  time_t now = time(nullptr);                      // seconds since epoch
  if (now > 1700000000) {                          // clock is set
    struct tm t;                                   // broken-down time
    localtime_r(&now, &t);                         // to local time
    char b[32];                                    // filename buffer
    snprintf(b, sizeof(b), LOG_DIR "/%04d-%02d-%02d.csv",
             t.tm_year + 1900, t.tm_mon + 1, t.tm_mday);
    return String(b);                              // e.g. /log/2026-08-15.csv
  }
  return String(LOG_DIR "/noclock.csv");           // pre-sync rows, kept separate
}


// -----------------------------------------------------------------------------
//  Mount the card and write the header if the file is new. Not fatal - the
//  system must keep alerting even with no card, it just stops collecting data.
// -----------------------------------------------------------------------------
static bool logBegin() {
  qLog = xQueueCreate(LOG_QUEUE, sizeof(LogRow));  // buffer first
  qModel = xQueueCreate(4, sizeof(LogRow));        // one line an hour needs little
  sdLock = xSemaphoreCreateMutex();                // guards every card access
  if (!qLog) {                                     // out of memory
    diagLog("[LOG] queue creation failed");
    return false;                                  // run without logging
  }

  SPI.begin(SD_SCK, SD_MISO, SD_MOSI, SD_CS);      // S3 has no fixed SPI pins
  if (!SD.begin(SD_CS)) {                          // mount the card
    diagLog("[LOG] no SD card - running without data collection");
    stSet(ST_SDCARD, ST_FAIL, "mount failed");     // nothing is being saved
    stSet(ST_LOGGER, ST_FAIL, "no card");          // and nothing will be
    // ARM THE RECOVERY TIMER EVEN THOUGH WE NEVER MOUNTED.
    // logTick() retries a lost card every 30 s, but it used this timestamp to
    // decide whether there was anything to recover - and left at zero it read
    // as "never mounted, nothing to do" and gave up permanently. A card that
    // was not seated at power-on therefore stayed dead until somebody rebooted
    // the panel, which on a wall-mounted unit means nobody notices for days.
    logFailedAt = millis();                        // start the retry clock
    return false;                                  // logReady stays false
  }

  SD.mkdir(LOG_DIR);                               // harmless if it exists
  SD.mkdir(MODEL_DIR);                             // the model's hourly scores

  logReady = true;                                 // good to go
  logLastFlush = millis();                         // start the timer
  diagLog("[LOG] SD ready, %llu MB free",
                (SD.totalBytes() - SD.usedBytes()) / (1024 * 1024));
  stSet(ST_SDCARD, ST_OK);                         // card is mounted
  stSet(ST_LOGGER, ST_OK, "starting");             // rows will follow
  return true;                                     // running
}


// -----------------------------------------------------------------------------
//  Queue one row. Safe from ANY task - it only copies into a queue.
//  A full queue drops the row rather than blocking; the count is reported.
// -----------------------------------------------------------------------------
// One hourly model line, from taskNet. Never blocks: a full queue drops it.
static void modelLogLine(const String &csv) {
  if (!logReady || !qModel) return;                // no card fitted
  LogRow r;
  strncpy(r.s, csv.c_str(), LOG_ROW_MAX - 1);
  r.s[LOG_ROW_MAX - 1] = '\0';
  xQueueSend(qModel, &r, 0);
}

static void logLine(const String &csv) {
  if (!logReady) return;                           // no card fitted

  LogRow r;                                        // somewhere to build it
  strncpy(r.s, csv.c_str(), LOG_ROW_MAX - 1);      // copy the text
  r.s[LOG_ROW_MAX - 1] = '\0';                     // strncpy may not terminate

  if (xQueueSend(qLog, &r, 0) != pdTRUE) {         // no space
    logDropped++;                                  // count it, never block
  }
}


// -----------------------------------------------------------------------------
//  Write buffered rows to the card. Called from taskIO. One open per batch.
// -----------------------------------------------------------------------------
static void logTick() {
  if (!logReady) {                                 // no card - try to get one back
    // logBegin() now arms logFailedAt on a failed first mount too, so this
    // covers both "the card was pulled" and "the card was not in at power-on".
    if (logFailedAt == 0) return;                  // logging was never started at all
    if (millis() - logFailedAt < 30000UL) return;  // retry every 30 s, not every tick
    logFailedAt = millis();                        // reset the timer

    SD.end();                                      // drop the stale handle
    if (SD.begin(SD_CS)) {                         // try to mount again
      SD.mkdir(LOG_DIR);                           // make sure the folder exists
      SD.mkdir(MODEL_DIR);                         // and the model's
      logReady = true;                             // back in business
      stSet(ST_SDCARD, ST_OK, "recovered");        // /status must agree
      stSet(ST_LOGGER, ST_OK, "recovered");        // and so must the logger line
      diagLog("[LOG] SD recovered");               // say so
    }
    return;                                        // nothing to write this pass
  }

  UBaseType_t waiting = uxQueueMessagesWaiting(qLog);   // how many are pending
  if (waiting == 0) return;                        // nothing buffered

  bool full = (waiting >= LOG_BATCH);              // enough for a batch
  bool old  = (millis() - logLastFlush > LOG_MAX_MS);   // or waited long enough
  if (!full && !old) return;                       // not yet

  if (xSemaphoreTake(sdLock, pdMS_TO_TICKS(200)) != pdTRUE) return;   // reader has it

  String path = logPathNow();                      // rolls over at midnight
  File f = SD.open(path.c_str(), FILE_APPEND);     // one open for the whole batch
  if (!f) {                                        // card removed or failed
    diagWriteErrors++;                             // Diag: rows genuinely lost
    stSet(ST_SDCARD, ST_FAIL, "write failed");     // and say so on /status
    diagLog("[LOG] write failed - card may have been removed");
    logReady = false;                              // stop trying every tick
    logFailedAt = millis();                        // start the recovery timer
    logCardLost = true;                            // tell the family: monitoring reduced
    xSemaphoreGive(sdLock);                        // release before bailing out
    return;                                        // report it in /status
  }
  if (f.size() == 0) {                             // a brand new day
    f.println("ts,hour,dow,node,present,motion,level,quiet_s,fall,dwell,tempC,humidity,heatIdx,amps,mains,pir,door,event");
    // A new file means the date rolled over. Reset the daily counters here
    // rather than on a clock comparison - this fires exactly once per day, and
    // only when a row is actually written.
    diagRowsToday = 0;                             // start the new day at zero
    memset(diagHourSeen, 0, sizeof(diagHourSeen)); // no hours covered yet
  }

  // Which hour of the day are we in? diagHourSeen[] uses this to catch a gap in
  // the baseline the same day, instead of weeks later when the model will not fit.
  int nowHour = -1;                                // -1 = clock not set yet
  {
    time_t tnow = time(nullptr);                   // system time
    if (tnow > 1700000000) {                       // a real clock
      struct tm tmv;                               // broken-down time
      localtime_r(&tnow, &tmv);                    // to local
      nowHour = tmv.tm_hour;                       // 0-23
    }
  }

  LogRow r;                                        // one row at a time
  while (xQueueReceive(qLog, &r, 0) == pdTRUE) {   // drain everything waiting
    f.println(r.s);                                // append it
    logRows++;                                     // count it
    diagRowsToday++;                               // Diag: rows this day
    diagLastRowMs = millis();                      // Diag: proof logging is live
    if (nowHour >= 0) diagHourSeen[nowHour] = 1;   // Diag: this hour has data
  }
  stAlive(ST_LOGGER);                              // SelfTest: the log is moving
  f.close();                                       // flush and close

  // The model's hourly lines, in the same pass and under the same lock.
  // Rows arrive every few seconds, so a batch is never far away.
  if (qModel && uxQueueMessagesWaiting(qModel) > 0) {
    String mpath = path;                           // /log/2026-09-27.csv
    mpath.replace(LOG_DIR "/", MODEL_DIR "/");      // -> /model/2026-09-27.csv
    File m = SD.open(mpath.c_str(), FILE_APPEND);
    if (m) {
      if (m.size() == 0) {                         // a new day's file
        m.println("hour,recorded_min,motion,still_min,cooking_amp_min,"
                  "z_motion,z_still,z_cooking,score,verdict,learned,model");
      }
      while (xQueueReceive(qModel, &r, 0) == pdTRUE) m.println(r.s);
      m.close();
    }
  }
  xSemaphoreGive(sdLock);                          // let a reader in
  logLastFlush = millis();                         // restart the timer
}


// -----------------------------------------------------------------------------
//  Read the end of the log, for viewing from Telegram. Bounded by design: the
//  file grows without limit and a Telegram message cannot exceed 4096 chars.
// -----------------------------------------------------------------------------
static String logTail(uint16_t maxBytes) {
  if (!logReady) return "_No SD card fitted._";    // nothing to show

  if (xSemaphoreTake(sdLock, pdMS_TO_TICKS(1000)) != pdTRUE) {
    return "_Log is busy writing. Try again._";    // rather than block taskNet
  }

  File f = SD.open(logPathNow().c_str(), FILE_READ);   // today's file
  if (!f) {                                        // gone
    xSemaphoreGive(sdLock);                        // release
    return "_Cannot open the log file._";          // report honestly
  }

  size_t sz = f.size();                            // total bytes
  size_t start = (sz > maxBytes) ? sz - maxBytes : 0;   // read only the tail
  f.seek(start);                                   // jump there
  if (start > 0) f.readStringUntil('\n');          // discard a partial first line

  String out;                                      // accumulates the text
  out.reserve(maxBytes + 16);                      // avoid repeated reallocation
  while (f.available()) out += (char)f.read();     // read to the end

  f.close();                                       // done
  xSemaphoreGive(sdLock);                          // release the card
  return out;                                      // caller formats it
}

// File size in bytes, or 0 when there is no card.
static uint32_t logSize() {
  if (!logReady) return 0;                         // no card
  if (xSemaphoreTake(sdLock, pdMS_TO_TICKS(500)) != pdTRUE) return 0;   // busy
  File f = SD.open(logPathNow().c_str(), FILE_READ);   // today's file
  uint32_t sz = f ? f.size() : 0;                  // its size
  if (f) f.close();                                // close
  xSemaphoreGive(sdLock);                          // release
  return sz;                                       // bytes on the card
}


// =============================================================================
//  SETTINGS BACKUP
//
//  The configuration and the recipient lists live in the panel's internal flash
//  (FFat), because they must survive an SD card being removed or failing - see
//  the design note at the top of Storage.h. That is still the right home for
//  them, and this does not change it.
//
//  But FAT is poor at surviving a power cut mid-write, and a corrupt partition
//  is reformatted on the next boot. Everything in it is then gone: who to call,
//  the resident's name, every threshold. The system rebuilds defaults and keeps
//  running - but it now alerts NOBODY by SMS, and nothing says so out loud.
//
//  So a copy is kept on the SD card. Written once per boot when flash is
//  healthy; read back automatically when flash comes up empty. Two independent
//  storages, and only both failing together loses anything.
//
//  Deliberately NOT a continuous mirror: one copy per boot is enough to survive
//  the failure this exists for, and it keeps the runtime path untouched.
// =============================================================================

#define BACKUP_DIR "/backup"                       // on the SD card

// Copy one file between the two filesystems. Small files only - these are a
// few hundred bytes each.
static bool copyAcross(fs::FS &from, const char *src, fs::FS &to, const char *dst) {
  File in = from.open(src, FILE_READ);             // the original
  if (!in) return false;                           // nothing to copy
  File out = to.open(dst, "w");                    // the destination
  if (!out) { in.close(); return false; }          // could not create it

  uint8_t buf[256];                                // a small window
  while (in.available()) {                         // until the end
    size_t n = in.read(buf, sizeof(buf));          // read a chunk
    if (n == 0) break;                             // defensive
    out.write(buf, n);                             // and write it
  }
  out.close();                                     // flush
  in.close();                                      // done
  return true;                                     // copied
}

// The three files worth keeping. telegram.map is included because it holds the
// username-to-chat-id pairings built up by /pair - losing it means every
// family member has to pair again.
static const char *BACKUP_FILES[] = { CONFIG_PATH, TELEGRAM_USR, SMS_USR, TELEGRAM_MAP };
static const uint8_t BACKUP_COUNT = 4;

// Build the SD path for one of them: "/config.json" -> "/backup/config.json".
static String backupPath(const char *name) {
  return String(BACKUP_DIR) + String(name);        // name already starts with /
}

// -----------------------------------------------------------------------------
//  Save the current settings to the SD card. Call once, at the end of a boot
//  that found its configuration intact.
// -----------------------------------------------------------------------------
static void settingsBackup() {
  if (!logReady) return;                           // no card, nothing to do
  if (xSemaphoreTake(sdLock, pdMS_TO_TICKS(1000)) != pdTRUE) return;   // busy

  SD.mkdir(BACKUP_DIR);                            // harmless if it exists
  uint8_t done = 0;                                // how many were copied
  for (uint8_t i = 0; i < BACKUP_COUNT; i++) {     // each file in turn
    if (!FS_TARGET.exists(BACKUP_FILES[i])) continue;        // not all always exist
    if (copyAcross(FS_TARGET, BACKUP_FILES[i], SD, backupPath(BACKUP_FILES[i]).c_str()))
      done++;                                      // count the successes
  }
  xSemaphoreGive(sdLock);                          // release the card
  diagLog("[BAK] %d settings files backed up to SD", done);
}

// -----------------------------------------------------------------------------
//  Restore from the SD card. Called at boot ONLY when internal flash came up
//  without a configuration - never otherwise, so a good live setup can never be
//  overwritten by a stale copy.
//
//  Returns true if anything was restored, and the caller then re-reads it.
// -----------------------------------------------------------------------------
static bool settingsRestore() {
  if (!logReady) return false;                     // no card to restore from
  if (xSemaphoreTake(sdLock, pdMS_TO_TICKS(1000)) != pdTRUE) return false;

  uint8_t done = 0;                                // how many came back
  for (uint8_t i = 0; i < BACKUP_COUNT; i++) {     // each file in turn
    String from = backupPath(BACKUP_FILES[i]);     // where the copy lives
    if (!SD.exists(from.c_str())) continue;        // never backed up
    if (copyAcross(SD, from.c_str(), FS_TARGET, BACKUP_FILES[i]))
      done++;                                      // count it
  }
  xSemaphoreGive(sdLock);                          // release the card

  if (done) diagLog("[BAK] restored %d settings files from SD", done);
  return done > 0;                                 // caller re-reads them
}


// -----------------------------------------------------------------------------
//  Timestamp helper. Real time once NTP has synced, uptime before that, so a
//  row is never stamped with a plausible but wrong date.
// -----------------------------------------------------------------------------
static String logStamp(int *hourOut, int *dowOut) {
  time_t now = time(nullptr);                      // seconds since epoch
  if (now > 1700000000) {                          // clock is set
    struct tm t;                                   // broken-down time
    localtime_r(&now, &t);                         // to local time
    *hourOut = t.tm_hour;                          // 0-23, for the model
    *dowOut  = t.tm_wday;                          // 0 = Sunday
    return String((uint32_t)now);                  // epoch seconds
  }
  *hourOut = -1;                                   // -1 marks "no real clock"
  *dowOut  = -1;                                   // so these rows can be excluded
  return String(millis() / 1000);                  // uptime seconds instead
}