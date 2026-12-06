// =============================================================================
//  Diag.h  -  LifeSense diagnostics over Telegram
//
//  Once the unit runs from the buck converter there is no serial monitor, so
//  everything that used to be printed has to be reachable from a phone.
//
//  Three screens:
//    diagSerial()      - the last 30 serial lines, mirrored into RAM
//    diagReport()      - full diagnostics: heap, stacks, radio, storage, clock
//    diagCollection()  - the ONE screen to check every morning during the
//                        10-day data collection. It answers a single question:
//                        "is today's data good, or did I lose a day?"
//
//  Owner: any task may call diagLog(). Only taskNet builds the reports.
// =============================================================================

#pragma once                                        // include once
#include <Arduino.h>                                // core types
#include <SD.h>                                     // storage figures
#include <WiFi.h>                                   // RSSI and state
#include <esp_heap_caps.h>                          // heap integrity checking

// -----------------------------------------------------------------------------
//  WIRE-UP BLOCK - point these at the task handles you already create.
//  Leave a handle as nullptr and its stack line is simply skipped.
// -----------------------------------------------------------------------------
#ifndef DIAG_TASKS_DECLARED
extern TaskHandle_t hTaskIO;                        // the IO task handle
extern TaskHandle_t hTaskNet;                       // the network task handle
#endif

// -----------------------------------------------------------------------------
//  Serial mirror. Every line that goes to Serial also lands here, so a problem
//  that happens overnight on battery is still readable in the morning.
// -----------------------------------------------------------------------------
#define DIAG_LINES  36                              // boot alone is ~25 lines
#define DIAG_LEN    92                              // max characters per line

static char     diagBuf[DIAG_LINES][DIAG_LEN];      // the ring itself
static uint8_t  diagHead = 0;                       // where the next line goes
static uint16_t diagTotal = 0;                      // lines ever written
static portMUX_TYPE diagMux = portMUX_INITIALIZER_UNLOCKED;   // guards the ring

// Counters the collection check reads. Bump these from the owning modules.
static uint32_t diagRowsToday   = 0;                // CSV rows written today
static uint32_t diagWriteErrors = 0;                // failed SD writes
static uint32_t diagLastRowMs   = 0;                // millis() of the last row
static uint32_t diagMeshRx      = 0;                // packets received from nodes
static uint32_t diagMeshFail    = 0;                // ESP-NOW send failures
static uint32_t diagWifiDrops   = 0;                // Wi-Fi reconnects this session
static uint32_t diagPolls       = 0;                // Telegram getUpdates calls made
static uint32_t diagPollsGot    = 0;                // ...that returned at least one update
static long     diagPollOffset  = 0;                // last update id acknowledged
static uint8_t  diagHourSeen[24] = {0};             // 1 once an hour has produced a row

// Survives a software reset, so a mid-collection reboot is visible.
RTC_DATA_ATTR static uint32_t diagBootCount = 0;    // times booted since power-on

// -----------------------------------------------------------------------------
//  Log a line to both Serial and the ring. Use exactly like printf.
//    diagLog("[WIFI] %s  RSSI %d dBm", ip.c_str(), WiFi.RSSI());
// -----------------------------------------------------------------------------
static void diagLog(const char *fmt, ...) {
  char line[DIAG_LEN];                              // build it on the stack first
  const uint32_t up = millis() / 1000UL;            // seconds since boot
  const int pre = snprintf(line, sizeof(line), "%02u:%02u:%02u ",
                           (unsigned)(up / 3600), (unsigned)((up / 60) % 60),
                           (unsigned)(up % 60));    // a timestamp prefix

  va_list ap;                                       // the caller's arguments
  va_start(ap, fmt);                                // start reading them
  vsnprintf(line + pre, sizeof(line) - pre, fmt, ap);   // format the message
  va_end(ap);                                       // done with them

  Serial.println(line);                            // still goes to serial when attached

  // Only the copy is inside the critical section - never format in there.
  portENTER_CRITICAL(&diagMux);                     // lock the ring
  strncpy(diagBuf[diagHead], line, DIAG_LEN - 1);   // store it
  diagBuf[diagHead][DIAG_LEN - 1] = 0;              // always terminate
  diagHead = (diagHead + 1) % DIAG_LINES;           // advance, wrapping round
  diagTotal++;                                      // count it
  portEXIT_CRITICAL(&diagMux);                      // unlock
}

