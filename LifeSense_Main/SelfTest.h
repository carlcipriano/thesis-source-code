// =============================================================================
//  SelfTest.h  -  LifeSense component health registry
//
//  Answers the question a caregiver and a defense panel both ask:
//  "Is the system actually working right now?"
//
//  This is the self-monitoring layer Chapter III already promises. It reports
//  four levels: sensor liveness, sensor plausibility, node liveness, and overall
//  capability. Objective 4 is graded on it, so the wording here should match the
//  wording in the paper.
//
//  Two kinds of check:
//    ACTIVE PROBE - the code re-reads the device right now (I2C, SD). This is
//                   real truth: it can catch a wire that fell off an hour ago.
//    REPORTED     - the owning module calls stSet() when it succeeds. Used for
//                   things that cannot be safely probed on demand.
//
//  Owner: taskIO. Nothing else calls stProbe().
// =============================================================================

#pragma once                                        // include once
#include <Arduino.h>                                // core types
#include <Wire.h>                                   // I2C bus, for the address probe
#include <SD.h>                                     // SD card presence check

// -----------------------------------------------------------------------------
//  WIRE-UP BLOCK - edit these to match the pin names already in your sketch.
//  Everything below this block is self-contained.
// -----------------------------------------------------------------------------
#ifndef ST_PIN_SDA
#define ST_PIN_SDA     8                            // I2C data
#define ST_PIN_SCL     9                            // I2C clock
#define ST_PIN_SD_CS  10                            // microSD chip select
#define ST_PIN_PIR     6                            // AM312 motion
#define ST_PIN_DOOR   41                            // front-door reed
#define ST_PIN_RELAY   2                            // mains-presence relay
#define ST_PIN_BTN1   15                            // panel button 1
#define ST_PIN_BTN2   16                            // panel button 2
#endif

#define ST_ADDR_OLED  0x3C                          // SSD1306
#define ST_ADDR_RTC   0x68                          // DS3231
#define ST_ADDR_BME   0x76                          // BME280

// -----------------------------------------------------------------------------
//  States. The gap between STALE and FAIL is the whole point of this file:
//  a broken sensor and a quiet house must not look the same.
// -----------------------------------------------------------------------------
enum StState : uint8_t {
  ST_UNKNOWN = 0,                                   // never reported yet
  ST_OK,                                            // answered correctly just now
  ST_STALE,                                         // worked before, quiet too long
  ST_FAIL,                                          // probed and did not answer
  ST_ABSENT                                         // deliberately not fitted
};

// -----------------------------------------------------------------------------
//  The component register. Order here is the order shown in Telegram, so it is
//  grouped the way a person would walk the box: compute, clock, storage,
//  sensors, outputs, links.
// -----------------------------------------------------------------------------
enum StId : uint8_t {
  ST_GATEWAY = 0, ST_OLED, ST_RTC, ST_BME, ST_SDCARD, ST_LOGGER,
  ST_PIR, ST_DOOR, ST_CT, ST_MAINS,
  ST_VOICE, ST_AMBIENT, ST_BUZZER, ST_BTN,
  ST_WIFI, ST_TELEGRAM, ST_GSM, ST_MESH, ST_NODE1,
  ST_MODEL,                                         // the Isolation Forest
  ST_COUNT                                          // how many entries - keep last
};

struct StEntry {
  const char *name;                                 // shown to the caregiver
  const char *where;                                // pin or bus, shown to you
  StState     state;                                // current verdict
  uint32_t    lastOk;                               // millis() of last good result
  uint32_t    maxQuietMs;                           // silence beyond this = STALE
  char        detail[24];                           // a live value, e.g. "28.4 C"
};

