// =============================================================================
//  LifeSense_Main.ino  -  revision 3
//
//  Main gateway. Menu-driven Telegram interface, parameter file, plain-text
//  recipient lists, emergency button and reset button.
//
//  CHANGED IN THIS REVISION
//    - /menu opens an inline button interface. Typed commands still work, but
//      nobody has to remember them.
//    - Adding a recipient is now: tap Add, type the name, tap a level.
//    - Changing a setting is: tap the group, tap the setting, type the value.
//
//  BOARD SETTINGS - the verified working set:
//    ESP32S3 Dev Module - USB CDC On Boot: Disabled - Flash QIO 80MHz - 16MB
//    PSRAM: OPI PSRAM - Upload Mode: UART0 / Hardware CDC
//
//  LIBRARIES
//    ArduinoJson v7
//    UniversalTelegramBot v1.3 or later (needs inline keyboard support)
//    Adafruit_NeoPixel
//
//  WIRING FOR THIS REVISION
//    Emergency button:  GPIO 15  to  GND    (internal pull-up, no resistor)
//    Reset button:      GPIO 16  to  GND    (internal pull-up, no resistor)
// =============================================================================

#include <WiFi.h>                        // Wi-Fi station mode
#include <WiFiClientSecure.h>            // TLS transport for the Telegram API
#include <UniversalTelegramBot.h>        // Telegram bot client
#include <Adafruit_NeoPixel.h>           // onboard RGB status LED
#include <time.h>                        // NTP time for timestamps
#include <esp_sntp.h>                    // to tell a real sync from a seeded clock

// Task handles, declared before Diag.h so it can read their stack headroom.
// Defined here rather than at the point of creation because the header needs
// them at include time.
TaskHandle_t hTaskIO  = nullptr;         // core 1: sensors, audio, SD, display
TaskHandle_t hTaskNet = nullptr;         // core 0: Telegram, mesh, escalation
#define DIAG_TASKS_DECLARED              // stop Diag.h re-declaring them

#include "SelfTest.h"                    // component health registry - FIRST,
                                         // every module below calls stSet()
#include "Diag.h"                        // serial mirror and Telegram diagnostics
                                         // - before Log.h, which feeds its counters

#include "Storage.h"                     // config.json
#include "Provision.h"                   // Wi-Fi setup portal, uses cfgDoc
#include "Users.h"                       // telegram.usr, sms.usr, pairing
#include "Admins.h"                      // who may change things - app and
                                         // Telegram share one list
#include "Notify.h"                      // alert wording and escalation
#include "Menu.h"                        // inline button interface
#include "Mesh.h"                        // ESP-NOW link to the remote units
#include "Voice.h"                       // spoken prompts on the wall panel
#include "Log.h"                         // append-only event log on SD
#include "Env.h"                         // DS3231 clock and BMP280 temperature
#include "Ambient.h"                     // 8-LED ambient bar, the visible zero-UI half
#include "Display.h"                     // 128x64 OLED on the wall panel
#include "Motion.h"                      // AM312 PIR at the wall panel
#include "Buzzer.h"                      // active buzzer, secondary to the voice
#include "Door.h"                        // front door reed switch
#include "Sms.h"                         // SIM800L SMS fallback
#include "AcAmp.h"                       // current trasformer to monitor appliance use
#include "Power.h"                       // mains presence via a 220 V relay
#include "Api.h"                         // JSON for the phone app - it reads
                                         // cfg, nodes, alarm and health
#include "Mqtt.h"                        // the way in from outside the house.
                                         // AFTER Api.h, and it has to be: when
                                         // a phone asks from away for the
                                         // settings or the component register,
                                         // Mqtt.h answers with the very strings
                                         // Api.h already built and redacted for
                                         // the local path, so there is one copy
                                         // of each and one place that decides
                                         // what an app may see. Api.h uses
                                         // nothing from here, so the dependency
                                         // runs one way only.
#include "Anomaly.h"                     // the Isolation Forest, hour by hour.
                                         // Last: it reads the node table, the
                                         // door count and the AC current.


// ---- EDIT THESE FOUR LINES --------------------------------------------------
// FALLBACK ONLY. The live credentials come from config.json (wifi.ssid /
// wifi.pass) and are set from a phone - hold the silence button at boot. These
// two constants are used only when nothing has been provisioned yet.
// ---- Telegram credentials ---------------------------------------------------
// These are DEFENCE CREDENTIALS, deliberately kept in the listing so the code
// volume is complete and self-contained. A bot token is a password: anyone
// holding it can read every alert and message every registered recipient.
//
// It is safe here only because it is disposable. REVOKE THIS TOKEN AFTER THE
// DEFENCE - message @BotFather, /mybots, select the bot, API Token, Revoke -
// and generate a new one for any real deployment.
//
// Note what is NOT here: the household's Wi-Fi password. That never appears in
// the source at all; it is entered from a phone and stored only on the unit.
#define BOT_TOKEN      "8940194040:AAFDCMtUOQUYCyEJzxjV9QXAgzO348eDopc"
#define OWNER_CHAT_ID  "8740460159"       // always an administrator
// -----------------------------------------------------------------------------

// ---- Pins in use ------------------------------------------------------------
#define PIN_EMERGENCY  15                // emergency push button to GND
#define PIN_RESET      16                // reset / silence button to GND
#define PIN_RGB        48                // onboard WS2812B status LED
#define PIN_WIFI_LED   21                // solid = online, blinking = trying, off = given up

// The rest of the map, kept here so the whole board stays visible in one place.
// Each pin is defined in the header that owns it; this is a reading aid only.
//
// CORRECTED - the previous version of this comment was wrong on four counts and
// had been wrong since before the parts were finalised. It listed the PIR on 21
// (it is 6, and 21 is the Wi-Fi LED), an RD-03D radar on 17/18 (that is the
// SIM800L, and the radar is a C1001 on the REMOTE board), an A7670 modem on 4/5
// (never fitted), and a sound sensor on 41 (that is the front-door reed). This
// comment is printed in the submitted code volume, so it had to be right.
//   6     AM312 PIR          8/9    I2C: OLED 0x3C, BME280 0x76, DS3231 0x68
//   7     ZMCT103C current   10-13  microSD SPI (CS 10, MOSI 11, SCK 12, MISO 13)
//   2     mains relay        14     WS2812B ambient bar (8 LED)
//   41    front-door reed    17/18  SIM800L (TX 17, RX 18)
//   39    buzzer, active low 38/40  DFPlayer (TX 38, RX 40)   42  DFPlayer BUSY

// ---- Telegram ---------------------------------------------------------------
WiFiClientSecure secured;                          // TLS socket
UniversalTelegramBot bot(BOT_TOKEN, secured);      // bot instance


// -----------------------------------------------------------------------------
//  WHO IS AN ADMINISTRATOR
//
//  The owner, whose chat id is compiled in and can never be locked out - the
//  account of last resort. And anybody on the administrator list in Admins.h,
//  which the app and Telegram share: the chat's paired @username is looked up
//  there, so appointing somebody in the app makes them an administrator here
//  too, with nothing to set up twice.
//
//  THIS REPLACED system.admin_id, a single second administrator appointed by
//  chat id. One was a single point of failure, a chat id is a long number
//  nobody can read off a phone, and the app had no way to use it at all.
//
//  Everyone else - the rest of the family - is a RECIPIENT. They receive every
//  alert they are entitled to and can acknowledge any of them, but they cannot
//  change thresholds, edit the recipient list, or read the household's data
//  log. Alerting is shared; control is not.
// -----------------------------------------------------------------------------
static bool isAdmin(const String &chatId) {
  if (chatId == OWNER_CHAT_ID) return true;        // the compiled-in owner
  if (!isKnownChat(chatId)) return false;          // not paired: no @username
  return adminIsListed(handleForChat(chatId));     // on the shared list?
}
// The last reason the Wi-Fi link was refused or dropped - see WiFi.onEvent()
// in setup(). Written by the core's event task, read by taskNet: one byte.
static volatile uint8_t wifiLastReason = 0;

// That reason in words a household can act on. The numbers are the 802.11
// reason codes plus Espressif's own (200 and up).
static const char *wifiReasonWords(uint8_t r) {
  switch (r) {
    case WIFI_REASON_NO_AP_FOUND:
      return "not found: off, far, or on 5 GHz";
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
      return "password refused";
    case WIFI_REASON_BEACON_TIMEOUT:
      return "signal lost";
    case WIFI_REASON_AUTH_EXPIRE:
    case WIFI_REASON_AUTH_LEAVE:
    case WIFI_REASON_DISASSOC_DUE_TO_INACTIVITY:
      return "dropped by the router/hotspot";
    case WIFI_REASON_ASSOC_TOOMANY:
      return "the hotspot is full";
    case WIFI_REASON_ASSOC_LEAVE:
      return "left on purpose";
    case WIFI_REASON_ASSOC_FAIL:
    case WIFI_REASON_CONNECTION_FAIL:
      return "could not join";
    default:
      return "other";
  }
}

// WHAT CAN THE PANEL ACTUALLY HEAR? "Not found" says only that the chosen
// network was missing. This lists what was there instead - which is what tells
// a hotspot on a channel the panel does not scan, or a name that changed, from
// a network that is simply off. taskNet ONLY, from the Wi-Fi retry ladder.
//
// The core's own reconnect loop has to be stopped first - a scan is refused
// while the station is busy connecting - and disconnect(false) does that
// without switching the radio off, which would take ESP-NOW down with it.
static void wifiDiagScan() {
  WiFi.disconnect(false);                          // stop the loop; radio stays on
  wifi_country_t c;
  bool widened = false;
  if (esp_wifi_get_country(&c) == ESP_OK) {
    diagLog("[WIFI] scan: country '%.2s', channels %u-%u", c.cc, (unsigned)c.schan,
            (unsigned)(c.schan + c.nchan - 1));
    // LOOK ACROSS 1-13, as the Philippines allows. The ESP32's default
    // ("01", world-safe) stops at 11, so a phone hotspot that picked 12 or 13
    // is invisible to the panel - and to the ceiling unit. This widens the
    // SCAN only: the country is put back straight after, so which channels
    // the panel may JOIN is unchanged.
    wifi_country_t wide = c;
    wide.schan = 1;
    wide.nchan = 13;
    wide.policy = WIFI_COUNTRY_POLICY_MANUAL;
    widened = (esp_wifi_set_country(&wide) == ESP_OK);
    diagLog("[WIFI] scan widened to channels 1-13: %s", widened ? "yes" : "refused");
  }
  int n = WiFi.scanNetworks(false, true, false, 200);   // wait, hidden too, 200 ms/ch
  if (widened) esp_wifi_set_country(&c);           // back to what it was
  if (n < 0) {
    diagLog("[WIFI] scan failed (%d)", n);
    return;
  }
  String want = provSsid();
  diagLog("[WIFI] scan: %d networks heard; looking for '%s'", n, want.c_str());
  for (int i = 0; i < n && i < 12; i++) {                // the strongest dozen
    diagLog("[WIFI]  %s'%s' ch %d, %d dBm, security %d",
            WiFi.SSID(i) == want ? "=> " : "", WiFi.SSID(i).c_str(),
            (int)WiFi.channel(i), (int)WiFi.RSSI(i), (int)WiFi.encryptionType(i));
  }
  WiFi.scanDelete();                               // free the list
}

unsigned long lastPoll = 0;                        // last getUpdates() call
const unsigned long POLL_MS = 1000;                // poll once per second

// ---- Inter-task queue -------------------------------------------------------
QueueHandle_t qOutbound;                 // control task (core 1) -> comms (core 0)

// Alarm latch handshake. Only taskNet may write activeAlarm; taskIO fills these
// and sets latchRequest LAST, so there is exactly one writer at any moment.
// Without this, a button press on core 1 rewrites activeAlarm.body while core 0
// is copying it out for an escalation repeat - the read runs past the NUL and
// the chip reboots. It only bites when an alarm is ALREADY active.
static char          latchTitle[32]  = {0};       // short label for the alarm
static char          latchBody[640]  = {0};       // the wording to latch
static volatile bool latchRequest    = false;     // taskIO asks, taskNet acts

// The same handshake in the other direction: the silence button on the panel
// CLOSES an alarm, and closing it is a write to activeAlarm just as much as
// raising it is. taskIO sets this; taskNet performs the clear.
static volatile bool silenceRequest  = false;     // taskIO asks, taskNet acts

// ---- Status LED -------------------------------------------------------------
Adafruit_NeoPixel statusLed(1, PIN_RGB, NEO_GRB + NEO_KHZ800);   // one pixel

static uint32_t shown = 0xFFFFFFFF;                // last colour actually on the pixel
static void setStatus(uint8_t r, uint8_t g, uint8_t b) {
  shown = ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;   // EVERY write updates it
  statusLed.setPixelColor(0, statusLed.Color(r, g, b));          // set colour
  statusLed.show();                                              // push it out
}

static volatile bool clearRemoteLeds = false;      // taskIO asks, taskNet sends: one owner for ESP-NOW
static volatile uint32_t wantStatus = 0x000800;    // colour taskIO should show; starts green
static void askStatus(uint8_t r, uint8_t g, uint8_t b) {        // safe to call from ANY task
  wantStatus = ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;    // record the request only
}


// =============================================================================
//  DELIVERY
// =============================================================================

static void broadcastTelegram(Level lvl, const String &text) {
  diagLog("[TG] send begins %lu ms after boot", millis());
  uint8_t sent = 0;                                       // count for the log

  // TEMPORARY INSTRUMENTATION - remove once the corruption is located.
  // A send that is not the first has aborted twice with a mangled heap header.
  // These probes bracket each step so the log names the operation that did it,
  // instead of a backtrace pointing at whichever free() noticed afterwards.
  diagHeapOk("entering broadcastTelegram");               // was it already bad?

  bot.sendMessage(OWNER_CHAT_ID, text, "Markdown");       // owner always gets it
  sent++;                                                 // count it
  diagHeapOk("after sendMessage to owner");               // the prime suspect

  for (uint8_t i = 0; i < tgCount; i++) {                 // walk recipients
    if (!tgUsers[i].paired) continue;                     // cannot reach them
    // The owner has already had it, above. An owner who is also on the
    // recipient list - the normal case - used to get every message twice,
    // alarms included, and the log counted them as two recipients.
    if (tgUsers[i].chatId == OWNER_CHAT_ID) continue;
    if ((int)lvl < tgUsers[i].minLevel) continue;         // below their floor
    bot.sendMessage(tgUsers[i].chatId, text, "Markdown"); // deliver
    sent++;                                               // tally
    diagHeapOk("after sendMessage to recipient");         // second send onward
    delay(200);                                           // let the socket close cleanly
  }
  diagLog("[TG] level %d sent to %d recipients", (int)lvl, sent);
}

// NOTE: a broadcastSMS() placeholder used to sit here. It dated from before the
// modem was chosen, it referred to an A7670 on GPIO 4/5, and nothing ever called
// it - the real path is smsFromAlert() -> smsBroadcast() in Sms.h, driving a
// SIM800L on 17/18 from its own task. Removed rather than left to be read at a
// defence as though it were live code.

// Pull the headline out of an alert body for the SMS version. One source of
// wording, two channels.
static void smsFromAlert(Level lvl, const String &text) {
  if ((int)lvl < cfgInt("alerts.sms_min_level", 2)) return;   // below the threshold

  // The acknowledgement is the one message where "Please call now" is wrong:
  // somebody is already responding, and the SMS must say who. Its second line
  // is "<who> is responding." - msgAcknowledged() in Notify.h.
  if (text.indexOf(ACK_HEADLINE) >= 0) {
    int from = text.indexOf("\n\n");                  // after the headline
    int to   = text.indexOf(" is responding", from);  // the name ends here
    String who = (from >= 0 && to > from) ? text.substring(from + 2, to) : "Somebody";
    who.trim();
    smsBroadcast((uint8_t)lvl, "Alarm acknowledged, " + who + " is responding",
                 ". No more reminders.");
    return;
  }

  String head = text;                                 // start from the body
  int nl = head.indexOf('\n');                        // first line only
  if (nl > 0) head = head.substring(0, nl);           // trim the rest
  head.replace("*", "");                              // strip the markdown
  head.trim();                                        // tidy
  // 60, raised from 40 when resends gained "RESEND 2 of 4: " in front of the
  // headline - one SMS now holds 160 characters, and a cut headline is worse
  // than a long one.
  if (head.length() > 60) head = head.substring(0, 60);   // keep SMS short
  smsBroadcast((uint8_t)lvl, head);                   // queue to the GSM task
}

static void broadcastAll(Level lvl, const String &text) {
  // SMS first. It needs no internet, it is queued to its own task, and it never
  // blocks - so the fallback path goes out even when Telegram cannot.
  smsFromAlert(lvl, text);                                // non-blocking

  if (WiFi.status() == WL_CONNECTED) {                    // the link is up
    broadcastTelegram(lvl, text);                         // send it now
    return;                                               // done
  }

  // OFFLINE. Do NOT call the Telegram client - a DNS lookup on an unreachable
  // host blocks for longer than the task watchdog allows, and the chip aborts.
  // Hold the message instead; taskNet delivers it when the link returns.
  OutMsg hold = {};                                       // zero every field
  hold.level = lvl;                                       // severity
  strncpy(hold.body, text.c_str(), sizeof(hold.body) - 1);   // the wording
  hold.body[sizeof(hold.body) - 1] = '\0';                // always terminate
  hold.smsDone = true;                                    // SMS already handled
  if (xQueueSend(qOutbound, &hold, 0) != pdTRUE) {        // queue full
    diagLog("[TG] outbound queue full, message dropped");
  } else {
    diagLog("[TG] offline - message held for delivery");
  }
}


// =============================================================================
//  INACTIVITY WATCH - the zero-UI ladder
//
//  Ask the room before alarming the family. No movement for warn_minutes plays
//  the check-in clip; if anyone stirs or presses a button inside the response
//  window, nothing is sent at all. Only silence escalates to Telegram.
//
//  This is what keeps a quiet afternoon from becoming a 3am phone call, and the
//  asked/answered counters below are the false-alarm data Objective 4 needs.
// =============================================================================

enum WatchState { W_IDLE, W_ASKED, W_ALERTED };    // where we are in the ladder

static WatchState watchState = W_IDLE;             // start calm
static uint32_t lastMotionAt = 0;                  // millis() of the last sign of life
static uint32_t askedAt = 0;                       // when the check-in clip played
static uint32_t watchAsked = 0;                    // how many times we have asked
static uint32_t watchAnswered = 0;                 // how many were answered locally
static bool     dwellPending = false;              // radar saw a long stillness (Rule F2)
static bool     urgentSent = false;                // the urgent tier fired this spell

