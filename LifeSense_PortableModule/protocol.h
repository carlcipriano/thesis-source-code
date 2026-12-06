// =============================================================================
//  protocol.h
//
//  The ESP-NOW message format shared by LifeSense_Main and every remote unit.
//
//  *** THIS FILE MUST BE BYTE-IDENTICAL IN BOTH SKETCH FOLDERS ***
//
//  If Main and Remote disagree about the layout of these structures, data
//  arrives silently corrupted. There is no error, no warning - just wrong
//  numbers. After any change here:
//     1. Copy the file from LifeSense_Main to LifeSense_Remote
//     2. Bump PROTO_VERSION
//     3. Reflash BOTH boards
//
//  Verify with PowerShell:
//     $a="...\LifeSense_Main\protocol.h"; $b="...\LifeSense_Remote\protocol.h"
//     if ((Get-FileHash $a).Hash -eq (Get-FileHash $b).Hash) {"IDENTICAL"}
//
//  WHY __attribute__((packed))
//  Without it the compiler inserts padding bytes to align fields, and it does
//  so differently on the ESP32-S3 and the classic ESP32. Packed means the bytes
//  on the wire are exactly the bytes in the struct, on every chip.
// =============================================================================

#pragma once
#include <stdint.h>

// Bump this on EVERY change to the structures below. The receiver checks it and
// rejects mismatched packets rather than misreading them - which is what turns
// "someone forgot to reflash the other board" from a silent data-corruption bug
// into a visible, diagnosable error.
// Version 2 (2026-09-18): NodeEvent.flags now carries the sender's CURRENT
// presence and movement state on every packet, not just on the event that
// changed it. See the flag definitions further down for why.
#define PROTO_VERSION 2

// ESP-NOW allows 250 bytes per packet. Both structures are far below this.
#define PROTO_MAX_PAYLOAD 250

// The FALLBACK channel only. In normal operation Main follows whatever
// network it joins and announces that channel to every remote in its reply to
// a HELLO; remotes sweep all 13 channels to find it. This value is used just
// twice: by Main when it boots with no Wi-Fi at all, and by a remote as a
// resting place when no gateway has answered yet.
#define MESH_CHANNEL 11


// -----------------------------------------------------------------------------
//  EVENT TYPES - Remote to Main
// -----------------------------------------------------------------------------
enum EventType : uint8_t {
  EV_HELLO        = 0,   // sent at boot: "I exist, here is my MAC"
  EV_HEARTBEAT    = 1,   // periodic "still alive"
  EV_BUTTON       = 2,   // push button or pull cord activated
  EV_PRESENCE     = 3,   // person detected or gone (value: 1 or 0)
  EV_MOTION       = 4,   // movement detected (value: intensity 0-100)
  EV_FALL         = 5,   // fall detected by the C1001
  EV_DWELL        = 6,   // stationary far too long
  EV_OCCUPANCY    = 7,   // number of people present (value: the count)
  EV_SENSOR_FAULT = 8,   // a sensor stopped responding (value: which one)
  EV_ACK          = 9    // acknowledging a command from Main
};


// -----------------------------------------------------------------------------
//  COMMAND TYPES - Main to Remote
//
//  This direction is what makes the Zero-UI loop possible: the gateway decides
//  an anomaly has occurred and tells the nearest remote unit to speak and light
//  up. Proving it works with a simple LED is the milestone that unlocks it.
// -----------------------------------------------------------------------------
enum CommandType : uint8_t {
  CMD_PING        = 0,   // "here I am" (value = my Wi-Fi channel); Remote replies EV_ACK
  CMD_LED         = 1,   // set the indicator (value: 0 off, 1 on, 2 blink)
  CMD_BUZZER      = 2,   // sound the local buzzer (value: duration in 100ms)
  CMD_IDENTIFY    = 3,   // flash and beep, so an installer can find this unit
  CMD_SET_ID      = 4,   // assign this unit a number (value: the new id)
  CMD_REBOOT      = 5    // restart the remote
};


// -----------------------------------------------------------------------------
//  REMOTE -> MAIN
//
//  16 bytes. Sent on every event, and periodically as a heartbeat.
// -----------------------------------------------------------------------------
struct __attribute__((packed)) NodeEvent {
  uint8_t  version;      // PROTO_VERSION - checked first by the receiver
  uint8_t  nodeId;       // 0 until assigned by Main; then 1, 2, 3...
  uint8_t  type;         // one of EventType
  uint8_t  value;        // meaning depends on type - see the enum comments
  uint32_t seq;          // increments every send; gaps reveal dropped packets
  uint32_t uptimeSec;    // how long this unit has been running
  uint16_t battery_mV;   // 0 when mains powered
  uint8_t  rssiHint;     // last RSSI this node saw from Main, offset by +128
  uint8_t  flags;        // see the flag bits below - carries live state
};

