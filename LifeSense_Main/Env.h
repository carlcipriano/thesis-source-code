// =============================================================================
//  Env.h - DS3231 real-time clock and BME280 environment sensor.
//
//  WHY THE RTC MATTERS MORE THAN IT LOOKS:
//  Without it the clock comes only from NTP, so boot blocks waiting for a sync,
//  and any row logged during a router outage is stamped with uptime and is
//  useless for training. The DS3231 makes time available a few milliseconds
//  after power-on, with or without internet.
//
//  THE RTC HOLDS UTC. NTP delivers UTC and configTime() applies the timezone
//  offset on top. Storing local time here would double-count the offset.
//
//  BME280 vs BMP280: the boards are silkscreened identically as GY-BM E/P 280.
//  Only the chip ID separates them - 0x60 is a BME280 with humidity, 0x58 is a
//  BMP280 without. This build confirmed 0x60. Humidity matters because the heat
//  index cannot be computed without it, and dry heat at 34 C is far less
//  dangerous to an older person than humid heat at the same temperature.
// =============================================================================

#pragma once                                       // include once per build
#include <Arduino.h>                               // core types
#include <Wire.h>                                  // I2C bus
#include <RTClib.h>                                // DS3231 driver
#include <Adafruit_BME280.h>                       // temperature, humidity, pressure
#include <sys/time.h>                              // settimeofday()

#define I2C_SDA     8                              // shared I2C data
#define I2C_SCL     9                              // shared I2C clock
#define BME_ADDR    0x76                           // confirmed by the bus scan
#define ENV_READ_MS 10000                          // room climate changes slowly

static RTC_DS3231 rtc;                             // the clock
static Adafruit_BME280 bme;                        // the environment sensor

static bool rtcReady = false;                      // false if the DS3231 is absent
static bool bmeReady = false;                      // false if the sensor is absent
static float envTemp = NAN;                        // last temperature, degrees C
static float envHum = NAN;                         // last humidity, percent
static float envPressure = NAN;                    // last pressure, hPa
static uint32_t envLastRead = 0;                   // millis() of the last read


// -----------------------------------------------------------------------------
//  Start I2C, the clock and the sensor. Call BEFORE Wi-Fi, so that the system
//  clock is already correct while the network is still connecting.
// -----------------------------------------------------------------------------
static bool envBegin() {
  Wire.begin(I2C_SDA, I2C_SCL);                    // explicit pins on the S3
  Wire.setClock(100000);                           // forgiving of long leads

  if (!rtc.begin()) {                              // no DS3231
    diagLog("[RTC] not responding - falling back to NTP only");
    stSet(ST_RTC, ST_FAIL, "no reply 0x68");       // visible on /status
  } else {
    rtcReady = true;                               // clock available

    DateTime chk = rtc.now();                      // what the chip actually holds
    diagLog("[RTC] chip says %04d-%02d-%02d %02d:%02d:%02d UTC",
                  chk.year(), chk.month(), chk.day(),
                  chk.hour(), chk.minute(), chk.second());

    if (rtc.lostPower()) {                         // coin cell flat or first run
      diagLog("[RTC] lost power - time is not trustworthy until NTP syncs");
    } else {
      // Seed the system clock from the RTC immediately, so timestamps are real
      // before Wi-Fi has even connected.
      struct timeval tv;                           // what settimeofday wants
      tv.tv_sec = rtc.now().unixtime();            // UTC seconds from the RTC
      tv.tv_usec = 0;                              // no sub-second precision
      settimeofday(&tv, nullptr);                  // set the system clock
      diagLog("[RTC] system clock seeded from the DS3231");
    }
    diagLog("[RTC] chip temperature %.1f C", rtc.getTemperature());

    // Report the time itself as the detail, so a wrong clock is visible at a
    // glance rather than needing a second command to check.
    char rb[24];                                   // scratch for the stamp
    DateTime nw = rtc.now();                       // read it once
    snprintf(rb, sizeof(rb), "%02d:%02d %02d/%02d",
             nw.hour(), nw.minute(), nw.day(), nw.month());
    stSet(ST_RTC, ST_OK, rb);                      // e.g. "09:34 29/08"
  }

  if (!bme.begin(BME_ADDR)) {                      // wrong chip, or absent
    // Report what is actually on the bus rather than a bare failure.
    Wire.beginTransmission(BME_ADDR);              // talk to the sensor
    Wire.write(0xD0);                              // the chip-ID register
    if (Wire.endTransmission() == 0 && Wire.requestFrom(BME_ADDR, 1) == 1) {
      uint8_t id = Wire.read();                    // whatever it reports
      diagLog("[ENV] chip id 0x%02X - %s", id,
                    id == 0x58 ? "BMP280, no humidity available" : "unknown part");
    } else {
      diagLog("[ENV] nothing answering at 0x76");
    }
    stSet(ST_BME, ST_FAIL, "wrong chip id");       // not a BME280
  } else {
    bmeReady = true;                               // sensor available
    // Weather-station preset: heavy oversampling, slow standby. Room climate
    // does not need fast sampling, and this keeps the noise down.
    bme.setSampling(Adafruit_BME280::MODE_NORMAL,      // continuous measurement
                    Adafruit_BME280::SAMPLING_X2,      // temperature
                    Adafruit_BME280::SAMPLING_X16,     // pressure
                    Adafruit_BME280::SAMPLING_X1,      // humidity
                    Adafruit_BME280::FILTER_X16,       // smoothing
                    Adafruit_BME280::STANDBY_MS_500);
    diagLog("[ENV] BME280 ready, chip id 0x%02X", bme.sensorID());
    char eb[24];                                   // scratch for the detail
    snprintf(eb, sizeof(eb), "id 0x%02X", bme.sensorID());
    stSet(ST_BME, ST_OK, eb);                      // "id 0x60" proves it is a BME
  }
  return rtcReady || bmeReady;                     // something is present
}