// -----------------------------------------------------------------------------
//  Heap integrity probe.
//
//  Heap corruption is always detected LATE. Some code writes past the end of its
//  block; nothing happens; minutes later an unrelated free() finds a mangled
//  header and the chip aborts pointing at innocent code. Every backtrace we have
//  is of the victim, not the culprit.
//
//  This walks the allocator's block headers on demand and reports the FIRST
//  moment they stop making sense. Drop calls either side of suspect operations
//  and the corruption gets bracketed to one of them - no guessing required.
//
//  It is not free: it walks every block, so it costs a few milliseconds. Fine
//  around a Telegram send that already takes seconds; do not put it in a tick.
//
//  Returns true when the heap is intact.
//
//  OFF BY DEFAULT. The probes in broadcastTelegram() were added to hunt a
//  specific corruption; that hunt is over. Leaving them on costs a full walk of
//  every heap block - and the allocator lock that goes with it - three or more
//  times per Telegram send, on the alert path, while taskIO may be allocating.
//
//  The call sites are deliberately left in place. Set this to 1 to bring them
//  back the next time something needs bracketing, rather than writing them
//  again from memory.
// -----------------------------------------------------------------------------
#define DIAG_HEAP_PROBES 0                          // 1 = walk the heap at each probe

static bool diagHeapOk(const char *where) {
#if DIAG_HEAP_PROBES
  if (heap_caps_check_integrity_all(true)) return true;    // all headers sane
  diagLog("[HEAP] ** CORRUPTED, detected at: %s **", where);
  return false;                                            // caller may act
#else
  (void)where;                                             // unused when disabled
  return true;                                             // assume intact, cost nothing
#endif
}


// -----------------------------------------------------------------------------
//  Why the last reboot happened, in words rather than an enum.
// -----------------------------------------------------------------------------
static const char *diagResetWord() {
  switch (esp_reset_reason()) {                     // ask the SDK
    case ESP_RST_POWERON:  return "power on";       // normal cold start
    case ESP_RST_SW:       return "software restart";
    case ESP_RST_PANIC:    return "CRASH - panic";  // the one that matters
    case ESP_RST_INT_WDT:  return "CRASH - interrupt watchdog";
    case ESP_RST_TASK_WDT: return "CRASH - task watchdog";
    case ESP_RST_WDT:      return "CRASH - other watchdog";
    case ESP_RST_BROWNOUT: return "BROWNOUT - supply sagged";
    case ESP_RST_DEEPSLEEP:return "woke from sleep";
    default:               return "unknown";        // rare
  }
}

// -----------------------------------------------------------------------------
//  Uptime as something a person can read.
// -----------------------------------------------------------------------------
static String diagUptime() {
  const uint32_t s = millis() / 1000UL;             // seconds up
  const uint32_t d = s / 86400UL;                   // whole days
  const uint32_t h = (s % 86400UL) / 3600UL;        // leftover hours
  const uint32_t m = (s % 3600UL) / 60UL;           // leftover minutes
  String r = "";                                    // build it up
  if (d) r += String((unsigned)d) + "d ";           // only show days if any
  r += String((unsigned)h) + "h " + String((unsigned)m) + "m";
  return r;                                         // e.g. "2d 7h 13m"
}

