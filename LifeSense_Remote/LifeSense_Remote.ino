// =============================================================================
//  LifeSense_Remote.ino
//
//  Remote sensing unit. One firmware for every remote, wherever it is mounted.
//
//  IDENTITY IS CONFIGURATION, NOT CODE
//  Every ESP32 has a unique MAC address burned into it, so no unit needs to be
//  flashed differently from any other. On first contact the Main gateway sees an
//  unfamiliar MAC and asks the caregiver where it is - "Ceiling, bedroom" - and
//  remembers the answer. Adding a third or fourth unit therefore costs no code
//  at all, which is what makes this a framework rather than a set of one-off
//  devices.
//
//  MILESTONE 2 SCOPE
//  Push button -> ESP-NOW -> Main -> Telegram, plus the reverse path so that a
//  Telegram button can light this unit's LED. Sensors come afterwards; proving
//  both directions of the link first means every later fault is a sensor fault,
//  not a comms fault.
//
//  BOARD: ESP32 Dev Module (WROOM-32, the 38-pin DevKitC form factor)
//         Any classic ESP32 works. An S3 works too - see PIN NOTES below.
//
//  WIRING
//    Push button / pull cord:  GPIO 27  to  GND      (internal pull-up)
//    Indicator LED:            GPIO 26  through 220R to GND
//    (Optional) buzzer:        GPIO 25  to a buzzer module
//
//  PIN NOTES for the classic ESP32
//    GPIO 6-11  are the SPI flash. Never use them.
//    GPIO 12    must read LOW at boot or the board will not start.
//    GPIO 34-39 are input-only and have no internal pull-ups.
//  The pins chosen above avoid all three traps.
// =============================================================================

#include <WiFi.h>                        // needed for ESP-NOW and for scanning
#include <esp_now.h>                     // the peer-to-peer protocol itself
#include <esp_wifi.h>                    // for esp_wifi_set_channel()
#include <esp_heap_caps.h>               // heap integrity checking
#include "protocol.h"                    // the shared message format
#include "Sensor.h"                      // C1001 radar task and its event queue

// ---- EDIT THIS: must match the SSID in LifeSense_Main -----------------------
// The remote never joins the network. It only scans for this name to discover
// which radio channel the Main is using. See the channel note below.
// -----------------------------------------------------------------------------

// ---- Pins -------------------------------------------------------------------
#define PIN_BUTTON  27                   // push button or pull cord, to GND
#define PIN_LED     26                   // indicator LED through a 220R resistor
#define PIN_BUZZER  25                   // optional local buzzer

// ---- Timing -----------------------------------------------------------------
#define HEARTBEAT_MS      30000UL        // "still alive" every 30 seconds
#define BUFFER_SIZE       20             // events held while the link is down
#define LINK_SILENCE_MS   15000UL        // contact lost this long -> look for Main
#define SWEEP_GAP_MS      15000UL        // and never sweep more often than this

// ---- Main gateway address ---------------------------------------------------
// Broadcast is used until the Main's MAC is learned from its first reply. That
// removes the need to hard-code an address, so this firmware is genuinely
// identical on every unit.
static uint8_t mainMac[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};   // broadcast
static bool mainKnown = false;           // true once the Main has replied

// ---- State ------------------------------------------------------------------
static uint8_t  myId = 0;                // assigned by Main; 0 means unassigned
static uint32_t txSeq = 0;               // outgoing sequence number
static uint32_t lastCmdSeq = 0;          // to ignore repeated commands
static uint32_t lastHeartbeat = 0;       // when the last heartbeat went out
static uint32_t lastChannelCheck = 0;    // when the channel was last verified
static uint8_t  currentChannel = 0;      // the channel currently in use
static bool     linkUp = false;          // has anything been delivered lately
static uint32_t lastDelivered = 0;       // millis() of the last successful send
static uint32_t lastRxMs = 0;            // millis() of the last packet FROM Main
static bool     nowInit = false;         // true once esp_now_init() has succeeded

