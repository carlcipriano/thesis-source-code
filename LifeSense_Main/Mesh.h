// =============================================================================
//  Mesh.h
//
//  ESP-NOW link to the remote nodes, for the Main gateway.
//
//  THE ONE THING THAT MAKES THIS TRICKY
//  ESP-NOW and Wi-Fi share a single radio. Main is joined to the router, so the
//  ROUTER decides which channel that radio uses. A remote sitting on any other
//  channel is invisible - and esp_now_send() still returns ESP_OK, because the
//  packet really was transmitted. It just went out on a frequency nobody was
//  listening to.
//
//  Main therefore does not choose a channel. It reports the one the router gave
//  it, and every remote follows. That is why LifeSense_Remote scans for the SSID
//  at boot rather than being told a channel.
//
//  THREAD SAFETY
//  ESP-NOW callbacks run in the Wi-Fi driver's own task, not in taskNet. They
//  must therefore be short and must never call bot.sendMessage() - that would
//  break the rule that only taskNet touches the Telegram client, and it is the
//  same class of bug that corrupted the heap during step 1.1. Callbacks push
//  onto a queue; taskNet drains it.
// =============================================================================

#pragma once
#include <Arduino.h>
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include "protocol.h"
#include "Storage.h"                                     // FS_TARGET, for the name file

#define MAX_NODES   8            // remote units this gateway will track
// A remote heartbeats every 30 s (HEARTBEAT_MS in the remote sketch), so
// this is three missed beats rather than six. Three minutes was chosen
// when nobody had watched a unit be unplugged: the module sat there saying
// ONLINE for three minutes after its power was pulled, which is a long
// time to be wrong about whether anything is watching the room. Ninety
// seconds still rides out two lost packets, which is a hiccup; three in a
// row is an outage.
#define NODE_TIMEOUT_MS 90000UL  // 3 missed heartbeats marks a node offline

// What the gateway knows about one remote unit.
struct NodeInfo {
  uint8_t  mac[6];        // its permanent identity, burned into the chip
  uint8_t  id;            // 1, 2, 3... assigned on first contact
  char     location[24];  // human-readable, set from Telegram
  uint32_t lastSeen;      // millis() of the last packet from it
  uint32_t lastSeq;       // last sequence number, for spotting gaps
  uint32_t lostPackets;   // running total of gaps - Objective 4 data
  uint32_t received;      // total packets accepted
  bool     online;        // false once NODE_TIMEOUT_MS elapses
  bool     present;       // someone is in this unit's field of view
  uint8_t  motionLevel;   // last movement intensity, 0-100
  uint32_t lastActivity;  // millis() of the last movement seen here
  uint32_t presenceAt;    // millis() of the last presence report, for staleness
  bool     used;          // is this slot occupied
  // A SLEEPING UNIT IS NOT A ROOM SENSOR. The Portable Call Module spends its
  // life in deep sleep and speaks only when pressed or once an hour, so it is
  // judged by its own heartbeat, never by NODE_TIMEOUT_MS, and it is left out
  // of every "is anybody there" question. See EVF_SLEEPY in protocol.h.
  bool     sleepy;        // sent EVF_SLEEPY: a battery button, not a radar
  uint8_t  beatMin;       // its heartbeat interval in minutes, from HELLO/HEARTBEAT
  uint16_t battery_mV;    // its last battery reading; 0 when mains powered
};

// A unit that watches the room: known, heard from recently, and not a
// sleeping call button. Every presence, contact and radar test goes through this.
static inline bool nodeWatches(const NodeInfo &n) {
  return n.used && n.online && !n.sleepy;
}

// How long a unit may be silent before it counts as lost. A sleeping unit gets
// two of its own heartbeats plus five minutes, so one missed wake is not a fault.
static uint32_t nodeTimeoutMs(const NodeInfo &n) {
  if (!n.sleepy) return NODE_TIMEOUT_MS;             // the ceiling unit: 90 s
  uint32_t beat = n.beatMin ? n.beatMin : 60;        // not said yet: assume hourly
  return (2UL * beat + 5UL) * 60000UL;               // 125 min for hourly
}

static NodeInfo nodes[MAX_NODES];        // the node table
static uint8_t nodeCount = 0;            // how many are known
static uint8_t meshChannel = 0;          // the channel the router gave us

