// =============================================================================
//  LifeSense_PortableModule.ino - the PORTABLE CALL MODULE
//
//  A hand-held call point - kept within reach at the bedside or in the
//  bathroom, NOT worn (the project has no wearables). One button with an LED
//  ring. Press it, and the panel raises a Level-3 help alarm exactly as it
//  does for the panel's own button.
//
//  HARDWARE
//    Seeed Studio XIAO ESP32-C3, 350 mAh LiPo on its BAT pads (it charges
//    the cell over USB-C), 12 mm push button with a 3-6 V LED ring.
//
//      D1 (GPIO3)  button to GND, 100 k pull-up to 3V3  - wakes the chip
//      D2 (GPIO4)  the button's LED ring (+)             - feedback
//      D0 (GPIO2)  battery divider midpoint, 2 x 470 k, 100 nF to GND
//
//  HOW IT SAVES ITS BATTERY
//  It is asleep almost all the time (the XIAO draws tens of microamps in deep
//  sleep) and wakes for only two reasons:
//    - the BUTTON: send EV_BUTTON, confirm with the LED, sleep again;
//    - the HEARTBEAT, once an hour: send EV_HEARTBEAT with the battery
//      voltage, so the panel knows it is alive and when it needs charging.
//  Every packet carries EVF_SLEEPY and, on HELLO and HEARTBEAT, the heartbeat
//  interval in `value` - so the panel treats an hour of silence as normal and
//  two missed heartbeats as a lost unit.
//
//  FINDING THE PANEL
//  The ESP-NOW handshake the ceiling unit uses: broadcast a HELLO, the panel
//  answers with CMD_PING naming its Wi-Fi channel, and from its reply we learn
//  its address. Channel and address are kept in RTC memory across sleep, so a
//  normal wake sends straight away; only if that fails does it sweep channels
//  1-13 to find the panel again (the router may have changed channel).
//
//  HOLD TO CALL (Gerald, 28 Sept). The button must be held for HOLD_MS -
//  2.5 s - before anything is sent, so a bump in a pocket or on the bedside
//  table does not call the family. A shorter press calls nobody: it sends a
//  heartbeat, so the panel's battery reading is refreshed on demand.
//
//  WHAT THE PERSON SEES (the LED ring)
//    steady on          - holding: keep holding
//    off                - let go early: no call (battery status sent quietly)
//    fast blink         - 2.5 s reached: calling, you can let go
//    slow blink, 10 s   - the panel has it: help is being called
//    three long flashes - the panel could not be reached (after two tries)
//
//  protocol.h MUST be byte-identical to LifeSense_Main/protocol.h.
// =============================================================================

#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <esp_sleep.h>
#include "protocol.h"

// ---- pins (XIAO ESP32-C3) ---------------------------------------------------
#define PIN_BUTTON    3       // D1 - only GPIO 0-5 can wake an ESP32-C3
#define PIN_LED       4       // D2 - the button's LED ring
#define PIN_BATTERY   2       // D0/A0 - half the battery voltage
#define DIVIDER       2.0f    // two equal resistors

// ---- timing -----------------------------------------------------------------
#define HOLD_MS       2500    // hold this long to call (Gerald, 28 Sept)
#define HEARTBEAT_MIN 60      // wake once an hour to say "still here"
#define SEND_TRIES    3       // unicast attempts before looking for the panel
#define PING_WAIT_MS  600     // per channel while sweeping, as the ceiling unit
#define ID_WAIT_MS    400     // after the panel answers, for its CMD_SET_ID
#define RELEASE_MAX_MS 10000  // a button held longer than this is stuck

// ---- kept across deep sleep (RTC memory; lost only if the power is) --------
RTC_DATA_ATTR static uint8_t  rtcChannel   = MESH_CHANNEL;
RTC_DATA_ATTR static uint8_t  rtcMain[6]   = {0};
RTC_DATA_ATTR static bool     rtcMainKnown = false;
RTC_DATA_ATTR static uint8_t  rtcId        = 0;
RTC_DATA_ATTR static uint32_t rtcSeq       = 0;
RTC_DATA_ATTR static uint32_t rtcWakes     = 0;

