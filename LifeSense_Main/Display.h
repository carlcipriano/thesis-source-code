// =============================================================================
//  Display.h - 128x64 OLED on the wall panel.
//
//  WHO IT IS FOR:
//  Not the resident - the zero-UI principle says they should never need to read
//  anything. This is for a caregiver or family member walking past, and for a
//  panel at the defense who wants to see state without a laptop.
//
//  NO GLOBALS REACHED INTO:
//  dispShow() takes everything it needs as a struct, so this header can be
//  included before the alarm, watch and node state exist. taskIO fills it in.
// =============================================================================

#pragma once                                       // include once per build
#include <Arduino.h>                               // core types
#include <Adafruit_SSD1306.h>                      // the display driver

#define OLED_ADDR   0x3C                           // confirmed by the bus scan
#define OLED_W      128                            // pixels across
#define OLED_H      64                             // pixels down
#define DISP_MS     1000                           // one refresh a second

static Adafruit_SSD1306 oled(OLED_W, OLED_H, &Wire, -1);   // no reset pin
static bool dispReady = false;                     // false if the panel is absent

// Everything the screen needs, gathered by the caller.
struct DispState {
  bool     alarm;      // an emergency is live
  bool     asking;     // the check-in is waiting for an answer
  bool     contact;    // we have heard from a node recently
  bool     present;    // someone is in the monitored area
  uint32_t quietS;     // seconds since the last movement
  float    tempC;      // room temperature
  float    hum;        // relative humidity, NAN when unavailable
  float    heatIdx;    // heat index - what it feels like - NAN without a BME280
  bool     wifi;       // Telegram reachable
  String   net;        // the Wi-Fi it is on, or the one it is trying to join
  bool     demo = false;   // the model's demo mode: its two lines replace the last two
  char     demo1[24] = "";
  char     demo2[24] = "";
};


// -----------------------------------------------------------------------------
//  Start the panel. Wire.begin() must already have run (envBegin does it).
// -----------------------------------------------------------------------------
static bool dispBegin() {
  if (!oled.begin(SSD1306_SWITCHCAPVCC, OLED_ADDR)) {    // talk to it
    diagLog("[OLED] not responding - running without a display");
    stSet(ST_OLED, ST_FAIL, "no reply 0x3C");      // show it on /status
    return false;                                  // not fatal
  }
  stSet(ST_OLED, ST_OK, "SSD1306");                // healthy
  dispReady = true;                                // usable
  oled.clearDisplay();                             // blank
  oled.setTextColor(SSD1306_WHITE);                // white on black
  oled.setTextSize(1);                             // small
  oled.setCursor(0, 24);                           // middle-ish
  oled.println(" LifeSense starting");             // something on screen at once
  oled.display();                                  // push it
  diagLog("[OLED] ready");                         // confirm
  return true;                                     // running
}