// Known units that sense the room - nodeCount less any sleeping call buttons.
static uint8_t nodeSensorCount() {
  uint8_t c = 0;                                     // none yet
  for (uint8_t i = 0; i < MAX_NODES; i++)            // walk the table
    if (nodes[i].used && !nodes[i].sleepy) c++;      // a radar unit
  return c;
}

// Events arrive in a driver task and are handed to taskNet through this queue.
static QueueHandle_t qMesh = NULL;       // created in meshBegin()

// One received event, plus who sent it.
struct MeshEvent {
  NodeEvent ev;           // the payload
  uint8_t   mac[6];       // the sender
};


#define NODES_USR "/nodes.usr"   // MAC|location, one per line - editable by hand

// -----------------------------------------------------------------------------
//  Look up a saved location name by MAC. Names must outlive a reboot, or every
//  power cut turns "Bedroom ceiling" back into "unassigned".
// -----------------------------------------------------------------------------
static bool nodeNameLoad(const uint8_t *mac, char *out, size_t outLen) {
  File f = FS_TARGET.open(NODES_USR, "r");           // may not exist yet
  if (!f) return false;                              // no names saved
  String want = String(macToStr(mac));               // the MAC we are after
  bool found = false;                                // nothing yet

  while (f.available()) {                            // walk the file
    String line = f.readStringUntil('\n');           // one entry
    line.trim();                                     // strip CR and spaces
    int bar = line.indexOf('|');                     // the separator
    if (bar < 1) continue;                           // blank or malformed
    if (line.substring(0, bar) != want) continue;    // a different unit
    String name = line.substring(bar + 1);           // the name part
    name.trim();                                     // tidy it
    strncpy(out, name.c_str(), outLen - 1);          // copy it out
    out[outLen - 1] = '\0';                          // strncpy may not terminate
    found = true;                                    // done
    break;                                           // stop reading
  }
  f.close();                                         // always close
  return found;                                      // caller falls back if false
}

// -----------------------------------------------------------------------------
//  Save or replace one name. The file is tiny, so it is rewritten whole.
// -----------------------------------------------------------------------------
static bool nodeNameSave(const uint8_t *mac, const String &name) {
  String want = String(macToStr(mac));               // the MAC being named
  String out;                                        // rebuilt file contents

  File f = FS_TARGET.open(NODES_USR, "r");           // read what is there
  if (f) {                                           // file exists
    while (f.available()) {                          // copy every other entry
      String line = f.readStringUntil('\n');         // one entry
      line.trim();                                   // tidy
      if (line.length() == 0) continue;              // skip blanks
      if (line.startsWith(want + "|")) continue;     // drop this unit's old name
      out += line + "\n";                            // keep the rest
    }
    f.close();                                       // done reading
  }
  out += want + "|" + name + "\n";                   // append the new name

  File w = FS_TARGET.open(NODES_USR, "w");           // truncate and rewrite
  if (!w) return false;                              // could not write
  w.print(out);                                      // one write, whole file
  w.close();                                         // flush
  return true;                                       // saved
}

// -----------------------------------------------------------------------------
//  Find a node by MAC, or register it if this is the first time we have seen it.
//  Returns nullptr only when the table is full.
// -----------------------------------------------------------------------------
static NodeInfo *nodeFind(const uint8_t *mac, bool createIfNew) {
  for (uint8_t i = 0; i < MAX_NODES; i++) {          // scan the table
    if (!nodes[i].used) continue;                    // empty slot
    if (memcmp(nodes[i].mac, mac, 6) == 0)           // MAC matches
      return &nodes[i];                              // found it
  }
  if (!createIfNew) return nullptr;                  // caller only wanted a lookup

  for (uint8_t i = 0; i < MAX_NODES; i++) {          // find a free slot
    if (nodes[i].used) continue;                     // taken
    memset(&nodes[i], 0, sizeof(NodeInfo));          // clear it fully
    memcpy(nodes[i].mac, mac, 6);                    // remember the identity
    nodes[i].id = i + 1;                             // 1-based node number
    nodes[i].used = true;                            // claim the slot
    nodes[i].online = true;                          // it just spoke to us
    if (!nodeNameLoad(mac, nodes[i].location, sizeof(nodes[i].location))) {
      strncpy(nodes[i].location, "unassigned", sizeof(nodes[i].location) - 1);
      nodes[i].location[sizeof(nodes[i].location) - 1] = '\0';   // always terminate
    }
    nodeCount++;                                     // one more known node
    return &nodes[i];                                // hand it back
  }
  return nullptr;                                    // table full
}