// Set by taskIO when the panel PIR fires or the front door opens. taskNet picks
// it up in watchTick() and runs the ladder itself.
//
// WHY NOT JUST CALL watchNoteMotion() FROM taskIO:
// because that function reads and writes watchState and activeAlarm, and
// watchTick() on taskNet does the same. Two tasks stepping the same state
// machine can interleave - a PIR trigger landing inside the W_ASKED -> W_ALERTED
// transition produced a stand-down message AND an escalation for one event.
// Nothing crashed; the family simply got both messages, which is precisely the
// false alarm the ladder exists to prevent.
//
// So taskIO reports the FACT (somebody moved) and taskNet owns the DECISION.
// Same rule as the DFPlayer, the WS2812, the Telegram client and the SD card:
// one owner per piece of state.
static volatile bool motionFromIO = false;         // taskIO reports, taskNet acts

// Called from taskIO ONLY. Records the movement and hands the decision over.
static void watchNoteMotionFromIO() {
  lastMotionAt = millis();                         // the timestamp is a single word
  motionFromIO = true;                             // taskNet does the rest
}

// Any sign of life. taskNet ONLY - see watchNoteMotionFromIO() above.
static void watchNoteMotion() {
  lastMotionAt = millis();                         // reset the clock

  dwellPending = false;                          // any movement clears a dwell
  urgentSent = false;                            // and re-arms the urgent tier

  if (watchState == W_ASKED) {                     // we had asked, and got a reply
    watchAnswered++;                               // a false alarm prevented
    watchState = W_IDLE;                           // stand down quietly
    ambientSet(AMB_CALM);                          // question answered
    diagLog("[WATCH] check-in answered - no alert sent");
  } else if (watchState == W_ALERTED) {            // family had been told
    watchState = W_IDLE;                           // movement has resumed

    // An emergency from the inactivity ladder is premised on nobody moving.
    // Movement removes the premise, so close it - the family is being told
    // "no further action needed" and must not get another EMERGENCY a minute
    // later. ONLY that alarm: a button press or a fall is never cancelled by
    // motion, so match on the title the ladder itself raises.
    if (activeAlarm.active &&
        String(activeAlarm.title) == "Prolonged inactivity") {  // the ladder's own
      activeAlarm.acknowledged = true;             // stop escalating
      activeAlarm.active = false;                  // close it
    }
    ambientSet(AMB_CALM);                          // and the room should look calm again
    // QUEUE IT rather than sending inline.
    //
    // HISTORY, because it explains the shape of this whole file: this function
    // used to be called from BOTH tasks, and it called broadcastAll() directly.
    // broadcastAll() sends over TLS on whichever task calls it, while taskNet
    // polls Telegram through the SAME WiFiClientSecure - so taskIO ended up
    // inside taskNet's mbedTLS session and corrupted the heap. The crash landed
    // on the first movement AFTER an inactivity alert, because only then is
    // this branch reached.
    //
    // It is now taskNet-only (taskIO goes through watchNoteMotionFromIO), so a
    // direct send would be safe. The queue is kept anyway: it is one path for
    // every outbound message, it already handles the offline case, and one
    // uniform rule is easier to defend than an exception.
    //
    // The one-owner rule holds through indirect calls too: it is not enough that
    // taskIO contains no broadcastAll(), nothing it CALLS may contain one either.
    OutMsg m = {};                                 // zero every field
    m.level = L_INFO;                              // Telegram only, no SMS
    strncpy(m.body, "*MOVEMENT RESUMED*\n\nThe earlier inactivity has ended. "
                    "No further action needed.", sizeof(m.body) - 1);
    m.body[sizeof(m.body) - 1] = '\0';             // strncpy may not
    xQueueSend(qOutbound, &m, 0);                  // hand to core 0
    diagLog("[WATCH] movement resumed after alert");
  }
}

// Drive the ladder. Called once a second from taskNet.
static void watchTick() {
  // Pick up anything taskIO reported since the last tick. Done FIRST, and on
  // this task, so watchState and activeAlarm only ever have one writer.
  if (motionFromIO) {                                   // the panel saw movement
    motionFromIO = false;                               // take the report
    watchNoteMotion();                                  // now run the ladder here
  }

  if (!cfgBool("inactivity.enabled", true)) return;     // switched off in config

  // THE LADDER NEEDS A WITNESS, NOT SPECIFICALLY A CEILING NODE.
  //
  // This used to be `if (nodeCount == 0) return;`, which disabled Rule F3
  // entirely on a gateway that had never seen a remote. That contradicts both
  // the manual - §5.2 F3 defines the rule over "either motion sensor" - and
  // Motion.h's own claim that the panel is not blind when the ceiling node
  // drops off. A panel-only unit watched nobody and said nothing about it.
  //
  // What the guard is actually for is not alarming before anything can possibly
  // have reported: at boot, with the PIR still in its 60-second warm-up, there
  // is no sensor able to contradict a wrongly-running clock. So wait for a real
  // witness - a registered node, or a PIR that has finished warming up - and
  // then run regardless of which one it is.
  if (nodeCount == 0 && !motionWarm()) return;          // no witness yet
  if (activeAlarm.active) return;                       // an emergency outranks this
  if (lastMotionAt == 0) lastMotionAt = millis();       // first run

  uint32_t quietMs = millis() - lastMotionAt;           // how long it has been still
  uint32_t warnMs = (uint32_t)cfgInt("inactivity.warn_minutes", 120) * 60000UL;
  uint32_t windowMs = (uint32_t)cfgInt("zeroui.response_window_seconds", 60) * 1000UL;

  switch (watchState) {
    case W_IDLE:
      // Two ways in. The clock: no movement for warn_minutes. Or the radar:
      // a person present but motionless past the dwell threshold (Rule F2) -
      // the slow slide from a chair that never looks like a fall. Either way
      // the answer is the same: ask the room before telling anyone.
      if (quietMs < warnMs && !dwellPending) break;     // still within normal
      if (cfgBool("zeroui.enabled", true)) {            // ask the room first
        voiceSay(CLIP_CHECKIN);                         // "are you alright?"
        ambientSet(AMB_ASKING);                         // amber pulse while waiting
        diagLog(dwellPending ? "[WATCH] radar dwell - asking locally"
                             : "[WATCH] no movement - asking locally");
      }
      dwellPending = false;                             // consumed
      askedAt = millis();                               // start the response window
      watchAsked++;                                     // count the ask
      watchState = W_ASKED;                             // waiting for a reply
      break;

    case W_ASKED:
      if (millis() - askedAt < windowMs) break;         // still waiting
      {                                                 // nobody responded
        int mins = quietMs / 60000UL;                   // for the wording

        // Is anyone actually there? "Still and present" is a very different
        // situation from "the house is empty", and the family needs to know
        // which one this is before deciding whether to worry.
        // Three outcomes, not two. Claiming somebody is present on a stale
        // reading is worse than admitting the system cannot tell.
        bool anyonePresent = false;                     // someone in view
        bool anyFresh = false;                          // and recently confirmed
        for (uint8_t i = 0; i < MAX_NODES; i++) {       // check every node
          if (!nodes[i].used || !nodes[i].online) continue;         // skip dead slots
          if (millis() - nodes[i].presenceAt < 300000UL) anyFresh = true;   // under 5 min
          if (nodes[i].present) anyonePresent = true;   // sensor says occupied
        }

        String extra;                                   // the honest sentence
        if (!anyFresh) {                                // no recent report either way
          extra = "\n\n_The system cannot currently confirm whether anyone is "
                  "in the monitored area._";
        } else if (anyonePresent) {                     // present and still
          extra = "\n\n*Someone is present but has not moved.* This is the "
                  "situation worth checking soonest.";
        } else if (doorOpenedWithin(quietMs + 120000UL)) {   // door opened in this quiet spell
          // The strongest reassurance the system can offer: somebody opened the
          // front door and the room has been empty since. They went out.
          extra = "\n\n*The front door was opened, and nobody has been detected "
                  "since.* This most likely means the house is empty.";
        } else {                                        // empty, but no door event
          extra = "\n\n*Nobody is detected in the monitored area, and the front "
                  "door has not been opened.* Worth a check - the sensor may "
                  "simply not cover where they are.";
        }
        broadcastAll(L_WARNING, msgInactivity(mins) + extra);   // tell the family
        askStatus(8, 4, 0);                             // amber, not red
        diagLog("[WATCH] no response after %d min - alert sent", mins);
      }
      watchState = W_ALERTED;                           // do not repeat endlessly
      break;

    case W_ALERTED: {
      // The family were warned once. If the stillness runs on to urgent_minutes
      // with still no movement, this stops being "worth a phone call" and
      // becomes an emergency: it latches, repeats every escalate_seconds until
      // acknowledged, goes out by SMS, and lights the room red.
      uint32_t urgentMs = (uint32_t)cfgInt("inactivity.urgent_minutes", 240) * 60000UL;
      if (urgentSent || quietMs < urgentMs) break;      // not yet, or already done
      urgentSent = true;                                // once per quiet spell

      int mins = quietMs / 60000UL;                     // for the wording
      String body = "*PROLONGED INACTIVITY*\n\n";       // stronger headline
      body += "No movement from " + cfgStr("system.person_name", "the resident");
      body += " for " + String(mins) + " minutes, and no answer to the check-in.\n\n";
      body += "*Where:* " + cfgStr("system.site_name", "home") + "\n";
      body += "*When:* " + stampNow() + "\n\n";
      body += "*Please do this now:*\n";                // the same ladder as a fall
      body += "1. Call immediately\n";
      body += "2. If no answer, call a neighbour to check\n";
      body += "3. Go to the house if nobody can make contact\n\n";
      body += "Reply /ack once you are responding.";

      raiseAlert(L_EMERGENCY, "Prolonged inactivity", body);   // latch: repeats until /ack
      askStatus(25, 0, 0);                              // red
      ambientSet(AMB_ALARM);                            // red sweep in the room
      broadcastAll(L_EMERGENCY, body);                  // Telegram now, SMS via level
      diagLog("[WATCH] urgent after %d min - emergency raised", mins);
      break;
    }
  }
}


// =============================================================================
//  HEAT WATCH (Rule F4)
//
//  Three thresholds on the heat index - the feels-like temperature, not the
//  thermometer - set to PAGASA's advisory bands: 32 caution, 36 extreme
//  caution, 42 danger. An alert fires when the index CROSSES UP into a band,
//  once per crossing, and re-arms only after the room has cooled 2 degrees
//  below the caution line. That hysteresis is what stops a room hovering at
//  32.0 from messaging the family every minute.
// =============================================================================

static uint8_t heatLevel = 0;                      // 0 normal, 1 warn, 2 urgent, 3 emergency

static void heatTick() {
  static uint32_t last = 0;                        // once a minute is plenty
  if (millis() - last < 60000UL) return;           // the room does not change faster
  last = millis();                                 // reset the timer

  if (!cfgBool("heat.enabled", true)) return;      // switched off in config
  float hi = envHeatIndex();                       // NAN without humidity
  if (isnan(hi)) return;                           // nothing to judge

  float warn = cfgFloat("heat.warn_index", 32.0);          // PAGASA caution
  float urgent = cfgFloat("heat.urgent_index", 36.0);      // extreme caution
  float emerg = cfgFloat("heat.emergency_index", 42.0);    // danger

  uint8_t now = (hi >= emerg) ? 3 : (hi >= urgent) ? 2 : (hi >= warn) ? 1 : 0;

  if (now > heatLevel) {                           // crossed UP into a worse band
    heatLevel = now;                               // remember it
    String body = msgHeat(hi);                     // the standard wording
    if (now == 3) {                                // PAGASA danger: an emergency
      raiseAlert(L_EMERGENCY, "Dangerous heat", body);   // latch, repeat, SMS
      askStatus(25, 0, 0);                         // red
      ambientSet(AMB_ALARM);                       // and the room
      broadcastAll(L_EMERGENCY, body);
    } else if (now == 2) {                         // extreme caution: a warning
      broadcastAll(L_WARNING, body);               // Telegram + SMS
    } else {                                       // caution: a notice
      broadcastAll(L_INFO, body);                  // Telegram only
    }
    diagLog("[HEAT] index %.1f C - level %d alert sent", hi, now);
  } else if (heatLevel > 0 && hi < warn - 2.0f) {  // cooled well below caution
    heatLevel = 0;                                 // re-arm for next time
    diagLog("[HEAT] index %.1f C - back to normal", hi);
  }
}


// =============================================================================
//  HEARTBEAT
//
//  A quiet "I am still running" every heartbeat_minutes. It exists to close the
//  worst failure a monitoring product can have: dying silently while the family
//  assumes silence means safety. The owner always receives it; other recipients
//  only if their minimum level is 1. Nothing else about it is clever.
// =============================================================================

static void heartbeatTick() {
  static uint32_t last = 0;                        // millis() of the last ping
  uint32_t every = (uint32_t)cfgInt("alerts.heartbeat_minutes", 30) * 60000UL;
  if (every == 0) return;                          // 0 in config = disabled
  if (last == 0) last = millis();                  // first one a full period after boot
  if (millis() - last < every) return;             // not yet
  last = millis();                                 // reset

  String m = "*LifeSense is running*\n\n";         // plain and short
  m += "Up " + diagUptime() + ", ";                // how long since boot
  m += String(nodeCount) + " ceiling node" + (nodeCount == 1 ? "" : "s") + " reporting.\n";
  m += "*At:* " + stampNow();                      // so a stale one is obvious
  broadcastAll(L_INFO, m);                         // level 1: Telegram only
  diagLog("[HB] heartbeat sent");                  // visible in /serial
}


// =============================================================================
//  ACTIONS - shared by typed commands and by menu buttons, so the two can never
//  drift apart. Menu.h calls these through function pointers.
// =============================================================================

static void actionStatus(const String &chatId) {
  // The live component check goes FIRST. A fault should be the first thing on
  // screen, not something found after scrolling past four healthy paragraphs.
  String m = stReport();                                              // probe now
  m += "\n";                                                          // spacer
  m += "*System status*\n\n";                                         // header
  m += "Home: " + cfgStr("system.site_name", "Home") + "\n";          // where
  m += "Watching over: " + cfgStr("system.person_name", "resident") + "\n";
  m += "Time: " + stampNow() + "\n";                                  // clock
  if (WiFi.status() == WL_CONNECTED) {                                // online
    m += "Signal: " + String(WiFi.RSSI()) + " dBm\n";                 // strength
  } else {
    m += "*Wi-Fi: not available* - alerts are queued\n";              // degraded
  }
  m += "Running for: " + String(millis() / 60000) + " min\n\n";       // uptime

  m += "*What is being monitored*\n";                                 // section
  m += "Emergency button: connected\n";                               // wired
  // Fall detection used to be printed as "connected (C1001)" unconditionally,
  // with nothing behind it. That is a hardcoded reassurance inside the one
  // subsystem whose whole purpose is to refuse false reassurance - and with no
  // ceiling node powered it was simply untrue. Report what is actually there.
  {
    bool radarUp = false;                                             // proven alive
    for (uint8_t i = 0; i < MAX_NODES; i++) {                         // any node
      if (nodes[i].used && nodes[i].online) radarUp = true;           // heard from it
    }
    if (radarUp && stReg[ST_NODE1].state == ST_OK) {                  // reporting, healthy
      m += "Fall detection: active (C1001)\n";                        // genuinely working
    } else if (radarUp) {                                             // node up, radar not
      m += "*Fall detection: node reporting, radar FAULT*\n";         // a monitoring gap
    } else {                                                          // nothing at all
      m += "*Fall detection: no ceiling node reporting*\n";           // say so plainly
    }
  }
  m += "Inactivity watch: after " + String(cfgInt("inactivity.warn_minutes", 120)) +
       " min, " + String(cfgInt("zeroui.response_window_seconds", 60)) +
       " s to respond\n";                                             // the demo values
  m += "Voice prompts: " + String(voiceReady ? "ready" : "not available") + "\n";
  m += "Room temperature: " + String(envTempC(), 1) + " C";           // live reading
  m += bmeReady ? " (BME280)\n" : " (RTC sensor, rough)\n";           // which source
  if (!isnan(envHumidity())) {                                        // BME280 fitted
    m += "Humidity: " + String(envHumidity(), 0) + "%\n";             // relative
    m += "Feels like: " + String(envHeatIndex(), 1) + " C\n";         // heat index
  }
  m += "Clock: " + String(rtcReady ? "DS3231 + NTP\n" : "NTP only\n");// time source
  m += "Alerts: Telegram active";                                     // primary path
  if (smsReady) {                                                     // GSM fitted
    m += ", SMS ";                                                    // and working
    m += smsRegistered ? "registered" : "*not registered*";           // network state
    m += " (signal " + String(smsSignal) + "/31)";                    // strength
    if (smsSent || smsFailed || smsInCount) {
      m += "\nSMS sent: " + String(smsSent);                          // delivered
      if (smsFailed) m += ", failed: " + String(smsFailed);           // and failures
      if (smsInCount) m += ", texts received: " + String(smsInCount); // INFO, ACK...
    }
    m += "\n\n";                                                      // spacer
  } else {
    m += ", *SMS not available*\n\n";                                 // honest
  }

  m += "*Right now*\n";                                               // the live picture
  for (uint8_t i = 0; i < MAX_NODES; i++) {                           // each unit
    if (!nodes[i].used) continue;                                     // empty slot
    m += String(nodes[i].location) + ": ";                            // where it watches
    if (!nodes[i].online) {                                           // no contact
      m += "*no contact*\n";                                          // cannot say
    } else if (nodes[i].present) {                                    // someone there
      uint32_t ago = (millis() - nodes[i].lastActivity) / 1000;       // since moving
      m += "someone present, last movement " + String(ago) + "s ago\n";
    } else {                                                          // empty room
      m += "nobody detected\n";                                       // as reported
    }
  }
  m += "\n";                                                          // spacer

  m += "Mains power: ";                                               // from the relay
  if (powerPresent()) {                                               // voltage at the wall
    m += "present\n";                                                 // normal
  } else {
    m += "*OUT for " + String(powerMinutes()) + " min - on battery*\n";
  }
  if (mainsOutages) m += "Outages this session: " + String(mainsOutages) + "\n";

  m += "Appliance circuit: ";                                         // from the CT
  m += acApplianceInUse() ? "in use, " : "idle, ";                    // behaviour signal
  m += String(acCurrent(), 2) + " A\n\n";                             // how much

  m += "*Data log*\n";                                                // Objective 2 evidence
  m += logReady ? "SD card active\n" : "*SD card not available*\n";   // honest either way
  m += "Rows this session: " + String(logRows);                       // how much collected
  if (logDropped) m += ", dropped " + String(logDropped);             // only if it happened
  m += "\n\n";                                                        // spacer

  m += "*Check-ins*\n";                                               // Objective 4 data
  m += "Asked: " + String(watchAsked) +
       ", answered locally: " + String(watchAnswered) + "\n";         // false alarms avoided
  m += "Escalated to family: " + String(watchAsked - watchAnswered) + "\n\n";

  if (activeAlarm.active) {                                           // live
    m += "*ALERT IN PROGRESS*\n";                                     // urgent
    m += String(activeAlarm.title) + "\n";                            // which
    m += "Sent " + String(activeAlarm.repeats) + " times.\n";         // count
    m += "Tap Acknowledge if you are responding.";                    // action
  } else {
    m += "No alerts. Everything normal.";                             // all clear
  }
  bot.sendMessage(chatId, m, "Markdown");                             // reply
}

