
// =============================================================================
//  Ambient.h - 8-LED WS2812B bar, the visible half of Objective 3.
//
//  WHY IT MATTERS:
//  The zero-UI claim is voice AND light. Speech is missed by anyone hard of
//  hearing; light is missed by anyone facing away. Together they cover both.
//
//  BRIGHTNESS IS CAPPED ON PURPOSE:
//  8 LEDs at full white is ~480 mA, on a rail already feeding the DFPlayer, the
//  SD card and three I2C boards. 25% is plainly visible indoors and keeps the
//  whole bar under 150 mA.
//
//  ONE OWNER: taskIO calls ambientTick(). Any task may call ambientSet().
// =============================================================================

#pragma once                                       // include once per build
#include <Arduino.h>                               // core types
#include <Adafruit_NeoPixel.h>                     // same library as the onboard pixel

#define PIN_AMBIENT   14                           // data in, through 330 ohm
#define AMBIENT_COUNT 8                            // LEDs on the bar
#define AMBIENT_MAX   64                           // 0-255; 64 = 25%, see note above

// What the room should be told, in order of urgency.
enum AmbientMode {
  AMB_OFF,        // nothing to show
  AMB_CALM,       // normal - slow green breath
  AMB_ASKING,     // check-in playing - amber pulse, "answer me"
  AMB_ALARM       // emergency - red sweep
};

static Adafruit_NeoPixel bar(AMBIENT_COUNT, PIN_AMBIENT, NEO_GRB + NEO_KHZ800);
static volatile AmbientMode ambMode = AMB_CALM;    // current state
static uint32_t ambStep = 0;                       // animation counter


// -----------------------------------------------------------------------------
//  Start the bar. Call once from setup().
// -----------------------------------------------------------------------------
static void ambientBegin() {
  bar.begin();                                     // set up the RMT channel
  bar.setBrightness(AMBIENT_MAX);                  // hard cap, never raised
  bar.clear();                                     // start dark
  bar.show();                                      // push it
  stSet(ST_AMBIENT, ST_OK, "8 LEDs");              // the visible half of zero-UI
  diagLog("[AMB] ambient bar ready");              // confirm
}


// -----------------------------------------------------------------------------
//  Request a mode. Safe from ANY task - it only writes a variable.
// -----------------------------------------------------------------------------
static void ambientSet(AmbientMode m) {
  ambMode = m;                                     // taskIO picks it up
}


// -----------------------------------------------------------------------------
//  Animate. Called from taskIO every 20 ms. Never blocks.
// -----------------------------------------------------------------------------
static void ambientTick() {
  static uint32_t last = 0;                        // last frame time
  if (millis() - last < 40) return;                // 25 fps is plenty
  last = millis();                                 // reset
  ambStep++;                                       // advance the animation

  switch (ambMode) {

    case AMB_OFF:                                  // dark
      bar.clear();                                 // all off
      break;

    case AMB_CALM: {                               // slow green breath, ~6 s cycle
      // A living-room device should look asleep, not like equipment. A slow
      // breath reads as "working" without demanding attention.
      float phase = (ambStep % 150) / 150.0f;      // 0..1 over 6 seconds
      float wave = (1 - cos(phase * 2 * PI)) / 2;  // smooth 0..1..0
      uint8_t g = 4 + (uint8_t)(wave * 26);        // never fully dark
      for (int i = 0; i < AMBIENT_COUNT; i++) {    // whole bar together
        bar.setPixelColor(i, bar.Color(0, g, 0));  // green only
      }
      break;
    }

    case AMB_ASKING: {                             // amber pulse, 1 s cycle
      // Faster and warmer than calm: this is a question waiting for an answer.
      float phase = (ambStep % 25) / 25.0f;        // 0..1 each second
      float wave = (1 - cos(phase * 2 * PI)) / 2;  // smooth pulse
      uint8_t v = 20 + (uint8_t)(wave * 60);       // clearly brighter
      for (int i = 0; i < AMBIENT_COUNT; i++) {    // whole bar
        bar.setPixelColor(i, bar.Color(v, v / 2, 0));   // amber
      }
      break;
    }

    case AMB_ALARM: {                              // red sweep, unmistakable
      // Movement draws the eye even in peripheral vision, which matters when
      // the person may be on the floor and not looking at the panel.
      int head = (ambStep / 2) % AMBIENT_COUNT;    // moving position
      for (int i = 0; i < AMBIENT_COUNT; i++) {    // each LED
        int d = abs(i - head);                     // distance from the head
        uint8_t r = (d == 0) ? 255 : (d == 1) ? 90 : 25;   // bright with a tail
        bar.setPixelColor(i, bar.Color(r, 0, 0));  // red only
      }
      break;
    }
  }
  bar.show();                                      // one write per frame
}