static StEntry stReg[ST_COUNT] = {
  // name              where            state       lastOk  maxQuiet   detail
  { "Gateway",         "ESP32-S3",      ST_UNKNOWN, 0,      0,         "" },
  { "Display",         "I2C 0x3C",      ST_UNKNOWN, 0,      0,         "" },
  { "Clock",           "I2C 0x68",      ST_UNKNOWN, 0,      0,         "" },
  { "Environment",     "I2C 0x76",      ST_UNKNOWN, 0,      0,         "" },
  { "SD card",         "SPI CS10",      ST_UNKNOWN, 0,      0,         "" },
  { "Data logging",    "/log",          ST_UNKNOWN, 0,      600000UL,  "" },
  { "Motion (panel)",  "GPIO 6",        ST_UNKNOWN, 0,      86400000UL,"" },
  { "Front door",      "GPIO 41",       ST_UNKNOWN, 0,      0,         "" },
  { "Appliance current","GPIO 7",       ST_UNKNOWN, 0,      120000UL,  "" },
  { "Mains power",     "GPIO 2",        ST_UNKNOWN, 0,      0,         "" },
  { "Voice",           "DFPlayer",      ST_UNKNOWN, 0,      0,         "" },
  { "Ambient light",   "GPIO 14",       ST_UNKNOWN, 0,      0,         "" },
  { "Buzzer",          "GPIO 39",       ST_UNKNOWN, 0,      0,         "" },
  { "Panel buttons",   "GPIO 15/16",    ST_UNKNOWN, 0,      0,         "" },
  { "Wi-Fi",           "station",       ST_UNKNOWN, 0,      0,         "" },
  { "Telegram",        "Bot API",       ST_UNKNOWN, 0,      900000UL,  "" },
  { "SMS",             "SIM800L 17/18", ST_UNKNOWN, 0,      0,         "" },
  { "Mesh",            "ESP-NOW ch11",  ST_UNKNOWN, 0,      0,         "" },
  { "Ceiling node",    "node 1",        ST_UNKNOWN, 0,      180000UL,  "" },
  { "Anomaly model",   "Isolation Forest", ST_UNKNOWN, 0,   0,         "" }
};

// -----------------------------------------------------------------------------
//  Called by the owning module whenever it succeeds or fails.
//  Example, at the end of envBegin():   stSet(ST_BME, ST_OK, "id 0x60");
// -----------------------------------------------------------------------------
static void stSet(StId id, StState s, const char *detail = nullptr) {
  if (id >= ST_COUNT) return;                       // guard against a bad id
  stReg[id].state = s;                              // record the verdict
  if (s == ST_OK) stReg[id].lastOk = millis();      // remember when it last worked
  if (detail) {                                     // an optional live value
    strncpy(stReg[id].detail, detail, sizeof(stReg[id].detail) - 1);
    stReg[id].detail[sizeof(stReg[id].detail) - 1] = 0;   // always terminate
  }
}

// -----------------------------------------------------------------------------
//  Mark a component as heard from, without changing its detail text.
//  Call this from the hot path - e.g. on every mesh packet from node 1.
// -----------------------------------------------------------------------------
static void stAlive(StId id) {
  if (id >= ST_COUNT) return;                       // guard
  stReg[id].lastOk = millis();                      // freshen the timestamp
  // Hearing from something IS proof that it works. This used to promote only
  // from STALE, so a component whose only report is stAlive() - the ceiling
  // node, which never calls stSet() - stayed "unknown" no matter how many
  // packets arrived. Anything but a declared absence becomes OK.
  if (stReg[id].state != ST_ABSENT) stReg[id].state = ST_OK;
}

// -----------------------------------------------------------------------------
//  Is a device answering on the I2C bus right now?
//  A bare address probe: write nothing, just look for the ACK. Non-destructive.
// -----------------------------------------------------------------------------
static bool stI2cAlive(uint8_t addr) {
  Wire.beginTransmission(addr);                     // address the device
  return Wire.endTransmission() == 0;               // 0 means it acknowledged
}

// -----------------------------------------------------------------------------
//  THE SD CARD FIGURES ARE CACHED, AND ONLY taskIO MAY REFRESH THEM.
//
//  SD.totalBytes() and SD.usedBytes() each call FatFs f_getfree() DIRECTLY,
//  bypassing the lock that the filesystem layer puts around ordinary file
//  writes. The FatFs in this core is built with FF_FS_REENTRANT = 0 - verified
//  by the absence of ff_req_grant / ff_cre_syncobj from libfatfs.a - so FatFs
//  itself does no locking whatsoever.
//
//  So calling them from taskNet, while taskIO is appending a log row, puts two
//  tasks inside the same FAT sector window with nothing between them. That is
//  a corrupted card, and a plausible reason for a reformat on the next boot.
//
//  It is also slow: f_getfree() can walk the whole allocation table on a 32 GB
//  card, and the pair of calls does it TWICE. Doing that on taskNet - which
//  must answer a remote's HELLO within 600 ms and feed the watchdog - is how a
//  /status turns into a reboot.
//
//  Fix: taskIO refreshes these during its own sweep; everyone else reads the
//  cached numbers. Same one-owner rule as the DFPlayer, the WS2812 and the
//  Telegram client.
// -----------------------------------------------------------------------------
static uint8_t  stSdCardType = 0;                   // CARD_NONE until first probed
static uint64_t stSdFreeMB   = 0;                   // free space in MB, from the probe

// taskNet raises this to ask taskIO for a fresh sweep; taskIO lowers it when
// the sweep is done. Exactly the pattern latchRequest and clearRemoteLeds use.
static volatile bool stProbeRequest = false;        // asked for, not yet performed