// =============================================================================
//  mqttNoteChanges - has anything happened that somebody abroad should see now?
//
//  ONE PLACE RATHER THAN TWENTY. The alternative was to set a flag at every
//  site that changes something interesting: where an alarm is raised, where it
//  is acknowledged, in the door handler, in the mains handler, in the watch
//  ladder. Five or six edits into code that is stable, and a permanent
//  invitation to add a seventh kind of event later and forget the flag.
//
//  This watches the handful of fields instead. It runs on taskIO beside the
//  snapshot it is derived from, costs six comparisons a second, and cannot be
//  forgotten by whoever adds the next kind of alert - because they will be
//  changing one of these values, or it was not an alert.
//
//  DELIBERATELY NOT WATCHED: temperature, humidity, the appliance current,
//  packet counts. They change constantly and by tiny amounts, and treating
//  them as news would mean a TLS handshake every second to report that a room
//  is a tenth of a degree warmer.
// =============================================================================
static void mqttNoteChanges() {
  if (!mqttEnabled()) return;                             // nothing to tell

  static bool     lastAlarm   = false;                    // was an alert live
  static uint8_t  lastWatch   = 0;                        // the ladder's rung
  static bool     lastPresent = false;                    // somebody in view
  static bool     lastDoor    = false;                    // front door open
  static bool     lastMains   = true;                     // voltage at the wall
  static uint8_t  lastOnline  = 0;                        // modules reporting
  static bool     primed      = false;                    // first pass seeds it

  bool present = false;                                   // recompute cheaply
  uint8_t online = 0;                                     // modules heard from
  for (uint8_t i = 0; i < MAX_NODES; i++) {
    if (!nodes[i].used || !nodes[i].online) continue;
    online++;
    if (nodes[i].present) present = true;
  }
  uint8_t watch = (uint8_t)watchState;                    // idle/asked/alerted
  bool mains = powerPresent();

  if (!primed) {                                          // seed, do not fire
    primed = true;
  } else if (activeAlarm.active != lastAlarm ||
             watch    != lastWatch   ||
             present  != lastPresent ||
             doorOpen != lastDoor    ||
             mains    != lastMains   ||
             online   != lastOnline) {
    mqttDirty = true;                                     // taskNet will send it
  }

  lastAlarm   = activeAlarm.active;
  lastWatch   = watch;
  lastPresent = present;
  lastDoor    = doorOpen;
  lastMains   = mains;
  lastOnline  = online;
}



// =============================================================================
//  apiFillHealth - the component register, one entry per component.
//
//  This is the honest half of the system, rendered as data. "18 of 19 healthy"
//  is a number; this is WHICH one is not, what it is, where it is wired, and
//  what it last said. A caregiver does not need it. The person holding the
//  board at half past eleven the night before a defence very much does.
//
//  Built by taskIO, like the status snapshot, and safe for the same reason:
//  stReg[] is what taskIO already reads on every pass to decide what to draw.
// =============================================================================
static void apiFillHealth(JsonDocument &doc) {
  doc["ok"] = true;                                       // the request succeeded
  doc["healthy"] = stCountOk();                           // the numerator
  doc["fitted"]  = stCountFitted();                       // the denominator

  JsonArray list = doc["components"].to<JsonArray>();     // one entry each
  for (uint8_t i = 0; i < ST_COUNT; i++) {                // the whole register
    JsonObject c = list.add<JsonObject>();                // a row for the app
    c["name"]  = stReg[i].name;                           // shown to the caregiver
    c["where"] = stReg[i].where;                          // pin or bus, for us
    // The word AND the number. The word is what a person reads; the number is
    // what the app colours from, and it will not drift if the wording changes.
    c["state"] = stWord(stReg[i].state);                  // OK / quiet / FAULT
    c["code"]  = (uint8_t)stReg[i].state;                 // StState, for colour
    if (stReg[i].detail[0]) c["detail"] = stReg[i].detail;   // a live value
  }
}


// =============================================================================
//  apiFillStatus - the same picture actionStatus() paints, as data instead of
//  prose. Declared in Api.h, defined here because this is where the watch state
//  lives, and placed immediately below actionStatus() so that adding a fact to
//  one is an obvious prompt to add it to the other.
//
//  WHY THIS SENDS NUMBERS AND NOT SENTENCES
//  "12 seconds ago" is a decision about wording, and wording belongs to
//  whatever is doing the showing. The panel sends 12. The phone decides whether
//  that reads as "12 seconds ago" or "just now", and a change of mind there
//  never needs the firmware reflashed - which matters, because the boards go
//  back to the university and the app does not.
//
//  WHY IT TOUCHES NO HARDWARE
//  Every value below is a variable another task has already put there: the
//  environment figures come from taskIO's sweep, the SD figures from the cached
//  stSdCardType/stSdFreeMB pair, the node table from taskNet's own queue drain.
//  Nothing here reads a bus. That restriction is not caution, it is the fix for
//  the crash that restarted the panel mid-/status - a second task calling into
//  FatFs while taskIO was writing a log row.
// =============================================================================
static void apiFillStatus(JsonDocument &doc) {
  doc["ok"]    = true;                                    // the request succeeded
  doc["proto"] = 1;                                       // API shape version

  // ---- who and where -------------------------------------------------------
  doc["site"]     = cfgStr("system.site_name", "Home");   // the household
  doc["person"]   = cfgStr("system.person_name", "resident");
  // For the "Call now" button on an alert. Empty is the normal case and
  // the app says so rather than offering a button that dials nothing.
  doc["person_phone"] = cfgStr("system.person_phone", "");
  doc["time"]     = stampNow();                           // the panel's own clock
  // Today, as the PANEL counts it - "2026-09-24", or "noclock" before the
  // clock is set. A user may read today's readings and no other day, and a
  // phone in another time zone cannot work out which day that is for itself:
  // late evening in Dubai is already tomorrow in the Philippines.
  {
    String lp = logPathNow();                             // /log/2026-09-24.csv
    int slash = lp.lastIndexOf('/');
    doc["date"] = lp.substring(slash + 1, lp.length() - 4);
  }
  doc["uptime_s"] = millis() / 1000;                      // since the last boot

  // ---- the panel itself ----------------------------------------------------
  JsonObject wifi = doc["wifi"].to<JsonObject>();
  bool wifiUp = (WiFi.status() == WL_CONNECTED);          // asked once, used twice
  wifi["up"]   = wifiUp;                                  // joined the router
  wifi["rssi"] = wifiUp ? WiFi.RSSI() : 0;                // meaningless when down
  wifi["ip"]   = wifiUp ? WiFi.localIP().toString() : String("");
  doc["heap_free"] = ESP.getFreeHeap();                   // the tight resource
  doc["psram_free"] = psramFound() ? ESP.getFreePsram() : 0;   // 0 = not fitted

  // The anomaly model, for the app's Insights screen and its switches: built
  // by taskNet (Anomaly.h) every two seconds and handed over as text.
  doc["model"] = serialized(anModelJson());

  // The panel's own network, so the app can tell the household what to join
  // when the router is the thing that has failed. Reported whether or not it
  // is running: "enabled: false" is an answer, an absent object is a mystery.
  JsonObject ap = doc["ap"].to<JsonObject>();
  bool apOn = cfgBool("api.ap_enabled", true);            // configured state
  ap["enabled"] = apOn;                                   // is it meant to be up
  if (apOn) {                                             // then describe it
    ap["name"]    = cfgStr("api.ap_name", "LifeSense-Panel");
    ap["ip"]      = WiFi.softAPIP().toString();           // normally 192.168.4.1
    ap["clients"] = WiFi.softAPgetStationNum();           // joined the panel's own Wi-Fi
    // The ceiling matters as much as the count. "3 phones" tells a household
    // nothing; "3 of 8" tells them whether the next person can join.
    ap["max_clients"] = apMaxClients;                     // what the AP accepted
    ap["channel"] = meshChannel;                          // shared with the mesh
  }

  // What the panel will and will not answer, so the app can say it plainly
  // rather than the household having to infer it. A panel with no key set is
  // unreachable from outside the house BY DESIGN, and that is worth showing
  // before somebody spends an evening blaming their router.
  // Phones that have actually ASKED FOR SOMETHING in the last ninety seconds.
  // The access point's station count answers a different question - how many
  // joined the panel's own Wi-Fi - and it is zero for a phone that reached us
  // across the household network, which is why the settings screen told
  // somebody plainly connected that there were "0 of 8 phones".
  doc["clients"] = apiClientCount();

  // The remote path, so its health is visible in the app rather than only in
  // a log nobody is watching.
  JsonObject mq = doc["mqtt"].to<JsonObject>();
  mq["enabled"] = mqttEnabled();
  if (mqttEnabled()) {
    mq["ok"]        = mqttLastOk;                         // did the last one land
    mq["published"] = mqttPublished;                      // how many have
    mq["failed"]    = mqttFailed;                         // and how many have not
    mq["refused"]   = mqttRefused;                        // sent, then dropped
    mq["cmds_done"] = mqttCmdsDone;                       // commands carried out
    mq["cmds_bad"]  = mqttCmdsRefused;                    // wrong password, or unknown
    mq["log_chunks"] = mqttLogChunks;                     // diary sent from away
    mq["log_bytes"]  = mqttLogBytes;                      // and how much of it
    // Seconds until the panel will try the broker again after a run of
    // failures. Zero is the normal case. Reported because a silent away path
    // with no explanation is exactly the kind of quiet failure this system is
    // built not to have.
    mq["resting_s"] = (mqttRestUntil && (int32_t)(millis() - mqttRestUntil) < 0)
                          ? (mqttRestUntil - millis()) / 1000 : 0;
    mq["last_ms"]   = mqttLastMs;                         // the cycle time
    mq["heap_cost"] = mqttLastHeapCost;                   // what TLS costs here
    mq["state"]     = mqttLastState;                      // PubSubClient's verdict
    mq["every_s"]   = cfgInt("api.mqtt_seconds", 30);     // the heartbeat
  }

  JsonObject sec = doc["security"].to<JsonObject>();
  sec["key_set"] = (cfgStr("api.key", "").length() > 0);
  // Reported as a flat false, and it is not a setting anybody can change. The
  // panel answers its own network and nothing else, by decision - family abroad
  // are reached by Telegram. Sending the field at all is so the app can SAY so
  // rather than leave somebody hunting for a switch that does not exist.
  sec["remote_allowed"] = false;
  sec["refused"] = apiRefused;                            // failed authorisations

  // ---- the person ----------------------------------------------------------
  // Presence and movement come from the node table, which now carries them in
  // every packet rather than only on a change - the fix for the display saying
  // "nobody here" with somebody standing under the sensor.
  JsonObject who = doc["person_state"].to<JsonObject>();
  bool present = false;                                   // until a node says so
  bool moving  = false;                                   // ditto
  for (uint8_t i = 0; i < MAX_NODES; i++) {               // every known unit
    if (!nodes[i].used || !nodes[i].online) continue;     // silent units say nothing
    if (nodes[i].present) present = true;                 // someone in view
    if (nodes[i].motionLevel > 0) moving = true;          // and stirring
  }
  who["present"] = present;                               // somebody is there
  who["moving"]  = moving;                                // and has just moved
  // lastMotionAt is zero until the first sign of life; reporting the seconds
  // since boot in that case would claim a stillness nobody has observed.
  who["last_movement_s"] = lastMotionAt ? (int32_t)((millis() - lastMotionAt) / 1000) : -1;
  who["check_in_min"]    = cfgInt("inactivity.warn_minutes", 120);
  who["response_s"]      = cfgInt("zeroui.response_window_seconds", 60);
  // Where the inactivity ladder has got to. The app colours the hero card from
  // this, so it must be the state machine's own word and not a re-derivation.
  who["watch"] = (watchState == W_IDLE)  ? "idle"
               : (watchState == W_ASKED) ? "asked"
                                         : "alerted";

  // ---- the room ------------------------------------------------------------
  JsonObject env = doc["env"].to<JsonObject>();
  env["temp_c"] = envTempC();                             // live reading, corrected
  env["temp_raw_c"] = envRawTempC();                      // what the sensor reads
  env["offset_c"] = envOffsetC();                         // the correction between them
  env["bme"]    = bmeReady;                               // or the RTC's rough one
  // A BME280 that is absent gives NaN, which serialises as null and would
  // reach the app as a number it cannot use. Send it only when it is real.
  if (!isnan(envHumidity())) {                            // sensor fitted
    env["humidity"]     = envHumidity();                  // relative, percent
    env["heat_index_c"] = envHeatIndex();                 // what it feels like
  }

  // ---- mains, appliance, door ---------------------------------------------
  JsonObject mains = doc["mains"].to<JsonObject>();
  mains["present"] = powerPresent();                      // voltage at the wall
  mains["out_min"] = powerPresent() ? 0 : powerMinutes(); // how long it has been off
  mains["outages"] = mainsOutages;                        // this session

  JsonObject app = doc["appliance"].to<JsonObject>();
  app["amps"]    = acCurrent();                           // calibrated amperes
  app["in_use"]  = acApplianceInUse();                    // the behaviour signal
  // The floor travels with the reading so the app never hardcodes its own
  // copy. Change ac.min_amps on the panel and the phone follows.
  app["floor_a"] = cfgFloat("ac.min_amps", 0.5);

  // THE SAME 24 HOURS TELEGRAM'S "Appliance use" SHOWS - acMinutesInHour(),
  // the very function acChart() prints - so the app and Telegram can never
  // show two different days. Minutes in use in each hour of the clock, from a
  // reading every AC_PERIOD. A rolling day: hours after now_hour are yesterday's,
  // and the counts start again from zero when the panel restarts.
  JsonArray hourMin = app["hour_min"].to<JsonArray>();
  for (int h = 0; h < 24; h++) hourMin.add(acMinutesInHour(h));
  {
    time_t now = time(nullptr);
    int nowHour = -1;                                     // -1: clock not set yet
    if (now > 1700000000) { struct tm t; localtime_r(&now, &t); nowHour = t.tm_hour; }
    app["now_hour"] = nowHour;
  }
  uint16_t since = acMinutesSinceUse();                   // 0xFFFF: not since start-up
  app["since_min"] = (since == 0xFFFF) ? -1 : (int)since;

  doc["door"]["open"] = doorOpen;                         // reed switch, debounced

  // ---- the alert -----------------------------------------------------------
  JsonObject al = doc["alarm"].to<JsonObject>();
  al["active"] = activeAlarm.active;                      // is one live
  if (activeAlarm.active) {                               // only then is the rest real
    al["title"]        = activeAlarm.title;               // the headline
    al["detail"]       = activeAlarm.body;                // the explanation
    // The SEVERITY, not the cause. The app used to print "POSSIBLE FALL"
    // across the top of every alert, including one raised by a pressed help
    // button - which is a sensor inference stated over a certainty. The panel
    // does not carry a cause code, and inventing one by matching words in the
    // title would be a guess. The level it does carry is exact, and the title
    // underneath already says what happened.
    al["level"]        = (uint8_t)activeAlarm.level;      // 1 notice 2 warning 3 emergency
    al["repeats"]      = activeAlarm.repeats;             // times sent
    // Which alarm this is - so the app can tell a NEW alarm, or a resend of
    // this one, from the same alarm seen again, and bring its page forward.
    al["id"]           = alarmSeq;
    // Whether it will be resent at all - so the app's alarm screen says what
    // the panel is actually doing, not what it would do with resends on.
    al["resend_on"]    = cfgBool("alerts.resend", false);
    al["resend_of"]    = cfgInt("alerts.max_repeats", 4);
    al["age_s"]        = (millis() - activeAlarm.createdAt) / 1000;
    al["acknowledged"] = activeAlarm.acknowledged;        // has anyone responded
  }

  // ---- what is provably working -------------------------------------------
  JsonObject health = doc["health"].to<JsonObject>();
  health["ok"]     = stCountOk();                         // the numerator
  health["fitted"] = stCountFitted();                     // the denominator
  // Reported separately because "18 of 19" hides which one is missing, and the
  // missing one is the thesis's only unbuilt objective. The app says so out loud.
  health["model_fitted"] = (stReg[ST_MODEL].state == ST_OK);

  JsonObject lg = doc["log"].to<JsonObject>();
  lg["ready"]   = logReady;                               // card mounted
  lg["rows"]    = logRows;                                // collected this session
  lg["dropped"] = logDropped;                             // and lost, if any

  JsonObject ci = doc["checkins"].to<JsonObject>();
  ci["asked"]    = watchAsked;                            // times the panel spoke
  ci["answered"] = watchAnswered;                         // false alarms prevented

  // ---- the remote units ----------------------------------------------------
  JsonArray mods = doc["modules"].to<JsonArray>();
  for (uint8_t i = 0; i < MAX_NODES; i++) {               // the whole table
    if (!nodes[i].used) continue;                         // empty slot
    JsonObject m = mods.add<JsonObject>();                // one entry per unit
    m["id"]          = nodes[i].id;                       // 1, 2, 3...
    m["name"]        = nodes[i].location;                 // named from Telegram
    m["online"]      = nodes[i].online;                   // heard from recently
    m["last_seen_s"] = (millis() - nodes[i].lastSeen) / 1000;
    m["present"]     = nodes[i].present;                  // its own view of the room
    m["motion"]      = nodes[i].motionLevel;              // 0-100
    m["lost"]        = nodes[i].lostPackets;              // gaps in the sequence
    m["received"]    = nodes[i].received;                 // packets accepted
    // Whether this unit has a radar is not in the protocol, so it is not
    // guessed: presenceAt is only ever stamped by a packet that carried real
    // presence state, so a non-zero value IS the evidence. A future help
    // button, which has no radar, will correctly report false.
    m["radar"]    = (nodes[i].presenceAt != 0);
    m["radar_ok"] = (stReg[ST_NODE1].state == ST_OK);     // the health registry's verdict
    m["uptime_s"] = 0;                                    // reserved; the node does
                                                          // not report its own yet
  }
}

