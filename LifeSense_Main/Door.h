// =============================================================================
//  Door.h - reed switch on the front door.
//
//  WHY THIS SENSOR EARNS ITS PLACE:
//  The inactivity ladder cannot tell "went out" from "collapsed in the bedroom".
//  Both look identical: no movement, no presence. The front door resolves it.
//  Door opened then nothing = left the house. No door event and nothing = the
//  case that should worry a family.
//
//  NORMALLY OPEN, WITH THE INTERNAL PULL-UP:
//    door closed (magnet near) -> contacts closed -> pin LOW
//    door open   (magnet away) -> contacts open   -> pin HIGH
//
//  NO is the fail-safe choice: a broken wire reads as "open", which is visible,
//  rather than as "closed" forever, which would be a silent monitoring failure.
// =============================================================================

#pragma once                                       // include once per build
#include <Arduino.h>                               // core types

#define PIN_DOOR     41                            // reed switch to GND
#define DOOR_DEBOUNCE 300                          // ms; reeds bounce as they close

static bool doorOpen = false;                      // current state
static bool doorRaw = false;                       // last raw reading
static uint32_t doorChangedAt = 0;                 // when the raw reading changed
static uint32_t doorLastOpenAt = 0;                // millis() of the last opening
static uint32_t doorOpenCount = 0;                 // openings this session


// -----------------------------------------------------------------------------
//  Start the sensor. Nothing to configure - it is a switch.
// -----------------------------------------------------------------------------
static void doorBegin() {
  pinMode(PIN_DOOR, INPUT_PULLUP);                 // HIGH unless the magnet closes it
  doorRaw = digitalRead(PIN_DOOR);                 // read the resting state
  doorOpen = doorRaw;                              // adopt it without an event
  doorChangedAt = millis();                        // start the debounce clock
  stSet(ST_DOOR, ST_OK, doorOpen ? "open" : "closed");   // state as the detail
  diagLog("[DOOR] ready, front door is %s", doorOpen ? "OPEN" : "closed");
}


// -----------------------------------------------------------------------------
//  Debounce and detect changes. Called from taskIO. Returns true once per
//  confirmed change; read doorOpen for the new state.
// -----------------------------------------------------------------------------
static bool doorTick() {
  bool raw = digitalRead(PIN_DOOR);                // current reading

  if (raw != doorRaw) {                            // reading moved
    doorRaw = raw;                                 // remember it
    doorChangedAt = millis();                      // restart the settle timer
    return false;                                  // not confirmed yet
  }

  if (raw == doorOpen) return false;               // settled, but nothing new
  if (millis() - doorChangedAt < DOOR_DEBOUNCE) return false;   // still settling

  doorOpen = raw;                                  // accept the new state
  stSet(ST_DOOR, ST_OK, doorOpen ? "open" : "closed");   // keep /status current
  if (doorOpen) {                                  // it just opened
    doorLastOpenAt = millis();                     // remember when
    doorOpenCount++;                               // count it
  }
  return true;                                     // caller acts on it
}


// -----------------------------------------------------------------------------
//  Did the door open recently? This is what turns "nobody is here" into
//  "they went out", which is reassurance rather than alarm.
// -----------------------------------------------------------------------------
static bool doorOpenedWithin(uint32_t ms) {
  if (doorLastOpenAt == 0) return false;           // never seen it open
  return (millis() - doorLastOpenAt) < ms;         // within the window
}