// -----------------------------------------------------------------------------
//  Active probe. Re-checks everything that can be safely re-checked, and ages
//  everything else.
//
//  OWNER: taskIO, and setup() before the tasks exist. NOTHING ELSE may call
//  this - it touches I2C and the SD card, both of which taskIO owns. If you
//  want a fresh sweep from another task, set stProbeRequest and wait.
// -----------------------------------------------------------------------------
static void stProbe() {
  const uint32_t now = millis();                    // one clock read for all of it
  char buf[24];                                     // scratch for detail strings

  // --- gateway itself: heap is the honest health metric on an MCU
  snprintf(buf, sizeof(buf), "%u KB free", (unsigned)(ESP.getFreeHeap() / 1024));
  stSet(ST_GATEWAY, ST_OK, buf);                    // if this line runs, we are alive

  // --- I2C devices: probed live, so a wire that fell off is caught
  stSet(ST_OLED, stI2cAlive(ST_ADDR_OLED) ? ST_OK : ST_FAIL);
  // The clock's detail is the time itself, refreshed every sweep and in LOCAL
  // time - what the OLED and the diary use. It used to be the chip's UTC time
  // at start-up, frozen there: "22:57 21/10" at 06:58 the next morning looked
  // like a broken clock when it was not (22 Oct).
  if (stI2cAlive(ST_ADDR_RTC)) {
    time_t tnow = time(nullptr);                    // the system clock, RTC-seeded
    struct tm lt;                                   // broken-down
    localtime_r(&tnow, &lt);                        // to local
    strftime(buf, sizeof(buf), "%H:%M %d/%m", &lt); // e.g. "06:58 22/10"
    stSet(ST_RTC, ST_OK, buf);
  } else {
    stSet(ST_RTC, ST_FAIL, "no reply 0x68");
  }
  stSet(ST_BME,  stI2cAlive(ST_ADDR_BME)  ? ST_OK : ST_FAIL);

  // --- SD card: card type reports NONE once the card is pulled or has failed
  // This is the ONLY place the two f_getfree() calls are made, and it runs on
  // taskIO - see the note above the cache declarations.
  stSdCardType = SD.cardType();                     // ask the driver, and cache it
  if (stSdCardType == CARD_NONE) {                  // no card responding
    stSdFreeMB = 0;                                 // nothing to report
    stSet(ST_SDCARD, ST_FAIL, "no card");           // say so plainly
  } else {                                          // card is there
    stSdFreeMB = (SD.totalBytes() - SD.usedBytes()) / (1024ULL * 1024ULL);
    snprintf(buf, sizeof(buf), "%llu MB free", stSdFreeMB);   // how much room is left
    stSet(ST_SDCARD, ST_OK, buf);                   // healthy
  }

  // --- age anything that reports rather than probes
  for (uint8_t i = 0; i < ST_COUNT; i++) {          // walk the whole register
    StEntry &e = stReg[i];                          // shorthand
    if (e.maxQuietMs == 0) continue;                // this entry does not age
    if (e.state != ST_OK) continue;                 // already failed or absent
    if (now - e.lastOk > e.maxQuietMs) {            // silent for too long
      e.state = ST_STALE;                           // not dead, but not proven alive
    }
  }
}

// -----------------------------------------------------------------------------
//  Word and symbol for each state. Kept short - this renders on a phone.
// -----------------------------------------------------------------------------
static const char *stWord(StState s) {
  switch (s) {
    case ST_OK:      return "OK";                   // answered just now
    case ST_STALE:   return "quiet";                // worked before, silent since
    case ST_FAIL:    return "FAULT";                // probed, no answer
    case ST_ABSENT:  return "not fitted";           // deliberate, not a fault
    default:         return "unknown";              // never reported
  }
}

static const char *stMark(StState s) {
  switch (s) {
    case ST_OK:      return "\xE2\x9C\x93";         // check mark
    case ST_STALE:   return "\xE2\x97\x8B";         // hollow circle
    case ST_FAIL:    return "\xE2\x9C\x97";         // cross
    case ST_ABSENT:  return "\xE2\x80\x93";         // en dash
    default:         return "?";                    // unknown
  }
}

// -----------------------------------------------------------------------------
//  One-line capability summary. This is the number Objective 4 wants: what
//  proportion of the system is provably working.
// -----------------------------------------------------------------------------
static uint8_t stCountOk() {
  uint8_t n = 0;                                    // running total
  for (uint8_t i = 0; i < ST_COUNT; i++)            // every component
    if (stReg[i].state == ST_OK) n++;               // count the healthy ones
  return n;                                         // hand it back
}

static uint8_t stCountFitted() {
  uint8_t n = 0;                                    // running total
  for (uint8_t i = 0; i < ST_COUNT; i++)            // every component
    if (stReg[i].state != ST_ABSENT) n++;           // ignore declared-absent ones
  return n;                                         // the denominator
}