// -----------------------------------------------------------------------------
//  STAND DOWN - what acknowledging an alarm DOES, wherever it was done from.
//  taskNet ONLY: it is the one writer of activeAlarm.
//
//  Telegram's /ack, its Acknowledge button, and the app - near the panel or
//  remotely - all end here, so they cannot drift apart. They had drifted: the
//  app's two paths closed the alarm and did nothing else. The family was never
//  told that somebody was responding, and the room stayed red with the fall
//  tone beeping. Worse, with the alarm closed, neither /ack nor the silence
//  button would act any more - both only act on a live alarm - so nothing
//  could stop the tone short of a restart. Manual section 5, step 4, is what
//  this does.
// -----------------------------------------------------------------------------
static void standDown(const String &who) {
  activeAlarm.acknowledged = true;                               // stop escalating
  activeAlarm.active = false;                                    // close it
  broadcastAll(L_EMERGENCY, msgAcknowledged(who));               // tell everyone
  askStatus(0, 8, 0);                                            // back to green
  voiceSay(CLIP_CALM);                                           // "someone is responding"
  ambientSet(AMB_CALM);                                          // back to the slow breath
  buzzerSay(BUZZ_NONE);                                          // stop the alert tone
  clearRemoteLeds = true;                                        // and clear every remote's latch
}

static void actionAck(const String &chatId) {
  if (!activeAlarm.active) {                                     // nothing live
    bot.sendMessage(chatId, "There is no alert to acknowledge.", "");
    return;                                                      // done
  }
  bool owner = isAdmin(chatId);                                  // who responded
  standDown(owner ? "The administrator" : handleForChat(chatId));
}

// =============================================================================
//  TEXTS TO THE PANEL - the SMS half of two-way.
//
//  Three one-word commands, for a relative with a basic phone or no internet:
//    INFO  is the panel working, and how is she?
//    ACK   I am responding - the same stand-down as /ack
//    HELP  the list (and the answer to anything else)
//
//  WHO IS ANSWERED. Only numbers on the SMS list. Anybody else gets silence:
//  every reply costs prepaid load, and a reply to a stranger would tell them
//  that a named elderly person lives there and whether she is alone. The
//  owner is told on Telegram instead, so a relative whose number was typed
//  wrong is found out rather than left wondering.
//
//  WHAT IT COSTS. One text per reply, 160 characters at most, and at most
//  SMS_REPLIES_PER_HOUR of them - so a phone stuck in a loop, or a joke, can
//  empty the load by an hour's worth and no more. An ACK is always carried
//  out, even when its reply is not sent; the reply is the least of it.
//
//  taskNet ONLY: it reads the recipient list, the node table and the alarm,
//  and may call standDown().
// =============================================================================
#define SMS_REPLIES_PER_HOUR 10

// "3 min" / "2 h 5 min" - short, because every character is paid for.
static String smsAgo(uint32_t s) {
  uint32_t m = s / 60;
  if (m < 120) return String(m) + " min";
  return String(m / 60) + " h " + String(m % 60) + " min";
}

// The answer to INFO. Two shapes, because 160 characters will not hold both:
// with an alarm live, the alarm and how to answer it come first, and the room
// is left out.
static String smsInfoText() {
  // "Internet OK" means Telegram answered within the last two minutes - not
  // merely that the router is up. A router whose line is dead (the red LOS
  // light) still gives us Wi-Fi, and that is the case this matters most for.
  bool net = (WiFi.status() == WL_CONNECTED) && stReg[ST_TELEGRAM].lastOk &&
             (millis() - stReg[ST_TELEGRAM].lastOk < 120000UL);
  String tail = powerPresent() ? String(" Power ON.")
                               : " Power OFF " + smsAgo(powerMinutes() * 60UL) + ".";
  tail += net ? " Internet OK." : " Internet DOWN.";

  if (activeAlarm.active) {                               // the one thing that matters
    String what = String(activeAlarm.title);              // "Fall detected"
    if (what.length() > 30) what = what.substring(0, 30); // the ask must fit too
    return "LifeSense ALARM: " + what + ", " +
           smsAgo((millis() - activeAlarm.createdAt) / 1000) +
           " ago, not acknowledged. Text ACK if you are responding." + tail;
  }

  String who = cfgStr("system.person_name", "Resident");
  if (who.length() > 24) who = who.substring(0, 24);      // keep room for the rest
  bool present = false, anyNode = false;                  // as apiFillStatus() does
  for (uint8_t i = 0; i < MAX_NODES; i++) {
    if (!nodes[i].used || !nodes[i].online) continue;     // silent units say nothing
    anyNode = true;
    if (nodes[i].present) present = true;
  }
  // Most important first. If a long name ever pushes this past 160 characters
  // the end is cut off, and the end is the room - never "no alarm".
  String m = "LifeSense active " + stampNow() + ". No alarm." + tail + " " + who + ": ";
  if (!anyNode)     m += "ceiling unit silent";           // cannot say either way
  else if (present) m += "present";
  else              m += "not detected";
  if (lastMotionAt) m += ", moved " + smsAgo((millis() - lastMotionAt) / 1000) + " ago";
  m += ". Room " + String(envTempC(), 0) + "C";
  if (!isnan(envHeatIndex())) m += ", feels " + String(envHeatIndex(), 0) + "C";
  m += ".";
  return m;
}

static void smsHandleInbox() {
  if (!qSmsIn) return;                                    // SMS not started
  static uint32_t windowAt = 0, repliesInWindow = 0;      // the hourly budget
  static uint32_t lastStrangerNote = 0;                   // owner told at most every 10 min

  SmsIn in;
  while (xQueueReceive(qSmsIn, &in, 0) == pdTRUE) {
    String from = normaliseMobile(in.from);               // +639...
    String word = String(in.text);
    word.trim();
    int sp = word.indexOf(' ');                           // first word only
    if (sp > 0) word = word.substring(0, sp);
    word.toUpperCase();                                   // "info", "Info", "INFO"

    int who = -1;                                         // on the SMS list?
    for (uint8_t i = 0; i < smsCount; i++) {
      if (normaliseMobile(smsUsers[i].handle) == from) { who = i; break; }
    }
    if (who < 0) {                                        // a stranger: no reply
      diagLog("[SMS] text from %s ignored - not on the SMS list", from.c_str());
      if (WiFi.status() == WL_CONNECTED &&
          (lastStrangerNote == 0 || millis() - lastStrangerNote > 600000UL)) {
        lastStrangerNote = millis();
        bot.sendMessage(OWNER_CHAT_ID, "A text from " + from + " was not answered - "
                        "that number is not on the SMS list. It said: " +
                        String(in.text), "");
      }
      continue;
    }
    diagLog("[SMS] %s from %s", word.c_str(), from.c_str());

    String reply;
    if (word == "ACK") {
      if (activeAlarm.active) {
        // The whole stand-down. Everybody on both lists is told, this sender
        // included, so no separate reply is needed or paid for.
        standDown(smsUsers[who].handle);
        continue;
      }
      reply = "LifeSense: there is no alarm to acknowledge. Text INFO for the status now.";
    } else if (word == "INFO") {
      reply = smsInfoText();
    } else {                                              // HELP, or anything else
      reply = "LifeSense SMS commands: INFO - status now. ACK - you are responding "
              "to the alarm. HELP - this list. Alarms are texted to you by themselves.";
    }

    if (windowAt == 0 || millis() - windowAt > 3600000UL) {   // a new hour
      windowAt = millis();
      repliesInWindow = 0;
    }
    if (repliesInWindow >= SMS_REPLIES_PER_HOUR) {
      diagLog("[SMS] reply to %s not sent - %d this hour already",
              from.c_str(), SMS_REPLIES_PER_HOUR);
      continue;
    }
    repliesInWindow++;
    smsSend(from, reply.substring(0, SMS_MAX_LEN - 1));   // one text, never two
  }
}

static void actionTest(const String &chatId) {
  bot.sendMessage(chatId,
    "Test message. If you can read this, alerts will reach you.", "");
}


// =============================================================================
//  TEXT COMMANDS
//
//  The menu is the front door, but typed commands still work - useful during
//  development, and a fallback if a button ever misbehaves.
// =============================================================================

// Remote units screen: the node table, plus a naming button for each unit.
static void showNodes(const String &chatId) {
  String text = meshShow();                                 // reuse the existing table
  text += "\n\nTap a unit to give it a location name.";     // what to do next

  String rows;                                              // build the keyboard
  for (uint8_t i = 0; i < MAX_NODES; i++) {                 // one button per node
    if (!nodes[i].used) continue;                           // empty slot
    rows += row(btn("Name node " + String(nodes[i].id),
                    "n:r" + String(nodes[i].id))) + ",";    // trailing comma joins rows
  }
  rows += row(btn("Back", "m:main"));                       // always a way out

  bot.sendMessageWithInlineKeyboard(chatId, text, "Markdown", keyboard(rows));
}

// Data log screen: how much has been collected, and the most recent rows.
static void showLog(const String &chatId) {
  String text = "*Data log*\n\n";                            // header
  text += "File: " + String(logSize() / 1024) + " KB on the card\n";
  text += "Rows this session: " + String(logRows) + "\n";     // since last boot
  if (logDropped) text += "Dropped: " + String(logDropped) + "\n";
  text += "\n_Most recent rows:_\n";                          // what follows

  String tail = logTail(1200);                                // bounded read
  text += "```\n" + tail + "\n```";                           // monospace block

  String rows = row(btn("Refresh", "lg:view"), btn("Back", "m:main"));
  bot.sendMessageWithInlineKeyboard(chatId, text, "Markdown", keyboard(rows));
}

static void handleCommand(const String &chatId, const String &fromName,
                          const String &text) {

  bool owner = isAdmin(chatId);                           // owner or appointed admin
  bool known = owner || isKnownChat(chatId);              // paired recipient?

  // ---- Answer to a question the menu asked earlier ------------------------
  // Checked first, so a pending answer is never mistaken for a command.
  // A location name is captured here rather than in Menu.h, because naming needs
  // the node table and Menu.h is included before Mesh.h.
  Pending *pn = pendingFor(chatId);                       // anything waiting?
  if (known && owner && pn && pn->kind == P_NODE_NAME) {  // yes, a node name
    uint8_t nid = pn->scratch.toInt();                    // which node
    String name = text;                                   // what they typed
    name.trim();                                          // tidy it
    pendingClear(chatId);                                 // one answer only
    if (name.length() == 0 || name.startsWith("/")) {     // a command, not a name
      bot.sendMessage(chatId, "Cancelled.", "");          // say so
      return;                                             // done
    }
    if (nodeSetLocation(nid, name)) {                     // store and persist
      bot.sendMessage(chatId, "Node " + String(nid) + " is now *" + name +
                              "*.\nAlerts will say this from now on.", "Markdown");
    } else {
      bot.sendMessage(chatId, "Could not save that name.", "");
    }
    return;                                               // handled
  }

  if (known && handlePendingText(bot, chatId, text, owner)) return;

  // ---- /start - works for anyone, so a newcomer can find their chat id ----
  if (text == "/start" || text == "/whoami") {
    String m = "*LifeSense*\n\n";                                  // greeting
    m += "Your Telegram chat id:\n`" + chatId + "`\n\n";           // useful either way
    if (known) {                                                   // set up already
      m += "You are set up to receive alerts";                     // confirm
      if (owner) {                                                 // one of the two
        m += (chatId == OWNER_CHAT_ID) ? " as the *owner*"          // compiled in
                                       : " as an *administrator*";  // appointed
      }
      m += ".\n\nSend /menu to open the menu.";                    // next step
      bot.sendMessage(chatId, m, "Markdown");                      // reply
      showMain(bot, chatId, owner);                                // and open it
    } else {                                                       // not yet
      m += "You are *not receiving alerts yet*.\n\n";              // state it
      m += "If your name has been added to the recipients list, send:\n";
      m += "`/pair @yourusername`\n\n";                            // the step
      m += "If not, ask the person who set up the device to add you first.";
      bot.sendMessage(chatId, m, "Markdown");                      // reply
    }
    return;                                                        // done
  }

  // ---- /pair @username - the one-time binding step -----------------------
  if (text.startsWith("/pair")) {
    String handle = text.substring(5);                             // after /pair
    handle.trim();                                                 // tidy
    if (!handle.startsWith("@")) handle = "@" + handle;            // be forgiving

    int r = userPair(handle, chatId);                              // attempt it

    if (r == 1) {                                                  // success
      String m = "Paired.\n\n";                                    // confirm
      m += handle + " will now receive alerts on this chat.";      // what happens
      bot.sendMessage(chatId, m, "Markdown");                      // reply
      showMain(bot, chatId, owner);                                // open the menu
      if (!owner) {                                                // tell the owner
        bot.sendMessage(OWNER_CHAT_ID,
          handle + " paired successfully and is now receiving alerts.", "");
      }
    } else if (r == -1) {                                          // already taken
      bot.sendMessage(chatId,
        "That name is already paired to a different Telegram account. "
        "Ask the administrator to check the recipients list.", "");
    } else {                                                       // not listed
      String m = handle + " is not on the recipients list.\n\n";   // explain
      m += "Ask the person who set up the device to add you, then try again.";
      bot.sendMessage(chatId, m, "");                              // reply
    }
    return;                                                        // done
  }

  // ---- Everything below needs a paired account ---------------------------
  if (!known) {                                                    // stranger
    bot.sendMessage(chatId,
      "You are not set up on this device. Send /start to begin.", "");
    return;                                                        // ignore
  }

  // ---- /menu - the main entry point --------------------------------------
  if (text == "/menu" || text == "/help") {
    showMain(bot, chatId, owner);                                  // open it
    return;                                                        // done
  }

  // ---- /cancel outside a pending question --------------------------------
  if (text == "/cancel") {
    pendingClear(chatId);                                          // clear anyway
    showMain(bot, chatId, owner);                                  // back to menu
    return;                                                        // done
  }

  // ---- Direct equivalents of the menu actions -----------------------------
  if (text == "/status") { actionStatus(chatId); return; }         // status
  if (text == "/diag")   { bot.sendMessage(chatId, diagReport(), "Markdown"); return; }
  if (text == "/serial") { bot.sendMessage(chatId, diagSerial(), "Markdown"); return; }
  if (text == "/collect") {                                        // daily data check
    int hr, dw;                                                    // logStamp fills these
    logStamp(&hr, &dw);                                            // current hour, or -1
    bot.sendMessage(chatId, diagCollection(hr < 0 ? 0 : (uint8_t)hr), "Markdown");
    return;                                                        // done
  }
  if (text == "/ack")    { actionAck(chatId); return; }            // acknowledge
  if (text == "/test")   { actionTest(chatId); return; }           // test message
  if (text == "/users")  { bot.sendMessage(chatId, usersShow(), "Markdown"); return; }
  if (text == "/nodes")  { bot.sendMessage(chatId, meshShow(), "Markdown"); return; }

  // ---- Administrator only from here --------------------------------------
  if (!owner) {                                                    // permission gate
    bot.sendMessage(chatId, "Only the administrator can do that.\n\n"
                            "Send /menu to see what you can do.", "");
    return;                                                        // refuse
  }

  // ---- The administrator list, shared with the app ------------------------
  // The same three things the app's Settings screen offers, typed rather than
  // tapped: see who they are, appoint somebody, and - the owner only - remove
  // somebody. Both doors call the same functions in Admins.h, so the app and
  // Telegram can never disagree about who is an administrator.
  if (text == "/admins") {
    String list = adminListJson();                                 // ["@a","@b"]
    list.replace("[", ""); list.replace("]", ""); list.replace("\"", "");
    list.replace(",", "\n");
    bot.sendMessage(chatId, "*Administrators*\n" + list +
                            "\n\nThe first is the owner.", "Markdown");
    return;
  }

  if (text.startsWith("/addadmin")) {                              // /addadmin @x pass
    String rest = text.substring(9);                               // after the command
    rest.trim();
    int sp = rest.indexOf(' ');
    String who  = sp > 0 ? rest.substring(0, sp) : rest;
    String pass = sp > 0 ? rest.substring(sp + 1) : "";
    pass.trim();
    if (who.length() == 0 || pass.length() == 0) {
      bot.sendMessage(chatId, "Send it as:\n`/addadmin @theirusername password`\n\n"
                              "They use the same two in the app's Admin Login.",
                      "Markdown");
      return;
    }
    String why = adminAdd(who, pass);                              // the shared list
    if (why.length()) {
      bot.sendMessage(chatId, "Not added: " + why + ".", "");
      return;
    }
    String h = adminNormalise(who);
    // The password is now in this chat's history, and a chat history is not
    // somewhere a password should stay.
    bot.sendMessage(chatId, h + " is now an administrator, here and in the app.\n\n"
                            "Delete your message above so the password does not "
                            "stay in this chat.", "");
    if (chatId != OWNER_CHAT_ID) {                                 // keep the owner told
      bot.sendMessage(OWNER_CHAT_ID, h + " was made an administrator by " +
                                     handleForChat(chatId) + ".", "");
    }
    return;
  }

  if (text.startsWith("/removeadmin")) {                           // /removeadmin @x
    if (chatId != OWNER_CHAT_ID) {                                 // the owner alone
      bot.sendMessage(chatId, "Only the owner can remove an administrator.", "");
      return;
    }
    String who = text.substring(12);
    who.trim();
    String why = adminRemove(who);
    bot.sendMessage(chatId, why.length() ? "Not removed: " + why + "."
                                         : adminNormalise(who) +
                                           " is no longer an administrator. "
                                           "They still receive alerts.", "");
    return;
  }

  if (text == "/reload") {                                         // re-read files
    usersLoad();                                                   // reload
    bot.sendMessage(chatId, "Recipient files reloaded.", "");      // confirm
    showPeople(bot, chatId, owner);                                // show result
    return;                                                        // done
  }

  if (text.startsWith("/get")) {                                   // read config
    String group = text.substring(4);                              // after /get
    group.trim();                                                  // tidy
    bot.sendMessage(chatId, cfgShow(group), "Markdown");           // show it
    return;                                                        // done
  }

  if (text.startsWith("/set ")) {                                  // write config
    String rest = text.substring(5);                               // arguments
    rest.trim();                                                   // tidy
    int sp = rest.indexOf(' ');                                    // split
    if (sp < 0) {                                                  // malformed
      bot.sendMessage(chatId, "Use: /set group.name value", "");
      return;                                                      // done
    }
    String path = rest.substring(0, sp);                           // group.key
    String value = rest.substring(sp + 1);                         // new value
    value.trim();                                                  // tidy

    if (cfgSet(path, value)) {                                     // applied
      bot.sendMessage(chatId, "`" + path + "` is now *" + value + "*", "Markdown");
      diagLog("[CFG] %s = %s", path.c_str(), value.c_str());
    } else {
      bot.sendMessage(chatId, "No setting by that name.", "");     // typo
    }
    return;                                                        // done
  }

  // ---- Anything else ------------------------------------------------------
  bot.sendMessage(chatId, "Send /menu to see what you can do.", "");
}

