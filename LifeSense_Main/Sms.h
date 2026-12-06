// =============================================================================
//  Sms.h - SIM800L SMS fallback.
//
//  WHY THIS EXISTS:
//  Telegram needs the internet. SMS needs only the cellular network. They fail
//  independently, which is the point: a household whose broadband is down still
//  gets the alert. This is the concrete answer to "reliability during ISP
//  outages" in Objective 4.
//
//  ITS OWN TASK, ON PURPOSE:
//  Sending one message takes seconds and can take up to a minute if the network
//  is slow. taskNet must not wait for that - it owns the Telegram client and
//  drains the mesh queue. taskIO must not wait either; it reads the emergency
//  button. So SMS gets a dedicated task and a queue, and blocking inside it is
//  harmless.
//
//  TWO-WAY, SINCE 25 SEPTEMBER 2026:
//  A relative with no internet can text the panel INFO (is it working, and how
//  is she?), ACK (I am responding) or HELP. Only numbers on the SMS list are
//  answered; a stranger gets silence, because every reply costs load and says
//  who lives there. This file only reads the texts - see smsHandleInbox() in
//  the .ino for what is done with them.
//
//  WIRING: 5VIN from the buck at 5.0 V, VDD to 3.3 V (level reference only),
//  GPIO 17 -> module RXD, GPIO 18 <- module TXD, 1000 uF at the module.
// =============================================================================

#pragma once                                       // include once per build
#include <Arduino.h>                               // core types
#include "Users.h"                                 // smsUsers[], smsCount

#define GSM_TX      17                             // ESP32 transmits -> module RXD
#define GSM_RX      18                             // ESP32 receives  <- module TXD
#define GSM_BAUD    9600                           // SIM800L default
// 161: one SMS carries 160 plain characters, plus the closing zero. It was 140,
// which is a Twitter number, not an SMS one - and the INFO reply needs the room.
#define SMS_MAX_LEN 161                            // one message, no concatenation
#define SMS_QUEUE   6                              // pending messages held in RAM

// ---- two-way: texts TO the panel --------------------------------------------
// ANSWERED THE MOMENT IT ARRIVES. The module is set with AT+CNMI=2,1: it keeps
// each incoming text on the SIM and at once announces it on the serial line -
//   +CMTI: "SM",3
// - which this task is listening for whenever it is not busy sending. The
// notice starts the inbox read immediately, so a reply goes out as fast as the
// network can carry it.
//
// Only the NOTICE is pushed, never the text itself, so nothing long can land
// in the middle of an alert being sent: at worst a one-line notice does, and
// every place this task reads from the modem checks what it read for one
// (smsNoteUrc). A notice lost anyway - the module can drop one while busy - is
// caught by a slow safety look at the inbox every SMS_INBOX_MS.
#define SMS_INBOX_MS 60000UL                       // safety look, not the main path
// A SIM800L takes 10-60 s to find the network after power-on. Until this has
// passed, "not registered" means "still searching", not a fault.
#define SMS_REGISTER_GRACE_MS 180000UL
#define SMS_CHECK_MS          120000UL             // re-check while registered
#define SMS_CHECK_SEARCH_MS    15000UL             // re-check while not
#define SMS_IN_QUEUE 4                             // read, waiting for taskNet
#define SMS_IN_LEN   32                            // a command is one word

struct SmsIn {
  char from[20];                                   // +639XXXXXXXXX, as the network gave it
  char text[SMS_IN_LEN];                           // the start of what they wrote
};
static QueueHandle_t qSmsIn = NULL;                // taskSms -> taskNet
static uint32_t smsInCount = 0;                    // texts read from the SIM
static bool smsInboxPending = false;               // a +CMTI notice was seen; taskSms only

// Anything read from the modem may carry a new-text notice, wherever in this
// file it was read. Noticed here, acted on by the task loop.
static void smsNoteUrc(const String &got) {
  if (got.indexOf("+CMTI:") >= 0) smsInboxPending = true;
}

// Empty the serial buffer before a command - but LOOK at what is thrown away
// first. It used to be discarded unread, which is exactly where a notice that
// arrived between two commands would have been lost.
static void smsFlushInput() {
  String junk;
  while (Serial1.available()) junk += (char)Serial1.read();
  smsNoteUrc(junk);
}