// -----------------------------------------------------------------------------
//  FLAG BITS - and why presence rides in EVERY packet
//
//  Presence used to be EDGE-TRIGGERED ONLY: the node sent EV_PRESENCE when the
//  radar changed its mind, and never otherwise. Two things went wrong with that,
//  and both were visible on the panel's OLED as a room state that did not match
//  the room.
//
//  1. ESP-NOW loses packets. The node table already counts them. If the single
//     EV_PRESENCE that says "she just walked in" is the one that goes missing,
//     the gateway believes the room is empty until the NEXT change - which may
//     be hours away. Nothing re-sent it, and nothing noticed.
//
//  2. Within one poll cycle the node could queue EV_PRESENCE(0) and then an
//     EV_MOTION carrying a non-zero intensity. The gateway read intensity > 0
//     as proof somebody was there and set presence straight back to true.
//
//  So the state now travels with every packet, including the 30-second
//  heartbeat. A lost packet costs at most one heartbeat of staleness instead of
//  desynchronising the two boards indefinitely, and a packet can no longer
//  contradict itself.
//
//  EVF_STATE_VALID exists because not every sender has a radar to report: a
//  HELLO sent during the channel sweep, or a button press before the sensor
//  task has completed its first read, carries no state. The gateway must be
//  able to tell "nobody is present" from "this packet is not telling you".
// -----------------------------------------------------------------------------
#define EVF_REPLAYED     0x01   // buffered during an outage, sent late
#define EVF_STATE_VALID  0x02   // the two fields below mean something
#define EVF_PRESENT      0x04   // someone is in the sensor's field of view
#define EVF_MOTION_MASK  0x18   // movement class: 0 none, 1 still, 2 active
#define EVF_MOTION_SHIFT 3      // shift for the mask above

// A unit that SLEEPS between messages - the Portable Call Module (28 Sept).
// Its silence is normal: it wakes on its button and once per heartbeat. On
// its HELLO and HEARTBEAT, `value` is the heartbeat interval in minutes, so
// the gateway knows how long a silence means "lost". Unused bits were zero
// before, so this changes nothing on the wire for the ceiling unit and needs
// no PROTO_VERSION bump - but the file must still be copied to every folder.
#define EVF_SLEEPY       0x20

// Pack a movement class into the flags byte.
static inline uint8_t evfMotion(uint8_t cls) {
  return (uint8_t)((cls << EVF_MOTION_SHIFT) & EVF_MOTION_MASK);
}

// Read the movement class back out of a flags byte.
static inline uint8_t evfMotionOf(uint8_t flags) {
  return (uint8_t)((flags & EVF_MOTION_MASK) >> EVF_MOTION_SHIFT);
}


// -----------------------------------------------------------------------------
//  MAIN -> REMOTE
//
//  8 bytes.
// -----------------------------------------------------------------------------
struct __attribute__((packed)) NodeCommand {
  uint8_t  version;      // PROTO_VERSION
  uint8_t  targetId;     // 0 means "any unit hearing this"
  uint8_t  type;         // one of CommandType
  uint8_t  value;        // meaning depends on type
  uint32_t seq;          // so a Remote can ignore a repeated command
};


// -----------------------------------------------------------------------------
//  Helper: render a MAC address as text, for logs and Telegram messages.
//  Returns a pointer to a static buffer - copy it if you need to keep it.
// -----------------------------------------------------------------------------
static inline const char *macToStr(const uint8_t *mac) {
  static char buf[18];                                    // xx:xx:xx:xx:xx:xx
  snprintf(buf, sizeof(buf), "%02X:%02X:%02X:%02X:%02X:%02X",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
  return buf;                                             // caller reads it now
}


// -----------------------------------------------------------------------------
//  Helper: short human-readable name for an event, used in logs and alerts.
// -----------------------------------------------------------------------------
static inline const char *eventName(uint8_t t) {
  switch (t) {                                            // map code to text
    case EV_HELLO:        return "hello";                 // unit booted
    case EV_HEARTBEAT:    return "heartbeat";             // still alive
    case EV_BUTTON:       return "button";                // help requested
    case EV_PRESENCE:     return "presence";              // someone here
    case EV_MOTION:       return "motion";                // movement
    case EV_FALL:         return "FALL";                  // the big one
    case EV_DWELL:        return "dwell";                 // motionless too long
    case EV_OCCUPANCY:    return "occupancy";             // how many people
    case EV_SENSOR_FAULT: return "sensor fault";          // something failed
    case EV_ACK:          return "ack";                   // command received
    default:              return "unknown";               // future event type
  }
}