static const uint8_t BROADCAST[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

// ---- filled in by the ESP-NOW callbacks ---------------------------------------
static volatile bool    sentDone = false, sentOk = false;
static volatile bool    heardPing = false;
static volatile uint8_t pingChannel = 0;
static uint8_t          pingMac[6];
static volatile bool    gotId = false;
static volatile uint8_t newId = 0;


// =============================================================================
//  The LED ring. A small task draws the pattern, so it keeps blinking while
//  the radio is busy finding the panel.
// =============================================================================
enum LedMode : uint8_t { LED_OFF, LED_ON, LED_FAST, LED_SLOW, LED_FAILED };
static volatile LedMode ledMode = LED_OFF;

static void led(bool on) { digitalWrite(PIN_LED, on ? HIGH : LOW); }

static void ledTask(void *) {
  uint32_t t = 0;                                  // ms into the current pattern
  LedMode last = LED_OFF;
  for (;;) {
    const LedMode m = ledMode;
    if (m != last) { t = 0; last = m; }
    switch (m) {
      case LED_OFF:  led(false); break;
      case LED_ON:   led(true);  break;
      case LED_FAST: led((t / 100) % 2 == 0); break;          // 5 Hz: calling
      case LED_SLOW: led((t / 500) % 2 == 0); break;          // 1 Hz: help is coming
      case LED_FAILED:                                         // three 1-s flashes
        led(t < 4500 && (t % 1500) < 1000); break;
    }
    t += 20;
    vTaskDelay(pdMS_TO_TICKS(20));
  }
}

// Show a pattern for a while, then turn the ring off.
static void show(LedMode m, uint32_t ms) {
  ledMode = m;
  delay(ms);
  ledMode = LED_OFF;
  delay(40);                                       // let the task draw the "off"
}

// Battery voltage in millivolts: average of 8 readings, times the divider.
static uint16_t batteryMv() {
  uint32_t sum = 0;
  for (int i = 0; i < 8; i++) sum += analogReadMilliVolts(PIN_BATTERY);
  return (uint16_t)(sum / 8 * DIVIDER);
}

// The radio's channel can only be set in promiscuous mode - the same trick
// the ceiling unit uses.
static void setChannel(uint8_t ch) {
  esp_wifi_set_promiscuous(true);
  esp_wifi_set_channel(ch, WIFI_SECOND_CHAN_NONE);
  esp_wifi_set_promiscuous(false);
}

static void addPeer(const uint8_t *mac) {
  if (esp_now_is_peer_exist(mac)) esp_now_del_peer(mac);
  esp_now_peer_info_t p = {};
  memcpy(p.peer_addr, mac, 6);
  p.channel = 0;                                   // whatever channel the radio is on
  p.encrypt = false;
  esp_now_add_peer(&p);
}


// =============================================================================
//  ESP-NOW callbacks - they only record; the work is done in setup()
// =============================================================================
static void onSent(const wifi_tx_info_t *info, esp_now_send_status_t status) {
  // A UNICAST success means the panel's radio acknowledged the packet. A
  // broadcast always "succeeds", so it is never taken as proof of anything.
  sentOk = (status == ESP_NOW_SEND_SUCCESS);
  sentDone = true;
}

static void onReceive(const esp_now_recv_info_t *info, const uint8_t *data, int len) {
  if (len != sizeof(NodeCommand)) return;
  NodeCommand c;
  memcpy(&c, data, sizeof(c));
  if (c.version != PROTO_VERSION) return;          // a mismatched panel: say nothing
  if (c.targetId != 0 && rtcId != 0 && c.targetId != rtcId) return;
  if (c.type == CMD_PING) {                        // "here I am, on channel N"
    memcpy(pingMac, info->src_addr, 6);
    pingChannel = c.value;
    heardPing = true;
  } else if (c.type == CMD_SET_ID) {               // the panel numbers us
    newId = c.value;
    gotId = true;
  }
}


// =============================================================================
//  Sending
// =============================================================================
// One event to one address. Returns true only for a unicast the panel
// acknowledged (or, for the broadcast HELLO, once it has gone out).
static bool sendTo(const uint8_t *mac, uint8_t type, uint8_t value) {
  NodeEvent e = {};
  e.version    = PROTO_VERSION;
  e.nodeId     = rtcId;
  e.type       = type;
  e.value      = value;
  e.seq        = ++rtcSeq;
  e.uptimeSec  = rtcWakes;                         // a sleeper has no uptime: wakes
  e.battery_mV = batteryMv();
  e.rssiHint   = 128;
  e.flags      = EVF_SLEEPY;                       // no radar state to report
  sentDone = false;
  sentOk = false;
  if (esp_now_send(mac, (uint8_t *)&e, sizeof(e)) != ESP_OK) return false;
  const uint32_t t0 = millis();
  while (!sentDone && millis() - t0 < 200) delay(2);
  Serial.printf("[TX] %s value=%u seq=%lu bat=%u mV -> %s\n", eventName(type), value,
                (unsigned long)e.seq, e.battery_mV, sentOk ? "delivered" : "no ack");
  return sentOk;
}

// Find the panel: HELLO on each channel until it answers with CMD_PING.
// Two passes over 1-13; about 16 s at worst.
static bool findPanel() {
  for (int pass = 0; pass < 2; pass++) {
    for (uint8_t ch = 1; ch <= 13; ch++) {
      setChannel(ch);
      heardPing = false;
      gotId = false;
      sendTo(BROADCAST, EV_HELLO, HEARTBEAT_MIN);
      const uint32_t t0 = millis();
      while (!heardPing && millis() - t0 < PING_WAIT_MS) delay(5);
      if (!heardPing) continue;

      // Believe the channel the panel STATES, not the one we heard it on.
      const uint8_t real = (pingChannel >= 1 && pingChannel <= 13) ? pingChannel : ch;
      setChannel(real);
      rtcChannel = real;
      memcpy(rtcMain, pingMac, 6);
      rtcMainKnown = true;
      addPeer(rtcMain);
      const uint32_t t1 = millis();                // the panel numbers us next
      while (!gotId && millis() - t1 < ID_WAIT_MS) delay(5);
      if (gotId) rtcId = newId;
      Serial.printf("[CH] panel %s on channel %u, id %u\n", macToStr(rtcMain), real, rtcId);
      return true;
    }
  }
  Serial.println("[CH] panel not found");
  return false;
}

// Deliver one event: straight to the known panel, else find it and try again.
static bool deliver(uint8_t type, uint8_t value) {
  if (rtcMainKnown) {
    setChannel(rtcChannel);
    addPeer(rtcMain);
    for (int i = 0; i < SEND_TRIES; i++) {
      if (sendTo(rtcMain, type, value)) return true;
      delay(50);
    }
  }
  if (!findPanel()) return false;                  // the router may have moved channel
  for (int i = 0; i < SEND_TRIES; i++) {
    if (sendTo(rtcMain, type, value)) return true;
    delay(50);
  }
  return false;
}


// =============================================================================
//  Sleep
// =============================================================================
static void sleepNow() {
  ledMode = LED_OFF;
  delay(40);
  led(false);
  // Wait for the button to be let go - asleep with it held, the chip would
  // wake again at once. A button held longer than RELEASE_MAX_MS is taken as
  // stuck: this sleep then wakes only on the heartbeat, not on the button, so
  // a jammed button cannot flatten the battery by waking it over and over.
  const uint32_t t0 = millis();
  while (digitalRead(PIN_BUTTON) == LOW && millis() - t0 < RELEASE_MAX_MS) delay(10);
  const bool stuck = digitalRead(PIN_BUTTON) == LOW;

  esp_sleep_enable_timer_wakeup((uint64_t)HEARTBEAT_MIN * 60ULL * 1000000ULL);
  if (!stuck) {
    esp_deep_sleep_enable_gpio_wakeup(1ULL << PIN_BUTTON, ESP_GPIO_WAKEUP_GPIO_LOW);
  } else {
    Serial.println("[SLEEP] button stuck - waking on the heartbeat only");
  }
  Serial.printf("[SLEEP] for %d min\n", HEARTBEAT_MIN);
  Serial.flush();
  esp_deep_sleep_start();
}


// =============================================================================
//  Everything happens here, once per wake. loop() is never reached.
// =============================================================================
void setup() {
  rtcWakes++;
  pinMode(PIN_BUTTON, INPUT_PULLUP);               // the 100 k does the work asleep
  pinMode(PIN_LED, OUTPUT);
  led(false);

  const esp_sleep_wakeup_cause_t why = esp_sleep_get_wakeup_cause();
  bool pressed = (why == ESP_SLEEP_WAKEUP_GPIO) ||
                 (why == ESP_SLEEP_WAKEUP_UNDEFINED && digitalRead(PIN_BUTTON) == LOW);
  xTaskCreate(ledTask, "led", 2048, nullptr, 1, nullptr);

  Serial.begin(115200);
  Serial.printf("\n=== LifeSense Portable Call Module === wake %lu, %s\n",
                (unsigned long)rtcWakes,
                pressed ? "button" : (why == ESP_SLEEP_WAKEUP_TIMER ? "heartbeat" : "power on"));

  // HOLD TO CALL. The press woke the chip, so millis() - time since boot -
  // is close to how long the button has been held. Released before HOLD_MS:
  // not a call. It is sent as a heartbeat instead (Gerald, 29 Sept), so a
  // short press refreshes the battery reading on the panel without waiting
  // up to an hour. No LED pattern for it: nothing on the ring may look like
  // "help is being called" when it was not.
  bool statusOnly = false;
  if (pressed) {
    ledMode = LED_ON;                              // keep holding
    while (digitalRead(PIN_BUTTON) == LOW && millis() < HOLD_MS) delay(10);
    if (millis() < HOLD_MS) {
      Serial.printf("[BTN] let go after %lu ms - not a call, sending status\n",
                    (unsigned long)millis());
      ledMode = LED_OFF;                           // let go: the ring goes dark
      pressed = false;
      statusOnly = true;
    } else {
      ledMode = LED_FAST;                          // calling - you can let go
      Serial.println("[BTN] held 2.5 s - calling");
    }
  }

  WiFi.mode(WIFI_STA);                             // radio on, never joins a network
  WiFi.disconnect();
  if (esp_now_init() != ESP_OK) {
    Serial.println("[NOW] init failed");
    if (pressed) show(LED_FAILED, 4600);           // the person must know it failed
    sleepNow();
  }
  esp_now_register_send_cb(onSent);
  esp_now_register_recv_cb(onReceive);
  addPeer(BROADCAST);

  if (pressed) {
    // HELP. Two full attempts; the ring keeps blinking fast throughout.
    bool ok = deliver(EV_BUTTON, 1);
    if (!ok) ok = deliver(EV_BUTTON, 1);           // once more
    if (ok) show(LED_SLOW, 10000);                 // help is being called
    else    show(LED_FAILED, 4600);                // not reached: press again
  } else if (why == ESP_SLEEP_WAKEUP_TIMER || statusOnly) {
    deliver(EV_HEARTBEAT, HEARTBEAT_MIN);          // still here, and the battery
  } else {
    findPanel();                                   // first power-on: introduce ourselves
  }
  sleepNow();
}

void loop() {}                                      // never reached: every wake ends asleep