// ---- Commands are RECEIVED in the callback and PERFORMED in loop() ----------
//
// THE ESP-NOW RECEIVE CALLBACK RUNS IN THE WI-FI DRIVER TASK, NOT IN loop().
// Two things must therefore never happen inside it, and both used to:
//
//   1. delay(). CMD_BUZZER slept for value*100 ms - up to 25.5 SECONDS - and
//      CMD_IDENTIFY for two. Blocking the Wi-Fi driver task that long starves
//      the stack that is feeding you packets, and ends in a watchdog reset.
//
//   2. esp_now_send(). Every command replied with EV_ACK from inside the
//      receive callback. ESP-IDF does not support transmitting from within the
//      receive callback, and it is the same one-owner mistake the gateway has
//      now been bitten by three times.
//
// Neither path is reachable today, because the gateway only ever sends CMD_LED
// with value 0. That is luck, not design - the first use of CMD_BUZZER would
// have found it. So the callback now only RECORDS; loop() performs and replies.
static QueueHandle_t qCmd = NULL;        // driver task -> loop(), never the reverse
static volatile bool needPeer = false;   // a MAC was learned and needs registering
static uint8_t pendingMac[6] = {0};      // where it came from, copied in the callback

// ---- Store and forward ------------------------------------------------------
// Events raised while the Main is unreachable are held here and sent when the
// link returns. Without this, a button press during a brief outage is simply
// lost - which for an emergency signal is not acceptable.
static NodeEvent buffer[BUFFER_SIZE];    // the ring buffer itself
static uint8_t bufHead = 0;              // next slot to write
static uint8_t bufCount = 0;             // how many are waiting


// =============================================================================
//  CHANNEL MATCHING
//
//  THE SINGLE MOST COMMON ESP-NOW FAILURE, AND IT IS SILENT.
//
//  ESP-NOW rides on the Wi-Fi radio, so both ends must be on the same channel.
//  The Main is connected to the router, which dictates its channel. If this unit
//  sits on a different one, esp_now_send() still returns ESP_OK - the packet
//  simply goes out on a frequency nobody is listening to. Nothing arrives, and
//  nothing reports an error.
//
//  Worse, many routers change channel automatically to avoid interference, and
//  the Main may be moved to a different network entirely - a phone hotspot, the
//  university Wi-Fi - so a link that worked yesterday can be dead today with no
//  code change.
//
//  THE APPROACH: ASK, DO NOT GUESS.
//  This unit parks on each of the 13 channels in turn, broadcasts a HELLO, and
//  listens. The Main answers every HELLO with a CMD_PING that carries its own
//  channel number, and this unit locks onto the channel the Main STATES - never
//  the channel it happened to be parked on when a reply arrived, because
//  adjacent 2.4 GHz channels overlap and a reply on 11 is audible on 12. No
//  SSID is involved anywhere; the node follows the Main wherever it goes. If the
//  Main falls silent, the sweep runs again by itself.
// =============================================================================
// -----------------------------------------------------------------------------
//  Periodic health line.
//
//  Every 30 s: free heap, the radar task's remaining stack, and a walk of every
//  heap block header. A slow decline in the heap figure is a leak; a shrinking
//  stack figure is a task close to overrunning; "CORRUPT" is a buffer overrun
//  somewhere. All three are invisible until they crash, and this unit has no
//  Telegram of its own - so it says so on serial, where it can be read during
//  bench testing. Measured steady state: 1516 B of the 4096 B stack in use.
// -----------------------------------------------------------------------------
static void healthTick() {
  static uint32_t last = 0;                          // last report
  if (millis() - last < 30000UL) return;             // every 30 s
  last = millis();                                   // reset the timer

  const bool ok = heap_caps_check_integrity_all(true);   // walk every block

  // ESP-IDF reports the stack high-water mark in BYTES, not words.
  unsigned sensorFree = hTaskSensor
                      ? (unsigned)uxTaskGetStackHighWaterMark(hTaskSensor) : 0;

  Serial.printf("[HEALTH] heap %u B free, sensor stack %u B free, blocks %s\n",
                (unsigned)ESP.getFreeHeap(),         // watch for a slow decline
                sensorFree,                          // under ~512 B means trouble
                ok ? "intact" : "** CORRUPT **");    // the answer we need
}


// Set to true by onReceive() the instant anything arrives from Main. Volatile
// because the ESP-NOW callback runs in the Wi-Fi task, not this one.
static volatile bool sweepHeard = false;

// The channel Main SAYS it is on, taken from a CMD_PING reply. 0 means it has
// not told us yet. Trusting this instead of "whatever channel we were parked on
// when a reply arrived" is what stops adjacent-channel bleed fooling the sweep.
static volatile uint8_t sweepChannel = 0;

// sendEvent() is defined further down but the sweep below needs it. The default
// argument belongs on the declaration, not the definition.
static bool sendEvent(uint8_t type, uint8_t value, bool allowBuffer = true);

// Likewise: the sweep re-registers the peer when it lands on a channel, and
// refreshPeer() is defined after it.
static void refreshPeer();

