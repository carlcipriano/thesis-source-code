// =============================================================================
//  AcAmp.h - ZMCT103C current transformer on a household appliance circuit.
//
//  WHAT IT IS FOR: appliance activity as a behaviour signal.
//  "The kitchen circuit drew current this morning" means somebody cooked. No
//  draw all day, on a circuit that normally sees daily use, is exactly the kind
//  of anomaly the Isolation Forest should learn. It pairs with the time
//  features: draw at 07:00 is breakfast, the same draw at 03:00 is not.
//
//  IT DOES NOT SENSE MAINS PRESENCE. A CT measures current, not voltage - mains
//  present with nothing switched on reads zero, identical to a blackout. Mains
//  presence is the relay's job, in Power.h.
//
//  HOW THE MEASUREMENT WORKS:
//  The output is an alternating signal centred on a DC bias. Averaging gives the
//  bias; the RMS of the deviation from it is proportional to current. The bias
//  is measured rather than assumed, so both module variants work.
//
//  ACCURACY: +/-10 to 20 %. The ESP32 ADC is non-linear near the rails and this
//  is a cheap CT. Adequate for "is anything running" and rough load; not for
//  billing. It also cannot tell a kettle from a fan - only how much current
//  flows through the one conductor it surrounds.
//
//  THE 0.5 A FLOOR: "in use" is decided in amperes, not raw counts, and nothing
//  under ac.min_amps counts. No cooking appliance draws less than half an amp -
//  a rice cooker is 3 to 5 A, a kettle more - while an unconnected or idle
//  input drifts around 0.1 to 0.3 A of pure noise. Judging in amps at a
//  threshold no real load can fall under is what makes the reading trustworthy
//  before calibration is even finished.
//
//  Philippine mains is 60 Hz, so one cycle is 16.7 ms and 100 ms covers six.
// =============================================================================

#pragma once                                       // include once per build
#include <Arduino.h>                               // core types

#define PIN_AC        7                            // ADC1_CH6, safe with Wi-Fi on
#define AC_SAMPLES    600                          // over ~100 ms, about 6 cycles
// Every 3 s, down from 10 (26 Sept): unplugging the appliance took up to ten
// seconds to reach the app, which read as a stuck value. One measurement holds
// taskIO for about 0.2 s (two passes of 600 samples), so 3 s costs under 7 %
// of that task - short enough that the buttons and the light bar never notice.
#define AC_PERIOD     3000UL                       // measure every 3 s
// Samples in one hour at that rate - the ceiling for each hourly bucket.
#define AC_PER_HOUR   (3600000UL / AC_PERIOD)

static float acRms = 0;                            // raw RMS in ADC counts, for calibration
static float acAmps = 0;                           // calibrated current, amperes
static bool acInUse = false;                       // is an appliance drawing now
static bool acKnown = false;                       // has a first reading happened
static uint32_t acLastRead = 0;                    // millis() of the last measurement

// Rolling 24-hour picture, one bucket per hour of the day. Each bucket counts
// the samples (one every AC_PERIOD) that saw an appliance running, so
// AC_PER_HOUR = a full hour.
// This is the "sign of life" a caregiver can read at a glance: cooked at 7,
// boiled water at 10, nothing since.
static uint16_t acHourSamples[24] = {0};           // samples in use, per hour
static int acLastHour = -1;                        // to detect the rollover
static uint32_t acLastUseAt = 0;                   // millis() of the last draw
static bool acEverUsed = false;                    // has anything run at all


// -----------------------------------------------------------------------------
//  Configure the ADC. 11 dB attenuation gives roughly the full 0-3.3 V range.
// -----------------------------------------------------------------------------
static void acBegin() {
  analogSetPinAttenuation(PIN_AC, ADC_11db);       // full-scale input range
  stSet(ST_CT, ST_OK, "waiting");                  // configured; no reading yet
  diagLog("[AC] appliance current sensor ready");
}