// -----------------------------------------------------------------------------
//  Write the current system time back to the RTC. Called after an NTP sync, so
//  the clock is disciplined whenever internet is available.
// -----------------------------------------------------------------------------
static void envSyncRtc() {
  if (!rtcReady) return;                           // no clock fitted
  time_t now = time(nullptr);                      // system time, UTC
  if (now < 1700000000) return;                    // not a real time, do not store
  rtc.adjust(DateTime((uint32_t)now));             // store UTC in the RTC
  diagLog("[RTC] updated from NTP");               // confirm
}


// -----------------------------------------------------------------------------
//  Refresh the cached readings. Called from taskIO. Cheap and non-blocking.
// -----------------------------------------------------------------------------
static void envTick() {
  if (!bmeReady) return;                           // nothing to read
  if (millis() - envLastRead < ENV_READ_MS) return;    // not yet
  envLastRead = millis();                          // reset the timer

  envTemp = bme.readTemperature();                 // degrees C
  envHum = bme.readHumidity();                     // percent relative
  envPressure = bme.readPressure() / 100.0F;       // hPa
}


// -----------------------------------------------------------------------------
//  THE SENSOR SITS IN THE PANEL'S BOX, next to the ESP32, the LM2596 and the
//  SIM800L, and reads warm: 30.3 C against a room thermometer's 28.2 C on
//  28 Sept, with the cover open. So there is a correction, set by hand
//  against a thermometer - env.temp_offset_tenths, in TENTHS of a degree
//  (-21 = -2.1 C), because the config file stores 0.0 as 0 and would then
//  refuse a decimal. The app asks what the thermometer reads and works it out.
// -----------------------------------------------------------------------------
static float envOffsetC() {
  return cfgInt("env.temp_offset_tenths", 0) / 10.0f;
}

// What the sensor itself reads, before the correction. The DS3231's own
// sensor, coarse but real, when no BME280 is fitted.
static float envRawTempC() {
  if (bmeReady && !isnan(envTemp)) return envTemp; // the good reading
  if (rtcReady) return rtc.getTemperature();       // rough, but better than nothing
  return NAN;                                      // no source at all
}

// Room temperature: the sensor's reading, corrected.
static float envTempC() {
  const float t = envRawTempC();
  return isnan(t) ? t : t + envOffsetC();
}

// Saturation vapour pressure, hPa (Magnus formula, over water).
static float envSatVap(float t) {
  return 6.112f * expf(17.62f * t / (243.12f + t));
}

// Relative humidity, or NAN when no BME280 is fitted.
//
// CORRECTED TOO, and this is not optional. The sensor measures humidity at ITS
// OWN, warmer temperature, where the same air holds more water - so it reads
// low. Correcting the temperature alone would make the heat index wrong the
// other way: on 28 Sept, 30.4 C at 70 % felt like 36.0 C (the urgent band);
// 28.2 C at 70 % gives 31.2 C; 28.2 C at the corrected 79 % gives 32.6 C.
// The water in the air is the same; only the temperature it is judged at moves.
static float envHumidity() {
  if (!bmeReady || isnan(envHum)) return NAN;
  const float off = envOffsetC();
  if (off == 0.0f) return envHum;
  const float rh = envHum * envSatVap(envTemp) / envSatVap(envTemp + off);
  return rh > 100.0f ? 100.0f : (rh < 0.0f ? 0.0f : rh);
}


// -----------------------------------------------------------------------------
//  Heat index - what the temperature FEELS like once humidity is accounted for.
//
//  This is the number that matters for an older person, not dry temperature.
//  At 34 C, 40 % humidity feels like 34 C; at 34 C and 80 % it feels like 48 C,
//  which is genuinely dangerous. PAGASA issues its warnings on this basis.
//
//  Rothfusz regression, the same formula the US NWS uses. It is defined in
//  Fahrenheit, so convert in and back out.
// -----------------------------------------------------------------------------
static float envHeatIndex() {
  float t = envTempC();                            // degrees C
  float h = envHumidity();                         // percent
  if (isnan(t) || isnan(h)) return NAN;            // cannot compute without both

  float f = t * 9.0 / 5.0 + 32.0;                  // to Fahrenheit

  // Below about 27 C the regression is not valid and the heat index is simply
  // the air temperature.
  if (f < 80.0) return t;                          // nothing to adjust

  float hi = -42.379 + 2.04901523 * f + 10.14333127 * h
             - 0.22475541 * f * h - 0.00683783 * f * f
             - 0.05481717 * h * h + 0.00122874 * f * f * h
             + 0.00085282 * f * h * h - 0.00000199 * f * f * h * h;

  return (hi - 32.0) * 5.0 / 9.0;                  // back to Celsius
}