// -----------------------------------------------------------------------------
//  Find the Main gateway by ASKING, not by guessing.
//
//  The old approach scanned for the router's SSID by name and assumed Main sat
//  on that channel. That breaks the moment Main is moved to another network - a
//  phone hotspot, or the university Wi-Fi on defense day - because this unit
//  keeps finding the old router and camping on the wrong channel. Worse, it
//  fails silently: esp_now_send() reports success into an empty room.
//
//  This asks instead. Park on a channel, shout HELLO, listen briefly. Main
//  answers a HELLO with CMD_SET_ID, so a reply is proof both radios are on the
//  same channel. No SSID, no router, no assumptions - it simply follows Main
//  wherever it goes.
//
//  Returns the channel Main answered on, or 0 if nobody did.
// -----------------------------------------------------------------------------
// THE SWEEP IS A STATE MACHINE, NOT A LOOP, AND THAT IS THE WHOLE POINT.
//
// It used to be two nested for-loops with delay() inside them: two passes over
// thirteen channels at 600 ms each, so up to about THIRTY-ONE SECONDS during
// which loop() did not run. In that half minute this unit:
//
//   - did not read the emergency button. The one on the ceiling node is a
//     person's way of calling for help, and it was dead while sweeping.
//   - did not drain qSensor, which holds eight events. A fall raised during a
//     sweep could be pushed out of the queue and lost entirely.
//
// A sweep happens exactly when the link is already broken, which is exactly
// when those two things matter most. So the sweep now advances ONE STEP per
// loop() iteration and everything else keeps running alongside it.
static bool     sweepActive  = false;      // is a sweep in progress
static uint8_t  sweepCh      = 1;          // channel currently being tried
static uint8_t  sweepPass    = 0;          // 0 or 1 - two passes before giving up
static uint32_t sweepChAt    = 0;          // millis() when we parked on sweepCh
static uint8_t  sweepGuess   = 0;          // heard something here, but unconfirmed

// Park the radio on one channel and call hello. Shared by every step below.
static void sweepPark(uint8_t ch) {
  esp_wifi_set_promiscuous(true);                    // channel is only settable here
  esp_wifi_set_channel(ch, WIFI_SECOND_CHAN_NONE);
  esp_wifi_set_promiscuous(false);                   // back to normal
  currentChannel = ch;                               // peers use channel 0 = this one

  sweepHeard   = false;                              // clear before asking
  sweepChannel = 0;                                  // and clear the stated channel
  sweepChAt    = millis();                           // start the listening window
  sendEvent(EV_HELLO, 0, false);                     // broadcast, never buffer
}

// Start a sweep. Returns immediately; sweepStep() does the work.
static void sweepBegin() {
  if (sweepActive) return;                           // one at a time
  Serial.println("[CH] sweeping for the gateway"); // takes a few seconds
  sweepActive = true;                                // loop() will drive it
  sweepPass   = 0;                                   // first pass
  sweepGuess  = 0;                                   // nothing heard yet
  sweepCh     = 1;                                   // start at the bottom
  sweepPark(sweepCh);                                // and ask
}

