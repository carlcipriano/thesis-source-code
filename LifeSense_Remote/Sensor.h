// =============================================================================
//  Sensor.h - C1001 60GHz mmWave on the remote node.
//
//  WHY A TASK AND NOT loop():
//  Every hu.* call blocks until the sensor answers, and a dead sensor blocks for
//  the library's full timeout. loop() owns the emergency button and ESP-NOW, so
//  it must never wait on a radar. The task polls; loop() only drains a queue.
//
//  WIRING (classic ESP32-WROOM-32):
//    C1001 VCC -> 5V     C1001 GND -> GND
//    C1001 TX  -> GPIO16 (Serial1 RX)   C1001 RX -> GPIO17 (Serial1 TX)
// =============================================================================

#pragma once                                       // include once per build
#include <Arduino.h>                               // core types
#include "DFRobot_HumanDetection.h"                // the patched DFRobot library
#include "protocol.h"                              // EV_* event codes
#ifndef PIN_LED                                    // the .ino defines this later,
#define PIN_LED 26                                 // so Sensor.h needs its own copy
#endif

#define C1001_RX        16                         // ESP32 receives here <- sensor TX
#define C1001_TX        17                         // ESP32 transmits here -> sensor RX
// =============================================================================
//  MOUNTING HEIGHT - EDIT THIS ONE LINE, AND READ THE NOTE.
//
//  Set it to the TRUE distance from the sensor face to the floor, in cm.
//  Measure it; do not estimate it.
// =============================================================================
#define INSTALL_HEIGHT  230                        // cm, measured sensor face to floor
                                                   // (mock ceiling, measured 2026-09-21)

// -----------------------------------------------------------------------------
//  WHY THERE IS COMPENSATION CODE BELOW, AND WHY IT IS NOT A HACK
//
//  dmInstallHeight() SILENTLY REJECTS values outside a band the manufacturer
//  does not publish. Measured on this sensor: 150, 200 and 250 were all
//  rejected; 280 was accepted. The true minimum is somewhere in 251-280 cm.
//  A rejected value is not reported as an error - the sensor simply keeps its
//  270 cm default, and the write appears to succeed.
//
//  The mock ceiling used for testing and for the panel demonstration is about
//  2.3-2.4 m, which is BELOW that minimum. So the sensor will keep believing it
//  is at 270 cm however politely we ask.
//
//  That matters because the radar measures the distance to a target and works
//  out height above the floor by subtracting:
//
//      height_above_floor = install_height - measured_distance
//
//  If it believes 270 while actually at 235, every height it computes is 35 cm
//  too tall. A person lying on the floor at a true 20 cm computes as 55 cm -
//  and if the classifier's "fall break height" threshold sits below that, the
//  fall is never recognised. That is a complete explanation for a fall alarm
//  that will not trigger on a low mock ceiling, and it is geometry, not
//  sensitivity: FALL_SENS is already at its maximum of 3.
//
//  THE FIX: measure the error and correct for it. After configuring, read the
//  height back. If the sensor kept a different number, the difference is a
//  known constant offset, and raising the fall break height by exactly that
//  much puts the threshold back over the real floor.
//
//  This is declared behaviour, not a fudge - it is reported on the serial log
//  at boot, and it belongs in Chapter III as a documented limitation of the
//  test rig together with the height actually achieved.
// -----------------------------------------------------------------------------
#define FALL_SECONDS    5                          // confirm delay before a fall is reported
#define UNMANNED_SECS   1                          // delay before "nobody present" is output
#define DWELL_SECONDS   200                        // motionless this long = stationary dwell
#define FALL_SENS       3                          // 0-3, higher is more sensitive
#define POLL_MS         1000                       // one full read cycle per second
#define FAULT_STRIKES   2                          // bad reads in a row before crying fault
#define LIVENESS_CYCLES 10                         // probe the sensor every N polls (~10 s)
#define INTENSITY_STEP  8                          // report movement when it moves this much
                                                   // (0-100 scale). Small enough that the model
                                                   // sees real variation, large enough that a
                                                   // still person does not flood the link.

DFRobot_HumanDetection hu(&Serial1);               // the sensor, on UART1

struct SensorEvent {                               // one thing worth telling Main
  uint8_t type;                                    // an EventType from protocol.h
  uint8_t value;                                   // meaning depends on type
};

static QueueHandle_t qSensor = NULL;               // task -> loop(), never the reverse
static TaskHandle_t  hTaskSensor = NULL;           // kept so its stack can be measured
static bool sensorReady = false;                   // true once init has succeeded
static volatile bool fallLatched = false;          // true once a fall or button owns the LED