// =============================================================================
//  MESH EVENTS - called from taskNet after pulling from qMesh.
//  Runs on core 0, so it may use bot directly.
// =============================================================================
static void handleMeshEvent(const MeshEvent &m) {
  NodeInfo *n = meshRecordEvent(m);                       // update the table
  if (!n) return;                                         // table was full

  diagLog("[MESH] node %d: %s value=%d",          // log every event
                n->id, eventName(m.ev.type), m.ev.value);

  // ---- Adopt the state this packet carries --------------------------------
  //
  // Presence and movement class now ride in the flags of EVERY packet from a
  // radar node, including the heartbeat - see the flag-bit note in protocol.h.
  // This replaces reconstructing the room state from event types, which went
  // wrong in two ways that a caregiver could see on the panel's OLED:
  //
  //   - EV_PRESENCE(0) and an EV_MOTION carrying a non-zero intensity could be
  //     queued in the SAME poll cycle. The motion branch read intensity > 0 as
  //     proof of occupancy and set presence straight back to true, so the panel
  //     said "Occupied" for an empty room.
  //
  //   - Presence was sent only when it changed. A single lost ESP-NOW packet -
  //     and the node table counts those - left this gateway wrong until the
  //     next change, which could be hours. That is the "Empty" shown with
  //     somebody standing under the sensor.
  //
  // A replayed packet is deliberately excluded: it was buffered during an
  // outage and its state is however old the outage was.
  const bool stateUsable = (m.ev.flags & EVF_STATE_VALID) &&
                           !(m.ev.flags & EVF_REPLAYED);
  uint8_t mcls;                                         // 0 none, 1 still, 2 active

  if (stateUsable) {                                    // the packet tells us
    n->present    = (m.ev.flags & EVF_PRESENT) != 0;    // authoritative
    n->presenceAt = millis();                           // and it is fresh
    mcls = evfMotionOf(m.ev.flags);                     // the radar's own judgement
    if (mcls == 2) n->lastActivity = millis();          // genuinely moving
  } else {                                              // a HELLO, or a replay
    mcls = (!n->present) ? 0 : (n->motionLevel > 0 ? 2 : 1);   // keep believing
  }
  if (m.ev.type == EV_MOTION) {
    n->motionLevel = m.ev.value;                                // intensity 0-100
    anNoteMotion();                                             // the model counts reports,
  }                                                             // one per CSV "motion" row

  // ---- What counts as a sign of life --------------------------------------
  //
  // MOVEMENT MEANS THE ACTIVE CLASS, NOT "INTENSITY ABOVE ZERO".
  //
  // The old test was `EV_MOTION && value > 0`. A person lying motionless on the
  // floor still returns a small non-zero body-movement figure - breathing is
  // what stops this radar losing an unconscious person, and it is a feature.
  // Treating it as movement reset the inactivity clock, so Rule F3 could never
  // reach its threshold in precisely the situation the rule exists for.
  //
  // The class is the sensor's own verdict on whether the body is moving, and it
  // is the honest signal. Arrival still counts, and so do the two deliberate
  // human acts.
  if ((stateUsable && mcls == 2) ||                     // the radar says active
      m.ev.type == EV_BUTTON || m.ev.type == EV_FALL ||  // deliberate acts
      (m.ev.type == EV_PRESENCE && m.ev.value == 1)) {   // somebody arrived
    watchNoteMotion();                                  // stand down if we had asked
  }

  // One row per event. This is the training data for Objective 2.
  {
    int hr, dow;                                        // filled by logStamp
    String ts = logStamp(&hr, &dow);                    // real time once NTP is up
    uint32_t quiet = (millis() - lastMotionAt) / 1000;  // seconds since movement
    // The motion column must mean ONE thing on every row. m.ev.value does not:
    // on EV_MOTION it is intensity, on EV_PRESENCE it is 0/1, and on EV_ACK it
    // is the command number - so an ack row used to log "motion = 4".
    // mcls is now the radar's OWN movement class, taken from the packet flags
    // above, rather than inferred from whether the intensity happened to be
    // non-zero. Same column meaning, a better source.
    logLine(ts + "," + hr + "," + dow + "," + n->id + "," +
            (n->present ? 1 : 0) + "," + mcls + "," + n->motionLevel + "," +
            quiet + "," + (m.ev.type == EV_FALL ? 1 : 0) + "," +
            (m.ev.type == EV_DWELL ? 1 : 0) + "," + String(envTempC(), 1) + "," +
            String(envHumidity(), 1) + "," + String(envHeatIndex(), 1) + "," +
            String(acCurrent(), 2) + "," + (powerPresent() ? 1 : 0) + "," +
            (motionRecent(30000) ? 1 : 0) + "," + (doorOpen ? 1 : 0) + "," +
            eventName(m.ev.type));
  }

  switch (m.ev.type) {                                    // act on it

    case EV_HELLO: {                                      // a node just booted
      meshAssignId(n);                                    // every hello, not just the first:
                                                          // a rebooted remote is back to myId 0

      // A CHANNEL SWEEP IS NOT A REBOOT.
      // While hunting for us, a remote broadcasts a HELLO on every channel -
      // up to twenty-six of them in a few seconds. Each one arrived here and
      // was announced as "node 1 rebooted", which is both wrong and alarming:
      // anyone reading the log would conclude the ceiling unit was crash
      // looping. Answer every HELLO, but only SAY so once a minute.
      static uint32_t lastHelloLog[MAX_NODES + 1] = {0};  // per node, by id
      const uint8_t slot = (n->id <= MAX_NODES) ? n->id : 0;
      const bool sayIt = (lastHelloLog[slot] == 0) ||
                         (millis() - lastHelloLog[slot] > 60000UL);
      if (sayIt) lastHelloLog[slot] = millis();           // remember when

      // A node we already know has simply restarted. Worth logging, but not
      // worth announcing as a new unit every time it is reflashed.
      if (n->received > 1) {                              // seen it before
        if (sayIt) diagLog("[MESH] node %d says hello", n->id);
        break;                                            // no Telegram message
      }
      String msg = "*New remote unit*\n\n";               // tell the owner
      msg += "Node " + String(n->id) + " has come online.\n";
      msg += "Location: " + String(n->location) + "\n";
      msg += "`" + String(macToStr(n->mac)) + "`\n\n";
      msg += "Use the menu to give it a location name.";
      bot.sendMessage(OWNER_CHAT_ID, msg, "Markdown");    // owner only
      break;                                              // done
    }

    case EV_BUTTON: {                                     // help requested
      String body = "*HELP REQUESTED*\n\n";               // build the alert
      body += cfgStr("system.person_name", "the resident");
      body += " pressed the help button.\n\n";
      body += "*Where:* " + String(n->location) + "\n";   // which unit
      body += "*When:* " + stampNow() + "\n\n";           // when
      body += "This was a deliberate request for help.\n\n";
      body += "*Please do this now:*\n";                  // action ladder
      body += "1. Call immediately\n";
      body += "2. If no answer, call a neighbour to check\n";
      body += "3. Go to the house if nobody can make contact\n\n";
      body += "Reply /ack once you are responding.";

      raiseAlert(L_EMERGENCY, "Remote help button", body); // latch it
      askStatus(25, 0, 0);                                 // red
      voiceSay(CLIP_HELP);                                 // speak in the room too
      ambientSet(AMB_ALARM);                             // and light the room
      broadcastAll(L_EMERGENCY, body);                     // send now
      break;                                               // done
    }

    case EV_FALL: {                                       // the radar fired
      String body = msgFall();                            // standard wording
      body += "\n\n*Unit:* " + String(n->location);       // which room it came from
      raiseAlert(L_EMERGENCY, "Fall detected", body);     // latch it
      askStatus(25, 0, 0);                                // red
      voiceSay(CLIP_HELP);                              // a fall: speak immediately
      ambientSet(AMB_ALARM);                            // red sweep, visible from the floor
      buzzerSay(BUZZ_ALERT);                            // and audible from another room
      broadcastAll(L_EMERGENCY, body);                    // send now
      break;                                              // done
    }

    case EV_DWELL:                                        // motionless past the threshold
      // Rule F2. The radar has watched someone stay perfectly still for longer
      // than dwell_seconds. Not an alarm on its own - reading a book looks
      // exactly like this - but reason enough to ask, without waiting for the
      // full inactivity clock. watchTick() picks the flag up within a second.
      dwellPending = true;                                // start the ladder early
      diagLog("[MESH] node %d reports stationary dwell", n->id);
      break;

    case EV_SENSOR_FAULT: {                               // the radar stopped answering
      // The node is alive - it just told us - but its sensor is not. Say so on
      // the status page and tell the family monitoring is reduced. Silence from
      // a dead sensor must never be mistaken for a peaceful room.
      stSet(ST_NODE1, ST_FAIL, "radar not responding");   // red on /status
      broadcastAll(L_WARNING, msgCapabilityLost("The ceiling radar"));
      diagLog("[MESH] node %d: SENSOR FAULT (value %d)", n->id, m.ev.value);
      break;
    }

    case EV_ACK:                                          // command confirmed
      diagLog("[MESH] node %d confirmed command %d", n->id, m.ev.value);
      break;                                              // nothing to send

    case EV_HEARTBEAT:                                    // routine liveness
      break;                                              // logged above, no alert

    default:                                              // everything else
      break;                                              // logged above
  }
}

// =============================================================================
//  CORE 0 - COMMUNICATION ONLY
// =============================================================================
// Startup notice, built in setup() and sent by taskNet once Telegram answers.
// Empty means "already sent, or nothing to send".
static String bootNotice = "";