struct SmsMsg {
  char to[20];                                     // +639XXXXXXXXX
  char body[SMS_MAX_LEN];                          // the text
};

static QueueHandle_t qSms = NULL;                  // any task -> taskSms
static bool smsReady = false;                      // module answered at boot
static bool smsRegistered = false;                 // network registration seen
static uint32_t smsSent = 0;                       // delivered this session
static uint32_t smsFailed = 0;                     // rejected or timed out
static int smsSignal = 0;                          // last CSQ reading


// -----------------------------------------------------------------------------
//  Send one AT command and wait for OK. Only ever called from taskSms.
// -----------------------------------------------------------------------------
static bool smsAt(const char *cmd, uint32_t waitMs, String *reply = nullptr) {
  smsFlushInput();      // clear anything stale
  Serial1.print(cmd);                              // the command
  Serial1.print("\r\n");                           // terminate it

  String got;                                      // collect the answer
  uint32_t t0 = millis();                          // start the clock
  while (millis() - t0 < waitMs) {                 // bounded wait
    while (Serial1.available()) got += (char)Serial1.read();
    if (got.indexOf("OK") >= 0) break;             // success
    if (got.indexOf("ERROR") >= 0) break;          // failure
    vTaskDelay(pdMS_TO_TICKS(10));                 // yield, never spin
  }
  smsNoteUrc(got);                                 // a notice may have come with it
  if (reply) *reply = got;                         // hand it back if wanted
  return (got.indexOf("OK") >= 0);                 // true only on OK
}


// -----------------------------------------------------------------------------
//  Ask the module how it is doing. Updates the status flags for /status.
// -----------------------------------------------------------------------------
static void smsCheckNetwork() {
  String r;                                        // the reply

  if (smsAt("AT+CREG?", 3000, &r)) {               // registration state
    // 0,1 is registered at home; 0,5 is registered while roaming.
    smsRegistered = (r.indexOf(",1") >= 0) || (r.indexOf(",5") >= 0);
  }
  if (smsAt("AT+CSQ", 3000, &r)) {                 // signal quality
    int p = r.indexOf("+CSQ: ");                   // find the value
    if (p >= 0) smsSignal = r.substring(p + 6).toInt();   // 0-31, 99 = none
  }
}

// -----------------------------------------------------------------------------
//  Put the latest reading on the health register. Called after EVERY check.
//
//  This used to happen once, about 6 s after power-on - before the module had
//  found the network - so the register said "FAULT, NO NETWORK" all day while
//  texts were going out (21-22 Oct). The 2-minute checks updated the flag that
//  /status reads, but never the register the app shows.
//
//  Three outcomes: registered is OK; not registered within the first few
//  minutes is "quiet" (still searching); not registered after that is a FAULT,
//  because then it is a real gap in the SMS path.
// -----------------------------------------------------------------------------
static uint32_t smsReadyAt = 0;                    // millis() when the module answered

static void smsReportHealth() {
  const bool young = millis() - smsReadyAt < SMS_REGISTER_GRACE_MS;
  char sb[24];                                     // scratch for the detail
  snprintf(sb, sizeof(sb), "%s, CSQ %d",
           smsRegistered ? "registered" : (young ? "searching" : "NO NETWORK"), smsSignal);
  stSet(ST_GSM, smsRegistered ? ST_OK : (young ? ST_STALE : ST_FAIL), sb);
}


