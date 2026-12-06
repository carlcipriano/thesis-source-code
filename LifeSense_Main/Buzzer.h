// =============================================================================
//  Buzzer.h - active buzzer module on the wall panel.
//
//  DELIBERATELY SECONDARY:
//  Objective 3 argues a familiar voice gets a better response from an older
//  person than an alarm tone. The buzzer is therefore NOT the main alert. It
//  covers the cases speech does not: a short chirp confirming a button press,
//  and an escalating tone when a fall has gone unanswered.
//
//  ACTIVE LOW: the module sounds when the pin is pulled to GND. The pin is
//  therefore driven HIGH in buzzerBegin() before anything else, or it screams
//  from boot until the first write.
//
//  NON-BLOCKING: patterns are stepped by taskIO. A delay() on the alarm path is
//  the bug already fixed twice - in the Telegram client and in the remote's
//  ESP-NOW callback.
// =============================================================================

#pragma once                                       // include once per build
#include <Arduino.h>                               // core types

#define PIN_BUZZER  39                             // module I/O, active LOW
#define BUZZ_ON     LOW                            // pulled to GND = sounding
#define BUZZ_OFF    HIGH                           // released = silent

// What the buzzer is currently doing.
enum BuzzPattern {
  BUZZ_NONE,      // silent
  BUZZ_CHIRP,     // one short beep - "your press registered"
  BUZZ_DOUBLE,    // two beeps - acknowledged, or a setting applied
  BUZZ_ALERT      // slow repeating beep - a fall nobody has answered
};

static volatile BuzzPattern buzzWanted = BUZZ_NONE;   // requested by any task
static BuzzPattern buzzActive = BUZZ_NONE;         // what taskIO is playing
static uint32_t buzzStartedAt = 0;                 // when this pattern began


// -----------------------------------------------------------------------------
//  Set the pin idle BEFORE anything else can drive it. Call early in setup().
// -----------------------------------------------------------------------------
static void buzzerBegin() {
  digitalWrite(PIN_BUZZER, BUZZ_OFF);              // release first
  pinMode(PIN_BUZZER, OUTPUT);                     // then take the pin
  digitalWrite(PIN_BUZZER, BUZZ_OFF);              // and make sure
  stSet(ST_BUZZER, ST_OK);                         // pin is driven idle
  diagLog("[BUZZ] ready");                         // confirm
}


// -----------------------------------------------------------------------------
//  Request a pattern. Safe from ANY task - it only writes a variable.
// -----------------------------------------------------------------------------
static void buzzerSay(BuzzPattern p) {
  buzzWanted = p;                                  // taskIO picks it up
}


// -----------------------------------------------------------------------------
//  Step the pattern. Called from taskIO every 20 ms. Never blocks.
// -----------------------------------------------------------------------------
static void buzzerTick() {
  if (buzzWanted != buzzActive) {                  // a new request arrived
    buzzActive = buzzWanted;                       // adopt it
    buzzStartedAt = millis();                      // restart the clock
  }

  uint32_t t = millis() - buzzStartedAt;           // ms into this pattern

  switch (buzzActive) {

    case BUZZ_NONE:                                // silent
      digitalWrite(PIN_BUZZER, BUZZ_OFF);          // make sure
      break;

    case BUZZ_CHIRP:                               // one 200 ms beep
      if (t < 200) {                               // during the beep
        digitalWrite(PIN_BUZZER, BUZZ_ON);         // sound
      } else {                                     // done
        digitalWrite(PIN_BUZZER, BUZZ_OFF);        // silence
        buzzWanted = BUZZ_NONE;                    // one-shot
      }
      break;

    case BUZZ_DOUBLE:                              // beep-beep: 80 on, 80 off, 80 on
      if (t < 80)        digitalWrite(PIN_BUZZER, BUZZ_ON);
      else if (t < 160)  digitalWrite(PIN_BUZZER, BUZZ_OFF);
      else if (t < 240)  digitalWrite(PIN_BUZZER, BUZZ_ON);
      else {                                       // finished
        digitalWrite(PIN_BUZZER, BUZZ_OFF);        // silence
        buzzWanted = BUZZ_NONE;                    // one-shot
      }
      break;

    case BUZZ_ALERT: {                             // 200 ms on, 1800 ms off
      // Slow on purpose. A continuous siren beside someone who has fallen adds
      // panic without adding information, and it drowns out the voice clip -
      // which is the part that actually tells them help is coming.
      uint32_t phase = t % 2000;                   // position in the 2 s cycle
      digitalWrite(PIN_BUZZER, (phase < 200) ? BUZZ_ON : BUZZ_OFF);
      break;                                       // repeats until told to stop
    }
  }
}