// -----------------------------------------------------------------------------
//  SCREEN 1 - the serial mirror.
// -----------------------------------------------------------------------------
static String diagSerial() {
  String m = "*Serial log*\n";                      // heading
  m += "last " + String((int)min((uint16_t)DIAG_LINES, diagTotal));
  m += " of " + String((unsigned)diagTotal) + " lines\n\n```\n";

  const uint8_t n = (diagTotal < DIAG_LINES) ? (uint8_t)diagTotal : DIAG_LINES;
  const uint8_t start = (uint8_t)((diagHead + DIAG_LINES - n) % DIAG_LINES);

  // Telegram rejects a message over 4096 characters, and it does so SILENTLY -
  // the reply simply never arrives, which looks like the command is broken.
  // Keep the newest lines and drop the oldest if we are close to the ceiling.
  for (uint8_t i = 0; i < n; i++) {                 // oldest kept line first
    const char *ln = diagBuf[(start + i) % DIAG_LINES];   // the line itself
    if (m.length() + strlen(ln) > 3800) {           // running out of room
      m += "... older lines dropped\n";             // say so rather than truncate
      break;                                        // stop adding
    }
    m += ln;                                        // the line
    m += "\n";                                      // one per row
  }
  m += "```\n";                                     // close the block
  return m;                                         // ready to send
}

// -----------------------------------------------------------------------------
//  SCREEN 2 - full diagnostics. Everything that used to be on serial at boot,
//  plus the things that only matter after hours of running.
// -----------------------------------------------------------------------------
static String diagReport() {
  String m = "*Diagnostics*\n```\n";                // aligned block

  m += "uptime      " + diagUptime() + "\n";        // how long since reboot
  m += "boots       " + String((unsigned)diagBootCount) + "\n";
  m += "last reset  " + String(diagResetWord()) + "\n";
  m += "\n";

  // Memory. A heap that falls steadily over days is a leak, and you will only
  // ever see that by comparing this number morning to morning.
  m += "heap now    " + String((unsigned)(ESP.getFreeHeap() / 1024)) + " KB\n";
  m += "heap min    " + String((unsigned)(ESP.getMinFreeHeap() / 1024)) + " KB\n";

  // Stack headroom. taskIO overflowed once already; this is how you see the
  // next one coming instead of finding it as a panic.
  // ESP-IDF returns BYTES here, not words. Vanilla FreeRTOS returns words, and
  // labelling it "words" made taskNet look like it had 111 KB of headroom in a
  // 32 KB stack - an impossible figure that would have been quoted in the paper.
  if (hTaskIO)  m += "taskIO stack  " +
                     String((unsigned)uxTaskGetStackHighWaterMark(hTaskIO)) + " B free\n";
  if (hTaskNet) m += "taskNet stack " +
                     String((unsigned)uxTaskGetStackHighWaterMark(hTaskNet)) + " B free\n";
  m += "\n";

  // Radio.
  if (WiFi.status() == WL_CONNECTED) {              // connected right now
    m += "wifi        " + WiFi.localIP().toString() + "\n";
    m += "rssi        " + String(WiFi.RSSI()) + " dBm\n";
  } else {
    m += "wifi        offline\n";                   // SMS path is what matters then
  }
  m += "wifi drops  " + String((unsigned)diagWifiDrops) + "\n";
  // Polls is the number of times we ASKED Telegram for commands; got is how
  // many times it handed one back. Polls climbing while got stays at zero
  // despite commands being sent = the bot is deaf, and the next line says why.
  m += "tg polls    " + String((unsigned)diagPolls) + "\n";
  m += "tg got      " + String((unsigned)diagPollsGot) + "\n";
  m += "tg offset   " + String((unsigned long)diagPollOffset) + "\n";
  m += "mesh rx     " + String((unsigned)diagMeshRx) + "\n";
  m += "mesh fail   " + String((unsigned)diagMeshFail) + "\n";
  m += "\n";

  // Storage. Read from the cache that taskIO fills during its sweep - NEVER by
  // calling SD.totalBytes()/usedBytes() here. Those go straight into FatFs,
  // which is built without reentrancy in this core, and diagReport() runs on
  // taskNet while taskIO may be writing a log row. See the note in SelfTest.h.
  if (stSdCardType == CARD_NONE) {                  // card gone or dead
    m += "sd          NO CARD\n";                   // shout about it
  } else {
    m += "sd free     " + String((unsigned)stSdFreeMB) + " MB\n";
  }
  m += "rows today  " + String((unsigned)diagRowsToday) + "\n";
  m += "write errs  " + String((unsigned)diagWriteErrors) + "\n";
  m += "```\n";
  return m;                                         // ready to send
}

