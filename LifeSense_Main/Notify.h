// =============================================================================
//  Notify.h
//
//  Alert wording, severity routing, and escalation for the Main gateway.
//
//  TWO PRINCIPLES THIS FILE ENFORCES:
//
//  1. An alert must say what happened, where, when, and WHAT TO DO. A caregiver
//     reading a notification at 3am should not have to work out the next step.
//
//  2. Level 3 escalates until acknowledged. Muting affects levels 1 and 2 only.
//     An emergency cannot be silenced from chat - only acknowledged, and the
//     acknowledgement is broadcast so everyone knows someone is responding.
//
//  NOTE: acknowledgement itself lives in the .ino as actionAck(), so that the
//  menu buttons and the typed /ack command share one implementation and cannot
//  drift apart. This file only supplies the wording and the escalation timer.
// =============================================================================

#pragma once
#include <Arduino.h>
#include "Storage.h"

// Severity levels. These match the four-level model in the project design.
enum Level {
  L_NORMAL    = 0,   // never sent
  L_INFO      = 1,   // routine event, dashboard only
  L_WARNING   = 2,   // caregiver should be aware, no escalation
  L_EMERGENCY = 3    // escalates until acknowledged
};

// One queued outbound message.
struct OutMsg {
  Level level;           // severity
  char title[48];        // headline line
  // 512, raised from 400. The emergency-button message is 379 characters with
  // the default names and 420 once a real person and household are configured -
  // which is precisely the setup used for a demonstration. Measure the longest
  // message in Notify.h before ever reducing this.
  char body[512];        // full message text
  uint32_t createdAt;    // millis() when raised
  uint8_t repeats;       // how many times it has been sent
  bool acknowledged;     // set when someone responds
  bool active;           // false once resolved or given up on
  bool smsDone;          // SMS already sent for this one - never send it twice
};

static OutMsg activeAlarm = {L_NORMAL, "", "", 0, 0, false, false, false};

// -----------------------------------------------------------------------------
//  COUNTERS FOR THE APP'S ALARM NOTIFICATIONS
//
//  A phone that is told "an alarm is active" every time it reconnects must be
//  able to tell a NEW alarm from the one it has already rung for - or every
//  hop between Wi-Fi and mobile data would ring again. So each alarm gets a
//  number, and so does each door alert, and the phone remembers the last one
//  it notified. See mqttAlarmDoc() in Mqtt.h.
//
//  alarmSeq is bumped by raiseAlert(), which runs on taskNet. doorAlertSeq is
//  bumped by taskIO, where the door alert is decided, and read by taskNet - a
//  32-bit aligned value, so the read is never torn.
// -----------------------------------------------------------------------------
static uint32_t alarmSeq = 0;                    // one per latched emergency
static volatile uint32_t doorAlertSeq = 0;       // one per door alert sent

// And WHEN, as seconds since 1970 - 0 if the clock was not yet set. A phone
// that was offline and hears about an alarm ten minutes late must say it was
// ten minutes ago, not let the person believe it is happening now. 32 bits,
// for the same torn-read reason as above; good until 2106.
static uint32_t alarmAt = 0;
static volatile uint32_t doorAlertAt = 0;


// -----------------------------------------------------------------------------
//  Format a timestamp for display. Uses the RTC once it is wired; falls back to
//  uptime so that messages are still readable during bench testing.
// -----------------------------------------------------------------------------
static String stampNow() {
  time_t now = time(nullptr);                   // seconds since epoch
  if (now > 1700000000) {                       // sane value means time is set
    struct tm t;                                // broken-down time
    localtime_r(&now, &t);                      // convert to local time
    char buf[32];                               // output buffer
    strftime(buf, sizeof(buf), "%I:%M %p, %d %b", &t);  // e.g. 10:42 PM, 11 Aug
    return String(buf);                         // formatted
  }
  // No valid clock yet - show uptime instead of a wrong date.
  return "uptime " + String(millis() / 60000) + " min";
}


// -----------------------------------------------------------------------------
//  ALERT TEMPLATES
//
//  Wording notes, since these are the sentences a family actually reads:
//
//  - Use the person's NAME from config, never "the elderly person". Recognition
//    is faster and the message reads as being about someone real.
//  - State the CONFIDENCE honestly. A pressed button is a deliberate act and is
//    worded with certainty. A sensor inference says "possible".
//  - Give a ladder of actions, because a relative abroad and a neighbour next
//    door need different first steps.
//  - Say how to acknowledge, so escalation can stop.
//  - Warnings are calming. Emergencies are not.
// -----------------------------------------------------------------------------