// Advance the sweep. Called from loop() on every iteration; cheap when idle.
static void sweepStep() {
  if (!sweepActive) return;                          // nothing in progress

  // Believe what Main SAYS, not where we happened to be standing. A reply heard
  // while parked on channel 12 may well have been sent on 11 - overlapping
  // channels carry perfectly well over a few metres. A stated channel is the
  // answer; anything else is a guess.
  if (sweepChannel) {                                // Main named its channel
    uint8_t real = sweepChannel;                     // take a copy, it is volatile
    if (real != currentChannel) {                    // we were one off
      Serial.printf("[CH] heard on %u, gateway says %u - moving\n",
                    currentChannel, real);
      esp_wifi_set_promiscuous(true);                // channel is settable here
      esp_wifi_set_channel(real, WIFI_SECOND_CHAN_NONE);
      esp_wifi_set_promiscuous(false);               // back to normal
      currentChannel = real;                         // adopt the stated one
    }
    Serial.printf("[CH] gateway found on channel %u\n", real);
    sweepActive = false;                             // done, verified
    lastChannelCheck = millis();                     // restart the retry timer
    refreshPeer();                                   // the peer entry must follow
    return;                                          // locked on
  }

  // Heard something, but nothing has named a channel yet. Remember where, and
  // KEEP SWEEPING - the gateway may still name itself on a later channel.
  if (sweepHeard && !sweepGuess) sweepGuess = currentChannel;

  // 600 ms per channel. The reply is not sent from an interrupt: Main queues the
  // HELLO and answers from its network task, which may be a few hundred
  // milliseconds into other work. A shorter window would make a perfectly good
  // channel look empty.
  if (millis() - sweepChAt < 600) return;            // still listening here

  if (sweepCh < 13) {                                // more channels this pass
    sweepPark(++sweepCh);                            // try the next one
    return;                                          // and come back next loop
  }

  // End of a pass.
  Serial.printf("[CH] pass %u: no channel stated\n", sweepPass + 1);
  if (++sweepPass < 2) {                             // one more pass to go
    sweepCh = 1;                                     // back to the bottom
    sweepPark(sweepCh);                              // and ask again
    return;                                          // continue next loop
  }

  // Both passes done and the gateway never named itself - it is running older
  // firmware, or every PING was lost. Use the channel we heard on, and say
  // plainly that it is a guess so a wrong one is visible in the log.
  sweepActive = false;                               // finished either way
  lastChannelCheck = millis();                       // restart the retry timer

  if (sweepGuess) {
    Serial.printf("[CH] gateway never stated a channel - guessing %u\n", sweepGuess);
    Serial.println("[CH] update the gateway firmware to remove this guess");
    esp_wifi_set_promiscuous(true);                  // channel is settable here
    esp_wifi_set_channel(sweepGuess, WIFI_SECOND_CHAN_NONE);
    esp_wifi_set_promiscuous(false);                 // back to normal
    currentChannel = sweepGuess;                     // adopt it
    refreshPeer();                                   // peer follows the radio
    return;                                          // best available answer
  }

  // Nobody at all. Rest on the compiled channel so we are at least somewhere
  // predictable, and let the retry timer bring us back.
  Serial.printf("[CH] gateway not found - resting on %d, will retry\n", MESH_CHANNEL);
  esp_wifi_set_promiscuous(true);                    // back to the default
  esp_wifi_set_channel(MESH_CHANNEL, WIFI_SECOND_CHAN_NONE);
  esp_wifi_set_promiscuous(false);                   // normal operation
  currentChannel = MESH_CHANNEL;                     // the compiled fallback
}


// Re-register the Main as a peer after a channel change. An ESP-NOW peer entry
// stores the channel it was added on; if the radio moves and the entry does not,
// every send goes out on the old frequency and reports success. Silent, again.
static void refreshPeer() {
  // Guard: the ESP-NOW stack must exist before a peer can be touched.
  if (!nowInit) return;                              // stack not started yet
  if (!esp_now_is_peer_exist(mainMac)) return;       // nothing registered yet
  esp_now_del_peer(mainMac);                         // drop the stale entry
  esp_now_peer_info_t p = {};                        // build a fresh one
  memcpy(p.peer_addr, mainMac, 6);                   // same address
  p.channel = 0;                                     // 0 = whatever channel we are on now
  p.encrypt = false;                                 // no PMK/LMK fitted
  esp_now_add_peer(&p);                              // re-register
  Serial.println("[CH] peer re-registered on the new channel");
}

// =============================================================================
//  SENDING
// =============================================================================

// Called by the ESP-NOW stack after each transmission attempt.
// NOTE: ESP32 core 3.x changed this signature. The destination MAC now arrives
// inside a wifi_tx_info_t rather than as a bare pointer.
static void onSent(const wifi_tx_info_t *info, esp_now_send_status_t status) {
  // A BROADCAST SEND ALWAYS REPORTS SUCCESS. There is no acknowledgement to
  // wait for, so the stack reports ESP_NOW_SEND_SUCCESS whether anything heard
  // it or not. Trusting that would set linkUp = true on the very first HELLO
  // and the channel re-check below would then never run again - the unit would
  // sit on the wrong channel forever, believing it was connected.
  // Only a unicast to a known Main proves anything.
  if (status == ESP_NOW_SEND_SUCCESS) {              // the transmit attempt worked
    if (mainKnown) {                                 // and it was a real unicast
      linkUp = true;                                 // link is genuinely healthy
      lastDelivered = millis();                      // note when
    }
  } else {                                           // nobody acknowledged
    linkUp = false;                                  // link is down
  }
}