static void taskNet(void *param) {
  for (;;) {                                                  // run forever
    // Offline is handled further down by the backoff ladder, without skipping
    // anything. Everything except Telegram must keep running with no network.

    // Outgoing alerts take priority over polling. getUpdates() blocks for
    // seconds on its TLS handshake, so a queued emergency must be sent first
    // rather than waiting behind a routine check for incoming messages.
    // Always drain. SMS needs no internet and must go out during an outage -
    // that is the whole point of the fallback. Only the Telegram half waits.
    // ---- Background clock sync ------------------------------------------
    // Called ONCE per session, and only with Wi-Fi associated. After that the
    // SNTP poll loop retries on its own schedule - re-calling configTime()
    // would repeat the sntp_stop()/sntp_init() pair, which is where the lwIP
    // asserts came from. Nothing waits on any of this.
    static bool   timeStarted = false;                        // configTime called
    static bool   timeSynced  = false;                        // NTP actually landed
    static time_t timeSeed    = 0;                            // what the RTC gave us
    static uint32_t timeSeedAt = 0;                           // when we read it

    if (!timeStarted && WiFi.status() == WL_CONNECTED) {      // first chance
      timeStarted = true;                                     // once only, ever
      timeSeed = time(nullptr);                               // the RTC's value
      timeSeedAt = millis();                                  // and when
      int tz = cfgInt("system.timezone_offset", 8);           // UTC+8
      configTime(tz * 3600, 0, "pool.ntp.org", "time.nist.gov");
      diagLog("[TIME] NTP requested in the background"); // no waiting
    }

    // Did it land? The RTC already seeded a plausible clock, so we cannot just
    // test time() - watch for it to JUMP away from where it should be by now.
    if (timeStarted && !timeSynced) {                         // still waiting
      time_t now = time(nullptr);                             // current clock
      time_t expected = timeSeed + (millis() - timeSeedAt) / 1000;
      if (now > 1700000000 &&
          (timeSeed < 1700000000 || labs((long)(now - expected)) > 2)) {
        timeSynced = true;                                    // NTP moved it
        envSyncRtc();                                         // write it to the DS3231
        diagLog("[TIME] NTP landed: %s", stampNow().c_str()); // visible in /serial
      }
    }

    // Whatever the app asked for: a setting to save, an alert to acknowledge.
    // Performed HERE rather than in the HTTP handler, because this task is the
    // only writer of config.json and of activeAlarm - taskApi only ever raises
    // the request.
    //
    // CALLED TWICE PER PASS, here and again after the Telegram poll.
    //
    // Once was enough in steady state and the measurement says so: writes come
    // back in 1.0-2.5 s whichever end of the pass they are serviced at. What
    // one call site cannot bound is the pass that contains a slow getUpdates(),
    // and the boot passes are exactly that - the first write after a restart
    // took 8 s and timed out. Calling it at both ends costs a branch when
    // nothing is pending and halves the window a request can fall into.
    apiServiceRequests();                                     // config writes, ack

    // Texts to the panel - INFO, ACK, HELP. Read off the SIM by taskSms and
    // acted on here, because an ACK closes the alarm and only this task may.
    // Before the outbound queue, so the stand-down an ACK causes goes out on
    // this same pass.
    smsHandleInbox();                                         // replies are queued

    OutMsg m;                                                 // queued alert
    while (xQueueReceive(qOutbound, &m, 0) == pdTRUE) {       // take one
      if (!m.smsDone) {                                       // not texted yet
        smsFromAlert(m.level, String(m.body));                // queue to the GSM task
        m.smsDone = true;                                     // never send it twice
      }
      if (WiFi.status() != WL_CONNECTED) {                    // Telegram unreachable
        xQueueSend(qOutbound, &m, 0);                         // put it back, SMS done
        break;                                                // stop until the link returns
      }
      broadcastTelegram(m.level, String(m.body));             // send it now
      vTaskDelay(pdMS_TO_TICKS(50));                          // feed the watchdog
    }

    // Events from the remote units. Handled here rather than in the ESP-NOW
    // callback, because only this task may touch the Telegram client.
    MeshEvent me;                                             // received event
    while (xQueueReceive(qMesh, &me, 0) == pdTRUE) {          // drain it
      handleMeshEvent(me);                                    // act on it
    }

    // Silencing an alarm anywhere must clear the latched LED on every remote.
    if (clearRemoteLeds) {                                    // somebody acknowledged
      clearRemoteLeds = false;                                // take the request
      meshCommand(0, CMD_LED, 0);                             // 0 = all nodes, LED off
    }

    // A power cut is a monitoring event in its own right: the system keeps
    // running on battery, but the household should know, and so should anyone
    // who might otherwise assume the silence means all is well.

    // A blackout is the one event where the family must understand that the
    // system's own survival is limited. Broadband is usually down too, so this
    // normally goes out by SMS - which is exactly what the fallback is for.
    if (powerTransition()) {                                  // confirmed change
      if (!powerPresent()) {                                  // blackout
        broadcastAll(L_WARNING,
          "*POWER FAILURE - RUNNING ON BATTERY*\n\n"
          "Mains power at " + cfgStr("system.site_name", "home") +
          " has failed. LifeSense is now on battery.\n\n"
          "*When:* " + stampNow() + "\n\n"
          "Sensing, the spoken prompt and SMS alerts all continue for now.\n\n"
          "*Important:* when the battery is exhausted, monitoring STOPS and you "
          "will not be told. If the outage looks like it will be long, please "
          "arrange for somebody to stay with " +
          cfgStr("system.person_name", "the resident") + ".");
      } else {                                                // power back
        String back = "*POWER RESTORED*\n\nMains power is back and LifeSense "
                      "is charging again. Monitoring continued throughout.\n\n"
                      "*When:* " + stampNow();
        broadcastAll(L_INFO, back);                           // Telegram, level 1
        // Always text the all-clear, whatever sms_min_level says. The family
        // were told by SMS that the power had failed, so they must be told by
        // the same channel that it is back - and the battery argument for
        // being sparing with texts does not apply once mains is restored.
        smsBroadcast(L_EMERGENCY, "POWER RESTORED");          // bypass the threshold
      }
    }

    // While on battery, remind them periodically. One message at the start of a
    // six-hour blackout is easy to forget about.
    static uint32_t lastPwrReminder = 0;                      // last reminder
    if (!powerPresent() && millis() - lastPwrReminder > 3600000UL) {
      lastPwrReminder = millis();                             // once an hour
      broadcastAll(L_WARNING,
        "*STILL ON BATTERY*\n\nPower has been out for " +
        String(powerMinutes()) + " minutes. LifeSense is still monitoring, but "
        "battery time is limited.\n\nIf you have not already, please arrange "
        "for somebody to check on " +
        cfgStr("system.person_name", "the resident") + ".");
    }

    // Losing the log is a monitoring gap too - the data stops without the
    // system looking any different from the outside.
    if (logCardLost) {                                        // card write failed
      logCardLost = false;                                    // report once
      broadcastAll(L_WARNING, msgCapabilityLost("Data logging to SD card"));
    }

    // A remote that has gone quiet is a monitoring gap, not silence.
    uint8_t lost = meshCheckTimeouts();                       // any timeouts
    if (lost > 0) {                                           // one just died
      broadcastAll(L_WARNING,
        msgCapabilityLost("Remote unit " + String(lost)));    // report it
    }

    // Reconnect in the background, backing off. NOTHING here blocks and nothing
    // is skipped: sensing, the log, the voice ladder and ESP-NOW all continue
    // exactly as if the network were up. Only Telegram waits.
    static uint32_t wifiLastTry = 0;                           // last attempt
    static uint16_t wifiTries = 0;                             // attempts so far
    static bool wifiWasUp = false;                             // to catch the moment it drops

    if (WiFi.status() == WL_CONNECTED) {                       // link is up
      {
        char wb[24];                                           // scratch
        snprintf(wb, sizeof(wb), "%d dBm", WiFi.RSSI());       // signal strength
        stSet(ST_WIFI, ST_OK, wb);                             // healthy, with a number
      }
      if (!wifiWasUp) {                                        // just came up
        wifiWasUp = true;
        uint8_t ch; wifi_second_chan_t sc;                     // which channel it
        esp_wifi_get_channel(&ch, &sc);                        // put the radio on
        diagLog("[WIFI] on '%s', channel %u, %d dBm", WiFi.SSID().c_str(),
                (unsigned)ch, WiFi.RSSI());
      }
      if (wifiTries) {                                         // we had been down
        diagLog("[WIFI] reconnected after %u tries", wifiTries); // mirrored to Telegram
        wifiTries = 0;                                         // reset the ladder
      }

      // RE-READ THE CHANNEL EVERY PASS, not only after a reconnect.
      //
      // meshChannel is not just a number for /status: Main STATES it to every
      // remote in its reply to a HELLO, and the remote locks onto the channel
      // it is told rather than the one it happened to be parked on. A stale
      // value therefore does not degrade the mesh, it actively breaks it -
      // the remote camps on a channel Main is not using and stays there until
      // its next recheck.
      //
      // Reading it only after a reconnect assumed every channel change comes
      // with one. That holds for a router, and a phone hotspot is a different
      // animal: it picks its own channel, can move, and the association may
      // survive the move. esp_wifi_get_channel() is a driver field read costing
      // nothing, and meshNoteChannel() only logs when the number has actually
      // changed - so doing it every pass is free and removes the assumption.
      meshNoteChannel();                                       // keep it truthful
    } else {                                                   // link is down
      uint8_t why = wifiLastReason;                            // one read of the byte
      if (wifiWasUp) {                                         // it just dropped
        wifiWasUp = false;
        diagLog("[WIFI] LOST the network: reason %u, %s", (unsigned)why,
                wifiReasonWords(why));
      }
      // Nothing to retry against if no network has ever been chosen. Say so
      // once and leave it: the unit runs offline until somebody provisions it.
      if (!provConfigured()) {                                 // never set up
        stSet(ST_WIFI, ST_ABSENT, "not set up");               // declared, not failed
      } else {
        char wb[24];                                           // detail holds 23 chars:
        snprintf(wb, sizeof(wb), "offline, reason %u", (unsigned)why);   // the words are in /serial
        stSet(ST_WIFI, ST_FAIL, why ? wb : "offline");
      }
      // Backs off when the network is genuinely gone, but a scan is cheap and a
      // demo cannot wait five minutes: if the SSID is visible again, try at once.
      askStatus(8, 4, 0);                                      // amber: degraded, not broken
      uint32_t gap = (wifiTries < 20) ? 20000UL                // first 20: every 20 s
                   : (wifiTries < 35) ? 60000UL                // next 15: every minute
                                      : 60000UL;               // never slower than a minute
      if (provConfigured() && millis() - wifiLastTry > gap) {   // due for a try
        wifiLastTry = millis();                                // reset the timer
        wifiTries++;                                           // count it
        // The first retry, and every tenth: log what the panel can hear.
        if (wifiTries == 1 || wifiTries % 10 == 0) wifiDiagScan();
        // NO disconnect(true) here - the 'true' powers the radio down and
        // deinitialises ESP-NOW, which kills the link to the remote nodes.
        WiFi.begin(provSsid().c_str(), provPass().c_str());     // from config.json
        WiFi.setSleep(false);                                  // begin() re-enables it
        if (wifiTries == 1) diagWifiDrops++;                   // count the DROP, not each retry
        diagLog("[WIFI] retry %u - last refusal: reason %u, %s", wifiTries,
                (unsigned)why, wifiReasonWords(why));          // one line, not a flood
      }
    }

    // Skip the poll entirely while alerts are waiting. getUpdates() blocks for
    // seconds, and an emergency must never queue behind a routine check.
    // ALSO skip the poll while a mesh packet is waiting. getUpdates() performs a
    // TLS handshake and can block for ten seconds; a HELLO queued behind it gets
    // its reply that much later. A remote sweeping for us listens in fractions
    // of a second, so a late reply is the same as no reply - it lands on the
    // wrong channel and the mesh never forms.
    if (WiFi.status() == WL_CONNECTED &&                       // no point polling offline
        uxQueueMessagesWaiting(qMesh) == 0 &&                  // answer the mesh first
        uxQueueMessagesWaiting(qOutbound) == 0 && millis() - lastPoll > POLL_MS) {
      // SKIP THE BACKLOG ON THE FIRST POLL AFTER A BOOT.
      //
      // Telegram holds undelivered updates for 24 hours and hands them over
      // from the oldest. bot.last_message_received lives in RAM, so a restart
      // forgets where we were and the very first poll asks for EVERYTHING still
      // queued - which, after an afternoon of pressing menu buttons, is a large
      // batch to fetch and parse in one call.
      //
      // That is how a single crash becomes an unbreakable loop: the panel
      // reboots, tries to swallow the whole backlog, takes too long, is killed
      // by the watchdog before it can acknowledge any of it, and starts again.
      // The backlog never shrinks because nothing is ever confirmed.
      //
      // Offset -1 asks for the LAST update only. Telegram treats that as
      // confirmation of everything before it, so the queue drains in one
      // exchange and the next poll starts clean. Commands sent while the panel
      // was rebooting are discarded - which is correct: they are stale, and a
      // stale command is worse than no command.
      static bool tgPrimed = false;                           // has the queue been cleared
      int n;                                                  // updates returned
      if (!tgPrimed) {                                        // first poll of this session
        n = bot.getUpdates(-1);                               // newest only; clears the rest
        tgPrimed = true;                                      // never again this session
        n = 0;                                                // and do not act on it
        diagLog("[TG] queue primed - older commands discarded");
      } else {
        n = bot.getUpdates(bot.last_message_received + 1);    // normal poll
      }
      diagPolls++;                                            // Diag: polls attempted
      if (n > 0) diagPollsGot++;                              // Diag: polls with updates
      diagPollOffset = bot.last_message_received;             // Diag: where we are
      stAlive(ST_TELEGRAM);                                   // the API answered
      stSet(ST_TELEGRAM, ST_OK, "polling");                   // and is being polled

      // A poll that returned proves the Bot API is genuinely reachable - not
      // merely that we hold an IP address. Only now is it safe to send the
      // startup notice that setup() deliberately did not send.
      if (bootNotice.length()) {                              // still pending
        bot.sendMessage(OWNER_CHAT_ID, bootNotice, "Markdown");   // to the owner
        bootNotice = "";                                      // once only
        diagLog("[TG] startup notice delivered");  // visible in /serial
      }

      for (int i = 0; i < n; i++) {                           // each update
        String id = bot.messages[i].chat_id;                  // who sent it
        String type = bot.messages[i].type;                   // message or button
        
        // Ignore updates already handled.
        //
        // The message key includes the CHAT ID, not just the message id.
        // Telegram numbers messages per conversation, so two different family
        // members can each hold message 47 - and keying on the number alone
        // meant whichever of them spoke second was silently ignored. Rare, but
        // the failure is invisible: their command simply does nothing.
        static String lastQueryId = "";                       // last button tap
        static String lastMsgKey  = "";                       // last message, per chat
        if (type == "callback_query") {                       // a button
          if (bot.messages[i].query_id == lastQueryId) continue;   // seen it
          lastQueryId = bot.messages[i].query_id;             // remember
        } else {                                              // a message
          String key = id + ":" + String(bot.messages[i].message_id);
          if (key == lastMsgKey) continue;                    // seen it
          lastMsgKey = key;                                   // remember
        }
        
        String txt = bot.messages[i].text;                    // body or callback data
        txt.trim();                                           // tidy

        bool owner = isAdmin(id);                             // admin check
        bool known = owner || isKnownChat(id);                // registered?

        if (type == "callback_query") {                       // a button was tapped
          // Acknowledge immediately so Telegram stops showing the spinner.
          bot.answerCallbackQuery(bot.messages[i].query_id);  // clear the spinner
          diagLog("[TG] button: %s", txt.c_str()); // log

          if (!known) {                                       // stranger tapped
            bot.sendMessage(id, "Send /start to begin.", "");
            continue;                                         // next update
          }
          if (txt == "ap:view") {                             // appliance use chart
            String rows = row(btn("Refresh", "ap:view"), btn("Back", "m:main"));
            bot.sendMessageWithInlineKeyboard(id, acChart(), "Markdown",
                                              keyboard(rows));
            continue;                                         // next update
          }
          if (txt == "lg:view") {                             // data log screen
            if (!owner) {                                     // admin only
              bot.sendMessage(id, "Only the administrator can do this.", "");
              continue;                                       // next update
            }
            showLog(id);                                      // render it
            continue;                                         // next update
          }
          if (txt.startsWith("dm:")) {                        // one-tap demo preset
            if (!owner) {                                     // admin only
              bot.sendMessage(id, "Only the administrator can do this.", "");
              continue;                                       // next update
            }
            bool demo = (txt == "dm:demo");                   // which preset
            cfgDefer = true;                                  // batch the three writes
            // Leaving demo mode restores the DOCUMENTED defaults (120 / 240),
            // not some other pair - the manual and the config must agree.
            cfgSet("inactivity.warn_minutes", demo ? "2" : "120");
            cfgSet("inactivity.urgent_minutes", demo ? "4" : "240");
            cfgSet("zeroui.response_window_seconds", demo ? "30" : "60");
            cfgFlush();                                       // one flash write, not three
            cfgDefer = false;                                 // back to immediate saves
            pendingClear(id);                                 // a preset answers any pending prompt
            lastMotionAt = millis();                          // restart the clock
            watchState = W_IDLE;                              // clear any pending ask
            bot.sendMessage(id, demo ? "*Demo mode*\nCheck-in after 2 min, 30 s to respond."
                                     : "*Normal mode*\nCheck-in after 120 min, 60 s to respond.",
                            "Markdown");
            continue;                                         // next update
          }
          if (txt == "n:list" || txt.startsWith("n:r")) {     // remote unit screens
            if (!owner) {                                     // admin only
              bot.sendMessage(id, "Only the administrator can do this.", "");
              continue;                                       // next update
            }
            if (txt == "n:list") {                            // show the list
              showNodes(id);                                  // render it
            } else {                                          // asked to name one
              pendingSet(id, P_NODE_NAME, txt.substring(3));  // scratch = node id
              bot.sendMessage(id, "Send the location name for node " +
                                  txt.substring(3) +
                                  "\n\nFor example: Bedroom ceiling", "");
            }
            continue;                                         // next update
          }
          handleCallback(bot, id, txt, owner,                 // dispatch it
                         actionStatus, actionAck, actionTest);
        } else {                                              // ordinary message
          diagLog("[TG] %s: %s",
                        bot.messages[i].from_name.c_str(), txt.c_str());
          handleCommand(id, bot.messages[i].from_name, txt);  // handle it
        }
      }
      lastPoll = millis();                                    // reset the timer
    }

    // One snapshot a minute, so stillness is recorded as data and not just as
    // an absence of events. A model cannot learn from rows that were never written.
    static uint32_t lastSnap = 0;                             // last snapshot time
    // Once a minute normally. Dropped to 20 s during a compressed collection
    // run, where one virtual hour is only five real minutes and 60 s would
    // yield just five rows an hour. Config, so no recompiling to collect data.
    uint32_t snapMs = (uint32_t)cfgInt("logging.snapshot_seconds", 60) * 1000UL;
    if (millis() - lastSnap > snapMs) {                        // due for a row
      lastSnap = millis();                                    // reset the timer
      // Main's own row, node 0. The gateway has its own sensors - PIR, door,
      // environment, appliance current - and they are worth recording whether
      // or not a ceiling node is present. Keying every row on nodes[] meant a
      // missing remote produced no data at all, not even a file.
      {
        int hr, dow;                                          // time features
        String ts = logStamp(&hr, &dow);                      // stamp it
        uint32_t quiet = (millis() - lastMotionAt) / 1000;    // stillness so far
        // Same movement class as every other row. The gateway has no radar, so
        // it infers the class from the PIR: recent movement is active, older
        // movement is still-but-occupied, nothing for two minutes is none.
        uint8_t gcls = motionRecent(30000) ? 2 : (motionRecent(120000) ? 1 : 0);
        logLine(ts + "," + hr + "," + dow + ",0," +
                (motionRecent(120000) ? 1 : 0) + "," + gcls + ",0," +
                quiet + ",0,0," + String(envTempC(), 1) + "," +
                String(envHumidity(), 1) + "," + String(envHeatIndex(), 1) + "," +
                String(acCurrent(), 2) + "," + (powerPresent() ? 1 : 0) + "," +
                (motionRecent(30000) ? 1 : 0) + "," + (doorOpen ? 1 : 0) +
                ",gateway");                                  // Main's own snapshot
      }

      for (uint8_t i = 0; i < MAX_NODES; i++) {               // every known node
        if (!nodes[i].used) continue;                         // empty slot
        int hr, dow;                                          // time features
        String ts = logStamp(&hr, &dow);                      // stamp it
        uint32_t quiet = (millis() - lastMotionAt) / 1000;    // stillness so far
        // Movement class, not a hardcoded zero. This column was constant on
        // every snapshot row, which made it useless to the model - an Isolation
        // Forest cannot split on a feature that never varies.
        uint8_t ncls = (!nodes[i].present) ? 0 : (nodes[i].motionLevel > 0 ? 2 : 1);
        logLine(ts + "," + hr + "," + dow + "," + nodes[i].id + "," +
                (nodes[i].present ? 1 : 0) + "," + ncls + "," + nodes[i].motionLevel + "," +
                quiet + ",0,0," + String(envTempC(), 1) + "," +
                String(envHumidity(), 1) + "," + String(envHeatIndex(), 1) + "," +
                String(acCurrent(), 2) + "," + (powerPresent() ? 1 : 0) + "," +
                (motionRecent(30000) ? 1 : 0) + "," + (doorOpen ? 1 : 0) +
                ",snapshot");                                            // periodic row
      }
    }

    watchTick();                                              // the inactivity ladder
    anomalyTick();                                            // the model's hourly count
    heatTick();                                               // Rule F4, PAGASA bands
    heartbeatTick();                                          // the 30-minute liveness ping

    // Latch requests raised on core 1 are performed HERE, so activeAlarm has a
    // single writer. taskIO has already lit the room; this only records it.
    if (latchRequest) {                                       // core 1 asked for a latch
      raiseAlert(L_EMERGENCY, latchTitle, latchBody);         // this task owns activeAlarm
      latchRequest = false;                                   // request consumed
    }

    // The silence button on the panel, performed here for the same reason: this
    // task is the only writer of activeAlarm, so it is the only place that may
    // close one. taskIO has already lit the room green and spoken.
    if (silenceRequest) {                                     // core 1 asked to silence
      silenceRequest = false;                                 // request consumed
      activeAlarm.acknowledged = true;                        // stop escalating
      activeAlarm.active = false;                             // close it
    }

    // The second of the two service points - see the note at the top of the
    // pass. A request that arrived while getUpdates() was blocking is handled
    // here rather than waiting for the next pass to come round.
    apiServiceRequests();                                     // config writes, ack

    // And texts again, for the same reason: a text that arrived while
    // getUpdates() was blocking is answered now, not a whole pass later.
    smsHandleInbox();                                         // INFO, ACK, HELP


    // THE TONE STOPS; THE LIGHT DOES NOT (KNOWN_ISSUES D5). The fall tone is
    // for somebody who might be in the house with the resident - and this
    // panel is mostly for people who live alone, where beeping on and on only
    // wears on a person who may be lying there. So it sounds for
    // alerts.beep_seconds (two minutes) and stops. The red sweep stays until
    // somebody acknowledges, so anyone who walks in still sees an alarm.
    {
      static uint32_t toneCutFor = 0;                         // which alarm was cut
      uint32_t beepMs = (uint32_t)cfgInt("alerts.beep_seconds", 120) * 1000UL;
      if (activeAlarm.active && toneCutFor != alarmSeq &&
          millis() - activeAlarm.createdAt > beepMs) {
        toneCutFor = alarmSeq;                                // once per alarm
        buzzerSay(BUZZ_NONE);                                 // silence; light stays red
        diagLog("[ALERT] tone stopped after %d s - light stays red until acknowledged",
                (int)(beepMs / 1000));
      }
    }

    // THE VOICE IS CHECKED FIRST (KNOWN_ISSUES I3). escalationDue() counts the
    // reminder as it answers yes, so asking it first, while a clip was
    // playing, counted a reminder that was then never sent - one fewer for the
    // family, and the panel gave up one reminder early. Now a reminder that
    // falls due mid-sentence simply waits for the next pass.
    if (!voiceIsPlaying() && escalationDue()) {               // never escalate mid-sentence
      // MARKED AS A RESEND AT THE TOP, not the bottom. The mark used to be a
      // line after the action list, so a resend looked like a second alarm -
      // and the SMS, which carries only the first line, was identical to the
      // first one. The headline now reads "RESEND 2 of 4: POSSIBLE FALL
      // DETECTED" in Telegram and in the text alike.
      String body = String(activeAlarm.body);                 // original text
      int nl = body.indexOf('\n');                            // end of the headline
      String head = (nl > 0) ? body.substring(0, nl) : body;
      head.replace("*", "");                                  // re-bolded below
      String again = "*RESEND " + String(activeAlarm.repeats) + " of " +
                     String(cfgInt("alerts.max_repeats", 4)) + ": " + head + "*\n" +
                     "_Nobody has responded yet._" +
                     ((nl > 0) ? body.substring(nl) : String(""));
      broadcastAll(L_EMERGENCY, again);                       // send again
    }

    // ---- the view from outside the house ---------------------------------
    //
    // AFTER the outbound queue above, never before. When an alert fires,
    // Telegram and SMS go first; this is the supplementary path and must not
    // delay the one that raises the alarm by so much as a handshake.
    //
    // Skipped entirely while anything is still queued, for the same reason.
    if (uxQueueMessagesWaiting(qOutbound) == 0 && mqttDue()) {
      mqttDirty = false;                                      // claimed
      mqttLastPublish = millis();                             // even if it fails
      String payload;                                         // the same document
      if (xSemaphoreTake(apiLock, pdMS_TO_TICKS(200)) == pdTRUE) {
        // The status snapshot taskIO already builds, sent as it stands. A
        // second shape would be a second thing to keep in step with the first.
        apiStatusDoc["stale_ms"] = millis() - apiPublishedAt;
        serializeJson(apiStatusDoc, payload);
        xSemaphoreGive(apiLock);
      }
      if (payload.length() > 2) {
        bool ok = mqttPublishOnce(payload);
        diagLog("[MQTT] %s in %u ms, %u bytes, cost %u, state %d",
                ok ? "published" : "FAILED", mqttLastMs,
                (unsigned)payload.length(), mqttLastHeapCost, mqttLastState);
      }
    }

    // Republish the parameter file for the app's settings screen. Only the
    // settings: the live status snapshot is published by taskIO, because a
    // pass of THIS task is mostly spent inside a TLS handshake and anything
    // published here inherits that delay. See the note above apiPublishStatus().
    apiPublishConfig();                                       // cfgDoc, serialised

    vTaskDelay(pdMS_TO_TICKS(100));                           // yield
  }
}


// =============================================================================
//  CORE 1 - SENSING AND CONTROL
// =============================================================================

// Shared debounce helper. Returns how long the button was held, or 0.
static uint32_t readButton(uint8_t pin, bool &lastState, uint32_t &pressedAt) {
  bool now = digitalRead(pin);                                // current level
  uint32_t held = 0;                                          // result

  if (lastState == HIGH && now == LOW) pressedAt = millis();  // pressed
  if (lastState == LOW && now == HIGH) {                      // released
    uint32_t d = millis() - pressedAt;                        // duration
    // NO UPPER LIMIT. This used to require d < 20000, so a press held for more
    // than twenty seconds returned 0 and was discarded entirely - the press
    // simply never happened as far as the system was concerned.
    //
    // That is the wrong way round for an emergency button. Someone who has
    // fallen onto it, or who grips it in distress, holds it for a long time,
    // and that is exactly when the alert matters most. The ceiling did not even
    // buy what it was presumably meant to buy: a button stuck down never
    // releases at all, so this branch is not reached and no alert fires either
    // way. It only ever lost real presses.
    if (d > 50) held = d;                                     // debounce only
  }
  lastState = now;                                            // remember
  return held;                                                // 0 unless released
}