// -----------------------------------------------------------------------------
//  Register a remote as an ESP-NOW peer so we can send commands back to it.
//  Safe to call repeatedly - an existing peer is simply updated.
// -----------------------------------------------------------------------------
static void meshAddPeer(const uint8_t *mac) {
  if (esp_now_is_peer_exist(mac)) return;            // already registered

  esp_now_peer_info_t p = {};                        // peer descriptor
  memcpy(p.peer_addr, mac, 6);                       // the address
  p.channel = 0;                                     // 0 = use the current channel
  p.encrypt = false;                                 // plain for now
  p.ifidx = WIFI_IF_STA;                             // the station interface

  esp_err_t r = esp_now_add_peer(&p);                // register it
  if (r != ESP_OK) {                                 // unexpected
    diagLog("[MESH] add peer failed: %d", r);
  }
}


// -----------------------------------------------------------------------------
//  RECEIVE CALLBACK
//
//  Runs in the Wi-Fi driver task. Keep it short: copy the data, push it onto a
//  queue, return. No TLS, no Telegram, no blocking - the driver task must not be
//  held up, and touching the bot object from here would repeat the heap
//  corruption found in step 1.1.
// -----------------------------------------------------------------------------
static void onMeshReceive(const esp_now_recv_info *info,
                          const uint8_t *data, int len) {

  if (len != sizeof(NodeEvent)) return;              // not one of ours

  MeshEvent m;                                       // somewhere to put it
  memcpy(&m.ev, data, sizeof(NodeEvent));            // copy the payload
  memcpy(m.mac, info->src_addr, 6);                  // and the sender

  if (m.ev.version != PROTO_VERSION) {               // the boards disagree
    diagLog("[MESH] protocol mismatch from %s: got %d, expected %d",
                  macToStr(m.mac), m.ev.version, PROTO_VERSION);
    return;                                          // refuse to guess
  }

  diagMeshRx++;                                      // Diag: packets in
  if (!(m.ev.flags & EVF_SLEEPY))                    // a call button proves nothing
    stAlive(ST_NODE1);                               // SelfTest: the ceiling node is alive

  // Non-blocking send. If the queue is full we drop the event rather than stall
  // the Wi-Fi driver - and the gap in seq will make the loss visible later.
  //
  // xQueueSend, NOT xQueueSendFromISR: this callback runs in the Wi-Fi driver's
  // TASK, not in an interrupt. The FromISR variants are undefined behaviour
  // outside interrupt context - they happen to work here, but they skip the
  // normal yield handling, and "happens to work" is not something to defend at
  // a panel. Timeout 0 keeps it non-blocking, which was the original intent.
  xQueueSend(qMesh, &m, 0);                          // hand to taskNet
}


// -----------------------------------------------------------------------------
//  SEND CALLBACK - logs delivery failures so a dead link is visible.
// -----------------------------------------------------------------------------
// NOTE: ESP32 core 3.x changed this signature. The destination MAC now arrives
// inside a wifi_tx_info_t rather than as a bare pointer.
static void onMeshSent(const wifi_tx_info_t *info, esp_now_send_status_t status) {
  if (status != ESP_NOW_SEND_SUCCESS) {              // nobody acknowledged
    diagMeshFail++;                                  // Diag: delivery failures
    diagLog("[MESH] delivery failed to %s", macToStr(info->des_addr));
  }
}


