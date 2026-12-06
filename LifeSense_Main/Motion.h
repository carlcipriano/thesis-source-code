// =============================================================================
//  Motion.h - AM312 PIR at the wall panel.
//
//  WHY A SECOND SENSOR AT ALL:
//  This is the "sensor fusion" in the title. The C1001 radar and a PIR fail in
//  opposite directions: radar sees a motionless person but is slow on sudden
//  movement; PIR catches movement instantly but goes blind when someone is
//  still. Agreement between them is stronger evidence than either alone, and
//  disagreement is itself a feature worth logging.
//
//  It also means Main is not blind when the ceiling node drops off.
//
//  TWO BEHAVIOURS THAT LOOK LIKE FAULTS:
//  1. Roughly 60 s of spurious triggering after power-up while the sensor
//     settles. Suppressed below rather than reported.
//  2. A fixed ~2 s output pulse, then a ~5 s blind window. It cannot report
//     continuously, so treat it as an event source, never as a state.
// =============================================================================

#pragma once                                       // include once per build
#include <Arduino.h>                               // core types

#define PIN_PIR      6                             // AM312 OUT, 3.3 V logic
#define PIR_WARMUP   60000UL                       // ignore everything for this long
#define PIR_MIN_GAP  3000UL                        // ignore retriggers inside this

static uint32_t pirBootAt = 0;                     // millis() when we started
static uint32_t pirLastAt = 0;                     // last accepted trigger
static uint32_t pirCount = 0;                      // accepted triggers this session
static bool pirLastState = LOW;                    // for edge detection


// -----------------------------------------------------------------------------
//  Start the sensor. No handshake exists - a PIR is just a pin.
// -----------------------------------------------------------------------------
static void motionBegin() {
  pinMode(PIN_PIR, INPUT);                         // the AM312 drives it both ways
  pirBootAt = millis();                            // start the warm-up clock
  stSet(ST_PIR, ST_OK, "warming up");              // fitted; not yet trusted
  diagLog("[PIR] warming up, ignoring 60 s");
}


// -----------------------------------------------------------------------------
//  True once, on each accepted rising edge. Called from taskIO.
// -----------------------------------------------------------------------------
static bool motionTriggered() {
  bool now = digitalRead(PIN_PIR);                 // current output
  bool rising = (now == HIGH && pirLastState == LOW);   // just went active
  pirLastState = now;                              // remember for next time

  if (!rising) return false;                       // nothing new
  if (millis() - pirBootAt < PIR_WARMUP) return false;   // still settling
  if (millis() - pirLastAt < PIR_MIN_GAP) return false;  // same movement, still pulsing

  pirLastAt = millis();                            // accept it
  pirCount++;                                      // count it
  stAlive(ST_PIR);                                 // proof of life for /status
  return true;                                     // caller treats this as a sign of life
}


// -----------------------------------------------------------------------------
//  Has the panel seen movement recently? Used as a coarse presence hint and as
//  a logged feature, NOT as a live state - see the blind-window note above.
// -----------------------------------------------------------------------------
static bool motionRecent(uint32_t withinMs) {
  if (pirLastAt == 0) return false;                // never triggered
  return (millis() - pirLastAt) < withinMs;        // within the window
}

static bool motionWarm() {
  return (millis() - pirBootAt) >= PIR_WARMUP;     // past the settling period
}