// Build and send one event. Buffers it if delivery fails.
static bool sendEvent(uint8_t type, uint8_t value, bool allowBuffer) {
  NodeEvent e = {};                                  // zero every field first
  e.version   = PROTO_VERSION;                       // so Main can check it
  e.nodeId    = myId;                                // 0 until assigned
  e.type      = type;                                // what happened
  e.value     = value;                               // the detail
  e.seq       = ++txSeq;                             // gaps reveal packet loss
  e.uptimeSec = millis() / 1000;                     // for diagnostics
  e.battery_mV = 0;                                  // mains powered for now
  e.rssiHint  = 128;                                 // neutral until measured
  e.flags     = 0;                                   // live, not replayed

  // ATTACH THE RADAR'S CURRENT STATE TO EVERY PACKET WE SEND.
  //
  // Presence used to travel only on the EV_PRESENCE that changed it, so one
  // dropped packet left the gateway believing the wrong thing about the room
  // until the next change - which is how the panel's OLED came to say "Empty"
  // with somebody standing under the sensor. Now the 30-second heartbeat
  // re-states it, so the worst case is half a minute of staleness.
  //
  // radarValid guards the case where there is nothing to say yet: a HELLO sent
  // during the channel sweep, or a button press before the sensor task has
  // finished its first read. The gateway must be able to tell "nobody is here"
  // from "this packet is not telling you".
  if (radarValid) {                                  // the sensor has read at least once
    e.flags |= EVF_STATE_VALID;                      // the bits below mean something
    if (radarPresent) e.flags |= EVF_PRESENT;        // somebody is in view
    e.flags |= evfMotion(radarMotion);               // none / still / active
  }

  // HOLD REAL EVENTS BACK WHILE THE RADIO IS SWEEPING.
  //
  // During a sweep we are parked on a channel chosen for asking, not for
  // talking, and the gateway is almost certainly not on it. Worse, a BROADCAST
  // send always reports ESP_OK whether anyone heard it or not - so an event
  // sent now looks delivered and is simply gone. A fall raised while the link
  // is being re-found is exactly the event that must not evaporate.
  //
  // The HELLO packets the sweep itself sends are the exception: they are the
  // question being asked, and they pass allowBuffer = false.
  if (sweepActive && allowBuffer) {                  // link is being re-found
    e.flags |= EVF_REPLAYED;                         // it will arrive late
    buffer[bufHead] = e;                             // hold it
    bufHead = (bufHead + 1) % BUFFER_SIZE;           // advance the ring
    if (bufCount < BUFFER_SIZE) bufCount++;          // count it, capped
    Serial.printf("[TX] %s held during sweep, %d waiting\n",
                  eventName(type), bufCount);
    return false;                                    // not delivered yet
  }

  esp_err_t r = esp_now_send(mainMac, (uint8_t *)&e, sizeof(e));   // transmit

  Serial.printf("[TX] %s value=%d seq=%lu -> %s\n",  // log every send
                eventName(type), value, e.seq,
                r == ESP_OK ? "queued" : "FAILED");

  if (r != ESP_OK && allowBuffer) {                  // could not even queue it
    e.flags |= EVF_REPLAYED;                         // mark it as delayed
    buffer[bufHead] = e;                             // store it
    bufHead = (bufHead + 1) % BUFFER_SIZE;           // advance the ring
    if (bufCount < BUFFER_SIZE) bufCount++;          // count it, capped
    Serial.printf("[TX] buffered, %d waiting\n", bufCount);
    return false;                                    // not delivered
  }
  return (r == ESP_OK);                              // queued successfully
}

// Send anything that was buffered during an outage.
static void flushBuffer() {
  if (bufCount == 0) return;                         // nothing waiting
  if (!linkUp) return;                               // still no link

  Serial.printf("[TX] flushing %d buffered events\n", bufCount);

  // Work out where the oldest entry sits in the ring.
  uint8_t idx = (bufHead + BUFFER_SIZE - bufCount) % BUFFER_SIZE;

  while (bufCount > 0) {                             // send them in order
    esp_err_t r = esp_now_send(mainMac,              // transmit one
                               (uint8_t *)&buffer[idx], sizeof(NodeEvent));
    if (r != ESP_OK) break;                          // link died again, stop
    idx = (idx + 1) % BUFFER_SIZE;                   // next entry
    bufCount--;                                      // one fewer waiting
    delay(20);                                       // do not flood the receiver
  }
}