// ---- The radar's CURRENT state, refreshed every poll ------------------------
// loop() reads these when it builds ANY outgoing packet, so presence and
// movement ride along with every event and with the 30-second heartbeat.
// See the flag-bit note in protocol.h for why that matters: a single lost
// EV_PRESENCE used to leave the gateway wrong about the room indefinitely.
static volatile uint8_t radarPresent = 0;          // 0 nobody, 1 somebody
static volatile uint8_t radarMotion  = 0;          // 0 none, 1 still, 2 active
static volatile bool    radarValid   = false;      // false until the first clean read
static uint16_t acceptedHeight = 0;                // what the sensor settled on at boot;
                                                   // may differ from INSTALL_HEIGHT if it
                                                   // rejected the value - see the note above


// -----------------------------------------------------------------------------
//  Bring the radar up. Runs inside the task because hu.begin(), configWorkMode()
//  and sensorRet() each hold a hardcoded 10 s delay - about 30 s of silence at
//  boot is normal, not a hang.
// -----------------------------------------------------------------------------
static void sensorConfigure() {
  Serial1.begin(115200, SERIAL_8N1, C1001_RX, C1001_TX);   // explicit pins: default 9/10 is the flash
  // NOTE - before ceiling mounting: a pull-up on C1001_RX stops a floating pin
  // (loose connector, sensor unpowered) being parsed as sensor data. Enable
  // once the cable is fixed; it must come AFTER Serial1.begin().
  // pinMode(C1001_RX, INPUT_PULLUP);

  Serial.println("[C1001] initialising");          // expect a long pause here
  while (hu.begin() != 0) {                        // retry until the sensor answers
    Serial.println("[C1001] init error - check 5V at the sensor pad");
    vTaskDelay(pdMS_TO_TICKS(1000));               // yield, unlike delay() in a callback
  }

  while (hu.configWorkMode(hu.eFallingMode) != 0) {   // fall mode, not sleep mode
    Serial.println("[C1001] work mode error");     // keep trying
    vTaskDelay(pdMS_TO_TICKS(1000));               // yield between attempts
  }

  hu.configLEDLight(hu.eHPLed, 1);                 // onboard presence LED on
  hu.configLEDLight(hu.eFALLLed, 1);               // onboard fall LED on - visible from a ladder
  hu.dmInstallHeight(INSTALL_HEIGHT);              // reference plane for posture height
  hu.dmFallTime(FALL_SECONDS);                     // rejects sitting down quickly
  hu.dmUnmannedTime(UNMANNED_SECS);                // debounce for "person left"
  hu.dmFallConfig(hu.eResidenceTime, DWELL_SECONDS);   // motionless threshold
  hu.dmFallConfig(hu.eFallSensitivityC, FALL_SENS);    // classifier sensitivity
  // ENABLE THE STATIC-RESIDENCY DETECTOR EXPLICITLY.
  // Rule F2 - the slow collapse that never looks like a fall - depends on this
  // being on. The dwell TIME was always set, but the switch that turns the
  // feature on never was, so the whole rule rested on an undocumented default.
  // A safety behaviour must never rest on a default the vendor does not state.
  hu.dmFallConfig(hu.eResidenceSwitchC, 1);        // 1 = report stationary dwell
  hu.sensorRet();                                  // MUST reset, or settings do not take

  // ---- Did it accept the height we asked for? ----------------------------
  // The readback is the only way to tell. Asking for 270 and reading back 270
  // proves nothing at all, because 270 is also what it keeps when it refuses.
  uint16_t got = hu.dmGetInstallHeight();          // what the sensor actually holds
  acceptedHeight = got;                            // the liveness probe watches this
  int16_t  offset = (int16_t)got - (int16_t)INSTALL_HEIGHT;   // its error, in cm

  if (got == 0) {                                  // no answer at all
    Serial.println("[C1001] height readback failed - sensor not answering");
  } else if (offset == 0) {                        // accepted, nothing to correct
    Serial.printf("[C1001] height %u cm accepted as asked\n", got);
  } else {
    // REJECTED. Correct the fall threshold by exactly the error, so that the
    // classifier's idea of "floor level" lands back on the real floor.
    Serial.printf("[C1001] *** height REJECTED: asked %d cm, sensor kept %u cm\n",
                  INSTALL_HEIGHT, got);
    Serial.printf("[C1001] *** every height it reports is %d cm out\n", offset);

    uint16_t baseBreak = hu.getFallData(hu.eFallBreakHeight);   // its own default
    if (baseBreak == 0) {                          // could not read it
      Serial.println("[C1001] *** fall break height unreadable - NOT compensating");
      Serial.println("[C1001] *** fall detection will be unreliable at this height");
    } else {
      uint16_t corrected = (uint16_t)((int16_t)baseBreak + offset);   // shift it
      hu.dmFallConfig(hu.eFallBreakHeightC, corrected);   // apply the correction
      hu.sensorRet();                              // settings only take after a reset
      Serial.printf("[C1001] *** fall break height %u -> %u cm to compensate\n",
                    baseBreak, hu.getFallData(hu.eFallBreakHeight));
      Serial.println("[C1001] *** REPORT THIS IN CHAPTER III - the rig is below");
      Serial.println("[C1001] *** the sensor's accepted mounting range");
    }
  }

  Serial.printf("[C1001] height %d cm (asked %d), fall %d s, dwell %d s, sens %d, break %u cm\n",
                hu.dmGetInstallHeight(), INSTALL_HEIGHT,   // readback proves what was accepted
                hu.getFallTime(), hu.getStaticResidencyTime(),
                hu.getFallData(hu.eFallSensitivity),
                hu.getFallData(hu.eFallBreakHeight));
  sensorReady = true;                              // loop() may now trust the readings
}