// -----------------------------------------------------------------------------
//  Draw one frame. Called from taskIO, rate-limited internally.
//
//  An SSD1306 refresh pushes 1 KB over I2C, which takes about 100 ms at 100 kHz.
//  That is why this runs once a second and not every tick - taskIO also reads
//  the emergency button, and that must stay responsive.
// -----------------------------------------------------------------------------
static void dispShow(const DispState &s) {
  if (!dispReady) return;                          // no panel fitted

  static uint32_t last = 0;                        // last refresh
  if (millis() - last < DISP_MS) return;           // not yet
  last = millis();                                 // reset

  oled.clearDisplay();                             // start from blank

  // ---- An emergency takes the whole screen. Nothing else matters. ----------
  if (s.alarm) {                                   // live alarm
    oled.fillRect(0, 0, OLED_W, 26, SSD1306_WHITE);     // inverted banner
    oled.setTextColor(SSD1306_BLACK);              // black on white
    oled.setTextSize(2);                           // large
    oled.setCursor(16, 6);                         // roughly centred
    oled.print("ALERT");                           // the word
    oled.setTextColor(SSD1306_WHITE);              // back to normal
    oled.setTextSize(1);                           // small
    oled.setCursor(0, 32);                         // below the banner
    oled.println("Help has been");                 // what happened
    oled.println("requested.");                    // plain words
    oled.setCursor(0, 54);                         // bottom line
    oled.print("Hold RESET to silence");            // what to do
    oled.display();                                // push it
    return;                                        // nothing else drawn
  }

  // ---- Normal screen (redesigned 27 Sept with Gerald) ---------------------
  //
  // Only what a person walking past needs, in the order they look for it:
  // the time, how hot it FEELS, whether somebody is there and when they last
  // moved, and whether the panel is online. The two things read from across
  // the room - the clock and the heat index - are in the large text.
  //
  //   y  0  12:34        27 Sep      large clock | small date
  //   y  9               31.5C 62%   small temperature and humidity
  //   y 18  Feels 38.9C              small label, large heat index
  //   y 36  Presence: Yes
  //   y 46  Last Movement: 2s
  //   y 56  Online
  //
  // Large text is 12 x 16 pixels a character, small 6 x 8; 21 small
  // characters fit across. The SD log line is gone: /status and the app's
  // health list still report the card, and a caregiver has no use for it.
  time_t now = time(nullptr);                      // system time
  struct tm t;                                     // broken-down
  localtime_r(&now, &t);                           // to local

  oled.setTextSize(2);                             // big clock
  oled.setCursor(0, 0);                            // top left
  char clk[8];                                     // buffer
  snprintf(clk, sizeof(clk), "%02d:%02d", t.tm_hour, t.tm_min);
  oled.print(clk);                                 // HH:MM

  oled.setTextSize(1);                             // small
  oled.setCursor(72, 0);                           // right of the clock
  char dt[12];                                     // buffer
  strftime(dt, sizeof(dt), "%d %b", &t);           // e.g. 16 Aug
  oled.print(dt);                                  // the date

  oled.setCursor(72, 9);                           // under the date
  if (!isnan(s.tempC)) {                           // have a reading
    oled.print(s.tempC, 1);                        // temperature
    oled.print("C ");                              // units, then humidity
    if (!isnan(s.hum)) { oled.print(s.hum, 0); oled.print("%"); }
  } else {
    oled.print("-- C");                            // no sensor
  }

  // How hot it FEELS, as large as the clock: the number that decides whether
  // somebody should be checking on the resident this afternoon.
  oled.setCursor(0, 22);                           // small label, centred on
  oled.print("Feels");                             // the large digits beside it
  oled.setTextSize(2);                             // large
  oled.setCursor(36, 18);
  if (!isnan(s.heatIdx)) {                         // BME280 fitted
    oled.print(s.heatIdx, 1);                      // e.g. 38.9
    oled.print("C");
  } else {
    oled.print("--");                              // no humidity, no heat index
  }
  oled.setTextSize(1);                             // small for the rest

  oled.setCursor(0, 36);                           // presence
  oled.print("Presence: ");
  if (!s.contact) oled.print("No contact");        // a monitoring gap, said so
  else            oled.print(s.present ? "Yes" : "None");

  // DEMO MODE takes the last two lines (agreed 27 Sept): the virtual clock,
  // and the last virtual hour's score. They come back when the demo ends.
  if (s.demo) {
    oled.setCursor(0, 46);
    oled.print(s.demo1);
    oled.setCursor(0, 56);
    oled.print(s.asking ? "Checking in..." : s.demo2);   // a real check-in still shows
    oled.display();
    return;
  }

  oled.setCursor(0, 46);                           // last movement
  oled.print("Last Movement: ");                   // 15 characters; 6 left
  if (s.quietS < 60) {                             // "59s"
    oled.print(s.quietS); oled.print("s");
  } else if (s.quietS < 3600) {                    // "45 min"
    oled.print(s.quietS / 60); oled.print(" min");
  } else {                                         // "2h 15m"
    oled.print(s.quietS / 3600); oled.print("h ");
    oled.print((s.quietS % 3600) / 60); oled.print("m");
  }

  oled.setCursor(0, 56);                           // bottom row
  if (s.asking) {
    oled.print("Checking in...");                  // the ladder is running
  } else {
    // "Online: TheBlocksPlace 2.4" - or, offline, the network it is TRYING to
    // join, which is exactly when somebody at the panel needs to know it.
    String head = s.wifi ? "Online" : "Offline";
    if (s.net.length() == 0) {
      oled.print(head);                            // no network chosen at all
    } else {
      head += ": ";
      int room = 21 - (int)head.length();          // characters left on the line
      oled.print(head);
      if ((int)s.net.length() <= room) {
        oled.print(s.net);                         // fits: shown still
      } else {
        // TOO LONG: IT SLIDES, one character a frame - a ticker, moving at the
        // screen's own once-a-second redraw. A smooth pixel slide would need
        // ten redraws a second, and on this 100 kHz bus each one holds taskIO
        // for about 0.1 s - the task that also reads the emergency button.
        static uint16_t tick = 0;
        String loop = s.net + "   ";               // a gap before it comes round
        int start = tick++ % loop.length();
        String window;
        for (int i = 0; i < room; i++) window += loop[(start + i) % loop.length()];
        oled.print(window);
      }
    }
  }

  oled.display();                                  // one push per frame
}