// =============================================================================
//  RECEIVING - commands from the Main gateway
// =============================================================================
static void onReceive(const esp_now_recv_info_t *info,
                      const uint8_t *data, int len) {

  if (len != sizeof(NodeCommand)) return;            // not a command, ignore

  NodeCommand c;                                     // somewhere to copy it
  memcpy(&c, data, sizeof(c));                       // copy out of the callback

  if (c.version != PROTO_VERSION) {                  // the boards disagree
    Serial.printf("[RX] protocol mismatch: got %d, expected %d\n",
                  c.version, PROTO_VERSION);         // this is the reflash hint
    return;                                          // refuse to guess
  }

  // targetId 0 means "any unit", otherwise it must be for us.
  if (c.targetId != 0 && c.targetId != myId) return; // not addressed to us

  lastRxMs = millis();                               // Main is definitely reachable
  sweepHeard = true;                                 // the sweep watches this flag
  if (c.type == CMD_PING && c.value >= 1 && c.value <= 13) {
    sweepChannel = c.value;                          // Main stated its channel
  }

  if (c.seq == lastCmdSeq) return;                   // a repeat, already handled
  lastCmdSeq = c.seq;                                // remember it

  // Learn the Main's address from the first command it sends, but only RECORD
  // it here. Registering the peer is an ESP-NOW stack call and belongs with the
  // rest of the work in loop(), not in the driver's own callback.
  if (!mainKnown && !needPeer) {                     // first contact, not yet queued
    memcpy(pendingMac, info->src_addr, 6);           // copy it out of the callback
    needPeer = true;                                 // loop() registers it
  }

  // Hand the command over and return. Nothing is performed here - see the note
  // beside qCmd above. A full queue drops the command rather than blocking the
  // Wi-Fi driver; commands are idempotent and Main repeats them.
  if (qCmd) xQueueSend(qCmd, &c, 0);                 // non-blocking by design
}


// -----------------------------------------------------------------------------
//  Perform one command. Called from loop(), where blocking is harmless and
//  esp_now_send() is legal. Every branch replies EV_ACK exactly as before, so
//  nothing changes as far as the gateway can tell.
// -----------------------------------------------------------------------------
static void runCommand(const NodeCommand &c) {
  Serial.printf("[RX] command %d value %d\n", c.type, c.value);

  switch (c.type) {                                  // act on it
    case CMD_PING:                                   // "are you there?"
      sendEvent(EV_ACK, CMD_PING, false);            // reply
      break;                                         // done

    case CMD_LED:                                    // set the indicator
      if (c.value == 0) {                            // off
        digitalWrite(PIN_LED, LOW);                  // clear it
        fallLatched = false;                         // the latch is released
      } else if (c.value == 1) {                     // on
        digitalWrite(PIN_LED, HIGH);                 // light it
      } else {                                       // blink
        for (int i = 0; i < 6; i++) {                // three cycles
          digitalWrite(PIN_LED, i % 2);              // alternate
          delay(150);                                // visible rate
        }
        digitalWrite(PIN_LED, LOW);                  // finish off
      }
      sendEvent(EV_ACK, CMD_LED, false);             // confirm to Main
      break;                                         // done

    case CMD_BUZZER: {                               // sound the buzzer
      // CLAMPED. The value is in 100 ms units and a byte reaches 255, so the
      // original could sound for 25.5 seconds - during which this unit reads no
      // button and forwards no radar event. Two seconds is long enough to find
      // a ceiling panel by ear and short enough not to be a monitoring gap.
      uint32_t ms = (uint32_t)c.value * 100;         // requested duration
      if (ms > 2000) ms = 2000;                      // hard ceiling
      digitalWrite(PIN_BUZZER, HIGH);                // on
      delay(ms);                                     // bounded, and in loop()
      digitalWrite(PIN_BUZZER, LOW);                 // off
      sendEvent(EV_ACK, CMD_BUZZER, false);          // confirm
      break;                                         // done
    }

    case CMD_IDENTIFY:                               // help an installer find it
      for (int i = 0; i < 10; i++) {                 // five flashes
        digitalWrite(PIN_LED, i % 2);                // alternate
        digitalWrite(PIN_BUZZER, i % 2);             // with sound
        delay(200);                                  // slow enough to see
      }
      digitalWrite(PIN_LED, LOW);                    // finish off
      digitalWrite(PIN_BUZZER, LOW);                 // and quiet
      sendEvent(EV_ACK, CMD_IDENTIFY, false);        // confirm
      break;                                         // done

    case CMD_SET_ID:                                 // Main assigns our number
      myId = c.value;                                // adopt it
      Serial.printf("[ID] assigned node id %d\n", myId);
      sendEvent(EV_ACK, CMD_SET_ID, false);          // confirm
      break;                                         // done

    case CMD_REBOOT:                                 // restart on request
      Serial.println("[CMD] rebooting");           // log first
      delay(100);                                    // let the log flush
      ESP.restart();                                 // go
      break;                                         // unreachable

    default:                                         // unknown command
      Serial.printf("[RX] unknown command %d\n", c.type);
      break;                                         // ignore it
  }
}