// -----------------------------------------------------------------------------
//  Poll the radar and queue only CHANGES. Sending a packet every second would
//  drown the link and teach the Isolation Forest nothing.
// -----------------------------------------------------------------------------
static void taskSensor(void *pv) {
  sensorConfigure();                               // ~30 s, off the critical path

  uint16_t lastPresence = 0xFF;                    // impossible value forces a first report
  uint16_t lastMotion   = 0xFF;                    // same for motion class
  uint16_t lastRange    = 0;                       // last intensity actually reported
  uint16_t lastFall     = 0;                       // falls are reported on the rising edge only
  uint16_t lastDwell    = 0;                       // dwell likewise
  uint8_t  strikes      = 0;                       // consecutive unreadable cycles
  bool     faultSent    = false;                   // so the fault is announced once
  uint8_t  cycle        = 0;                       // counts polls, for the liveness probe
  bool     heightWarned = false;                   // warn once, not every probe

  for (;;) {                                       // forever
    uint16_t fall     = hu.getFallData(hu.eFallState);            // 1 = fallen - read FIRST
    uint16_t dwell    = hu.getFallData(hu.estaticResidencyState); // 1 = motionless too long
    uint16_t presence = hu.smHumanData(hu.eHumanPresence);        // 0 none, 1 present - proven in C1001.ino
    uint16_t motion   = hu.smHumanData(hu.eHumanMovement);        // 0 none, 1 still, 2 active
    uint16_t range    = hu.smHumanData(hu.eHumanMovingRange);     // 0-100 body movement

    SensorEvent e;                                 // what we might report

    fall  = (fall  == 1) ? 1 : 0;                  // normalise: any other value = "not fallen"
    dwell = (dwell == 1) ? 1 : 0;                  // so a junk read cannot poison the edge test

    if (fall == 1 && lastFall == 0) {              // RISING EDGE ONLY - Main alarms on any EV_FALL
      e.type = EV_FALL; e.value = 1;               // the big one
      xQueueSend(qSensor, &e, 0);                  // hand to loop() to transmit
      digitalWrite(PIN_LED, HIGH);                 // latch locally - visible without serial
      fallLatched = true;                          // stop onSent() wiping the latch
      Serial.println("[C1001] FALL");              // log it
    }
    lastFall = fall;                               // remember for next cycle

    if (dwell == 1 && lastDwell == 0) {            // motionless past the threshold
      e.type = EV_DWELL; e.value = 1;              // the case fall detection misses
      xQueueSend(qSensor, &e, 0);                  // report once per onset
      Serial.println("[C1001] stationary dwell");  // log it
    }
    lastDwell = dwell;                             // remember

    // ---- IS THE RADAR ACTUALLY ANSWERING? ----------------------------------
    //
    // THIS IS THE IMPORTANT ONE, AND IT USED TO BE IMPOSSIBLE.
    //
    // The old test was `presence > 1`. It can catch a nonsense value, and it is
    // kept below for that, but it can NEVER catch silence - because the library
    // cannot report silence. getFallData() and smHumanData() both start with
    // `ret = 0` and only overwrite it when the read succeeds; getData() returns
    // 2 on timeout, which the caller discards. So a sensor that has stopped
    // answering returns 0 to every question, and 0 means "nobody present, not
    // moving, has not fallen" - a calm, empty room, reported forever.
    //
    // That is the exact failure this system exists to prevent, and it made both
    // EV_SENSOR_FAULT here and the FAULT branch on the gateway dead code.
    //
    // The fix needs a question whose answer cannot legitimately be zero.
    // dmGetInstallHeight() is one: it returns the configured mounting height,
    // which is always a few hundred centimetres on a working sensor. Zero means
    // the read failed, and that is unambiguous.
    //
    // It costs one extra UART exchange every ten seconds, and it doubles as the
    // readback check the install-height gotcha calls for - see the note in
    // sensorConfigure().
    if (++cycle >= LIVENESS_CYCLES) {              // time to prove it is alive
      cycle = 0;                                   // restart the count
      uint16_t askedBack = hu.dmGetInstallHeight();    // cannot be 0 if answering

      if (askedBack == 0) {                        // no answer at all
        if (++strikes >= FAULT_STRIKES && !faultSent) {   // persistent, not a glitch
          e.type = EV_SENSOR_FAULT;                // monitoring gap, not silence
          e.value = 1;                             // 1 = the radar
          xQueueSend(qSensor, &e, 0);              // never block the poll
          faultSent = true;                        // say it once
          Serial.println("[C1001] not responding - readback returned 0");
        }
      } else {                                     // it answered
        strikes = 0;                               // clean read resets the counter
        faultSent = false;                         // and re-arms the fault report

        // The sensor silently keeps its 270 cm default when asked for a height
        // it does not accept. If the readback disagrees with what we asked for,
        // fall geometry is wrong by the difference and every fall result is
        // measured against a sensor that thinks it is somewhere else.
        // Compare against what the sensor SETTLED ON at boot, not against what
        // we asked for. A rejection is already reported once, loudly, by
        // sensorConfigure(), and repeating it every ten seconds would bury the
        // log. A change from the settled value means something different and
        // worse: the sensor has reset itself and lost its configuration, which
        // silently returns fall geometry to the default.
        if (acceptedHeight && askedBack != acceptedHeight && !heightWarned) {
          heightWarned = true;                     // once per boot is enough
          Serial.printf("[C1001] WARNING height changed %u -> %u cm - the sensor "
                        "appears to have reset and lost its settings\n",
                        acceptedHeight, askedBack);
        }
      }
    }

    if (presence > 1) {                            // a nonsense value, not silence
      vTaskDelay(pdMS_TO_TICKS(POLL_MS));          // wait and retry
      continue;                                    // skip presence/motion only
    }

    // PUBLISH THE STATE BEFORE QUEUEING ANYTHING.
    // Every packet loop() sends from here on carries these, so the gateway is
    // resynchronised by the next heartbeat even if an event packet is lost.
    if (range > 100) range = 100;                  // clamp the intensity to 0-100
    radarPresent = (presence == 1) ? 1 : 0;        // authoritative presence
    radarMotion  = (motion <= 2) ? (uint8_t)motion : 0;   // authoritative class
    radarValid   = true;                           // the flags may now be trusted

    if (presence != lastPresence) {                // someone arrived or left
      e.type = EV_PRESENCE; e.value = (uint8_t)presence;   // 0 or 1
      xQueueSend(qSensor, &e, 0);                  // baseline data for Objective 2
      lastPresence = presence;                     // remember
    }

    // MOVEMENT INTENSITY IS REPORTED ON A CHANGE OF *VALUE*, NOT ONLY OF CLASS.
    //
    // This used to fire only when the class changed - none/still/active - and
    // then carried whatever the intensity happened to be at that instant. So
    // the whole of a person's activity within one class was invisible: the
    // gateway's `level` column barely moved, and the Isolation Forest feature
    // built on it (mean_body_movement) had almost nothing to split on. A forest
    // cannot learn from a column that does not vary.
    //
    // Reporting every change would flood the link, so a change of more than
    // INTENSITY_STEP is what counts. A class change always reports, whatever
    // the intensity did, because that is a real state transition.
    bool classChanged = (motion != lastMotion);    // a genuine state change
    int  drift = (int)range - (int)lastRange;      // how far the intensity moved
    if (drift < 0) drift = -drift;                 // magnitude only

    if (classChanged || drift >= INTENSITY_STEP) { // worth telling the gateway
      e.type = EV_MOTION;                          // movement report
      e.value = (uint8_t)range;                    // intensity 0-100
      xQueueSend(qSensor, &e, 0);                  // queue it
      lastMotion = motion;                         // remember the class
      lastRange  = range;                          // and the intensity we sent
    }

    vTaskDelay(pdMS_TO_TICKS(POLL_MS));            // yields the core between cycles
  }
}


// -----------------------------------------------------------------------------
//  Start the sensor. Call once from setup(), after ESP-NOW is up.
// -----------------------------------------------------------------------------
static void sensorBegin() {
  qSensor = xQueueCreate(8, sizeof(SensorEvent));  // small: only changes are queued
  if (!qSensor) {                                  // out of memory
    Serial.println("[C1001] queue creation failed");
    return;                                        // run without the radar
  }
  // 4096 bytes; measured peak use is 1516 B. The handle is kept so the health
  // line in the .ino can report the remaining headroom - a FreeRTOS stack lives
  // on the heap, and a task that overruns it corrupts its neighbours silently.
  xTaskCreatePinnedToCore(taskSensor, "sensor", 4096, NULL, 1, &hTaskSensor, 0);  // core 0
}