// -----------------------------------------------------------------------------
//  Start ESP-NOW. Call AFTER Wi-Fi has connected, so the channel is settled.
// -----------------------------------------------------------------------------
static bool meshBegin() {
  qMesh = xQueueCreate(16, sizeof(MeshEvent));       // driver task -> taskNet
  if (!qMesh) {                                      // out of memory
    diagLog("[MESH] queue creation failed");
    return false;                                    // fatal
  }

  // Report the channel the router gave us. Every remote must match this, and it
  // is the first thing to check when packets are not arriving.
  wifi_second_chan_t second;                         // needed by the call
  esp_wifi_get_channel(&meshChannel, &second);       // read the current channel

  // WI-FI DOWN AT BOOT IS THE CASE THIS SYSTEM EXISTS FOR.
  // meshBegin() is called after the Wi-Fi attempt, so normally the router has
  // already set the channel and we simply inherit it. But during an ISP outage
  // or a router reboot there is no association, and the radio sits on its
  // power-up default - channel 1 - while every remote is on MESH_CHANNEL.
  // The mesh would then be dead precisely when Objective 4 promises it is not.
  // Pinning here costs nothing when Wi-Fi is up, because this branch is skipped.
  if (WiFi.status() != WL_CONNECTED) {               // never associated
    esp_wifi_set_promiscuous(true);                  // channel is only settable here
    esp_wifi_set_channel(MESH_CHANNEL, WIFI_SECOND_CHAN_NONE);   // from protocol.h
    esp_wifi_set_promiscuous(false);                 // back to normal
    meshChannel = MESH_CHANNEL;                      // report what we actually used
    diagLog("[MESH] Wi-Fi down at boot - pinned to compiled channel %d",
                  MESH_CHANNEL);                     // visible, not silent
  }

  if (esp_now_init() != ESP_OK) {                    // start the protocol
    diagLog("[MESH] init failed");
    return false;                                    // fatal
  }

  esp_now_register_recv_cb(onMeshReceive);           // incoming events
  esp_now_register_send_cb(onMeshSent);              // delivery reports

  {
    char mb[24];                                     // scratch for the detail
    snprintf(mb, sizeof(mb), "channel %u", (unsigned)meshChannel);
    stSet(ST_MESH, ST_OK, mb);                       // the channel, at a glance
  }
  diagLog("[MESH] ready on channel %d", meshChannel);
  diagLog("[MESH] my MAC is %s", WiFi.macAddress().c_str());
  diagLog("[MESH] remotes must be on this same channel");
  return true;                                       // running
}


// -----------------------------------------------------------------------------
//  Re-read the channel after a Wi-Fi state change.
//
//  If Wi-Fi connects AFTER meshBegin() ran, the radio moves to the router's
//  channel and meshChannel becomes stale - so /status and meshShow() would
//  report a channel the gateway is no longer on. The remotes heal themselves by
//  rescanning; this just keeps what we TELL the operator true.
//  Call from the Wi-Fi tick whenever the connection state changes.
// -----------------------------------------------------------------------------
static void meshNoteChannel() {
  uint8_t ch;                                        // current channel
  wifi_second_chan_t second;                         // needed by the call
  esp_wifi_get_channel(&ch, &second);                // ask the driver
  if (ch == meshChannel) return;                     // nothing moved
  diagLog("[MESH] channel changed %d -> %d", meshChannel, ch);
  meshChannel = ch;                                  // adopt the new one
}


// -----------------------------------------------------------------------------
//  Send a command to one node, or to every node when id is 0.
// -----------------------------------------------------------------------------
static bool meshCommand(uint8_t targetId, CommandType type, uint8_t value) {
  static uint32_t cmdSeq = 0;                        // so repeats can be ignored

  NodeCommand c = {};                                // zero every field
  c.version  = PROTO_VERSION;                        // receiver checks this
  c.targetId = targetId;                             // 0 means everyone
  c.type     = type;                                 // what to do
  c.value    = value;                                // the detail
  c.seq      = ++cmdSeq;                             // increments every time

  bool any = false;                                  // did anything go out

  for (uint8_t i = 0; i < MAX_NODES; i++) {          // walk known nodes
    if (!nodes[i].used) continue;                    // empty slot
    if (targetId != 0 && nodes[i].id != targetId) continue;   // not this one
    if (targetId == 0 && nodes[i].sleepy) continue;  // asleep: it cannot hear a broadcast

    esp_err_t r = esp_now_send(nodes[i].mac, (uint8_t *)&c, sizeof(c));
    if (r == ESP_OK) any = true;                     // at least one accepted
    diagLog("[MESH] cmd %d value %d -> node %d (%s)",
                  type, value, nodes[i].id, r == ESP_OK ? "queued" : "FAILED");
  }
  return any;                                        // false if nothing sent
}