// -----------------------------------------------------------------------------
//  Actually send one message. Blocking, but only inside taskSms.
// -----------------------------------------------------------------------------
static bool smsDeliver(const SmsMsg &m) {
  if (!smsAt("AT+CMGF=1", 3000)) return false;     // text mode

  smsFlushInput();      // clear the buffer
  Serial1.printf("AT+CMGS=\"%s\"\r\n", m.to);      // open the message

  String prompt;                                   // wait for '>'
  uint32_t t0 = millis();                          // clock
  while (millis() - t0 < 10000) {                  // up to 10 s
    while (Serial1.available()) prompt += (char)Serial1.read();
    if (prompt.indexOf('>') >= 0) break;           // got it
    vTaskDelay(pdMS_TO_TICKS(10));                 // yield
  }
  smsNoteUrc(prompt);                              // a notice may have come with it
  if (prompt.indexOf('>') < 0) {                   // never arrived
    diagLog("[SMS] no prompt from the module");
    return false;                                  // give up on this message
  }

  Serial1.print(m.body);                           // the text
  Serial1.write(26);                               // Ctrl+Z ends the message

  String result;                                   // the network's answer
  t0 = millis();                                   // restart the clock
  while (millis() - t0 < 60000) {                  // sending can be slow
    while (Serial1.available()) result += (char)Serial1.read();
    smsNoteUrc(result);                            // a text can arrive mid-send
    if (result.indexOf("+CMGS:") >= 0) return true;    // accepted
    if (result.indexOf("ERROR") >= 0) break;       // rejected
    vTaskDelay(pdMS_TO_TICKS(20));                 // yield
  }
  diagLog("[SMS] send failed or timed out");
  return false;                                    // caller counts it
}


// -----------------------------------------------------------------------------
//  Send a command whose answer is several lines long, and collect all of it.
//  Only ever called from taskSms.
//
//  smsAt() stops at the first "OK" it sees, which is right for a one-line
//  answer and wrong for an inbox listing: somebody can text the word "OK", and
//  it would end the listing halfway. So this waits for the answer to END in
//  OK - and then for the line to go quiet, because at 9600 baud a message body
//  of "OK" briefly looks like the end too.
// -----------------------------------------------------------------------------
static String smsAtCollect(const char *cmd, uint32_t waitMs) {
  smsFlushInput();      // clear anything stale
  Serial1.print(cmd);                              // the command
  Serial1.print("\r\n");                           // terminate it
  String got;                                      // collect the answer
  uint32_t t0 = millis(), lastByte = millis();     // two clocks
  while (millis() - t0 < waitMs) {                 // bounded wait
    while (Serial1.available()) {                  // take what has arrived
      got += (char)Serial1.read();
      lastByte = millis();                         // and when
    }
    bool ended = got.endsWith("\r\nOK\r\n") || got.indexOf("ERROR") >= 0;
    if (ended && millis() - lastByte > 200) break; // ended, and stayed ended
    vTaskDelay(pdMS_TO_TICKS(10));                 // yield, never spin
  }
  smsNoteUrc(got);                                 // one more may have arrived meanwhile
  return got;
}

// -----------------------------------------------------------------------------
//  Look in the SIM's inbox, hand every text to taskNet, and delete it.
//  Only ever called from taskSms.
//
//  In text mode one listed message is two lines:
//    +CMGL: 3,"REC UNREAD","+639171234567","","26/09/25,07:42:10+32"
//    INFO
//  The number is the second quoted field; the body is the next line.
//
//  DELETED ONLY ONCE IT IS SAFELY QUEUED. If taskNet's queue is full, the text
//  stays on the SIM and is read again on the next look - late, never lost.
//  Nothing is decided here: who sent it and what to do about it is taskNet's
//  business, because the answer involves the recipient list, the alarm and
//  Telegram, all of which taskNet owns.
// -----------------------------------------------------------------------------
static void smsReadInbox() {
  if (!smsAt("AT+CMGF=1", 3000)) return;           // text mode
  String r = smsAtCollect("AT+CMGL=\"ALL\"", 8000);    // every stored text
  int at = 0;                                      // where we are in the listing
  while ((at = r.indexOf("+CMGL: ", at)) >= 0) {   // the next message
    int eol = r.indexOf("\r\n", at);               // end of its header line
    if (eol < 0) break;                            // cut off; next look
    String head = r.substring(at + 7, eol);        // 3,"REC UNREAD","+639...",...
    int idx = head.toInt();                        // its slot on the SIM

    int q1 = head.indexOf('"');                    // the quoted fields
    int q2 = head.indexOf('"', q1 + 1);            // status is the first,
    int q3 = head.indexOf('"', q2 + 1);            // the sender the second
    int q4 = head.indexOf('"', q3 + 1);
    String from = (q3 >= 0 && q4 > q3) ? head.substring(q3 + 1, q4) : "";

    int bodyEnd = r.indexOf("\r\n", eol + 2);      // one line of body is plenty
    String body = (bodyEnd > 0) ? r.substring(eol + 2, bodyEnd) : r.substring(eol + 2);
    at = (bodyEnd > 0) ? bodyEnd : r.length();     // carry on after it

    SmsIn in = {};                                 // zero every field
    strncpy(in.from, from.c_str(), sizeof(in.from) - 1);
    strncpy(in.text, body.c_str(), sizeof(in.text) - 1);
    if (xQueueSend(qSmsIn, &in, 0) != pdTRUE) break;   // full: leave it on the SIM
    smsInCount++;                                  // one more read

    char del[24];                                  // and only now remove it
    snprintf(del, sizeof(del), "AT+CMGD=%d", idx);
    if (!smsAt(del, 5000)) diagLog("[SMS] could not delete text %d", idx);
  }
}