static void taskIO(void *param) {
  bool emgLast = HIGH, rstLast = HIGH;                        // previous states
  uint32_t emgAt = 0, rstAt = 0;                              // press timestamps

  for (;;) {                                                  // run forever

    // ---- Component sweep ----------------------------------------------------
    // taskIO already owns I2C and the SD card, so it is the only task that may
    // re-probe them. Once a minute is plenty: this is for catching a wire that
    // fell off an hour ago, not for sub-second reporting.
    static uint32_t lastProbe = 0;                            // last sweep
    // Two reasons to sweep: the minute is up, or taskNet has asked for a fresh
    // one because somebody sent /status. Answering the request here is what
    // keeps taskNet off the I2C bus and out of FatFs - see SelfTest.h.
    if (millis() - lastProbe > 60000UL || stProbeRequest) {    // due, or asked
      lastProbe = millis();                                   // reset the timer
      stProbe();                                              // re-read I2C and SD
      stProbeRequest = false;                                 // release the waiter
    }

    // ---- Heap trend ---------------------------------------------------------
    // A memory leak never announces itself. It shows as a slow decline over
    // hours and then a crash at 3 a.m. on day six of a collection run. Printing
    // the figure every five minutes puts the trend on the serial monitor AND in
    // the /serial ring buffer - so it is readable with no internet, which is
    // exactly when /diag cannot be reached.
    //
    // Compare "heap" between two lines an hour apart. Steady is healthy.
    // Falling by tens of KB with nothing else going on is a leak.
    static uint32_t lastHeap = 0;                             // last report
    if (millis() - lastHeap > 300000UL) {                     // every 5 minutes
      lastHeap = millis();                                    // reset the timer
      diagLog("[MEM] heap %u KB, min %u KB, up %u min, tg polls %u got %u",
              (unsigned)(ESP.getFreeHeap() / 1024),           // free right now
              (unsigned)(ESP.getMinFreeHeap() / 1024),        // lowest ever seen
              (unsigned)(millis() / 60000UL),                 // minutes since boot
              (unsigned)diagPolls, (unsigned)diagPollsGot);   // is the bot listening?
    }

    // ---- Emergency button: any press counts --------------------------------
    uint32_t emg = readButton(PIN_EMERGENCY, emgLast, emgAt); // check it
    if (emg > 0) {                                            // was pressed
      stAlive(ST_BTN);                                        // proven, not just fitted
      diagLog("[BTN] emergency pressed");          // mirrored to /serial

      String body = msgEmergencyButton();                     // build the alert
      if (!latchRequest) {                                    // last request consumed
        strncpy(latchTitle, "Emergency button", sizeof(latchTitle) - 1);
        latchTitle[sizeof(latchTitle) - 1] = '\0';            // strncpy may not
        strncpy(latchBody, body.c_str(), sizeof(latchBody) - 1);
        latchBody[sizeof(latchBody) - 1] = '\0';              // strncpy may not
        latchRequest = true;                                  // publish LAST
      }
      askStatus(25, 0, 0);                                    // red
      voiceSay(CLIP_HELP);                                    // speak in the room
      ambientSet(AMB_ALARM);                                  // and light the room
      buzzerSay(BUZZ_CHIRP);                                  // "your press registered"
      {                                                       // record it too
        int hr, dow;                                          // time features
        String ts = logStamp(&hr, &dow);                      // stamp it
        logLine(ts + "," + hr + "," + dow + ",0,1,0,0,0,0,0," +
                String(envTempC(), 1) + "," + String(envHumidity(), 1) + "," +
                String(envHeatIndex(), 1) + "," + String(acCurrent(), 2) + "," +
                (powerPresent() ? 1 : 0) + ",1," + (doorOpen ? 1 : 0) +
                ",button");                                   // panel button
      }

      OutMsg m = {};                                          // queue for sending
      m.level = L_EMERGENCY;                                  // severity
      strncpy(m.body, body.c_str(), sizeof(m.body) - 1);      // copy text
      m.body[sizeof(m.body) - 1] = '\0';                      // guarantee termination; strncpy may not
      xQueueSend(qOutbound, &m, 0);                           // hand to core 0
    }

    // ---- Reset button: two-second hold to silence --------------------------
    uint32_t rst = readButton(PIN_RESET, rstLast, rstAt);     // check it
    if (rst > 0) stAlive(ST_BTN);                             // proven, not just fitted
    if (rst >= 2000) {                                        // held long enough
      if (activeAlarm.active) {                               // something to clear
        diagLog("[BTN] alarm silenced locally");   // log
        // ASK, do not write. taskNet owns activeAlarm - it raises it, it
        // escalates it, and it is the task that may be halfway through copying
        // activeAlarm.body out for a repeat at this very moment. Writing the
        // flags from here is the same mistake as raiseAlert() used to be, just
        // smaller. taskNet clears it on its next pass, within 100 ms.
        silenceRequest = true;                                // taskNet closes it
        askStatus(0, 8, 0);                                   // green: a local effect,
                                                              // and taskIO owns the LED
        voiceSay(CLIP_CALM);                                  // reassure in the room
        ambientSet(AMB_CALM);                                 // back to normal
        buzzerSay(BUZZ_DOUBLE);                               // "silenced, confirmed"
        clearRemoteLeds = true;                               // clear every remote's latch too

        // A local silence must never be invisible to the caregiver.
        OutMsg m = {};                                        // queue the notice
        m.level = L_WARNING;                                  // not an emergency
        String body = msgLocalReset();                        // the wording
        strncpy(m.body, body.c_str(), sizeof(m.body) - 1);    // copy
        m.body[sizeof(m.body) - 1] = '\0';                    // guarantee termination; strncpy may not
        xQueueSend(qOutbound, &m, 0);                         // send it
      }
    } else if (rst > 50) {                                    // short press
      askStatus(0, 0, 20);                                    // blue blink
      vTaskDelay(pdMS_TO_TICKS(200));                         // brief flash
      askStatus(activeAlarm.active ? 25 : 0, activeAlarm.active ? 0 : 8, 0);
    }

        // Stack headroom. If this falls near zero the task is about to panic - far
    // better to see it in the log than to debug a corrupted backtrace.
    static uint32_t lastStackChk = 0;                       // last report
    if (millis() - lastStackChk > 60000UL) {                // once a minute
      lastStackChk = millis();                              // reset
      UBaseType_t hw = uxTaskGetStackHighWaterMark(NULL);   // words remaining
      if (hw < 512) diagLog("[IO] stack low: %u words free", hw);
    }

    voiceTick();                                             // drive playback, never blocks
    envTick();                                               // refresh temperature
    acTick();                                                // measure appliance current
    powerTick();                                             // AC mains present or not (voltage)
    ambientTick();                                           // animate the bar
    buzzerTick();                                            // step the buzzer pattern

    // The panel's own eyes. Independent of the ceiling node, so the system is
    // not blind if the remote drops off.
    if (doorTick()) {                                       // front door changed
      diagLog("[DOOR] front door %s", doorOpen ? "OPENED" : "closed");
      // A ROW IN THE RECORD FOR EVERY CHANGE (KNOWN_ISSUES E4, measured
      // 27 Sept: six days held one door opening). The door was only a column
      // on the once-a-minute rows, so a door opened and shut between two of
      // them never reached the card at all.
      {
        int hr, dw;                                         // logStamp fills these
        String ts = logStamp(&hr, &dw);
        logLine(ts + "," + hr + "," + dw + ",0,0,0,0," +
                (millis() - lastMotionAt) / 1000 + ",0,0," +
                String(envTempC(), 1) + "," + String(envHumidity(), 1) + "," +
                String(envHeatIndex(), 1) + "," + String(acCurrent(), 2) + "," +
                (powerPresent() ? 1 : 0) + "," + (motionRecent(30000) ? 1 : 0) + "," +
                (doorOpen ? 1 : 0) + ",door");
      }
      // Opening the door is a deliberate human act, so it counts as a sign of
      // life exactly like a button press. Closing it does not - the door can
      // swing shut on its own.
      if (doorOpen) watchNoteMotionFromIO();                // somebody did that

      // ---- Wandering watch (opt-in) --------------------------------------
      // For a household caring for someone with dementia. A plain door chime
      // would fire for every visitor; this reads the radar at the moment the
      // door opens and reports WHETHER ANYONE IS STILL INSIDE, which is the
      // only question the family actually needs answered.
      if (doorOpen && cfgBool("door.alert_enabled", false)) {
        static uint32_t lastDoorAlert = 0;                  // millis() of the last one
        uint32_t gap = (uint32_t)cfgInt("door.alert_gap_minutes", 5) * 60000UL;

        if (lastDoorAlert == 0 || millis() - lastDoorAlert > gap) {
          lastDoorAlert = millis();                         // start the cooldown
          // For the app's notifications. At the default level 2 a door alert
          // is a warning and never becomes the latched alarm, so a phone
          // watching only for alarms would miss it - and for a household that
          // has switched this on, a door opening needs attention now.
          {
            time_t now = time(nullptr);                     // when, for the app
            doorAlertAt = (now > 1700000000) ? (uint32_t)now : 0;
          }
          doorAlertSeq++;                                   // last: taskNet reads it

          // Ask the mesh what it can see right now. A node that has not
          // reported recently cannot be trusted either way, and the message
          // says so rather than guessing.
          bool inside = false, reporting = false;           // what we can tell
          for (uint8_t i = 0; i < MAX_NODES; i++) {         // every known node
            if (!nodes[i].used || !nodes[i].online) continue;   // skip silent ones
            reporting = true;                               // at least one is live
            if (nodes[i].present) inside = true;            // and sees somebody
          }
          if (motionRecent(60000UL)) {                      // the panel's own PIR
            reporting = true; inside = true;                // counts as inside
          }

          int lvl = cfgInt("door.alert_level", 2);          // 1, 2 or 3
          if (lvl < 1) lvl = 1;                             // clamp to the
          if (lvl > 3) lvl = 3;                             // three real levels
          String body = msgDoorOpened(inside, reporting);   // the wording

          if (lvl == 3) {                                   // treat as emergency
            if (!latchRequest) {                              // last request consumed
              strncpy(latchTitle, "Front door opened", sizeof(latchTitle) - 1);
              latchTitle[sizeof(latchTitle) - 1] = '\0';      // strncpy may not
              strncpy(latchBody, body.c_str(), sizeof(latchBody) - 1);
              latchBody[sizeof(latchBody) - 1] = '\0';        // strncpy may not
              latchRequest = true;                            // publish LAST
            }
            askStatus(25, 0, 0);                            // red - a local write
            ambientSet(AMB_ALARM);                          // and the room
          }

          // QUEUE IT. Do NOT call broadcastAll() from here.
          //
          // This runs in taskIO. broadcastAll() sends over TLS on whichever task
          // calls it, and taskNet is already polling Telegram once a second
          // through the SAME WiFiClientSecure and the same mbedTLS context.
          // Two tasks inside one TLS session corrupt each other's buffers - it
          // shows up as a mangled heap block somewhere else entirely, minutes
          // later or instantly.
          //
          // taskNet owns the Telegram client. Everything raised on core 1 goes
          // through this queue, exactly as the emergency button does below.
          OutMsg m = {};                                    // zero every field
          m.level = (Level)lvl;                             // severity
          strncpy(m.body, body.c_str(), sizeof(m.body) - 1);   // the wording
          m.body[sizeof(m.body) - 1] = '\0';                // strncpy may not
          if (xQueueSend(qOutbound, &m, 0) != pdTRUE) {     // hand to core 0
            diagLog("[DOOR] outbound queue full, alert dropped");
          } else {
            diagLog("[DOOR] wandering alert queued (level %d, %s inside)",
                    lvl, inside ? "someone" : "nobody");
          }
        } else {
          diagLog("[DOOR] opened again inside the quiet gap - not re-alerting");
        }
      }
    }

    if (motionTriggered()) {                                // movement at the panel
      watchNoteMotionFromIO();                              // report it; taskNet decides
      diagLog("[PIR] movement at the panel");      // visible on serial
    }

    // Gather the panel's state here, where all of it is in scope, and hand it
    // to the display as one struct.
    DispState ds;                                           // what to show
    ds.alarm   = activeAlarm.active;                        // emergency live
    ds.asking  = (watchState == W_ASKED);                   // check-in waiting
    ds.contact = false;                                     // until a node proves it
    ds.present = false;                                     // likewise
    for (uint8_t i = 0; i < MAX_NODES; i++) {               // every known node
      if (!nodes[i].used || !nodes[i].online) continue;     // skip dead slots
      ds.contact = true;                                    // at least one is alive
      if (nodes[i].present) ds.present = true;              // someone in view
    }
    ds.quietS = (millis() - lastMotionAt) / 1000;           // stillness so far
    ds.tempC  = envTempC();                                 // room temperature
    ds.hum    = envHumidity();                              // relative humidity
    ds.heatIdx = envHeatIndex();                            // what it feels like
    ds.wifi   = (WiFi.status() == WL_CONNECTED);            // Telegram reachable
    ds.net    = ds.wifi ? WiFi.SSID() : provSsid();         // on it, or trying it
    ds.demo   = anDemoLines(ds.demo1, ds.demo2, sizeof(ds.demo1));   // model demo mode
    dispShow(ds);                                           // draw it

    // Wi-Fi indicator: solid when online, slow blink while it keeps trying.
    // Deliberately readable from across the room without touching anything.
    if (WiFi.status() == WL_CONNECTED) {                    // link is up
      digitalWrite(PIN_WIFI_LED, HIGH);                     // solid
    } else {                                                // link is down
      digitalWrite(PIN_WIFI_LED, (millis() / 500) % 2);     // 1 Hz blink
    }
    logTick();                                               // batched SD writes
    if (wantStatus != shown) {                               // only when it changed
      setStatus(wantStatus >> 16, (wantStatus >> 8) & 0xFF, wantStatus & 0xFF);
      shown = wantStatus;                                    // remember
    }

    // The snapshot the phone app is served. Published from here, not from
    // taskNet, because this task runs at 50 Hz and makes no network calls -
    // and because everything it reads to build that snapshot has already been
    // read a few lines above to draw the OLED. It rate-limits itself to 1 Hz.
    apiPublishStatus();                                      // fresh, and cheap
    apiPublishHealth();                                      // slower, and bigger
    mqttNoteChanges();                                       // anything worth sending?

    vTaskDelay(pdMS_TO_TICKS(20));                            // 50 Hz
  }
}