static String msgEmergencyButton() {
  String who = cfgStr("system.person_name", "the resident");   // from config
  String site = cfgStr("system.site_name", "home");            // location name

  String m;
  m += "*HELP REQUESTED*\n\n";                                 // unmistakable
  m += who + " pressed the emergency button.\n\n";             // deliberate act
  m += "*Where:* " + site + "\n";                              // which house
  m += "*When:* " + stampNow() + "\n\n";                       // exact time
  m += "This was a deliberate request for help, not a sensor reading.\n\n";
  m += "*Please do this now:*\n";                              // action ladder
  m += "1. Call " + who + " immediately\n";                    // fastest check
  m += "2. If no answer, call a neighbour to check\n";         // local backup
  m += "3. Go to the house if nobody can make contact\n\n";    // last resort
  m += "Reply /ack once you are responding, so the others stop being alerted.";
  return m;
}

static String msgFall() {
  String who = cfgStr("system.person_name", "the resident");   // from config
  String site = cfgStr("system.site_name", "home");            // location

  String m;
  m += "*POSSIBLE FALL DETECTED*\n\n";                         // "possible" is honest
  m += "The sensor detected " + who + " falling, with no movement since.\n\n";
  m += "*Where:* " + site + "\n";                              // which room
  m += "*When:* " + stampNow() + "\n\n";                       // exact time
  m += "*Please do this now:*\n";                              // action ladder
  m += "1. Call " + who + " immediately\n";                    // confirm first
  m += "2. If no answer, call a neighbour to check\n";         // local backup
  m += "3. Consider emergency services if there is no response\n\n";
  m += "Reply /ack once you are responding.";
  return m;
}

static String msgInactivity(int minutes) {
  String who = cfgStr("system.person_name", "the resident");   // from config

  String m;
  m += "*UNUSUAL INACTIVITY*\n\n";                             // warning, not alarm
  m += "No movement detected from " + who + " for ";           // the observation
  m += String(minutes) + " minutes.\n\n";                      // duration
  m += "*When:* " + stampNow() + "\n\n";                       // time
  m += "This is longer than usual for this time of day. It is often nothing - ";
  m += "resting, or out of the house - but it is worth a quick check.\n\n";
  m += "A phone call is usually enough to confirm all is well.";
  return m;
}

static String msgHeat(float index) {
  String who = cfgStr("system.person_name", "the resident");   // from config

  String m;
  m += "*ROOM IS DANGEROUSLY HOT*\n\n";                        // clear subject
  m += "Heat index is " + String(index, 1) + " C.\n\n";        // the measurement
  m += "*When:* " + stampNow() + "\n\n";                       // time
  m += "Older people often do not feel how hot they are, and heat stress can ";
  m += "develop without any complaint.\n\n";                   // why it matters
  m += "*Please do this:*\n";                                  // actions
  m += "1. Call and ask " + who + " to drink water\n";         // hydration first
  m += "2. Ask for windows to be opened, or a fan switched on\n";   // cooling
  m += "3. If there is confusion or illness, seek medical advice\n";  // red flag
  return m;
}

// -----------------------------------------------------------------------------
//  The front door was opened, and the household has asked to be told.
//
//  WHO THIS IS FOR: a resident with dementia. Wandering - leaving the house and
//  becoming lost - is among the most dangerous things that can happen to them,
//  and unlike a fall it produces no distress signal at all. The house simply
//  becomes quiet.
//
//  The message is built around the ONE question the family actually needs
//  answered, which a plain door sensor cannot answer: is she still inside? The
//  radar and the panel's motion sensor are read at the moment the door opens,
//  and the wording changes completely with the answer.
// -----------------------------------------------------------------------------
static String msgDoorOpened(bool someoneInside, bool nodeReporting) {
  String who = cfgStr("system.person_name", "the resident");   // from config
  String site = cfgStr("system.site_name", "home");            // which house

  String m;
  m += "*FRONT DOOR OPENED*\n\n";                              // the fact
  m += "The front door at " + site + " was opened.\n";         // where
  m += "*When:* " + stampNow() + "\n\n";                       // exact time

  if (!nodeReporting) {                                        // cannot tell
    m += "*The system cannot currently confirm whether anyone is inside.*\n\n";
    m += "*Please do this now:*\n";
    m += "1. Call " + who + "\n";
    m += "2. If there is no answer, ask someone nearby to look\n";
  } else if (someoneInside) {                                  // still detected
    m += "*Someone is still detected inside.* This is most likely a visitor, ";
    m += "or " + who + " opening the door briefly.\n\n";
    m += "No action is needed unless you were not expecting it.\n";
  } else {                                                     // the worrying one
    m += "*Nobody is detected inside.* " + who + " may have gone out.\n\n";
    m += "*Please do this now:*\n";
    m += "1. Call " + who + " immediately\n";
    m += "2. Check whether they are expected to be out\n";
    m += "3. If not, ask a neighbour to look outside before going yourself\n";
  }
  return m;
}


static String msgCapabilityLost(const String &what) {
  String m;
  m += "*MONITORING REDUCED*\n\n";                             // not an emergency
  m += what + " is no longer available.\n\n";                  // what specifically
  m += "*When:* " + stampNow() + "\n\n";                       // time
  m += "The system is still running, but it is no longer watching for this. ";
  m += "Silence from the system does not currently mean everything is fine.\n\n";
  m += "Please check the device when you can.";                // action
  return m;
}