// -----------------------------------------------------------------------------
//  Give one node its number. targetId MUST be 0: a freshly booted remote still
//  has myId 0 and rejects anything addressed to a number it does not yet own.
//  Unicast to its MAC, so only that node adopts this id.
// -----------------------------------------------------------------------------
static bool meshAssignId(const NodeInfo *n) {
  static uint32_t idSeq = 90000;                     // own range, so it cannot repeat a cmdSeq
  NodeCommand c = {};                                // zero every field
  c.version  = PROTO_VERSION;                        // receiver checks this
  c.targetId = 0;                                    // "any unit hearing this" - see note above
  c.type     = CMD_SET_ID;                           // assign a number
  c.value    = n->id;                                // the number itself
  c.seq      = ++idSeq;                              // so a repeat is ignored
  esp_err_t r = esp_now_send(n->mac, (uint8_t *)&c, sizeof(c));   // to that node only
  diagLog("[MESH] assigning id %d to %s (%s)",
                n->id, macToStr(n->mac), r == ESP_OK ? "queued" : "FAILED");

  // TELL THE NODE WHICH CHANNEL WE ARE ON. It cannot safely work this out for
  // itself: while sweeping, it hears a reply and assumes the channel it is
  // currently parked on - but 2.4 GHz channels are 20 MHz wide and only 5 MHz
  // apart, so at close range a reply sent on 11 is plainly audible on 12.
  // Saying the number outright removes the guess entirely.
  NodeCommand ch = {};                               // second, separate message
  ch.version  = PROTO_VERSION;                       // receiver checks this
  ch.targetId = 0;                                   // whoever is listening
  ch.type     = CMD_PING;                            // "here I am"
  ch.value    = meshChannel;                         // ...and this is my channel
  ch.seq      = ++idSeq;                             // distinct from the SET_ID
  esp_now_send(n->mac, (uint8_t *)&ch, sizeof(ch));  // best effort, not checked
  return (r == ESP_OK);                              // false if the radio refused
}


// -----------------------------------------------------------------------------
//  Mark nodes offline once they have been silent too long.
//  Returns the id of a node that JUST went offline, or 0.
//
//  This is the capability-failure detection the design calls for: a node that
//  stops reporting is not "nothing happening", it is a monitoring gap.
// -----------------------------------------------------------------------------
static uint8_t meshCheckTimeouts() {
  for (uint8_t i = 0; i < MAX_NODES; i++) {          // walk known nodes
    if (!nodes[i].used) continue;                    // empty slot
    if (!nodes[i].online) continue;                  // already reported

    if (millis() - nodes[i].lastSeen > nodeTimeoutMs(nodes[i])) {   // too quiet
      nodes[i].online = false;                       // mark it
      if (!nodes[i].sleepy)                          // the radar's health, not the button's
        stSet(ST_NODE1, ST_FAIL, "silent 90 s");     // a monitoring gap, not quiet
      diagLog("[MESH] node %d (%s) has gone silent",
                    nodes[i].id, nodes[i].location);
      return nodes[i].id;                            // caller raises the alert
    }
  }
  return 0;                                          // everything still alive
}


// -----------------------------------------------------------------------------
//  Update the node table from a received event, and report packet loss.
//  Called from taskNet after pulling an item off qMesh.
// -----------------------------------------------------------------------------
static NodeInfo *meshRecordEvent(const MeshEvent &m) {
  NodeInfo *n = nodeFind(m.mac, true);               // find or register
  if (!n) {                                          // table full
    diagLog("[MESH] node table full");
    return nullptr;                                  // ignore this node
  }

  bool isNew = (n->received == 0);                   // first packet ever

  // Sequence gaps reveal dropped packets. This is measured data for the
  // evaluation chapter, not a diagnostic afterthought.
  //
  // A GAP THAT ENDS IN A HELLO IS THE CHANNEL SEARCH, NOT LOSS. A unit looking
  // for us sends a HELLO on every channel, each with its own sequence number,
  // and we hear only the one on ours - so the others arrive here as a gap.
  // They were never meant to reach us. Counting them made one call-module
  // reset look like a dozen lost packets (59 after a few, 29 Sept).
  if (!isNew && m.ev.type != EV_HELLO &&
      m.ev.seq > n->lastSeq + 1) {                   // one or more missing
    uint32_t lost = m.ev.seq - n->lastSeq - 1;       // how many
    n->lostPackets += lost;                          // running total
    diagLog("[MESH] node %d: %lu packets lost", n->id, lost);
  }

  n->lastSeq  = m.ev.seq;                            // remember for next time
  n->lastSeen = millis();                            // it is alive
  n->received++;                                     // count it

  // Every packet says whether its sender sleeps; HELLO and HEARTBEAT also say
  // how often it wakes. Taken from the packet, so it survives a panel restart.
  n->sleepy = (m.ev.flags & EVF_SLEEPY) != 0;        // a call button, or a radar
  n->battery_mV = m.ev.battery_mV;                   // 0 from a mains unit
  if (n->sleepy && (m.ev.type == EV_HELLO || m.ev.type == EV_HEARTBEAT) && m.ev.value)
    n->beatMin = m.ev.value;                         // minutes between heartbeats

  if (!n->online) {                                  // it had been marked down
    n->online = true;                                // back with us
    diagLog("[MESH] node %d is back online", n->id);
  }

  if (isNew) {                                       // first contact
    meshAddPeer(m.mac);                              // so we can reply to it
    diagLog("[MESH] new node %d at %s", n->id, macToStr(m.mac));
  }
  return n;                                          // caller acts on the event
}