// -----------------------------------------------------------------------------
//  Register the gateway as a peer, once its address has been learned. Called
//  from loop() for the same reason runCommand() is.
// -----------------------------------------------------------------------------
static void adoptMain() {
  memcpy(mainMac, pendingMac, 6);                    // the address we were told
  esp_now_peer_info_t p = {};                        // register it as a peer
  memcpy(p.peer_addr, mainMac, 6);                   // the address
  p.channel = 0;                                     // 0 = follow the current radio channel
  p.encrypt = false;                                 // plain for now
  esp_now_add_peer(&p);                              // add it
  mainKnown = true;                                  // stop broadcasting
  needPeer = false;                                  // request consumed
  Serial.printf("[RX] Main is at %s\n", macToStr(mainMac));
}


// =============================================================================
//  SETUP
// =============================================================================
void setup() {
  Serial.begin(115200);                              // serial monitor
  delay(500);                                        // let it settle
  Serial.println("\n\n=== LifeSense Remote ===");  // banner

  pinMode(PIN_BUTTON, INPUT_PULLUP);                 // idle high, pressed low
  pinMode(PIN_LED, OUTPUT);                          // indicator
  pinMode(PIN_BUZZER, OUTPUT);                       // optional buzzer
  digitalWrite(PIN_LED, LOW);                        // start dark
  digitalWrite(PIN_BUZZER, LOW);                     // start quiet

  // Station mode without connecting. ESP-NOW needs the radio active, but this
  // unit deliberately never joins the network - that is the whole point of a
  // router-independent protocol.
  WiFi.mode(WIFI_STA);                               // radio on, no association
  WiFi.disconnect();                                 // make sure of it

  // The channel is NOT chosen here any more. Finding Main requires sending and
  // receiving, so it happens after ESP-NOW is up - see the sweep below.
  esp_wifi_set_promiscuous(true);                    // park somewhere sensible
  esp_wifi_set_channel(MESH_CHANNEL, WIFI_SECOND_CHAN_NONE);
  esp_wifi_set_promiscuous(false);                   // for the first HELLO
  currentChannel = MESH_CHANNEL;                     // compiled starting guess

  // The command queue must exist BEFORE the receive callback is registered -
  // the first packet can arrive the instant esp_now_init() returns, and the
  // callback drops anything it cannot queue.
  qCmd = xQueueCreate(4, sizeof(NodeCommand));       // driver task -> loop()
  if (!qCmd) {                                       // out of memory
    Serial.println("[NOW] command queue creation failed");
  }

  if (esp_now_init() != ESP_OK) {                    // start the protocol
    Serial.println("[NOW] init failed");           // fatal
    delay(2000);                                     // let the message be seen
    ESP.restart();                                   // try again from scratch
  }

  nowInit = true;                                    // refreshPeer() may run from here on

  esp_now_register_send_cb(onSent);                  // delivery notifications
  esp_now_register_recv_cb(onReceive);               // incoming commands

  // Register the broadcast address so the first HELLO can go out before the
  // Main's actual address is known.
  esp_now_peer_info_t p = {};                        // peer descriptor
  memcpy(p.peer_addr, mainMac, 6);                   // broadcast for now
  p.channel = 0;                                     // 0 = follow the current radio channel
  p.encrypt = false;                                 // plain until pairing
  if (esp_now_add_peer(&p) != ESP_OK) {              // register it
    Serial.println("[NOW] could not add peer");    // unexpected
  }

  // Read the MAC as raw bytes. WiFi.macAddress() with no argument returns TEXT,
  // so casting that to a byte pointer prints the ASCII codes of the characters.
  // Passing a buffer gives the six raw bytes instead.
  uint8_t myMac[6];                                  // six raw bytes
  WiFi.macAddress(myMac);                            // fills the buffer
  Serial.printf("[ID] my MAC is %s\n", macToStr(myMac));

  Serial.println("[NOW] ready");                   // done

  // Now that we can both send and listen, go and find the gateway. This STARTS
  // the sweep and returns at once - loop() drives it to completion. setup()
  // used to block here for up to half a minute, which delayed the radar task
  // and left the button dead for the whole of it.
  sweepBegin();                                      // ask every channel, in the background

  sensorBegin();                                     // start the radar task; ~30 s to first reading
  lastHeartbeat = millis();                          // start the timer

  // Two flashes means setup completed. Useful when the unit is on a ceiling and
  // the serial monitor is not attached.
  for (int i = 0; i < 4; i++) {                      // two on, two off
    digitalWrite(PIN_LED, i % 2);                    // alternate
    delay(120);                                      // visible
  }
  digitalWrite(PIN_LED, LOW);                        // finish dark
}