// =============================================================================
//  SETUP
// =============================================================================
void setup() {
  diagBootCount++;                                            // survives a soft reset
  Serial.begin(115200);                                       // serial monitor
  delay(500);                                                 // let it settle
  diagLog("\n\n=== LifeSense - Main Gateway ===");

  // Why did we restart? The chip knows, and guessing at reboot causes wastes
  // days. BROWNOUT means power; watchdog or panic means code.
  esp_reset_reason_t why = esp_reset_reason();     // ask the hardware
  const char *reason = "unknown";                  // human-readable
  switch (why) {
    case ESP_RST_POWERON:  reason = "power on";              break;
    case ESP_RST_BROWNOUT: reason = "BROWNOUT - supply sag";  break;
    case ESP_RST_PANIC:    reason = "PANIC - crash";          break;
    case ESP_RST_TASK_WDT: reason = "TASK WATCHDOG";          break;
    case ESP_RST_INT_WDT:  reason = "INTERRUPT WATCHDOG";     break;
    case ESP_RST_SW:       reason = "software restart";       break;
    case ESP_RST_EXT:      reason = "external reset pin";     break;
    default: break;                                // leave as unknown
  }
  diagLog("[BOOT] reset reason: %s", reason);      // mirrored to /serial
  diagLog("[BOOT] free heap %u", ESP.getFreeHeap());
  // The 8 MB of external RAM on the N16R8. Checked, not assumed: the build is
  // configured to boot WITHOUT it if the chip does not answer, so the only
  // proof it is there is asking at run time. The diary compressor lives in it.
  if (psramFound()) {
    diagLog("[BOOT] PSRAM %u KB, %u KB free",
            ESP.getPsramSize() / 1024, ESP.getFreePsram() / 1024);
  } else {
    diagLog("[BOOT] no PSRAM - diary compression from away is unavailable");
  }

  statusLed.begin();                                          // init LED driver
  statusLed.setBrightness(40);                                // dim
  setStatus(0, 0, 20);                                        // blue: starting

  pinMode(PIN_EMERGENCY, INPUT_PULLUP);                       // idle high
  pinMode(PIN_RESET, INPUT_PULLUP);                           // idle high
  // Buttons have no handshake - a switch cannot be interrogated. Declaring them
  // at the pinMode is the honest maximum: "fitted and configured", upgraded to
  // a real proof of life by stAlive() the first time one is pressed.
  stSet(ST_BTN, ST_OK, "2 fitted");                           // emergency + reset
  pinMode(PIN_WIFI_LED, OUTPUT);                              // Wi-Fi indicator
  digitalWrite(PIN_WIFI_LED, LOW);                            // off until connected

  if (!storageBegin()) {                                      // mount LittleFS
    setStatus(25, 0, 0);                                      // red: fatal
    while (true) delay(1000);                                 // stop here
  }
  // SD FIRST, before the configuration is read. Internal flash is where the
  // settings live, but if it has been reformatted after a power cut the only
  // surviving copy is on the card - and it cannot be read from a card that has
  // not been mounted yet.
  logBegin();                                                 // SD card; not fatal if absent

  bool cfgHealthy = loadJson(CONFIG_PATH, cfgDoc);            // the normal path
  if (!cfgHealthy) {                                          // flash came up empty
    diagLog("[CFG] no configuration in flash - looking for a backup");
    if (settingsRestore() && loadJson(CONFIG_PATH, cfgDoc)) { // the card had one
      cfgHealthy = true;                                      // recovered
      diagLog("[CFG] settings recovered from the SD card");
    } else {
      diagLog("[CFG] no backup either - writing defaults");
      writeDefaultConfig();                                   // start clean
    }
  }
  // A config written by an earlier build will not have newer keys, and cfgSet()
  // deliberately refuses to create them - so the setting cannot be reached from
  // the menu or the app, and the only symptom is a refusal with no reason.
  //
  // This used to be a hand-written block per key. It was written twice and
  // missed the third time, which is how the entire api section - including the
  // key that decides whether the panel answers from outside the house - came to
  // be invisible on a panel that had been running since before it existed.
  // Driving it from the defaults means there is no fourth time.
  if (cfgAddMissingKeys()) {                                  // added some
    diagLog("[CFG] settings new in this build were added - check /get");
  }

  // Settings that an older build stored as the WRONG TYPE. Adding a missing key
  // is not enough: a key that is present but holds a string where a boolean
  // belongs is worse than one that is absent, because everything downstream
  // reads it without complaint and gets the wrong answer. See cfgRepairTypes().
  if (cfgRepairTypes()) {                                     // found and fixed some
    diagLog("[CFG] settings of the wrong type were repaired - check /get");
  }
  if (cfgDoc["door"]["alert_enabled"].isNull()) {             // added for wandering watch
    cfgDoc["door"]["alert_enabled"] = false;                  // opt in per household
    cfgDoc["door"]["alert_level"] = 2;                        // warning, so SMS goes too
    cfgDoc["door"]["alert_gap_minutes"] = 5;                  // repeat suppression
    saveJson(CONFIG_PATH, cfgDoc);                            // persist it
    diagLog("[FS] added the door section");                   // note it
  }
  // Resending unanswered alarms is a household's choice, off until turned on,
  // and the fall tone sounds for a set time rather than for ever (D5).
  if (cfgDoc["alerts"]["resend"].isNull()) {                  // added 27 Sept
    cfgDoc["alerts"]["resend"] = false;                       // opt in per household
    saveJson(CONFIG_PATH, cfgDoc);
    diagLog("[FS] added alerts.resend (off)");
  }
  if (cfgDoc["alerts"]["beep_seconds"].isNull()) {            // added 27 Sept
    cfgDoc["alerts"]["beep_seconds"] = 120;                   // two minutes of tone
    saveJson(CONFIG_PATH, cfgDoc);
    diagLog("[FS] added alerts.beep_seconds");
  }
  if (cfgDoc["voice"]["volume"].isNull()) {                   // was compiled in
    cfgDoc["voice"]["volume"] = 25;                           // 0-30, room-size setting
    saveJson(CONFIG_PATH, cfgDoc);                            // persist it
    diagLog("[FS] added voice.volume");                       // note it
  }
  if (cfgDoc["logging"]["snapshot_seconds"].isNull()) {       // was compiled in
    cfgDoc["logging"]["snapshot_seconds"] = 60;               // 20 for compressed runs
    saveJson(CONFIG_PATH, cfgDoc);                            // persist it
    diagLog("[FS] added logging.snapshot_seconds");           // note it
  }
  if (cfgDoc["ac"]["min_amps"].isNull()) {                    // "in use" is now judged in amps
    cfgDoc["ac"]["min_amps"] = 0.5;                           // no cooking appliance is under this
    cfgDoc["ac"].as<JsonObject>().remove("present_counts");   // the raw-count threshold it replaces
    saveJson(CONFIG_PATH, cfgDoc);                            // persist it
    diagLog("[FS] ac.min_amps added, present_counts retired");
  }

  if (cfgDoc["model"]["learning"].isNull()) {                 // added 27 Sept, item 3
    cfgDoc["model"]["learning"] = false;                      // off until after the demo
    saveJson(CONFIG_PATH, cfgDoc);                            // persist it
    diagLog("[FS] added model.learning");                     // note it
  }
  if (cfgDoc["env"]["temp_offset_tenths"].isNull()) {         // added 28 Sept
    cfgDoc["env"]["temp_offset_tenths"] = 0;                  // set against a thermometer
    saveJson(CONFIG_PATH, cfgDoc);
    diagLog("[FS] added env.temp_offset_tenths");
  }
  if (cfgDoc["model"]["demo"].isNull()) {                     // added 27 Sept, item 4
    cfgDoc["model"]["demo"] = false;                          // the app starts and ends it
    cfgDoc["model"]["demo_start_hour"] = 6;                   // the virtual clock's first hour
    saveJson(CONFIG_PATH, cfgDoc);
    diagLog("[FS] added model.demo");
  }

  if (cfgDoc["alerts"]["sms_min_level"].isNull()) {           // added after first release
    cfgDoc["alerts"]["sms_min_level"] = 2;                    // warnings and above
    saveJson(CONFIG_PATH, cfgDoc);                            // persist it
    diagLog("[FS] added alerts.sms_min_level");    // note it
  }

  voiceBegin();                                               // DFPlayer; not fatal if absent
  usersLoad();                                                // .usr files + map
  adminBegin();                                               // the administrator list,
                                                              // before any task can ask

  // Recipients live in the same flash as the configuration, so they are lost in
  // the same event. An empty list is silent: alerts would simply reach nobody.
  if (tgCount == 0 && smsCount == 0) {                        // nobody at all
    diagLog("[USR] no recipients - looking for a backup");
    if (settingsRestore()) {                                  // the card had them
      usersLoad();                                            // read them again
      diagLog("[USR] recipients recovered: %d Telegram, %d SMS", tgCount, smsCount);
    }
  }

  envBegin();                                                 // clock first, so time is real early
  ambientBegin();                                             // ambient bar, before any task can tick it
  dispBegin();                                                // OLED, after Wire is up
  motionBegin();                                              // PIR, starts its warm-up
  // ---- Wi-Fi setup portal ------------------------------------------------
  // Checked here: config.json is loaded, so credentials can be saved, and this
  // is still before any network or task exists.
  //
  // Two ways in, and one deliberate way NOT in - see the table in Provision.h.
  bool held = provRequested(PIN_RESET);                       // held for 3 s
  bool firstRun = !provConfigured();                          // no network ever chosen

  if (held || firstRun) {
    if (firstRun && !held) {                                  // nothing to lose
      diagLog("[PROV] no network configured - opening setup");
    }
    if (dispReady) {                                          // tell the person
      oled.clearDisplay();                                    // blank it
      oled.setTextSize(1);                                    // small text
      oled.setCursor(0, 8);                                   // near the top
      oled.println(" Wi-Fi setup mode");                      // what is happening
      oled.println("");                                       // spacer
      oled.println(" Join Wi-Fi:");                           // instructions
      oled.println(" LifeSense-Setup");                       // the AP name
      oled.println(" pass: lifesense");                       // the AP password
      oled.display();                                         // push it
    }
    // On a first run, a timeout returns here and the unit monitors offline.
    // On a button hold it reboots, because a network was already working.
    provRun(firstRun && !held);                               // blocks
  }

  buzzerBegin();                                              // silent from boot
  doorBegin();                                                // front door reed switch
  smsBegin();                                                 // GSM task, not fatal if absent
  acBegin();                                                  // AC Current Transformer (current)
  powerBegin();                                               // mains presence relay (voltage)

  // BOUNDED. The system must reach "ready" whether or not there is a network -
  // sensing, ESP-NOW, voice, the LED and the SD log all work without one. Only
  // Telegram needs internet, and taskNet retries in the background forever.
  esp_log_level_set("wifi", ESP_LOG_NONE);                    // silence IDF's reconnect noise

  // ---------------------------------------------------------------------------
  //  THE PANEL'S OWN WI-FI, so the app works with no router at all.
  //
  //  The household this is for may lose their internet, their router, or both,
  //  and a child standing in the same room should still be able to open the app
  //  and see how their parent is. Joining "LifeSense-Panel" reaches the panel
  //  directly - no router, no internet, no infrastructure of any kind. The API
  //  listens on 0.0.0.0, so the same endpoints answer on both interfaces
  //  without a line of extra code.
  //
  //  AP_STA, NOT AP. The panel still joins the household network for Telegram
  //  and NTP; the access point is an addition, not a replacement.
  //
  //  THE CHANNEL IS THE THING THAT CAN BREAK THE MESH.
  //
  //  One radio serves Wi-Fi and ESP-NOW, so the access point cannot sit on a
  //  channel of its own choosing - it would drag the radio there and the
  //  ceiling node, listening on 11, would simply stop being heard. Falls would
  //  go undetected and nothing would say so. The AP is therefore created on
  //  MESH_CHANNEL, the same constant the remotes use.
  //
  //  Created BEFORE WiFi.begin() on purpose. With no station connection the AP
  //  honours the channel it is given, which is the case that matters - no
  //  router means nothing else is choosing one. Once the station does
  //  associate, the driver moves BOTH interfaces to the router's channel and
  //  meshNoteChannel() notices; that is correct and already handled, and it is
  //  why the router is specified as locked to channel 11 rather than Auto.
  // ---------------------------------------------------------------------------
  WiFi.mode(WIFI_AP_STA);                                     // both at once
  if (cfgBool("api.ap_enabled", true)) {                      // household can turn it off
    String apName = cfgStr("api.ap_name", "LifeSense-Panel"); // what they look for
    String apPass = cfgStr("api.ap_pass", "lifesense");       // WPA2 needs 8+
    if (apPass.length() < 8) {                                // WPA2 would silently
      diagLog("[AP] password shorter than 8 characters - the network would be "
              "OPEN. Using the default instead.");            // fail open, so say so
      apPass = "lifesense";                                   // never open by accident
    }
    // HOW MANY PHONES AT ONCE. The Arduino default is FOUR - not a number
    // anybody chose, just the default - and four is short for a defence panel
    // handing phones around. Clamped to the driver's ceiling of ten.
    int apMax = cfgInt("api.ap_max_clients", 8);              // from config
    if (apMax < 1) apMax = 1;                                 // nonsense guard
    if (apMax > 10) apMax = 10;                               // driver ceiling

    // Tried at the configured size, and RETRIED AT THE DEFAULT if that fails.
    // A value the driver will not accept must not be able to leave the
    // household with no access point at all - losing the extra capacity is a
    // disappointment, losing the whole direct path is a fault.
    bool up = WiFi.softAP(apName.c_str(), apPass.c_str(), MESH_CHANNEL, 0, apMax);
    if (!up && apMax != 4) {                                  // refused that size
      diagLog("[AP] the driver refused %d clients - falling back to 4", apMax);
      apMax = 4;                                              // the known-good value
      up = WiFi.softAP(apName.c_str(), apPass.c_str(), MESH_CHANNEL, 0, apMax);
    }

    if (up) {
      apMaxClients = apMax;                                   // what we actually got
      diagLog("[AP] '%s' on channel %d, panel at %s, up to %d phones",
              apName.c_str(), MESH_CHANNEL,
              WiFi.softAPIP().toString().c_str(), apMax);      // 192.168.4.1
      if (apPass == "lifesense") {                            // shipped default
        diagLog("[AP] still using the default password - change api.ap_pass");
      }
    } else {
      diagLog("[AP] failed to start - the app will need the household Wi-Fi");
    }
  } else {
    diagLog("[AP] disabled in config (api.ap_enabled)");       // deliberate, not broken
  }

  WiFi.setAutoReconnect(true);                                // keep trying on its own

  // WHY THE LINK WENT DOWN, in the panel's own log. The ESP32 core knows the
  // reason for every disconnect, but prints it only in a debug build - so a
  // panel that kept dropping off a phone hotspot could say only "retry 11",
  // and nobody could tell a hotspot that had moved to 5 GHz from a password
  // it no longer accepted. The reason is stored here and logged by taskNet.
  // Only a byte is written: this runs on the core's event task.
  WiFi.onEvent([](arduino_event_id_t, arduino_event_info_t info) {
    uint8_t r = info.wifi_sta_disconnected.reason;
    // 36 is the panel's OWN doing: the core's auto-reconnect cancels each
    // failed attempt before starting the next, and that cancellation arrives
    // as a second event in the same second as the real one. Measured on
    // 25 Sept - "201, then 36" every three seconds. Keeping it would hide
    // the reason that matters behind one that never does.
    if (r == WIFI_REASON_STA_LEAVING) return;
    wifiLastReason = r;
    // Every refusal, as it happens - not just the last one. diagLog() is safe
    // from any task: it formats on the caller's stack and only copies into
    // the log under a lock.
    diagLog("[WIFI] refused or dropped: reason %u, %s", (unsigned)r,
            wifiReasonWords(r));
  }, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);

  // And every time it gets IN, with the network's channel and security: a
  // phone hotspot picks both itself, and either can be the reason it will
  // not keep the panel.
  WiFi.onEvent([](arduino_event_id_t, arduino_event_info_t info) {
    diagLog("[WIFI] joined, channel %u, security type %u",
            (unsigned)info.wifi_sta_connected.channel,
            (unsigned)info.wifi_sta_connected.authmode);
  }, ARDUINO_EVENT_WIFI_STA_CONNECTED);

  // Credentials come from config.json and nowhere else. None in the source.
  String wSsid = provSsid();                                  // chosen network
  String wPass = provPass();                                  // its password
  if (wSsid.length()) {                                       // a network is set
    diagLog("[WIFI] using SSID '%s'", wSsid.c_str());         // visible in /serial
    WiFi.begin(wSsid.c_str(), wPass.c_str());                 // start connecting
  } else {                                                    // nothing chosen
    diagLog("[WIFI] no network configured - hold the silence button at boot to set one");
    stSet(ST_WIFI, ST_ABSENT, "not set up");                  // declared absence
  }

  // MODEM SLEEP OFF. This one line is the difference between a stable link and
  // a connection that drops every twenty seconds.
  //
  // When associated, the ESP32 sleeps its radio between AP beacons to save
  // power. ESP-NOW needs the radio awake to hear the remote node, so the two
  // fight: beacons get missed, the access point decides the client is gone, and
  // the link flaps. A domestic router is forgiving enough to hide it; a phone
  // hotspot is not, which is why this only appeared once the unit was moved.
  //
  // The cost is roughly 20-30 mA. On a mains-fed panel with battery backup that
  // is a fair trade for a link that stays up.
  WiFi.setSleep(false);                                       // keep the radio awake
  Serial.print("[WIFI] connecting");               // progress

  for (int i = 0; i < 30 && WiFi.status() != WL_CONNECTED; i++) {   // 15 s ceiling
    delay(500);                                               // yields
    Serial.print(".");                             // one dot per try
  }

  if (WiFi.status() == WL_CONNECTED) {                        // we got a network
    diagLog("\n[WIFI] %s  RSSI %d dBm",               // report it
                  WiFi.localIP().toString().c_str(), WiFi.RSSI());
  } else {                                                    // no network
    diagLog("\n[WIFI] NOT AVAILABLE - continuing offline");
    diagLog("[WIFI] Telegram is unavailable; everything else runs normally");
  }

  // NO NETWORK CALLS IN setup(). NONE.
  // configTime() and the blocking NTP wait used to live here. With the router
  // up but the WAN down - the exact state a damaged line produces - that path
  // put the gateway into a reboot loop, taking sensing, logging, the mesh and
  // SMS down with it. A clock refinement must never be able to do that.
  //
  // The DS3231 has already seeded the system clock a few lines above, so every
  // timestamp is real from this point on with or without internet. NTP is now
  // requested once from taskNet, in the background, only when Wi-Fi is up, and
  // its failure costs nothing but a slightly stale clock.
  diagLog("[TIME] clock from RTC; NTP will refine it in the background");

  meshBegin();               // ESP-NOW, after Wi-Fi so the channel is settled

  // The phone app talks to this. Started here, beside the mesh, because both
  // are ways in and a failure in either should be visible in the same part of
  // the boot log. Binding with no network is harmless - it simply never hears
  // anything until an address arrives.
  apiBegin();                // JSON on port 80, served from taskNet
  learnApiBegin();           // and the model's two buttons, /api/model

  secured.setInsecure();     // TODO: pin the Telegram root cert before deployment
  secured.setTimeout(5);     // seconds - never let a stalled TLS send hang

  // The library parses each incoming update into a buffer of this size and,
  // if the update does not fit, returns 0 WITHOUT advancing the offset - so the
  // same oversized update is fetched on every poll and every later command is
  // stuck behind it. A callback query carries the whole message it came from,
  // including its inline keyboard; the Settings menus are large enough to blow
  // the 1500-byte default. Give it room.
  bot.maxMessageLength = 6144;                                 // bytes

  // First component sweep, BEFORE the tasks start. stProbe() touches I2C and the
  // SD card, both of which taskIO owns exclusively once it is running - calling
  // it afterwards was a race I introduced. From here on only taskIO probes.
  // Keep a copy of a healthy setup on the card. Once per boot, and only when
  // the configuration was genuinely there - so a boot that fell back to
  // defaults can never overwrite a good backup with an empty one.
  if (cfgHealthy) settingsBackup();                           // belt and braces

  stProbe();                                                  // first sweep

  qOutbound = xQueueCreate(8, sizeof(OutMsg));                // the only queue

  // SETUP DOES NO NETWORK I/O.
  // This used to call bot.sendMessage() here. Associating with the router is not
  // the same as having internet: with the router up and the WAN down, every DNS
  // lookup fails, and a failure inside the TLS/DNS path during setup() takes the
  // whole device into a boot loop - sensing, logging and SMS included. That is
  // the Tier 1 state the paper claims to survive, so it must not be fatal.
  // Build the notice now; taskNet sends it when, and if, Telegram is reachable.
  bootNotice  = "*System started*\n\n";                            // header
  bootNotice += "Home: " + cfgStr("system.site_name", "Home") + "\n";    // where
  bootNotice += "IP: " + WiFi.localIP().toString() + "\n";               // for later
  bootNotice += "Recipients: " + String(tgCount) + " Telegram, ";        // counts
  bootNotice += String(smsCount) + " SMS\n\n";                           // counts
  bootNotice += "Monitoring is active. Send /menu to begin.";            // next step

  // 32768, raised from 20480 on 30 Aug 2026 after a heap-corruption panic during
  // a Telegram send. FreeRTOS task stacks are allocated ON THE HEAP, so a task
  // that overruns its stack writes straight into neighbouring heap blocks and
  // corrupts them - which is what "CORRUPT HEAP: Bad head ... Expected
  // 0xabba1234" reports, one free() later and nowhere near the real culprit.
  // An mbedTLS handshake is among the most stack-hungry things this chip does,
  // and 20 KB was marginal for it. taskIO hit the same wall at 3072 and is now
  // at 10240; this is the same lesson on the other core.
  // Check "taskNet stack" in /diag: if it now reports MORE than 3072 words free
  // the old 20480 was genuinely too small, and this was the bug.
  // The Isolation Forest: score the pipeline's test vector and compare it
  // with the PC's answer. OK on /status only if they agree - the proof that
  // the panel runs the model that was trained, not merely that a file exists.
  // BEFORE the tasks start, because taskNet scores with it. The learning half
  // (Learn.h) starts on taskNet's first pass, since it writes FFat.
  anomalyBegin();

  xTaskCreatePinnedToCore(taskNet, "T_Net", 32768, NULL, 3, &hTaskNet, 0);  // core 0
  // 3072 was sized when taskIO only read two buttons. It now drives voice, the
  // ambient bar, the buzzer, the OLED, PIR, door, AC sampling, mains sensing and
  // SD writes, and String building is expensive on the stack. It overflowed and
  // panicked with a stack canary trip.
  xTaskCreatePinnedToCore(taskIO,  "T_IO",  10240, NULL, 5, &hTaskIO, 1);  // core 1

  setStatus(0, 8, 0);                                         // green: ready
  diagLog("[MEM] heap %u KB at start of run",                 // the baseline figure
          (unsigned)(ESP.getFreeHeap() / 1024));              // compare later lines to this
  diagLog("=== ready ===");                        // mirrored for /serial

}


// =============================================================================
//  LOOP - deliberately empty. All work happens in the two tasks.
// =============================================================================
void loop() {
  vTaskDelay(pdMS_TO_TICKS(1000));                            // idle
}