// -----------------------------------------------------------------------------
//  Forget one node: free its slot and drop its saved name.
//
//  WHAT THIS DOES NOT DO: stop the unit existing. A remote that is still
//  powered will say HELLO within seconds and be adopted again, with a fresh id
//  and no name. That is correct - the mesh has no way to refuse a unit, and
//  pretending otherwise would be a lie in the interface. This is for clearing
//  out a unit that has genuinely gone: moved to another house, or retired.
//
//  Writes the name file, so like every other FFat write it belongs to the task
//  that owns config - never to the HTTP task.
// -----------------------------------------------------------------------------
static bool nodeForget(uint8_t id) {
  for (uint8_t i = 0; i < MAX_NODES; i++) {                   // walk the table
    if (!nodes[i].used || nodes[i].id != id) continue;        // not this one

    // Drop the saved name first, while the MAC is still to hand. An empty name
    // makes nodeNameSave() rewrite the file without this unit's line.
    nodeNameSave(nodes[i].mac, String(""));                   // remove the entry

    diagLog("[MESH] forgetting node %d (%s)", id, nodes[i].location);
    nodes[i] = NodeInfo();                                    // clear the slot
    if (nodeCount) nodeCount--;                               // one fewer known
    return true;                                              // done
  }
  return false;                                               // no such node
}


// -----------------------------------------------------------------------------
//  Name one node, in RAM and on disk. Max 23 characters; longer names are cut.
// -----------------------------------------------------------------------------
static bool nodeSetLocation(uint8_t id, const String &name) {
  for (uint8_t i = 0; i < MAX_NODES; i++) {                   // walk the table
    if (!nodes[i].used) continue;                             // empty slot
    if (nodes[i].id != id) continue;                          // not this one
    strncpy(nodes[i].location, name.c_str(), sizeof(nodes[i].location) - 1);
    nodes[i].location[sizeof(nodes[i].location) - 1] = '\0';  // always terminate
    return nodeNameSave(nodes[i].mac, String(nodes[i].location));   // persist it
  }
  return false;                                               // no such node
}


// -----------------------------------------------------------------------------
//  Render the node table for Telegram.
// -----------------------------------------------------------------------------
static String meshShow() {
  String out = "*Remote units*\n\n";                          // header

  if (nodeCount == 0) {                                       // nothing yet
    out += "_No remote units have reported in._\n\n";
    out += "Power on a remote and it will appear here automatically.\n";
    out += "Gateway channel: " + String(meshChannel) + "\n";
    out += "_Remotes must be on this same channel._";
    return out;                                               // done
  }

  for (uint8_t i = 0; i < MAX_NODES; i++) {                   // each node
    if (!nodes[i].used) continue;                             // empty slot

    out += "*Node " + String(nodes[i].id) + "* - ";            // its number
    out += String(nodes[i].location) + "\n";                   // where it is
    out += nodes[i].online ? "Online" : "*OFFLINE*";           // its state
    if (nodes[i].sleepy) {                                     // a call button
      out += " (call module, sleeps between presses";
      if (nodes[i].battery_mV)                                 // it measured itself
        out += ", battery " + String(nodes[i].battery_mV / 1000.0f, 2) + " V";
      out += ")";
    }

    uint32_t ago = (millis() - nodes[i].lastSeen) / 1000;      // seconds ago
    out += ", last heard " + String(ago) + "s ago\n";          // freshness

    out += "Received " + String(nodes[i].received);            // packet count
    if (nodes[i].lostPackets > 0) {                            // any losses
      out += ", lost " + String(nodes[i].lostPackets);         // show them
    }
    out += "\n`" + String(macToStr(nodes[i].mac)) + "`\n\n";   // its identity
  }

  out += "Gateway channel: " + String(meshChannel);            // for diagnosis
  return out;                                                  // formatted
}