// -----------------------------------------------------------------------------
//  One measurement. Called from taskIO every AC_PERIOD.
//
//  The sampling loop takes about 100 ms. taskIO also reads the emergency button,
//  but a press lasts far longer than that, so the delay is invisible.
// -----------------------------------------------------------------------------
static void acTick() {
  if (millis() - acLastRead < AC_PERIOD) return;   // not yet
  acLastRead = millis();                           // reset the timer

  // Pass one: find the DC bias by averaging. Measured, not assumed, because
  // module types differ and the trimmer moves it.
  uint32_t sum = 0;                                // running total
  for (int i = 0; i < AC_SAMPLES; i++) {           // collect samples
    sum += analogRead(PIN_AC);                     // raw count
  }
  float bias = (float)sum / AC_SAMPLES;            // the midpoint

  // Pass two: RMS of the deviation from that bias.
  double sq = 0;                                   // sum of squares
  for (int i = 0; i < AC_SAMPLES; i++) {           // collect again
    float d = analogRead(PIN_AC) - bias;           // deviation
    sq += (double)d * d;                           // accumulate
  }
  acRms = sqrt(sq / AC_SAMPLES);                   // RMS in ADC counts

  // Convert to amperes. counts_per_amp comes from calibration against a known
  // load; noise_counts is what the sensor reads with nothing flowing.
  float noise = cfgFloat("ac.noise_counts", 4.0);        // zero-current offset
  float perAmp = cfgFloat("ac.counts_per_amp", 100.0);   // calibration constant
  acAmps = (acRms > noise) ? (acRms - noise) / perAmp : 0.0;

  // What a caregiver sees on /status: amperes only. The raw count is a
  // calibration figure and lives in the serial log below, where it belongs.
  {
    char cb[24];                                   // scratch for the detail
    snprintf(cb, sizeof(cb), "%.2f A", (double)acAmps);
    stSet(ST_CT, ST_OK, cb);                       // sampling is running
  }

  // Is anything actually running? Decided in amperes, at a floor no cooking
  // appliance can fall under, so idle noise can never register as a meal.
  float minAmps = cfgFloat("ac.min_amps", 0.5);    // half an amp, see the header
  bool nowUsing = (acAmps >= minAmps);             // something real is drawing

  // Bucket it by hour of the day, so the caregiver sees WHEN, not just whether.
  time_t now = time(nullptr);                      // system time
  if (now > 1700000000) {                          // only with a real clock
    struct tm t;                                   // broken-down time
    localtime_r(&now, &t);                         // to local

    if (t.tm_hour != acLastHour) {                 // the hour has rolled over
      acHourSamples[t.tm_hour] = 0;                // clear this slot, 24 h ago
      acLastHour = t.tm_hour;                      // remember it
    }
    if (nowUsing && acHourSamples[t.tm_hour] < AC_PER_HOUR) {   // never past a full hour
      acHourSamples[t.tm_hour]++;                  // count this sample
    }
  }

  if (nowUsing) {                                  // something is running
    acLastUseAt = millis();                        // for "last used" reporting
    acEverUsed = true;                             // at least once
  }

  // Log only on a change of state. At one reading every few seconds, printing
  // every sample would bury everything else in the serial log.
  if (!acKnown || nowUsing != acInUse) {           // first reading, or it changed
    acKnown = true;                                // no longer the first
    acInUse = nowUsing;                            // adopt the new state
    diagLog("[AC] current draw %.2f A - %s  (raw %.1f)",
            acAmps, acInUse ? "appliance in use" : "no appliance use", acRms);
  }
}


static float acCurrent()  { return acAmps; }       // amperes, calibrated
static float acCounts()   { return acRms; }        // raw ADC counts, for calibration
static bool  acApplianceInUse() { return acInUse; }    // behaviour signal

// -----------------------------------------------------------------------------
//  Minutes of appliance use in a given hour of the day.
// -----------------------------------------------------------------------------
static uint8_t acMinutesInHour(int hour) {
  if (hour < 0 || hour > 23) return 0;             // out of range
  uint16_t s = acHourSamples[hour];                // samples counted
  uint8_t mins = (uint8_t)((s * (AC_PERIOD / 1000UL)) / 60);   // to minutes
  return mins > 60 ? 60 : mins;                    // cap at a full hour
}

// How long since anything last ran, in minutes. 0xFFFF means never.
static uint16_t acMinutesSinceUse() {
  if (!acEverUsed) return 0xFFFF;                  // nothing yet this session
  return (uint16_t)((millis() - acLastUseAt) / 60000UL);
}


// -----------------------------------------------------------------------------
//  Render the day as a text bar chart for Telegram.
//
//  Deliberately text and not an image: a code block renders in monospace on
//  every phone, costs nothing to generate on the ESP32, and can be read on a
//  basic handset. The point is not precision - it is the SHAPE of the day.
// -----------------------------------------------------------------------------
static String acChart() {
  String out = "*Appliance use today*\n\n";        // header

  time_t now = time(nullptr);                      // system time
  int nowHour = -1;                                // current hour, if known
  if (now > 1700000000) {                          // clock is set
    struct tm t;                                   // broken-down
    localtime_r(&now, &t);                         // to local
    nowHour = t.tm_hour;                           // remember it
  }

  out += "```\n";                                  // monospace block

  bool any = false;                                // did anything run at all
  for (int h = 0; h < 24; h++) {                   // every hour of the day
    uint8_t mins = acMinutesInHour(h);             // how long it ran
    if (mins > 0) any = true;                      // something happened

    char line[40];                                 // one row
    int blocks = (mins + 5) / 6;                   // 0-10 blocks, 6 min each
    String bar;                                    // the bar itself
    for (int b = 0; b < 10; b++) {                 // fixed width, so rows align
      bar += (b < blocks) ? "#" : ".";             // filled or empty
    }
    snprintf(line, sizeof(line), "%02d %s %2d min%s\n",
             h, bar.c_str(), mins, (h == nowHour) ? "  <- now" : "");
    out += line;                                   // add the row
  }
  out += "```\n";                                  // end the block

  if (!any) {                                      // nothing all day
    out += "\n_No appliance use recorded yet._";
    return out;                                    // done
  }

  // The sentence that matters. A caregiver should not have to read the chart
  // to learn the one thing they came for.
  uint16_t since = acMinutesSinceUse();            // minutes since last draw
  out += "\n";                                     // spacer
  if (acApplianceInUse()) {                        // running right now
    out += "An appliance is running now (" + String(acCurrent(), 2) + " A).";
  } else if (since == 0xFFFF) {                    // never seen
    out += "Nothing has been used since the monitor started.";
  } else if (since < 60) {                         // recent
    out += "Last used " + String(since) + " minutes ago.";
  } else {                                         // a while
    out += "Last used " + String(since / 60) + " hours " +
           String(since % 60) + " minutes ago.";
  }
  return out;                                      // formatted for Telegram
}