// -----------------------------------------------------------------------------
//  The SMS task. Owns Serial1 and the module completely.
// -----------------------------------------------------------------------------
static void taskSms(void *pv) {
  Serial1.begin(GSM_BAUD, SERIAL_8N1, GSM_RX, GSM_TX);   // module side
  vTaskDelay(pdMS_TO_TICKS(6000));                 // the module needs time to boot

  for (int i = 0; i < 5 && !smsReady; i++) {       // a few attempts
    smsReady = smsAt("AT", 2000);                  // does it answer at all
    if (!smsReady) vTaskDelay(pdMS_TO_TICKS(2000));    // wait and retry
  }

  if (!smsReady) {                                 // no module fitted or it failed
    diagLog("[SMS] module not responding - running without SMS");
    // Not fitted vs faulty matters. The module is deliberately unpowered during
    // bench work, so this reads as a declared absence rather than a red cross.
    stDeclareAbsent(ST_GSM, "not powered");        // see the note in /status
  } else {
    smsAt("AT+CMEE=2", 2000);                      // verbose errors in the log
    // 2,1: keep each text on the SIM and announce it at once with +CMTI. See
    // the note at SMS_INBOX_MS for why the notice, and not the text itself.
    smsAt("AT+CNMI=2,1,0,0,0", 2000);
    smsInboxPending = true;                        // texts sent while we were off
    smsReadyAt = millis();                         // the grace period starts here
    smsCheckNetwork();                             // first status read
    smsReportHealth();                             // honest either way
    diagLog("[SMS] ready, registered %s, signal %d",
                  smsRegistered ? "yes" : "no", smsSignal);
  }

  uint32_t lastCheck = millis();                   // network poll timer
  SmsMsg m;                                        // one message at a time

  for (;;) {                                       // forever
    // 20 ms, not the 1 s this used to wait: between sends this loop is also
    // what listens for a new text, and a second here was a second on every
    // reply.
    if (smsReady && xQueueReceive(qSms, &m, pdMS_TO_TICKS(20)) == pdTRUE) {
      diagLog("[SMS] sending to %s", m.to);        // progress
      if (smsDeliver(m)) {                         // it went
        smsSent++;                                 // count it
        diagLog("[SMS] delivered");                // confirm
        // The network accepted it, so the module is registered, whatever
        // the last check said.
        smsRegistered = true;
        smsReportHealth();
      } else {
        smsFailed++;                               // count the failure
      }
      vTaskDelay(pdMS_TO_TICKS(2000));             // let the module settle
    } else if (smsReady) {
      // Idle: listen. Kept in a small rolling buffer because the notice can
      // arrive in two pieces - "+CM" in one look and "TI: ..." in the next.
      static String heard;
      while (Serial1.available()) heard += (char)Serial1.read();
      smsNoteUrc(heard);
      if (smsInboxPending || heard.length() > 64) {
        heard = heard.substring(heard.length() > 16 ? heard.length() - 16 : 0);
        if (smsInboxPending) heard = "";           // used; start clean
      }
    }

    // A text has arrived: read it NOW. Still after any alert waiting to go out
    // - that is checked first, above, and takes a few seconds at most.
    if (smsReady && qSmsIn && smsInboxPending && uxQueueMessagesWaiting(qSms) == 0) {
      smsInboxPending = false;                     // taken
      smsReadInbox();                              // hand it to taskNet
    }

    // Refresh registration and signal every couple of minutes, but never in the
    // middle of sending - the queue is checked first above. While not
    // registered, every 15 s instead, so recovery shows within seconds.
    if (smsReady && millis() - lastCheck >
                    (smsRegistered ? SMS_CHECK_MS : SMS_CHECK_SEARCH_MS)) {
      lastCheck = millis();                        // reset
      smsCheckNetwork();                           // update the flags
      smsReportHealth();                           // and the register the app shows
    }

    // The safety look, for a notice the module dropped while busy - also never
    // while something is waiting to go out.
    static uint32_t lastInbox = 0;                 // when we last looked
    if (smsReady && qSmsIn && uxQueueMessagesWaiting(qSms) == 0 &&
        millis() - lastInbox > SMS_INBOX_MS) {
      lastInbox = millis();                        // reset
      smsReadInbox();                              // hand any texts to taskNet
    }
  }
}


