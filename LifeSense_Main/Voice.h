// =============================================================================
//  Voice.h - spoken prompts on the wall panel (Objective 3).
//
//  ONE OWNER, AS ALWAYS:
//  Any task may call voiceSay(). Only taskIO touches the DFPlayer, through
//  voiceTick(). Same pattern as askStatus() for the WS2812 and clearRemoteLeds
//  for ESP-NOW - the three cross-core bugs of 14 Aug all had this shape.
//
//  NON-BLOCKING BY DESIGN:
//  voiceTick() starts a clip and returns. It never waits for playback, because
//  taskIO also reads the emergency button - a 7 second wait would make the
//  button dead while the unit is speaking, which is the worst possible moment.
//
//  WIRING: 38 -> module RX, 40 <- module TX, 42 <- BUSY, VCC 5V, SPK_1/SPK_2.
// =============================================================================

#pragma once                                       // include once per build
#include <Arduino.h>                               // core types
#include "DFRobotDFPlayerMini.h"                   // DFRobot library v1.0.6

#define PIN_DF_TX    38                            // ESP32 transmits -> module RX
#define PIN_DF_RX    40                            // ESP32 receives  <- module TX
#define PIN_DF_BUSY  42                            // LOW while a clip is playing
#define VOICE_VOLUME_DEFAULT 25                    // 0-30; overridden by voice.volume
                                                   // in config.json. Clips are
                                                   // loudness-normalised, so this
                                                   // is a room-size setting
#define VOICE_MAX_MS 20000                         // give up waiting on BUSY after this
#define VOICE_TRIES  4                             // handshake attempts at boot
#define VOICE_GAP_MS 1200                          // wait between them

// Clip numbers on the card, /mp3/000N.mp3
#define CLIP_CHECKIN  1                            // "Kumusta po kayo? ... pindutin po ang button"
#define CLIP_HELP     2                            // "Na-inform na po namin ang pamilya ..."
#define CLIP_CALM     3                            // "May sumasagot na po ... manatili lang po"

static DFRobotDFPlayerMini df;                     // the player, on UART2
static bool voiceReady = false;                    // false if the module never answered

static volatile uint8_t voiceWanted = 0;           // clip requested by any task, 0 = none
static bool voicePlaying = false;                  // is a clip running right now
static uint32_t voiceStarted = 0;                  // millis() when it began
static int voiceVolApplied = -1;                   // last volume sent to the module


// -----------------------------------------------------------------------------
//  Start the player. Call once from setup(). A failure is not fatal - the system
//  must keep alerting by Telegram even with no speaker.
// -----------------------------------------------------------------------------
static bool voiceBegin() {
  pinMode(PIN_DF_BUSY, INPUT);                     // BUSY is driven by the module
  Serial2.begin(9600, SERIAL_8N1, PIN_DF_RX, PIN_DF_TX);   // 9600 is fixed by the module

  // RETRY THE HANDSHAKE. The DFPlayer needs up to about three seconds after
  // power-up before it answers on the serial line, and this runs roughly two
  // seconds into boot - so a single attempt is a coin toss. A module that lost
  // the toss stayed silent for the whole session, which matters more than it
  // sounds: a silent check-in means the resident is never actually asked, and
  // the family are alerted anyway. Four tries covers about six seconds, and
  // costs nothing at all on a module that answers first time.
  bool up = false;                                 // did it ever reply
  for (uint8_t i = 1; i <= VOICE_TRIES && !up; i++) {
    up = df.begin(Serial2);                        // handshake
    if (!up) {                                     // no answer yet
      diagLog("[VOICE] no reply, attempt %d of %d", i, VOICE_TRIES);
      if (i < VOICE_TRIES) delay(VOICE_GAP_MS);    // give it time to wake
    }
  }

  if (!up) {                                       // still nothing after all tries
    diagLog("[VOICE] no response - running without audio");
    voiceReady = false;                            // remember, so we stop trying
    stSet(ST_VOICE, ST_FAIL, "no reply");          // Objective 3 is degraded
    return false;                                  // caller continues anyway
  }
  voiceVolApplied = cfgInt("voice.volume", VOICE_VOLUME_DEFAULT);   // from config
  if (voiceVolApplied < 0) voiceVolApplied = 0;    // clamp: the module rejects
  if (voiceVolApplied > 30) voiceVolApplied = 30;  // anything outside 0-30
  df.volume(voiceVolApplied);                      // set the level
  voiceReady = true;                               // good to go
  stSet(ST_VOICE, ST_OK, "DFPlayer");              // audio path is live
  diagLog("[VOICE] ready");                        // confirm on serial
  return true;                                     // running
}


// -----------------------------------------------------------------------------
//  Ask for a clip. Safe from ANY task - it only sets a variable.
//  A newer request replaces an older one that has not started yet.
// -----------------------------------------------------------------------------
static void voiceSay(uint8_t clip) {
  if (!voiceReady) return;                         // no module, nothing to do
  voiceWanted = clip;                              // taskIO picks this up
}


// -----------------------------------------------------------------------------
//  True while a clip is sounding. Used to hold off escalation, so the system
//  never talks over itself or escalates mid-sentence.
// -----------------------------------------------------------------------------
static bool voiceIsPlaying() {
  return voicePlaying;                             // set and cleared by voiceTick()
}


// -----------------------------------------------------------------------------
//  Drive playback. Called from taskIO about every 20 ms. Never blocks.
// -----------------------------------------------------------------------------
static void voiceTick() {
  if (!voiceReady) return;                         // no module fitted or it failed

  if (!voicePlaying && voiceWanted != 0) {         // something to start
    // Pick up a volume change from the menu without needing a reboot. Checked
    // only here, at the start of a clip - never in the 20 ms tick.
    int want = cfgInt("voice.volume", VOICE_VOLUME_DEFAULT);   // configured level
    if (want < 0) want = 0;                        // clamp to what the module
    if (want > 30) want = 30;                      // will accept
    if (want != voiceVolApplied) {                 // it changed
      voiceVolApplied = want;                      // remember
      df.volume(want);                             // and apply it
      diagLog("[VOICE] volume set to %d", want);   // visible in /serial
    }

    uint8_t clip = voiceWanted;                    // take a copy
    voiceWanted = 0;                               // clear the request
    df.playMp3Folder(clip);                        // plays /mp3/000N.mp3
    voicePlaying = true;                           // now speaking
    voiceStarted = millis();                       // start the clock
    diagLog("[VOICE] playing clip %d", clip);
    return;                                        // check BUSY next tick
  }

  if (voicePlaying) {                              // a clip is running
    if (millis() - voiceStarted < 400) return;     // BUSY needs time to assert

    if (digitalRead(PIN_DF_BUSY) == HIGH) {        // module says it has finished
      voicePlaying = false;                        // free for the next clip
      diagLog("[VOICE] finished after %lu ms", millis() - voiceStarted);
    } else if (millis() - voiceStarted > VOICE_MAX_MS) {   // BUSY stuck
      voicePlaying = false;                        // do not hang forever
      diagLog("[VOICE] timed out waiting for BUSY");
    }
  }
}