// -----------------------------------------------------------------------------
//  The Telegram report. Monospace block so the columns line up on any phone,
//  exactly like the appliance chart already does.
// -----------------------------------------------------------------------------
static String stReport() {
  // ASK taskIO FOR A FRESH SWEEP - DO NOT PERFORM ONE HERE.
  //
  // This function is called from actionStatus(), which runs on taskNet. It used
  // to call stProbe() directly, which put taskNet on the I2C bus and inside
  // FatFs while taskIO was using both. See the note above stProbe().
  //
  // Raising the flag and waiting keeps the figures live - which is the whole
  // point of /status - without a second task ever touching the hardware.
  // taskIO ticks at 50 Hz, so this normally returns in well under 100 ms.
  stProbeRequest = true;                            // ask the owning task
  const uint32_t asked = millis();                  // start the clock
  while (stProbeRequest && millis() - asked < 1000) {    // bounded wait
    vTaskDelay(pdMS_TO_TICKS(10));                  // yield, never spin
  }
  // A timeout is not fatal: the cached values are at most a minute old, because
  // taskIO sweeps on its own schedule too. But it does mean taskIO is wedged,
  // which is worth knowing, so say so rather than reporting silence as health.
  const bool stale = stProbeRequest;                // true if nobody answered
  stProbeRequest = false;                           // withdraw the request

  const uint8_t ok = stCountOk();                   // healthy count
  const uint8_t total = stCountFitted();            // fitted count

  String m = "*System check*\n";                    // heading
  m += String(ok) + " of " + String(total) + " components healthy\n";
  if (stale) {                                      // taskIO never answered
    m += "_Readings may be up to a minute old - the sensing task did not "
         "respond to a refresh request._\n";        // honest, not silent
  }
  m += "\n";                                        // spacer before the block

  m += "```\n";                                     // start the aligned block
  for (uint8_t i = 0; i < ST_COUNT; i++) {          // one line per component
    const StEntry &e = stReg[i];                    // shorthand
    m += stMark(e.state);                           // symbol first, scannable
    m += " ";
    String n = String(e.name);                      // pad the name to a column
    while (n.length() < 18) n += " ";               // 18 chars fits a phone
    m += n;
    if (e.state == ST_ABSENT && e.detail[0]) {      // absence carries its reason
      m += e.detail;                                // "not powered" beats "not fitted  not powered"
    } else {
      m += stWord(e.state);                         // the verdict word
      if (e.detail[0]) {                            // a live value, if we have one
        m += "  ";
        m += e.detail;                              // e.g. "28.4 C"
      }
    }
    m += "\n";                                      // next line
  }
  m += "```\n";                                     // close the block

  // Name the faults again in plain language. A caregiver should not have to
  // read a table to learn that something is broken.
  String bad = "";                                  // collect failures here
  for (uint8_t i = 0; i < ST_COUNT; i++)            // scan for real faults
    if (stReg[i].state == ST_FAIL)                  // only hard failures
      bad += String("\n- ") + stReg[i].name + " (" + stReg[i].where + ")";

  // A component that has never reported is NOT a pass. Saying "all good" while
  // fourteen entries are unknown is exactly the false reassurance this layer
  // exists to prevent - a silent system and a healthy one must not look alike.
  String quiet = "";                                // never-reported entries
  for (uint8_t i = 0; i < ST_COUNT; i++)            // scan for silence
    if (stReg[i].state == ST_UNKNOWN)               // never called stSet()
      quiet += String("\n- ") + stReg[i].name;

  if (bad.length()) {                               // something is genuinely wrong
    m += "\n*Needs attention:*" + bad + "\n";
    m += "\nMonitoring continues on the remaining sensors, but this system "
         "is not at full capability.\n";
  }
  if (quiet.length()) {                             // never heard from at all
    m += "\n*Not yet reported:*" + quiet + "\n";
    m += "\nThese have not called stSet() even once. Until they do, their "
         "state is unproven - treat that as a wiring job, not a pass.\n";
  }
  if (!bad.length() && !quiet.length()) {           // only now is it truly clean
    m += "\nAll fitted components are responding.\n";
  }
  return m;                                         // ready to send
}

// -----------------------------------------------------------------------------
//  Call once at the end of setup(), after every module has begun, to declare
//  anything deliberately not fitted. A declared absence is not a fault - and
//  saying so is what stops the panel asking why there is a red cross on screen.
// -----------------------------------------------------------------------------
static void stDeclareAbsent(StId id, const char *why) {
  stSet(id, ST_ABSENT, why);                        // mark it, with a reason
}