// =============================================================================
//  LOOP
//
//  Single core is assumed here - a classic ESP32 remote does little enough that
//  a plain loop is clearer than tasks. The Main is where the dual-core split
//  matters, because that is where blocking sensor calls meet network traffic.
// =============================================================================
void loop() {
  static bool lastButton = HIGH;                     // previous button state
  static uint32_t pressedAt = 0;                     // when it went down

  // ---- Button -------------------------------------------------------------
  bool now = digitalRead(PIN_BUTTON);                // read it

  if (lastButton == HIGH && now == LOW) {            // just pressed
    pressedAt = millis();                            // start timing
  }
  if (lastButton == LOW && now == HIGH) {            // just released
    uint32_t held = millis() - pressedAt;            // how long
    // Longer than the 50 ms debounce, with NO upper limit. There used to be
    // one - under ten seconds - and a press held past it counted as nothing
    // at all. For a help button that is exactly backwards: somebody who has
    // fallen onto it, or grips it in distress, holds it longest, and that is
    // when it matters most. The same fix as G3 on the panel's button.
    if (held > 50) {                                 // a real press
      Serial.println("[BTN] pressed");             // log
      digitalWrite(PIN_LED, HIGH);                   // latch: the person must see it stayed on
      fallLatched = true;                            // nothing else may clear it
      sendEvent(EV_BUTTON, 1);                       // tell Main
    }
  }
  lastButton = now;                                  // remember

  // ---- Heartbeat ----------------------------------------------------------
  if (millis() - lastHeartbeat > HEARTBEAT_MS) {     // time for one
    sendEvent(EV_HEARTBEAT, 0, false);               // do not buffer these
    lastHeartbeat = millis();                        // reset the timer
  }

  // ---- Finding Main again ---------------------------------------------------
  // WHEN TO SWEEP: a send to Main has FAILED - linkUp is false, and only a
  // unicast can fail (see onSent) - AND nothing has got through in either
  // direction for LINK_SILENCE_MS. Then look on every channel, and again every
  // SWEEP_GAP_MS after a sweep that found nobody, until Main answers.
  //
  // IT USED TO WAIT FIVE MINUTES, on the theory that Main might only be
  // rebooting and a sweep would disturb a link about to come back. Measured on
  // 25 September 2026, that cost six minutes with no fall detection: Main
  // joined a phone hotspot on channel 1, and this unit went on talking on 11
  // until the five minutes were up. The disturbance it was avoiding is small -
  // a sweep is a few seconds off-channel, during which events are buffered and
  // the button still works, because the sweep is a state machine and not a
  // loop. So an unneeded sweep costs seconds and a wrong wait costs minutes. A
  // Main that is only rebooting is found by the sweep all the same.
  //
  // NOT A BLIND TIMER. While sends are getting through, nothing sweeps, so a
  // healthy link is never pulled off its channel.
  healthTick();                                      // 30 s heap and integrity line

  uint32_t lastGood = (lastRxMs > lastDelivered) ? lastRxMs : lastDelivered;
  bool silent = (lastGood == 0) || (millis() - lastGood > LINK_SILENCE_MS);

  if (!sweepActive && !linkUp && silent &&
      millis() - lastChannelCheck > SWEEP_GAP_MS) {
    Serial.println("[CH] lost the gateway - sweeping");
    lastChannelCheck = millis();                     // reset before the sweep
    sweepBegin();                                    // starts it; sweepStep() finishes it
  }

  sweepStep();                                       // advance a sweep, if one is running

  // ---- Commands from the gateway ------------------------------------------
  // Recorded by onReceive() in the Wi-Fi driver task, performed here where
  // blocking is harmless and esp_now_send() is legal.
  if (needPeer) adoptMain();                         // learn the gateway's address
  NodeCommand nc;                                    // one queued command
  while (qCmd && xQueueReceive(qCmd, &nc, 0) == pdTRUE) {   // drain, never block
    runCommand(nc);                                  // perform it and reply
  }

  // ---- Radar events -------------------------------------------------------
  SensorEvent se;                                    // one queued change
  while (qSensor && xQueueReceive(qSensor, &se, 0) == pdTRUE) {   // drain, never block
    sendEvent(se.type, se.value);                    // transmit from loop(), not the task
  }

  flushBuffer();                                     // no-op when empty

  delay(20);                                         // 50 Hz is plenty
}