// -----------------------------------------------------------------------------
//  Start the SMS subsystem. Call from setup(), before the other tasks.
// -----------------------------------------------------------------------------
static void smsBegin() {
  qSms = xQueueCreate(SMS_QUEUE, sizeof(SmsMsg));  // producers -> taskSms
  if (!qSms) {                                     // out of memory
    diagLog("[SMS] queue creation failed");
    return;                                        // run without SMS
  }
  // Without this one the panel still sends; it just cannot be texted.
  qSmsIn = xQueueCreate(SMS_IN_QUEUE, sizeof(SmsIn));   // taskSms -> taskNet
  xTaskCreatePinnedToCore(taskSms, "T_Sms", 4096, NULL, 2, NULL, 0);   // core 0
}


// -----------------------------------------------------------------------------
//  Queue a message to one number. Safe from ANY task.
// -----------------------------------------------------------------------------
static void smsSend(const String &to, const String &body) {
  if (!qSms) return;                               // subsystem not started

  SmsMsg m;                                        // build it
  strncpy(m.to, to.c_str(), sizeof(m.to) - 1);     // the number
  m.to[sizeof(m.to) - 1] = '\0';                   // always terminate
  strncpy(m.body, body.c_str(), sizeof(m.body) - 1);   // the text
  m.body[sizeof(m.body) - 1] = '\0';               // always terminate

  if (xQueueSend(qSms, &m, 0) != pdTRUE) {         // queue full
    smsFailed++;                                   // count it, never block
    diagLog("[SMS] queue full, message dropped");
  }
}


// -----------------------------------------------------------------------------
//  Send an alert to every SMS recipient whose minimum level this meets.
//
//  SMS is deliberately terse. A 140-character message costs money, arrives on a
//  basic phone, and is read at a glance - so it carries what happened, where,
//  and what to do, and nothing else.
// -----------------------------------------------------------------------------
//
//  [tail] is what to do. Almost always "call now" - but not for the message
//  saying somebody is already responding, which would otherwise send every
//  phone off to call at the exact moment the family has it in hand.
static void smsBroadcast(uint8_t level, const String &what,
                         const char *tail = ". Please call now.") {
  if (!smsReady) return;                           // no module
  if (!cfgBool("alerts.sms_fallback", true)) return;   // switched off in config

  String site = cfgStr("system.site_name", "home");     // where
  String who  = cfgStr("system.person_name", "the resident");

  // THE RESIDENT'S OWN NUMBER, right after their name (27 Sept, Gerald).
  // Phones turn a number in a text into a link, so "Please call now" becomes
  // one tap - no searching contacts at the worst moment. It goes BEFORE the
  // site, so that if a long name and place push the text past 160 characters
  // it is the place that gets cut, never the number. Left out when none is
  // saved (system.person_phone, Settings -> Their phone number).
  String phone = cfgStr("system.person_phone", "");
  phone.trim();
  String body = "LIFESENSE: " + what + " - " + who +
                (phone.length() ? " (" + phone + ")" : String("")) +
                " at " + site + tail;              // terse by design

  for (uint8_t i = 0; i < smsCount; i++) {         // every SMS recipient
    if (smsUsers[i].minLevel > level) continue;    // below their threshold
    smsSend(normaliseMobile(smsUsers[i].handle), body);   // queue it
  }
}