// -----------------------------------------------------------------------------
//  SCREEN 3 - collection health. Check this every morning of the 10 days.
//
//  It deliberately reports a PROBLEM rather than a number wherever it can.
//  A screen full of healthy-looking figures that you have to interpret is how
//  you lose four days of data without noticing.
// -----------------------------------------------------------------------------
static String diagCollection(uint8_t hourNow) {
  String m = "*Collection check*\n\n";              // heading
  bool good = true;                                 // until proven otherwise

  // --- 1. Is the log still growing?
  const uint32_t sinceRow = (millis() - diagLastRowMs) / 1000UL;   // seconds
  if (diagLastRowMs == 0) {
    m += "\xE2\x9C\x97 No rows written at all this session\n";
    good = false;                                   // nothing is being recorded
  } else if (sinceRow > 300) {                      // five minutes with no row
    m += "\xE2\x9C\x97 Last row " + String((unsigned)sinceRow) + "s ago - logging has stopped\n";
    good = false;                                   // this is the silent killer
  } else {
    m += "\xE2\x9C\x93 Logging live, last row " + String((unsigned)sinceRow) + "s ago\n";
  }

  // --- 2. Rows today. Roughly 2000/day is expected at the snapshot cadence.
  m += "\xE2\x80\xA2 " + String((unsigned)diagRowsToday) + " rows today\n";
  if (diagRowsToday < (uint32_t)hourNow * 60UL) {    // well under one a minute
    m += "  \xE2\x9A\xA0 fewer rows than expected for this hour\n";
    good = false;                                   // a gap is forming
  }

  // --- 3. Hour coverage. The model cannot learn an hour it never saw, and a
  //        missing hour is invisible until fitting fails weeks later.
  String missing = "";                              // list them by number
  for (uint8_t h = 0; h < hourNow && h < 24; h++)   // only hours already past
    if (!diagHourSeen[h]) missing += String((int)h) + " ";
  if (missing.length()) {
    m += "  \xE2\x9A\xA0 no data for hour(s): " + missing + "\n";
    good = false;                                   // a hole in the baseline
  }

  // --- 4. Did it reboot mid-collection? A reboot is not fatal, but an
  //        unexplained crash means the dataset has a seam in it.
  m += "\xE2\x80\xA2 boots: " + String((unsigned)diagBootCount);
  m += "  (last: " + String(diagResetWord()) + ")\n";
  if (esp_reset_reason() != ESP_RST_POWERON && esp_reset_reason() != ESP_RST_SW) {
    m += "  \xE2\x9A\xA0 last restart was not clean - check the serial log\n";
    good = false;                                   // worth investigating today
  }

  // --- 5. Write errors mean rows were lost, not just delayed.
  if (diagWriteErrors) {
    m += "\xE2\x9C\x97 " + String((unsigned)diagWriteErrors) + " failed SD writes\n";
    good = false;                                   // data is genuinely missing
  }

  // --- 6. Storage headroom. Cached figure, same reason as diagReport() above.
  if (stSdCardType == CARD_NONE) {
    m += "\xE2\x9C\x97 SD card not responding - nothing is being saved\n";
    good = false;                                   // the worst case
  }

  // --- 7. Is the ceiling node contributing? Radar columns come only from it.
  if (diagMeshRx == 0) {
    m += "\xE2\x9A\xA0 No packets from the ceiling node - radar columns will be empty\n";
    // Not fatal: the gateway logs itself as node 0 and collection continues.
  }

  m += "\n";
  m += good ? "*Today's data looks good.*\n"
            : "*Something needs attention before another day passes.*\n";
  return m;                                         // ready to send
}
