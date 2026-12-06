// =============================================================================
//  Power.h - mains presence via a 220 V relay.
//
//  WHY A RELAY AND NOT THE CURRENT TRANSFORMER:
//  A CT measures current, not voltage. Mains present with nothing switched on
//  reads zero - identical to a blackout. The relay's coil is across live and
//  neutral, so it answers the right question: is there voltage at the wall.
//
//  WHY A RELAY AND NOT A DIVIDER:
//  The contacts are galvanically isolated from mains. Nothing on the ESP32 side
//  shares a connection with 220 V. This is the safest way to sense it.
//
//  FAIL-SAFE WIRING: coil across L and N, one NORMALLY OPEN contact between the
//  pin and GND, internal pull-up enabled.
//     mains present -> coil energised -> contact closed -> pin LOW
//     mains lost    -> coil released  -> contact open   -> pin HIGH
//  A broken wire therefore reads as "power lost", which is visible, rather than
//  as "all is well", which would be a silent monitoring failure.
//
//  WHY THE MESSAGE MATTERS MORE THAN THE SENSOR:
//  During a blackout the household's internet is usually down too, so SMS is the
//  only path out - and the family needs to understand something the system
//  cannot fix: LifeSense runs on battery, and when the battery is exhausted the
//  monitoring STOPS. That is the moment to arrange for somebody to be with the
//  resident. An alert that only says "power is out" does not convey that.
// =============================================================================

#pragma once                                       // include once per build
#include <Arduino.h>                               // core types

#define PIN_MAINS_SENSE  2                         // relay contact to GND
#define MAINS_DEBOUNCE   2000UL                    // mains flickers; ignore brief dips

static bool mainsOn = true;                        // assume power until told otherwise
static bool mainsRaw = true;                       // last raw reading
static uint32_t mainsRawAt = 0;                    // when the raw reading changed
static uint32_t mainsSinceAt = 0;                  // when the confirmed state began
static bool mainsChanged = false;                  // set on a confirmed transition
static uint32_t mainsOutages = 0;                  // count this session


// -----------------------------------------------------------------------------
//  Start sensing. The pull-up is what makes an open contact read HIGH.
// -----------------------------------------------------------------------------
static void powerBegin() {
  pinMode(PIN_MAINS_SENSE, INPUT_PULLUP);          // HIGH unless the relay closes it
  mainsRaw = (digitalRead(PIN_MAINS_SENSE) == LOW);    // LOW = contact closed = power
  mainsOn = mainsRaw;                              // adopt without an alert
  mainsRawAt = millis();                           // start the debounce clock
  mainsSinceAt = millis();                         // and the duration clock
  stSet(ST_MAINS, ST_OK, mainsOn ? "present" : "OUT");   // state as the detail
  diagLog("[PWR] mains is %s at boot", mainsOn ? "present" : "ABSENT");
}


// -----------------------------------------------------------------------------
//  Debounce and detect changes. Called from taskIO.
//
//  Two seconds of debounce because mains genuinely flickers - a brief dip during
//  a storm is not a blackout, and waking the family for it is exactly the kind
//  of false alarm this project exists to avoid.
// -----------------------------------------------------------------------------
static void powerTick() {
  bool raw = (digitalRead(PIN_MAINS_SENSE) == LOW);    // LOW = power present

  if (raw != mainsRaw) {                           // reading moved
    mainsRaw = raw;                                // remember it
    mainsRawAt = millis();                         // restart the settle timer
    return;                                        // not confirmed yet
  }

  if (raw == mainsOn) return;                      // settled, nothing new
  if (millis() - mainsRawAt < MAINS_DEBOUNCE) return;   // still settling

  mainsOn = raw;                                   // accept the new state
  mainsSinceAt = millis();                         // reset the duration clock
  if (!mainsOn) mainsOutages++;                    // count blackouts
  mainsChanged = true;                             // caller raises the alert
  stSet(ST_MAINS, ST_OK, mainsOn ? "present" : "OUT");   // keep /status current
  diagLog("[PWR] mains %s", mainsOn ? "RESTORED" : "LOST");
}


// -----------------------------------------------------------------------------
//  True once per confirmed transition. Cleared by reading it.
// -----------------------------------------------------------------------------
static bool powerTransition() {
  if (!mainsChanged) return false;                 // nothing new
  mainsChanged = false;                            // consume it
  return true;                                     // caller acts
}

static bool powerPresent() { return mainsOn; }     // current belief
static uint32_t powerMinutes() {                   // how long in this state
  return (millis() - mainsSinceAt) / 60000UL;      // minutes
}