// Named, because smsFromAlert() recognises this message by it: the SMS version
// must say who is responding instead of telling everybody to call.
#define ACK_HEADLINE "ALERT ACKNOWLEDGED"

static String msgAcknowledged(const String &byName) {
  String m;
  m += "*" ACK_HEADLINE "*\n\n";                               // closure
  m += byName + " is responding.\n";                           // who took it
  m += "*At:* " + stampNow() + "\n\n";                         // when
  m += "No further reminders will be sent for this alert.";    // stops escalation
  return m;
}

static String msgLocalReset() {
  String who = cfgStr("system.person_name", "the resident");   // from config

  String m;
  m += "*ALARM SILENCED AT THE DEVICE*\n\n";                   // transparency
  m += "The button on the unit was pressed, which cleared the alarm.\n\n";
  m += "*When:* " + stampNow() + "\n\n";                       // time
  m += "This usually means " + who + " is up and well. ";      // likely benign
  m += "It is still worth confirming by phone, because the system cannot tell ";
  m += "the difference between someone recovering and someone silencing it.";
  return m;
}


// -----------------------------------------------------------------------------
//  Raise an alert. Level 3 becomes the active alarm and begins escalating.
//  Delivery happens in the network task, which walks the recipient list and
//  sends to everyone whose minimum level this severity meets.
// -----------------------------------------------------------------------------
static void raiseAlert(Level lvl, const char *title, const String &body) {
  if (lvl == L_EMERGENCY) {                       // emergencies take over
    activeAlarm.level = lvl;                      // record severity

    // strncpy does NOT terminate when the source fills the buffer. Both of
    // these used to rely on it doing so, which meant a long alert left body[]
    // with no closing zero - and the escalation path then does
    // String(activeAlarm.body), reading past the end of the array into
    // whatever follows it in memory. Terminate explicitly, every time.
    strncpy(activeAlarm.title, title, sizeof(activeAlarm.title) - 1);  // headline
    activeAlarm.title[sizeof(activeAlarm.title) - 1] = '\0';           // always
    strncpy(activeAlarm.body, body.c_str(), sizeof(activeAlarm.body) - 1);
    activeAlarm.body[sizeof(activeAlarm.body) - 1] = '\0';             // always

    // A truncated alert is a real loss - the action ladder is at the END of the
    // message, so a cut message loses the part telling the family what to do.
    // Say so rather than shortening it silently.
    if (body.length() >= sizeof(activeAlarm.body)) {
      diagLog("[ALERT] message truncated: %u chars into %u byte buffer",
              (unsigned)body.length(), (unsigned)sizeof(activeAlarm.body));
    }

    activeAlarm.createdAt = millis();             // start the escalation clock
    activeAlarm.repeats = 0;                      // no sends yet
    activeAlarm.acknowledged = false;             // waiting for a response
    activeAlarm.active = true;                    // now live
    time_t now = time(nullptr);                   // for the app's notification
    alarmAt = (now > 1700000000) ? (uint32_t)now : 0;
    alarmSeq++;                                   // a new one, for the app
  }
}


// -----------------------------------------------------------------------------
//  Escalation tick. Called about once a second from the network task.
//  Returns true when the alarm should be re-sent to everyone.
// -----------------------------------------------------------------------------
static bool escalationDue() {
  if (!activeAlarm.active) return false;                    // nothing pending
  if (activeAlarm.acknowledged) return false;               // someone responded

  // RESENDING IS A HOUSEHOLD'S CHOICE, OFF UNTIL SWITCHED ON (27 Sept,
  // Gerald). For a resident who is well, or who might press the button to get
  // a child's attention, a message every two minutes is a nuisance that
  // teaches the family to ignore the system. alerts.resend turns it on.
  if (!cfgBool("alerts.resend", false)) return false;

  int interval = cfgInt("alerts.escalate_seconds", 120);    // from config
  int maxRep = cfgInt("alerts.max_repeats", 4);             // from config

  // THE ALARM STAYS OPEN WHEN THE RESENDS RUN OUT (KNOWN_ISSUES D5). It used
  // to be closed here with nobody having answered - and every way of
  // acknowledging only acts on an open alarm, so after the last resend the
  // room stayed red with nothing able to calm it. Now the resends simply stop;
  // /ack, SMS ACK, the app and the silence button still work, and still turn
  // the room green.
  if (activeAlarm.repeats >= maxRep) return false;          // no more resends

  uint32_t elapsed = (millis() - activeAlarm.createdAt) / 1000;   // seconds
  if (elapsed >= (uint32_t)(interval * (activeAlarm.repeats + 1))) {
    activeAlarm.repeats++;                                  // count this send
    return true;                                            // send again now
  }
  return false;                                             // not yet
}