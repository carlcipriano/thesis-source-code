// =============================================================================
//  Mqtt.h - the panel's way of being seen from outside the house.
//
//  WHAT THIS IS FOR, AND WHAT IT IS NOT
//
//  The app talks to the panel directly whenever the phone is near it: over the
//  household Wi-Fi, or over the panel's own. That path is free, instant,
//  private, and needs no internet at all, and nothing here changes it.
//
//  This is the fallback for a phone that is NOT near - a family member abroad,
//  or simply out of the house. The panel publishes its status to a broker on
//  the internet; the phone subscribes to it. Both sides dial OUT, which is why
//  it works from a school network, a phone hotspot and another country alike,
//  none of which can accept an inbound connection.
//
//  IT IS AN ADDITION, NOT A REPLACEMENT. It is off unless api.mqtt_enabled is
//  set, and with it off this file costs the panel one comparison per pass.
//
//  ---------------------------------------------------------------------------
//  WHY IT CONNECTS AND DISCONNECTS EVERY TIME, rather than staying connected
//  ---------------------------------------------------------------------------
//
//  Measured on this panel: a second TLS connection costs 45,184 bytes while it
//  is open. Held permanently, that takes the worst-case free heap from about
//  90 KB to somewhere under 50 KB - and the worst case is precisely when the
//  Telegram client is mid-handshake, which is the moment the panel can least
//  afford to fail an allocation.
//
//  Connecting per publish avoids it entirely, and not by luck. Telegram and
//  this both run on taskNet, which is sequential: while this is connected,
//  taskNet is not polling Telegram, so the two TLS contexts CANNOT coexist.
//  The cost is a handshake per publish, measured at about 830 ms.
//
//  A note for whoever is tempted to "optimise" this into a persistent
//  connection: the measurement above is the reason not to. Take it again
//  before changing it.
//
//  ---------------------------------------------------------------------------
//  HOW IT LISTENS WITHOUT STAYING CONNECTED
//  ---------------------------------------------------------------------------
//
//  This used to say the panel never subscribes, and that the away path was
//  therefore view only. It is not, and the reason it changed is worth keeping:
//  the obstacle was never subscribing, it was STAYING CONNECTED to hear the
//  result, which is the 45 KB above.
//
//  cleanSession = false solves it. With a persistent session the broker
//  remembers this client between connections: it keeps the subscription, and
//  it QUEUES QoS 1 messages that arrive while the panel is away, handing them
//  over the moment it comes back. So the panel subscribes, collects whatever
//  was sent while it was gone, acts on it, answers, and disconnects - all
//  inside the same two seconds it was already spending to publish.
//
//  The cost is latency, not memory: a command waits at the broker for up to
//  one heartbeat before the panel sees it. That is fine for a setting and
//  poor for an emergency, which is why acknowledging an alert urgently is
//  still a job for /ack in Telegram, where the panel is already listening.
//
//  ---------------------------------------------------------------------------
//  ORDERING, WHICH IS NOT OPTIONAL
//  ---------------------------------------------------------------------------
//
//  When an alert fires, Telegram and SMS go FIRST and this goes after. This is
//  the supplementary path; it must never delay the one that raises the alarm
//  by so much as a handshake.
// =============================================================================

#pragma once
#include <Arduino.h>
#include <WiFiClientSecure.h>
#include <PubSubClient.h>
#include <mbedtls/base64.h>                        // already linked, for TLS
#include "miniz.h"                                 // the deflate in the chip's ROM

// The queue taskNet drains before it gets anywhere near this file: every
// alert, every SMS fallback, everything the household is actually told. It is
// defined in the sketch, which the compiler reaches after this header, so it
// is declared here rather than reached for.
//
// Streaming the diary is the one thing in this file that holds taskNet for
// longer than a moment, and a non-empty queue is the most direct way to ask
// "is something waiting that matters more than this?".
extern QueueHandle_t qOutbound;

// PubSubClient defaults to 256 bytes and silently refuses to publish anything
// larger - it returns false with no explanation, which is a long afternoon.
//
// The status document is about 1.2 KB, measured on the wire. What set this to
// 4096 rather than 2048 is the component register, which the app asks for over
// this same path: nineteen components with a name, a pin, a state and a live
// value each comes to roughly 1.7 KB, and one buffer has to hold the payload
// plus the topic plus the header. Two kilobytes would have fitted it today and
// overflowed the first time a component gained a longer detail string - and
// overflowed SILENTLY, as a publish that returns false.
//
// The extra 2 KB exists only while a cycle is open, which is about two seconds
// in every thirty. Measured free heap after the change is reported by /status
// as mqtt.heap_cost; if it ever approaches the floor, this is the first number
// to look at.
#define MQTT_BUFFER 4096

// ---------------------------------------------------------------------------
//  THE TOPIC TREE
//
//    <base>/status   the panel publishes, retained. The app reads this.
//    <base>/cmd      the app publishes, the panel collects. Commands.
//    <base>/reply    the panel publishes the outcome of each command.
//
//  api.mqtt_topic holds the BASE. A trailing "/status" is stripped, because
//  that is what it held before commands existed and a panel in the field
//  should not need reconfiguring to gain them.
// ---------------------------------------------------------------------------
static String mqttBase() {
  String t = cfgStr("api.mqtt_topic", "");
  if (t.endsWith("/status")) t = t.substring(0, t.length() - 7);
  while (t.endsWith("/")) t = t.substring(0, t.length() - 1);
  return t;
}

// Commands arrive in PubSubClient's callback, which runs inside mqtt.loop().
// They are BUFFERED there and acted on afterwards rather than handled inline:
// a callback that writes to flash and publishes a reply while the client is
// halfway through parsing its own input stream is a good way to find out what
// re-entrancy does to a library that does not expect it.
// Eight, and it was four. A command beyond the limit is DROPPED in the
// callback, and the broker never resends it - it counts a QoS 1 message as
// delivered once the panel acknowledges receiving it. Four was "more than
// anyone will send" until there were administrators: two phones opening
// Settings remotely in the same half-minute, each asking for the settings and
// logging in, is four already. Eight short strings cost nothing.
#define MQTT_CMD_QUEUE 8
static String mqttCmds[MQTT_CMD_QUEUE];            // raw JSON, as received
static uint8_t mqttCmdCount = 0;                   // how many are waiting
static uint32_t mqttCmdsDone = 0;                  // executed, for /status
static uint32_t mqttCmdsRefused = 0;               // wrong password, or unknown

// ---------------------------------------------------------------------------
//  SENDING A DAY OF THE DIARY FROM AWAY
//
//  WHY THIS IS A PUSH AND NOT A REQUEST PER PAGE.
//
//  The obvious design reuses the paging that GET /api/log already does - ask
//  for sixty rows, get sixty rows, ask again. It cannot work here. The panel
//  collects commands only when it next connects, so each page would cost a
//  whole heartbeat: a day is about two thousand rows, which is eighty pages,
//  which is forty minutes. The volume was never the problem. The round trips
//  were.
//
//  So the app asks ONCE and the panel streams the file on <base>/log while it
//  is connected anyway, in chunks that fit the buffer.
//
//  WHY IT IS BOUNDED BY A CLOCK, WHICH IS THE PART THAT MATTERS.
//
//  Streaming means holding the connection open longer than the two seconds a
//  status publish needs, and taskNet is sequential - while this runs, Telegram
//  is not being polled. The rule at the top of this file is that the away path
//  must never delay the path that raises the alarm. A transfer that ran until
//  it finished would break that rule for as long as the file was large.
//
//  MQTT_LOG_MAX_MS is the answer: the stream stops after that many
//  milliseconds whatever it has sent, tells the app where it got to, and the
//  app asks for the rest on the next cycle. The delay to an alert is therefore
//  bounded by a constant that can be read off the page, rather than by how big
//  somebody's diary happens to be. An alert raised mid-stream aborts it
//  immediately on top of that.
// ---------------------------------------------------------------------------
#define MQTT_LOG_MAX_MS 8000                       // longest one stream may run

// AND A CAP ON HOW MANY CHUNKS, WHICH IS THE ONE THAT ACTUALLY BINDS.
//
// Measured, not guessed. Left to the clock alone the panel pushed fifty
// chunks - 194 KB - into the socket in ten seconds and the subscriber received
// six. publish() reported success for every one, because success there means
// "handed to the socket" and nothing more; the rest sat in buffers draining
// far more slowly than they were written, and what had not gone by the time
// the connection closed was thrown away.
//
// The waste is the point. Those 170 KB were charged against the broker's
// monthly allowance and delivered nothing. Eight chunks is roughly what one
// connection reliably carries, so the panel now sends what will arrive and
// asks the app to come back for the rest. A large day takes several cycles
// either way - the difference is that it no longer pays for the ones that
// were never going to land.
#define MQTT_LOG_MAX_CHUNKS 8

static String   mqttLogDate = "";                  // "" = nothing to send
static uint32_t mqttLogFrom = 0;                   // byte offset to resume at
static uint32_t mqttLogChunks = 0;                 // chunks sent, for /status
static uint32_t mqttLogBytes = 0;                  // and how much, for /status

static uint32_t mqttLastPublish = 0;               // millis() of the last attempt
static uint32_t mqttPublished = 0;                 // how many succeeded
static uint32_t mqttFailed = 0;                    // and how many did not
// Publishes the broker threw away, which is a different fault from a
// connection that never opened: the credentials were accepted but the topic
// was not allowed. Counted apart so the two are not confused on screen.
static uint32_t mqttRefused = 0;
static uint32_t mqttLastMs = 0;                    // how long the last cycle took
static uint32_t mqttLastHeapCost = 0;              // what it cost while connected
static bool     mqttLastOk = false;                // did the last one work
// PubSubClient's own verdict on the last attempt: 0 connected, -4 timeout,
// -2 the network connect failed, 1-5 the broker refused us and why. Reported
// rather than kept, because "it did not publish" is not a diagnosis.
static int      mqttLastState = 0;

// ---------------------------------------------------------------------------
//  RESTING A BROKER THAT IS NOT ANSWERING
//
//  Every attempt blocks taskNet for as long as the socket timeout allows, and
//  taskNet is the task that sends alerts. A healthy broker costs about a
//  second of that. A sick one costs the full timeout, every heartbeat, for as
//  long as it stays sick - and HiveMQ's free tier carries no service
//  guarantee, so "as long as it stays sick" is not a hypothetical. It went
//  down during development and returned "server unavailable" for several
//  minutes at a stretch.
//
//  Three failures in a row buys five minutes of quiet. The away path is the
//  supplementary one; a family member abroad loses nothing but freshness, and
//  the panel stops spending a blocking call every thirty seconds on a host
//  that has already said no three times.
// ---------------------------------------------------------------------------
#define MQTT_FAILS_BEFORE_REST 3                   // in a row
#define MQTT_REST_MS 300000UL                      // five minutes

static uint8_t   mqttFailStreak = 0;               // consecutive failures
static uint32_t  mqttRestUntil = 0;                // millis() to resume at
static IPAddress mqttHostIp = INADDR_NONE;         // resolved once, then kept

static void mqttNoteFailure() {
  mqttHostIp = INADDR_NONE;                        // look the name up again
  if (++mqttFailStreak < MQTT_FAILS_BEFORE_REST) return;
  mqttFailStreak = 0;
  mqttRestUntil = millis() + MQTT_REST_MS;
  diagLog("[MQTT] three failures in a row - resting for %lu minutes",
          MQTT_REST_MS / 60000UL);
}

// Set by anything that changes what a watcher would want to see, so the next
// pass publishes immediately rather than waiting for the heartbeat. An alert,
// a door, a power cut: the things somebody abroad is actually watching for.
static volatile bool mqttDirty = false;

static inline bool mqttEnabled() {
  return cfgBool("api.mqtt_enabled", false) &&
         cfgStr("api.mqtt_host", "").length() > 0;
}

// -----------------------------------------------------------------------------
//  Incoming command. Runs inside mqtt.loop(); does nothing but remember it.
// -----------------------------------------------------------------------------
static void mqttOnMessage(char *topic, byte *payload, unsigned int len) {
  if (mqttCmdCount >= MQTT_CMD_QUEUE) return;      // full; drop the rest
  if (len == 0 || len > 400) return;               // a command is small
  String body;
  body.reserve(len + 1);
  for (unsigned int i = 0; i < len; i++) body += (char)payload[i];
  mqttCmds[mqttCmdCount++] = body;                 // acted on after the loop
}


// -----------------------------------------------------------------------------
//  Which days have a file, and how big each one is.
//
//  The same answer GET /api/log/dates gives, built the same way. It is not
//  cached at either end because it is a directory walk of a few entries and
//  caching it would mean a day that has just rolled over being absent until
//  something remembered to refresh it.
// -----------------------------------------------------------------------------
static String mqttLogDates() {
  if (!logReady) return String("{\"ok\":true,\"card\":false,\"dates\":[]}");

  JsonDocument doc;
  doc["ok"] = true;
  doc["card"] = true;
  JsonArray days = doc["dates"].to<JsonArray>();

  if (xSemaphoreTake(sdLock, pdMS_TO_TICKS(400)) == pdTRUE) {
    File dir = SD.open(LOG_DIR);
    if (dir) {
      for (File f = dir.openNextFile(); f; f = dir.openNextFile()) {
        String n = f.name();
        int slash = n.lastIndexOf('/');            // keep the basename
        if (slash >= 0) n = n.substring(slash + 1);
        if (n.endsWith(".csv")) {
          JsonObject d = days.add<JsonObject>();
          d["date"]  = n.substring(0, n.length() - 4);
          d["bytes"] = (uint32_t)f.size();
          // A file holding only its header has no readings in it, and the app
          // greys the export out rather than handing somebody an empty sheet.
          d["empty"] = (f.size() <= (uint32_t)(strlen(API_LOG_HEADER) + 2));
        }
        f.close();
      }
      dir.close();
    }
    xSemaphoreGive(sdLock);                        // release the card
  }

  String out;
  serializeJson(doc, out);
  return out;
}


// -----------------------------------------------------------------------------
//  Send one day of the diary, in chunks, on <base>/log.
//
//  Called from mqttPublishOnce() with the connection already open. Every
//  message carries the date and a sequence number so the app can spot a gap
//  and ask again, and `from` - the byte offset this chunk started at - so that
//  asking again does not mean starting over.
//
//  The last message says which of three things happened:
//    seq -1   finished. `rows` is how many were sent in this pass.
//    seq -2   an alert fired and this was dropped for it.
//    seq -3   the time limit was reached. `from` says where to resume.
//
//  WHY THE ROW BUDGET IS COUNTED BY HAND rather than by serialising and
//  measuring: a publish that will not fit the buffer returns false with no
//  explanation, and finding that out after building the document means
//  throwing the work away. Each row costs its own length plus three - two
//  quotes and a comma - and the position is remembered before each read so a
//  row that does not fit can be put back rather than lost.
// -----------------------------------------------------------------------------
static void mqttStreamLog(PubSubClient &mqtt, const String &base) {
  String topic = base + "/log";
  String path  = apiLogPath(mqttLogDate);
  uint32_t t0  = millis();

  // An alert already running when the request arrives is not a reason to
  // refuse - it is the state we must not make WORSE. What matters is a NEW
  // one, so the starting state is remembered and only a change aborts.
  //
  // AND THE OUTBOUND QUEUE, which is the more direct question. taskNet drains
  // qOutbound before it ever reaches this file, so anything put there while a
  // stream is running waits for the stream. Watching the queue itself catches
  // every kind of message - a fall, a door alert, a heat warning, an SMS
  // fallback - rather than only the ones that happen to raise activeAlarm.
  bool alarmAtStart = activeAlarm.active;

  auto say = [&](const String &msg) {
    mqtt.publish(topic.c_str(), (const uint8_t *)msg.c_str(), msg.length(), false);
    // Long enough for the last of the stream to leave the socket before the
    // caller disconnects. publish() returning true only means "written"; a
    // disconnect on its heels throws away whatever has not gone yet, which
    // would lose the very message that says the transfer finished.
    // Seventy-five passes of twenty milliseconds - a second and a half. It
    // sounds generous and it is measured: chunks were still arriving at the
    // subscriber seconds after the panel had finished writing them, which is
    // the socket draining long after publish() claimed success.
    for (uint8_t i = 0; i < 75 && mqtt.connected(); i++) {
      mqtt.loop();
      delay(20);                                   // and yields, as above
    }
  };

  if (!logReady) {
    say(String("{\"date\":\"") + mqttLogDate +
        "\",\"seq\":-2,\"error\":\"no card fitted\"}");
    return;
  }
  if (xSemaphoreTake(sdLock, pdMS_TO_TICKS(600)) != pdTRUE) {
    say(String("{\"date\":\"") + mqttLogDate +
        "\",\"seq\":-2,\"error\":\"the card is busy, try again\"}");
    return;
  }

  File f = SD.open(path.c_str(), FILE_READ);
  if (!f) {
    xSemaphoreGive(sdLock);
    say(String("{\"date\":\"") + mqttLogDate +
        "\",\"seq\":-2,\"error\":\"no readings for that date\"}");
    return;
  }

  uint32_t total = (uint32_t)f.size();             // for the app's progress bar
  if (mqttLogFrom == 0) f.readStringUntil('\n');   // step over the header row
  else                  f.seek(mqttLogFrom);       // continue where we stopped

  // The envelope, the topic and a little slack. Everything left is rows.
  const size_t budget = MQTT_BUFFER - topic.length() - 220;

  int16_t  seq = 0;                                // this pass only
  uint32_t rows = 0;                               // rows sent this pass
  int8_t   ending = -1;                            // -1 done, -2 alert, -3 time

  while (f.available()) {
    if (!mqtt.connected()) { ending = -3; break; } // dropped; app will resume
    if (activeAlarm.active && !alarmAtStart) { ending = -2; break; }
    if (uxQueueMessagesWaiting(qOutbound) > 0) { ending = -2; break; }
    if (millis() - t0 > MQTT_LOG_MAX_MS)     { ending = -3; break; }
    if (seq >= MQTT_LOG_MAX_CHUNKS)          { ending = -3; break; }

    uint32_t chunkFrom = (uint32_t)f.position();   // where this chunk starts

    JsonDocument doc;
    doc["date"]  = mqttLogDate;
    doc["seq"]   = seq;
    doc["from"]  = chunkFrom;
    doc["bytes"] = total;
    // Only on the very first chunk of a fresh request. A resumed stream does
    // not repeat it, and the app already has it.
    if (seq == 0 && mqttLogFrom == 0) doc["header"] = API_LOG_HEADER;
    JsonArray arr = doc["rows"].to<JsonArray>();

    size_t used = 0;
    while (f.available()) {
      uint32_t before = f.position();              // so a row can be put back
      String line = f.readStringUntil('\n');
      line.trim();                                 // drop the carriage return
      if (line.length() == 0) continue;            // blank line at the end
      if (used + line.length() + 3 > budget) {     // will not fit this chunk
        f.seek(before);                            // put it back, unread
        break;
      }
      arr.add(line);                               // raw CSV, split by the app
      used += line.length() + 3;
      rows++;
    }
    if (arr.size() == 0) break;                    // nothing left worth sending

    // Where the NEXT chunk will start. The app checks this against the next
    // chunk's `from`, which is how it can tell a lost chunk from a slow one -
    // and a day with a silent hole in it from a day.
    doc["next"] = (uint32_t)f.position();

    String out;
    serializeJson(doc, out);
    if (!mqtt.publish(topic.c_str(),
                      (const uint8_t *)out.c_str(), out.length(), false)) {
      ending = -3;                                 // did not fit, or the socket
      break;                                       // went; the app resumes
    }
    mqtt.loop();                                   // keep the link serviced

    // YIELD. NOT OPTIONAL, AND THIS COST A REBOOT LOOP TO LEARN.
    //
    // taskNet runs at priority 3 on core 0. A loop that never blocks starves
    // the idle task on that core, and the idle task is what feeds the task
    // watchdog - so after five seconds of streaming the watchdog fired and
    // restarted the panel. From outside it looked like the broker dropping
    // us: the panel simply stopped publishing, and it did it again on every
    // reboot because the request was still waiting at the broker.
    //
    // delay() is vTaskDelay(), which blocks this task and lets the idle task
    // run. The publish dwell above uses delay(20) for the same reason. Five
    // milliseconds across forty chunks is a fifth of a second, and it paces
    // the TLS writes into the bargain.
    //
    // Eighty, not five, now that the cap above bounds the count. Writing
    // faster than the link drains is what filled the buffers in the first
    // place, and a pause between chunks lets each one leave before the next
    // is handed over. Eight chunks at eighty milliseconds is under a second.
    delay(80);

    mqttLogChunks++;
    mqttLogBytes += out.length();
    seq++;
  }

  uint32_t stoppedAt = (uint32_t)f.position();
  bool finished = !f.available();
  f.close();
  xSemaphoreGive(sdLock);                          // release the card

  if (finished && ending == -1) {
    say(String("{\"date\":\"") + mqttLogDate +
        "\",\"seq\":-1,\"rows\":" + rows + ",\"bytes\":" + total + "}");
    diagLog("[MQTT] sent %s: %u rows in %d chunks", mqttLogDate.c_str(),
            rows, seq);
  } else if (ending == -2) {
    say(String("{\"date\":\"") + mqttLogDate +
        "\",\"seq\":-2,\"from\":" + stoppedAt +
        ",\"error\":\"stopped - the panel has an alert to send\"}");
    diagLog("[MQTT] log stream dropped for an alert");
  } else {
    // More to come. `from` is what the app sends back to continue.
    say(String("{\"date\":\"") + mqttLogDate +
        "\",\"seq\":-3,\"from\":" + stoppedAt + ",\"bytes\":" + total + "}");
    diagLog("[MQTT] %s paused at %u of %u bytes", mqttLogDate.c_str(),
            stoppedAt, total);
  }
}


// =============================================================================
//  THE DIARY, COMPRESSED - what app v2.7.0 and later ask for
//
//  WHY THIS EXISTS, IN TWO MEASUREMENTS
//
//  The uncompressed stream above works and is slow: the largest day on the
//  card took seven minutes. Only twelve seconds of that was data moving. The
//  rest was nine waits for the panel's next heartbeat, because a connection
//  reliably carries about 30 KB and the day is 262 KB.
//
//  And a day's CSV is very repetitive. The same 262 KB deflates to 30 KB -
//  one connection's worth. So the day goes in one pass instead of nine.
//
//  WHERE THE COMPRESSOR COMES FROM
//
//  The ESP32-S3's mask ROM already contains miniz's deflate (tdefl_*), at fixed
//  addresses - see miniz.h in the core's esp_rom headers. No library is added
//  and no flash is spent. It is the same deflate used inside every .zip file,
//  and the phone undoes it with one call that ships with Dart.
//
//  WHY IT LIVES IN PSRAM
//
//  The compressor's working memory is about 165 KB, and internal RAM runs
//  about 100 KB free during a TLS connection. The N16R8 has 8 MB of external
//  PSRAM that nothing else in this sketch asks for, so every large buffer here
//  goes there with ps_malloc(). Internal heap is not touched.
//
//  WHY IT IS A SNAPSHOT
//
//  Today's file is still being written - a row a minute. If each pass
//  compressed the file afresh, the second pass would be slicing a different
//  compressed stream from the first and the phone would stitch together two
//  halves of two different files. So the day is compressed ONCE into a
//  buffer, identified by a transfer id, and every pass serves slices of that
//  same buffer until it is finished. Rows written after the snapshot are not
//  in it, which is the honest meaning of "the day as it was when you asked".
//
//  THE INTEGRITY CHECK COMES FREE
//
//  The stream carries a zlib header and an Adler-32 checksum of the original
//  file (TDEFL_WRITE_ZLIB_HEADER). The phone's decoder verifies it, so a
//  missing, repeated or corrupted chunk does not produce a plausible-looking
//  day with a hole in it - it produces an error.
// =============================================================================

// How much compressed data each chunk carries. Base64 turns 3 bytes into 4
// characters, so 2,700 bytes become 3,600 - which leaves room in the 4 KB
// buffer for the topic and the JSON envelope. A multiple of three, so no chunk
// but the last needs padding.
#define MQTT_Z_SLICE 2700

// How soon to go back for the next pass, when a day needs more than one.
// Long enough for taskNet to run one whole loop - Telegram poll, outbound
// queue, everything - so an alert is never waiting behind a spreadsheet.
#define MQTT_Z_CONTINUE_MS 2000UL

// And after a pass was cut short by an alert. The alert and its escalation
// go first; the diary waits its turn.
#define MQTT_Z_AFTER_ALERT_MS 10000UL

// How long a finished snapshot is kept, so a second phone asking for the same
// day - or a phone asking again - is not made to wait for it to be rebuilt.
#define MQTT_Z_KEEP_MS 120000UL

struct MqttZ {
  char     date[11];                               // "2026-09-22", "" = none
  uint32_t tid;                                    // this snapshot's identity
  uint8_t *buf;                                    // compressed day, in PSRAM
  uint32_t len;                                    // compressed length
  uint32_t rawLen;                                 // bytes of the file it holds
  uint32_t cursor;                                 // where the next pass starts
  bool     sending;                                // a pass is owed
  uint32_t continueAt;                             // millis() for the next pass
  uint32_t builtAt;                                // millis() it was made
  uint32_t lastUsed;                               // millis() of the last pass
  uint32_t readMs;                                 // time spent on the card
  uint32_t buildMs;                                // card plus compression
};
static MqttZ mqttZ = {};                           // owned by taskNet alone

static void mqttZFree() {
  if (mqttZ.buf) free(mqttZ.buf);                  // free() handles PSRAM too
  mqttZ = {};                                      // back to "no snapshot"
}

// Where tdefl writes its output: the end of our PSRAM buffer. Returning false
// makes the compressor stop with an error rather than run off the end.
struct MqttZOut { uint8_t *buf; uint32_t len; uint32_t cap; };
static mz_bool mqttZPut(const void *p, int n, void *user) {
  MqttZOut *o = (MqttZOut *)user;
  if (n < 0 || o->len + (uint32_t)n > o->cap) return MZ_FALSE;
  memcpy(o->buf + o->len, p, n);
  o->len += n;
  return MZ_TRUE;
}


// -----------------------------------------------------------------------------
//  Read one day off the card and compress it into a fresh snapshot.
//
//  Returns "" on success, or the reason it could not, in words for the phone.
//
//  TWO STAGES, AND THE ORDER MATTERS. The card is read first, whole, under
//  sdLock - about a third of a second for the largest day - and the lock is
//  released before any compressing starts. The logger waits up to 200 ms for
//  the card and, if it cannot have it, keeps its rows queued for the next
//  attempt (see logFlush in Log.h), so a short hold costs nothing; holding
//  the card for the whole compression would be asking it to wait longer than
//  it needs to.
//
//  Reads go through a small internal buffer rather than straight into PSRAM,
//  so the card driver is never handed memory it might not be able to reach.
//
//  YIELDING IS NOT OPTIONAL, for the reason that cost a reboot loop when the
//  uncompressed stream was first written: taskNet must let the idle task on
//  core 0 run, or the task watchdog restarts the panel. delay(1) between
//  blocks is enough.
// -----------------------------------------------------------------------------
static String mqttZBuild(const String &date) {
  mqttZFree();                                     // one snapshot at a time
  if (!psramFound()) return "the panel has no PSRAM for compression";
  if (!logReady)     return "no card fitted";

  String path = apiLogPath(date);
  uint32_t t0 = millis();

  // ---- 1. the file, into PSRAM ----------------------------------------------
  if (xSemaphoreTake(sdLock, pdMS_TO_TICKS(1000)) != pdTRUE) {
    return "the card is busy, try again";
  }
  File f = SD.open(path.c_str(), FILE_READ);
  if (!f) {
    xSemaphoreGive(sdLock);
    return "no readings for that date";
  }
  uint32_t rawLen = (uint32_t)f.size();            // the snapshot's edge
  uint8_t *raw = (uint8_t *)ps_malloc(rawLen ? rawLen : 1);
  uint8_t *block = (uint8_t *)malloc(4096);        // internal, for the driver
  if (!raw || !block) {
    f.close();
    xSemaphoreGive(sdLock);
    if (raw) free(raw);
    if (block) free(block);
    return "not enough memory to read that day";
  }
  uint32_t got = 0;
  while (got < rawLen) {                           // only what existed just now
    size_t want = min((uint32_t)4096, rawLen - got);
    size_t n = f.read(block, want);
    if (n == 0) break;                             // shorter than it said
    memcpy(raw + got, block, n);
    got += n;
    if ((got & 0x3FFF) == 0) delay(1);             // every 16 KB, let IDLE0 run
  }
  f.close();
  xSemaphoreGive(sdLock);                          // the card is free again
  free(block);
  rawLen = got;                                    // what we actually have
  uint32_t tRead = millis() - t0;

  // ---- 2. deflate it, PSRAM to PSRAM -----------------------------------------
  // Room for the worst case: incompressible input grows slightly, never by
  // anything like 1/64, and the zlib header and checksum are ten bytes.
  MqttZOut out = { nullptr, 0, rawLen + rawLen / 64 + 1024 };
  out.buf = (uint8_t *)ps_malloc(out.cap);
  tdefl_compressor *comp = (tdefl_compressor *)ps_malloc(sizeof(tdefl_compressor));
  if (!out.buf || !comp) {
    free(raw);
    if (out.buf) free(out.buf);
    if (comp) free(comp);
    return "not enough memory to compress that day";
  }

  // 128 probes is miniz's default, and what Python's zlib level 6 uses - the
  // setting that turned the largest day's 262 KB into 30 KB on the bench.
  tdefl_status st = tdefl_init(comp, mqttZPut, &out,
                               TDEFL_WRITE_ZLIB_HEADER | TDEFL_DEFAULT_MAX_PROBES);
  uint32_t done = 0;
  while (st == TDEFL_STATUS_OKAY && done < rawLen) {
    size_t n = min((uint32_t)16384, rawLen - done);
    st = tdefl_compress_buffer(comp, raw + done, n, TDEFL_NO_FLUSH);
    done += n;
    delay(1);                                      // let IDLE0 run
  }
  if (st == TDEFL_STATUS_OKAY) {
    st = tdefl_compress_buffer(comp, nullptr, 0, TDEFL_FINISH);
  }
  free(comp);                                      // 165 KB back straight away
  free(raw);                                       // and the raw copy

  if (st != TDEFL_STATUS_DONE) {
    free(out.buf);
    return "compression failed";
  }

  // ---- 3. keep it ----------------------------------------------------------
  // Hand back the worst-case headroom. The buffer was sized for input that
  // would not compress at all; the largest real day needed 29 KB of its
  // 267 KB. If the shrink fails the original is still valid, so keep it.
  uint8_t *fit = (uint8_t *)ps_realloc(out.buf, out.len ? out.len : 1);
  if (fit) out.buf = fit;

  strncpy(mqttZ.date, date.c_str(), sizeof(mqttZ.date) - 1);
  mqttZ.tid     = (esp_random() & 0x7FFFFFFF) | 1; // never 0, never reused by a reboot
  mqttZ.buf     = out.buf;
  mqttZ.len     = out.len;
  mqttZ.rawLen  = rawLen;
  mqttZ.cursor  = 0;
  mqttZ.builtAt = millis();
  mqttZ.lastUsed = millis();
  mqttZ.readMs  = tRead;                           // reported to the phone,
  mqttZ.buildMs = millis() - t0;                   // so it can be measured

  diagLog("[MQTT] diary %s: %u -> %u bytes (%.1fx) - read %u ms, total %u ms",
          date.c_str(), rawLen, out.len,
          out.len ? (float)rawLen / out.len : 0.0f, tRead, mqttZ.buildMs);
  return "";
}


// -----------------------------------------------------------------------------
//  A request for a compressed day. Called from mqttRunCommand; returns the
//  reply to publish.
//
//  Decides between four cases, in this order:
//    - a resume of the transfer already in hand     -> carry on from `from`
//    - the same day, snapshot still fresh or moving -> reuse it from the start
//    - a different day while one is still moving    -> refuse, and say why
//    - anything else                                -> build a new snapshot
// -----------------------------------------------------------------------------
static String mqttZRequest(const String &id, const String &date,
                           uint32_t tid, uint32_t from) {
  uint32_t now = millis();
  bool sameDay = mqttZ.buf && date == mqttZ.date;

  if (sameDay && tid && tid == mqttZ.tid) {
    mqttZ.cursor = min(from, mqttZ.len);           // a phone that lost a piece
  } else if (sameDay && (mqttZ.sending || now - mqttZ.builtAt < 60000UL)) {
    mqttZ.cursor = 0;                              // a second phone, same day
  } else if (mqttZ.buf && !sameDay && mqttZ.sending &&
             now - mqttZ.lastUsed < 60000UL) {
    // One day at a time. Two transfers interleaved would each slow the other
    // and, with one cursor, could each keep resetting the other's progress.
    return String("{\"id\":\"") + id +
           "\",\"ok\":false,\"error\":\"another day is being sent - try again "
           "in a minute\"}";
  } else {
    String why = mqttZBuild(date);
    if (why.length()) {
      return String("{\"id\":\"") + id + "\",\"ok\":false,\"error\":\"" + why + "\"}";
    }
  }

  mqttZ.sending = true;                            // stream it this pass
  mqttZ.continueAt = 0;                            // not waiting on a timer
  mqttZ.lastUsed = now;
  return String("{\"id\":\"") + id + "\",\"ok\":true,\"streaming\":true,\"z\":1" +
         ",\"tid\":" + mqttZ.tid + ",\"bytes\":" + mqttZ.len +
         ",\"raw\":" + mqttZ.rawLen + ",\"read_ms\":" + mqttZ.readMs +
         ",\"built_ms\":" + mqttZ.buildMs + "}";
}


// -----------------------------------------------------------------------------
//  Send the next slices of the snapshot. Called from mqttPublishOnce() after
//  the status and the command replies have gone.
//
//  Same limits as the uncompressed stream, for the same measured reasons: at
//  most MQTT_LOG_MAX_CHUNKS per connection, eighty milliseconds apart, and a
//  drain before disconnecting. What is new is what happens when the pass ends
//  with more to send: the panel does not wait for the phone to ask again, or
//  for its thirty-second heartbeat. It sets continueAt, and mqttDue() brings
//  it back in two seconds.
// -----------------------------------------------------------------------------
static void mqttStreamLogZ(PubSubClient &mqtt, const String &base) {
  String topic = base + "/log";
  uint32_t t0 = millis();
  bool alarmAtStart = activeAlarm.active;          // see mqttStreamLog
  String head = String("{\"date\":\"") + mqttZ.date + "\",\"tid\":" + mqttZ.tid;

  // Base64 of one slice, in PSRAM so a 4 KB scratch buffer never lands on
  // taskNet's stack.
  size_t b64cap = ((MQTT_Z_SLICE + 2) / 3) * 4 + 1;
  unsigned char *b64 = (unsigned char *)ps_malloc(b64cap);
  if (!b64) { mqttZ.continueAt = millis() + MQTT_Z_CONTINUE_MS; return; }

  int16_t seq = 0;
  int8_t ending = 0;                               // 0 = ran out of data
  while (mqttZ.cursor < mqttZ.len) {
    if (!mqtt.connected())                      { ending = -3; break; }
    if (activeAlarm.active && !alarmAtStart)    { ending = -2; break; }
    if (uxQueueMessagesWaiting(qOutbound) > 0)  { ending = -2; break; }
    if (millis() - t0 > MQTT_LOG_MAX_MS)        { ending = -3; break; }
    if (seq >= MQTT_LOG_MAX_CHUNKS)             { ending = -3; break; }

    uint32_t n = min((uint32_t)MQTT_Z_SLICE, mqttZ.len - mqttZ.cursor);
    size_t olen = 0;
    mbedtls_base64_encode(b64, b64cap, &olen, mqttZ.buf + mqttZ.cursor, n);
    b64[olen] = '\0';

    String out;
    out.reserve(olen + 140);
    out = head + ",\"seq\":" + seq + ",\"from\":" + mqttZ.cursor +
          ",\"next\":" + (mqttZ.cursor + n) + ",\"bytes\":" + mqttZ.len +
          ",\"z\":\"" + (const char *)b64 + "\"}";

    if (!mqtt.publish(topic.c_str(), (const uint8_t *)out.c_str(),
                      out.length(), false)) {
      ending = -3;                                 // try the rest next pass
      break;
    }
    mqtt.loop();
    delay(80);                                     // pace it, and let IDLE0 run
    mqttZ.cursor += n;
    mqttLogChunks++;
    mqttLogBytes += out.length();
    seq++;
  }
  free(b64);
  mqttZ.lastUsed = millis();

  // How the pass ended. `more` tells the phone the panel will carry on by
  // itself, so it waits rather than asking again.
  String end;
  if (mqttZ.cursor >= mqttZ.len) {
    end = head + ",\"seq\":-1,\"bytes\":" + mqttZ.len + ",\"raw\":" + mqttZ.rawLen + "}";
    mqttZ.sending = false;
    mqttZ.continueAt = 0;
    diagLog("[MQTT] diary %s sent", mqttZ.date);
  } else if (ending == -2) {
    end = head + ",\"seq\":-2,\"from\":" + mqttZ.cursor +
          ",\"more\":true,\"error\":\"paused - the panel has an alert to send\"}";
    mqttZ.continueAt = millis() + MQTT_Z_AFTER_ALERT_MS;
  } else {
    end = head + ",\"seq\":-3,\"from\":" + mqttZ.cursor +
          ",\"bytes\":" + mqttZ.len + ",\"more\":true}";
    mqttZ.continueAt = millis() + MQTT_Z_CONTINUE_MS;
  }

  if (mqtt.connected()) {
    mqtt.publish(topic.c_str(), (const uint8_t *)end.c_str(), end.length(), false);
    // The same drain as the uncompressed stream, for the same measured
    // reason: publish() returning true means "handed to the socket", and a
    // disconnect on its heels throws away whatever has not left yet.
    for (uint8_t i = 0; i < 75 && mqtt.connected(); i++) {
      mqtt.loop();
      delay(20);
    }
  }
}


// -----------------------------------------------------------------------------
//  Tidy up a snapshot nobody is using. Called from mqttDue(), on taskNet.
// -----------------------------------------------------------------------------
static void mqttZHousekeeping() {
  if (!mqttZ.buf) return;
  uint32_t idle = millis() - mqttZ.lastUsed;
  // Finished and unasked-for for two minutes: nobody is coming back for it.
  if (!mqttZ.sending && idle > MQTT_Z_KEEP_MS) mqttZFree();
  // Still owed but not a single pass in three minutes - the broker has been
  // resting, or the panel lost the internet. The phone will ask again, and a
  // fresh snapshot then is better than a stale one now.
  else if (mqttZ.sending && idle > 180000UL) mqttZFree();
}


// =============================================================================
//  THE ALARM TOPIC - <base>/alarm, what the app's notifications listen to.
//
//  WHY A TOPIC OF ITS OWN. A phone that notifies has to stay subscribed all
//  day, in the background, on mobile data. Subscribing to /status would hand
//  it 1.2 KB every thirty seconds - a hundred megabytes a month per phone, and
//  a radio woken twice a minute - to learn, almost always, that nothing is
//  wrong. This is a couple of hundred bytes, published only when something
//  changes: an alarm starts, an alarm ends, or a door alert goes out.
//
//  RETAINED, so a phone that reconnects - which a phone on the move does all
//  day - is handed the current state at once rather than waiting for the next
//  change, and a phone that was switched off during an alarm finds out about
//  it when it comes back.
//
//  WHAT IT CARRIES
//    boot      a random number per panel start-up, so counters that restart
//              from zero after a reboot are not mistaken for old ones
//    active    whether an emergency is live right now - fall, either help
//              button, unanswered check-in, dangerous heat, or the door at
//              level 3. Exactly what raiseAlert() latches.
//    acked     whether somebody acknowledged it - false after the panel gave
//              up on an alarm nobody answered
//    alarm_id  which one, so the phone rings once per alarm, not per reconnect
//    title     what it was - "Fall detected" - kept after it ends
//    at        when it was raised, seconds since 1970 (0 = clock not set)
//    door_id   how many door alerts have gone out since boot, at any level
//    door_at   when the last one went out
//
//  NOT A REPLACEMENT FOR ANYTHING. Telegram and SMS go out first - this is
//  only reached when the outbound queue is empty - and they are the alarm.
//  This is a second tap on the shoulder for somebody who has the app.
// =============================================================================
static uint32_t mqttBootId = 0;                    // this run of the panel
static String   mqttAlarmSent = "";                // what was last published

// A cheap fingerprint of the alarm state, compared every pass.
static String mqttAlarmSig() {
  return String(activeAlarm.active ? 1 : 0) + ":" +
         String(activeAlarm.acknowledged ? 1 : 0) + ":" + alarmSeq + ":" +
         activeAlarm.repeats + ":" + doorAlertSeq;   // a resend is news too
}

static String mqttAlarmDoc() {
  if (mqttBootId == 0) mqttBootId = (esp_random() & 0x7FFFFFFF) | 1;
  JsonDocument d;
  d["boot"]     = mqttBootId;
  d["active"]   = activeAlarm.active;
  // ACKNOWLEDGED IS NOT THE SAME AS OVER. An alarm stops being active two
  // ways: somebody acknowledged it, or nobody did and escalationDue() gave up
  // after alerts.max_repeats sends. A phone that cleared its notification on
  // "not active" would take the dot away at the worst possible moment - ten
  // minutes into an emergency nobody has answered. So the phone is told
  // which, and only an acknowledgement clears it.
  d["acked"]    = activeAlarm.acknowledged;
  d["alarm_id"] = alarmSeq;
  // WHICH SEND THIS IS: 0 the alarm itself, 1..resend_of the resends. The
  // phone rings again for each resend and says it is one - the same "RESEND
  // 2 of 4" Telegram and SMS carry - so a family member knows it is the same
  // alarm, still unanswered, and not a second one.
  d["resend"]    = activeAlarm.repeats;
  d["resend_of"] = cfgInt("alerts.max_repeats", 4);
  // The last alarm's details, kept after it ends - a phone told that an alarm
  // went unanswered has to be able to say WHICH alarm it was.
  if (alarmSeq) {
    d["title"] = activeAlarm.title;                // "Fall detected"
    d["level"] = (int)activeAlarm.level;
    d["at"]    = alarmAt;                          // seconds since 1970, or 0
  }
  d["door_id"]  = doorAlertSeq;
  if (doorAlertSeq) d["door_at"] = doorAlertAt;
  d["person"]   = cfgStr("system.person_name", "the resident");
  d["site"]     = cfgStr("system.site_name", "Home");
  String out;
  serializeJson(d, out);
  return out;
}


// -----------------------------------------------------------------------------
//  Act on one command, and say what happened.
//
//  THE PASSWORD IN THE PAYLOAD IS THE POINT.
//
//  Both broker credentials can publish to this topic tree, because HiveMQ's
//  free tier allows one permission per credential and two-way needs both
//  verbs. So the broker cannot be the thing that decides who may command the
//  panel - anybody holding the app's credential, which ships inside a
//  distributed APK, can put a message on this topic.
//
//  What they cannot do is know api.key. Every command carries it and the panel
//  checks it before acting, so reaching the topic is not the same as being
//  allowed to change anything. It is the same password the app already asks
//  for once when it is first set up near the panel.
//
//  This does NOT protect the status topic, and the manual says so: a forged
//  reading is still possible for anyone with the app credential. Commands are
//  what this closes.
// -----------------------------------------------------------------------------
static String mqttRunCommand(const String &raw) {
  JsonDocument cmd;
  if (deserializeJson(cmd, raw)) {
    return String("{\"ok\":false,\"error\":\"not JSON\"}");
  }

  String id = cmd["id"] | "";                      // echoed back, so the app
  String reply;                                    // can match reply to request

  String want = cfgStr("api.key", "");
  if (want.length() && String(cmd["key"] | "") != want) {
    mqttCmdsRefused++;
    diagLog("[MQTT] command refused - wrong password");
    return String("{\"id\":\"") + id + "\",\"ok\":false,\"error\":\"wrong password\"}";
  }

  String act = cmd["do"] | "";                     // what to do

  // WHO IS ASKING - the same rule as the local interface, applied the same
  // way. A phone that has done Admin Login sends its username and password in
  // every command; one that has not sends neither and is a user. Nothing is
  // remembered between commands.
  AdminRole role = adminCheck(cmd["user"] | "", cmd["pass"] | "");
  auto notAdmin = [&](const char *what) {
    mqttCmdsRefused++;
    return String("{\"id\":\"") + id + "\",\"ok\":false,\"error\":\"" + what + "\"}";
  };

  // Settings, renaming or forgetting a module, choosing a day of the diary:
  // an administrator's. Acknowledging an alert and looking are everybody's.
  bool adminOnly = act == "config" || act == "node" || act == "model" ||
                   (act == "get" && String(cmd["what"] | "") == "log_dates");
  if (adminOnly && role < ROLE_ADMIN) {
    return notAdmin("only an administrator can do that");
  }
  // A user may read today's readings - the two charts on Data - and no other
  // day. Checked here so the compressed and plain paths get the same rule.
  if (act == "log" && role < ROLE_ADMIN &&
      apiLogPath(cmd["date"] | "") != logPathNow()) {
    return notAdmin("only an administrator can read another day");
  }

  if (act == "admin") {
    // The app's four admin doors, over the relay. Telegram's /addadmin and
    // /removeadmin reach the same functions from the other side.
    String what = cmd["action"] | "";
    String who  = cmd["target"] | "";
    if (what == "login") {
      if (role == ROLE_USER) return notAdmin("wrong username or password");
      mqttCmdsDone++;
      return String("{\"id\":\"") + id + "\",\"ok\":true,\"role\":\"" +
             adminRoleName(role) + "\"}";
    }
    if (role < ROLE_ADMIN) return notAdmin("only an administrator can do that");
    if (what == "list") {
      mqttCmdsDone++;
      return String("{\"id\":\"") + id + "\",\"ok\":true,\"role\":\"" +
             adminRoleName(role) + "\",\"admins\":" + adminListJson() + "}";
    }
    String why;
    if (what == "add") {
      why = adminAdd(who, cmd["target_pass"] | "");   // this IS taskNet
    } else if (what == "remove") {
      if (role != ROLE_OWNER) return notAdmin("only the owner can remove an administrator");
      why = adminRemove(who);
    } else {
      return notAdmin("unknown admin action");
    }
    if (why.length()) return notAdmin(why.c_str());
    mqttCmdsDone++;
    return String("{\"id\":\"") + id + "\",\"ok\":true}";
  }

  if (act == "model") {
    // The app's Retrain now and Reset learning, from away. Learn.h (included
    // after this file) does the work on taskNet's next pass, as it does for
    // POST /api/model near the panel.
    extern volatile bool learnRetrainReq, learnResetReq;
    String what = cmd["action"] | "";
    if (what == "retrain")    learnRetrainReq = true;
    else if (what == "reset") learnResetReq = true;
    else return notAdmin("action must be retrain or reset");
    diagLog("[MQTT] model %s requested remotely", what.c_str());
    mqttCmdsDone++; mqttDirty = true;
    reply = String("{\"id\":\"") + id + "\",\"ok\":true}";

  } else if (act == "config") {
    String path = cmd["path"] | "";
    String value = cmd["value"] | "";
    bool ok = path.length() && cfgSet(path, value);
    diagLog("[MQTT] config %s = %s %s", path.c_str(), value.c_str(),
            ok ? "" : "(refused)");
    reply = String("{\"id\":\"") + id + "\",\"ok\":" + (ok ? "true" : "false") +
            (ok ? "" : ",\"error\":\"no such setting, or value rejected\"") + "}";
    if (ok) { mqttCmdsDone++; mqttDirty = true; }  // tell watchers at once

  } else if (act == "ack") {
    // Acknowledged remotely. Same effect as /ack in Telegram - the whole
    // stand-down in standDown(), which tells the family and calms the room.
    //
    // HANDED OVER, NOT DONE HERE, though this already is taskNet. This runs
    // inside the relay session, with its TLS connection still open, and the
    // stand-down sends to Telegram. So it raises the same flag the app raises
    // near the panel, and apiServiceRequests() does it at the start of the
    // next pass - about a second from now, after this session has closed.
    bool had = activeAlarm.active;
    if (had) {
      apiAckRequest = true;
      diagLog("[MQTT] alert acknowledged remotely");
      mqttDirty = true;
    }
    mqttCmdsDone++;
    reply = String("{\"id\":\"") + id + "\",\"ok\":true,\"was_active\":" +
            (had ? "true" : "false") + "}";

  } else if (act == "get") {
    // THE SAME DOCUMENT THE LOCAL API SERVES, BYTE FOR BYTE.
    //
    // apiConfigJson and apiHealthJson are already rendered and already
    // redacted - wifi.pass and api.mqtt_pass are blanked in apiPublishConfig()
    // before either of them is ever seen. Handing those same strings out here
    // rather than building a second copy means there is ONE place where the
    // panel decides what an app may see. A redaction added for the local path
    // protects the remote one without anybody remembering to do it twice,
    // which is exactly the kind of thing nobody remembers to do twice.
    //
    // The lock is not optional: apiHealthJson is written by taskIO, and this
    // runs on taskNet.
    String what = cmd["what"] | "";
    String body;
    if (what == "log_dates") {
      // NOT from the apiLock pair, because there is no cached copy of this -
      // the local endpoint walks the directory on every request. It is a
      // handful of filenames and sizes, so it is built here the same way,
      // under the card's own lock.
      body = mqttLogDates();
    } else if (apiLock && xSemaphoreTake(apiLock, pdMS_TO_TICKS(500)) == pdTRUE) {
      if (what == "config")      body = apiConfigJson;
      else if (what == "health") body = apiHealthJson;
      xSemaphoreGive(apiLock);                     // release promptly
    }

    if (body.length() <= 2) {                      // "{}" means not published yet
      mqttCmdsRefused++;
      reply = String("{\"id\":\"") + id +
              "\",\"ok\":false,\"error\":\"no such document, or the panel has "
              "not built it yet\"}";
    } else {
      mqttCmdsDone++;
      reply = String("{\"id\":\"") + id + "\",\"ok\":true,\"doc\":" + body + "}";
    }

  } else if (act == "log") {
    // Only records what to send. The sending itself happens back in
    // mqttPublishOnce(), because that is where the connected client lives and
    // this function has no access to it - and because a reply saying "yes, I
    // will" must go out before the thing it is promising, or the app has no
    // way to tell a refusal from a silence.
    String date = cmd["date"] | "";
    if (apiLogPath(date).length() == 0) {         // validated, never raw
      mqttCmdsRefused++;
      reply = String("{\"id\":\"") + id +
              "\",\"ok\":false,\"error\":\"date must be YYYY-MM-DD\"}";
    } else if (cmd["z"] | 0) {
      // App v2.7.0 and later: the compressed snapshot. The uncompressed path
      // below is kept only for phones still on v2.6.0, which would otherwise
      // be sent a format they cannot read and would show an empty day without
      // saying why. Delete it once every phone has updated.
      reply = mqttZRequest(id, date, cmd["tid"] | 0u, cmd["from"] | 0u);
      if (reply.indexOf("\"ok\":true") >= 0) mqttCmdsDone++;
      else                                    mqttCmdsRefused++;
    } else {
      mqttLogDate = date;
      mqttLogFrom = cmd["from"] | 0;              // 0, or where we left off
      mqttCmdsDone++;
      reply = String("{\"id\":\"") + id + "\",\"ok\":true,\"streaming\":true}";
    }

  } else if (act == "node") {
    uint8_t nid = cmd["node"] | 0;
    String name = cmd["name"] | "";
    bool forget = (String(cmd["action"] | "") == "forget");
    bool ok = nid && (forget ? nodeForget(nid) : nodeSetLocation(nid, name));
    if (ok) { mqttCmdsDone++; mqttDirty = true; }
    reply = String("{\"id\":\"") + id + "\",\"ok\":" + (ok ? "true" : "false") +
            (ok ? "" : ",\"error\":\"no module with that number\"") + "}";

  } else {
    mqttCmdsRefused++;
    reply = String("{\"id\":\"") + id + "\",\"ok\":false,\"error\":\"unknown command\"}";
  }
  return reply;
}


// -----------------------------------------------------------------------------
//  One complete cycle: connect, publish, disconnect. Called from taskNet only.
//
//  Returns true if the broker accepted the message. Everything is created and
//  destroyed inside this function on purpose - when it returns, the 45 KB is
//  back.
// -----------------------------------------------------------------------------
static bool mqttPublishOnce(const String &payload) {
  uint32_t t0 = millis();                          // time the whole cycle
  uint32_t heapBefore = ESP.getFreeHeap();         // to report the real cost
  bool ok = false;

  {
    WiFiClientSecure tls;                          // freed when this block ends
    // A prototype's compromise, and it is written down rather than hidden: the
    // broker's certificate is not checked, so something impersonating the
    // broker would be believed.
    //
    // WHAT THAT COSTS, NOW THAT THE PANEL ALSO LISTENS. A fake broker could
    // collect everything the panel publishes, and it could feed the panel
    // commands. What it could not do is get one obeyed: every command carries
    // api.key and mqttRunCommand() checks it before acting. So the exposure is
    // disclosure, not control - and the password is the thing standing between
    // the two, which is a reason to change it from the shipped default.
    //
    // Pinning the root certificate is the production answer and costs nothing
    // but a constant.
    tls.setInsecure();
    tls.setTimeout(2);                             // seconds; see setSocketTimeout

    PubSubClient mqtt(tls);
    mqtt.setBufferSize(MQTT_BUFFER);               // or it silently refuses
    // TWO SECONDS, NOT EIGHT, AND IT IS THE WATCHDOG THAT SETS THE NUMBER.
    //
    // Every one of these calls blocks taskNet, which runs at priority 3 on
    // core 0. While it blocks, the idle task on that core does not run - and
    // the idle task is what feeds the task watchdog. Eight seconds of a broker
    // that accepts a connection and then says nothing was enough to trip it,
    // and the panel rebooted every thirty seconds for as long as the broker
    // stayed sick. A handshake to a healthy broker is measured at 830 ms, so
    // two seconds is better than twice the margin it needs and leaves the
    // whole cycle comfortably inside the watchdog's window.
    //
    // This is the same hazard the comment beside broadcastTelegram() warns
    // about: a blocking call to a host that is not answering outlasts the
    // watchdog. That one is avoided by not making the call when the link is
    // down. A broker can be unreachable while the link is perfectly fine, so
    // here it is bounded instead, and backed off - see mqttDue().
    mqtt.setSocketTimeout(2);                      // seconds
    mqtt.setCallback(mqttOnMessage);               // commands arrive here

    // THE HOST MUST OUTLIVE setServer(). PubSubClient stores the POINTER and
    // never copies it - see setServer() in PubSubClient.cpp - so handing it
    // cfgStr(...).c_str() directly leaves it holding a pointer into a String
    // that was destroyed at the end of that statement. It then spent eighteen
    // seconds per attempt trying to resolve whatever was left in that memory,
    // and reported nothing more useful than "failed".
    String host = cfgStr("api.mqtt_host", "");     // lives as long as mqtt does
    String base = mqttBase();                      // <base>/status, /cmd, /reply
    String user = cfgStr("api.mqtt_user", "");
    String pass = cfgStr("api.mqtt_pass", "");

    // RESOLVE FIRST, BUT STILL CONNECT BY NAME.
    //
    // The lookup is done here, where a failure costs nothing but a return,
    // because a name lookup is the one part of this with no timeout worth
    // relying on - exactly what the note beside broadcastTelegram() warns
    // blocks for longer than the watchdog allows. Doing it now means the
    // connect below finds the answer already in lwIP's cache, so the only
    // thing left that can block is the socket, which is bounded above.
    //
    // THE HOSTNAME IS STILL WHAT IS HANDED TO setServer, and that is not a
    // detail. Connecting to the resolved address instead leaves the TLS
    // handshake with no Server Name Indication, and HiveMQ Cloud is
    // multi-tenant - many brokers behind one address, told apart only by the
    // name in the handshake. Without it the connection is refused in about a
    // second, which reads exactly like a broker being down and is not.
    //
    // The cached address is dropped whenever a cycle fails, so a broker that
    // moves is picked up next time rather than being wrong forever.
    if (mqttHostIp == INADDR_NONE) {
      if (!WiFi.hostByName(host.c_str(), mqttHostIp)) {
        diagLog("[MQTT] cannot resolve %s", host.c_str());
        mqttHostIp = INADDR_NONE;                  // try again next time
        mqttLastState = -2;                        // the network connect failed
        tls.stop();
        mqttLastMs = millis() - t0;
        mqttLastOk = false;
        mqttFailed++;
        mqttNoteFailure();                         // count it towards a rest
        return false;
      }
    }
    mqtt.setServer(host.c_str(), (uint16_t)cfgInt("api.mqtt_port", 8883));

    String id = "lifesense-" + WiFi.macAddress();  // unique per panel
    id.replace(":", "");

    // cleanSession FALSE, and it is what makes two-way work without holding
    // the connection open.
    //
    // With a persistent session the broker REMEMBERS this client between
    // connections: it keeps the subscription, and it queues QoS 1 messages
    // that arrive while the panel is away, handing them over the moment it
    // comes back. So a command sent from abroad waits at the broker for up to
    // one heartbeat instead of needing the panel to be listening when it was
    // sent - which would mean a connection held open, which would mean 45 KB
    // of heap this panel does not have.
    bool connected = user.length()
        ? mqtt.connect(id.c_str(), user.c_str(), pass.c_str(),
                       nullptr, 0, false, nullptr, false)
        : mqtt.connect(id.c_str(), nullptr, nullptr,
                       nullptr, 0, false, nullptr, false);

    if (connected) {
      // NOW THAT THE BROKER HAS ANSWERED, BE PATIENT WITH IT.
      //
      // The two-second timeout above exists for one purpose: to stop a broker
      // that never answers from blocking taskNet past the watchdog. A broker
      // that has completed a TLS handshake and accepted our credentials is
      // demonstrably alive, so that danger is gone - and the same two seconds
      // now does harm instead, because it applies to every write. Streaming a
      // day of the diary pushes two hundred kilobytes through this socket,
      // and a write that gives up after two seconds under that load reports
      // success for data the broker never receives. Fifty chunks were sent
      // and five arrived.
      //
      // Short to find out whether anybody is there; generous once somebody is.
      tls.setTimeout(15);
      mqtt.setSocketTimeout(15);

      mqttLastHeapCost = heapBefore - ESP.getFreeHeap();   // what TLS really cost
      // SUBSCRIBE FIRST. The broker delivers anything it queued while the
      // panel was away as soon as the session resumes, and those deliveries
      // arrive during the loop below. Asking for them before publishing gives
      // them the whole of that window to turn up rather than part of it.
      //
      // mqttCmdCount IS NOT RESET HERE, AND IT USED TO BE. A command that
      // arrives after the command loop - during a diary stream, or in the
      // drain before disconnecting - is buffered by the callback like any
      // other. Clearing the buffer at the start of the next connection threw
      // it away, and the broker never sends it again: it counts a QoS 1
      // message as delivered the moment the panel acknowledged receiving it.
      // So the phone waited its full 75 seconds for an answer to a command
      // the panel had received and silently dropped. Measured, not guessed: a
      // diary requested the instant the previous one finished took 97 s
      // instead of 14. Whatever is in the buffer was received and is owed an
      // answer, so it is carried over and answered this time round.
      mqtt.subscribe((base + "/cmd").c_str(), 1);  // QoS 1, so it is queued

      // RETAINED, which is the whole trick on the way out. The broker keeps
      // the last message and hands it to a phone the moment it subscribes - so
      // the app shows something immediately instead of waiting up to a
      // heartbeat for the next publish.
      ok = mqtt.publish((base + "/status").c_str(),
                        (const uint8_t *)payload.c_str(), payload.length(),
                        true);

      // The alarm topic, only when it has changed - and the FIRST pass after
      // every boot, because mqttAlarmSent starts empty. That first publish
      // matters: a panel restarted during an alarm would otherwise leave the
      // broker holding "active" for ever, and every phone would keep ringing.
      String alarmSig = mqttAlarmSig();
      bool alarmOut = false;
      if (ok && alarmSig != mqttAlarmSent) {
        String doc = mqttAlarmDoc();
        alarmOut = mqtt.publish((base + "/alarm").c_str(),
                                (const uint8_t *)doc.c_str(), doc.length(), true);
      }

      // publish() RETURNING TRUE ONLY MEANS "WRITTEN TO THE SOCKET".
      //
      // PubSubClient publishes at QoS 0, so there is no acknowledgement to
      // wait for and nothing in the protocol will ever tell us the broker
      // threw it away. And a broker that refuses a topic does not answer -
      // it DISCONNECTS. So the way to find out is to stay a moment longer
      // and see whether we are still there.
      //
      // Without this the panel reported fifteen successful publishes in a row
      // while HiveMQ was dropping every one of them, because the credential
      // it had been given was subscribe-only. Fifteen silent failures on a
      // screen saying "ok". This system's first rule is that it must never
      // fail quietly, and that included this.
      if (ok) {
        // Long enough for two things: for a broker that is going to refuse
        // the publish to hang up, and for anything it queued for us to be
        // delivered. Both show up in this window.
        uint32_t until = millis() + 1200;
        while (millis() < until && mqtt.connected()) {
          mqtt.loop();                             // callbacks fire in here
          delay(20);                               // yields to the scheduler
        }
        if (!mqtt.connected()) {
          ok = false;                              // the broker refused us
          mqttRefused++;                           // counted separately
        }
      }
      // Recorded only now, after the same wait that proves the status went:
      // a broker that refuses a publish hangs up rather than saying so.
      if (ok && alarmOut) mqttAlarmSent = alarmSig;

      // Act on whatever arrived, and answer each one. Done here rather than in
      // the callback, and while the connection is still up so the replies go
      // out in the same session rather than waiting for the next heartbeat.
      for (uint8_t i = 0; i < mqttCmdCount && mqtt.connected(); i++) {
        String reply = mqttRunCommand(mqttCmds[i]);
        String topic = base + "/reply";

        // A REPLY TOO BIG TO SEND MUST SAY SO, NOT VANISH.
        //
        // The buffer holds the payload plus the topic plus a five-byte fixed
        // header, and publish() returns false without explanation when the
        // whole lot will not fit. The documents asked for by "get" are the
        // only replies anywhere near that size, and they grow whenever a
        // component or a setting is added - so this is a limit that will
        // eventually be met by somebody who is not looking for it. Answering
        // with the reason beats answering with silence, which the app can only
        // report as "the panel did not answer".
        if (reply.length() + topic.length() + 8 > MQTT_BUFFER) {
          // Named rid, not id: id is this connection's client name a few lines
          // above, and shadowing it here would read as the same thing twice.
          String rid = "";                         // echo the command's id back
          int at = reply.indexOf("\"id\":\"");
          if (at >= 0) {
            int end = reply.indexOf('"', at + 6);
            if (end > at) rid = reply.substring(at + 6, end);
          }
          reply = String("{\"id\":\"") + rid +
                  "\",\"ok\":false,\"error\":\"that document is too large to "
                  "send from away\"}";
          diagLog("[MQTT] reply too large for the buffer");
        }

        mqtt.publish(topic.c_str(),
                     (const uint8_t *)reply.c_str(), reply.length(), false);
        mqtt.loop();                               // let it go out

      }
      mqttCmdCount = 0;                            // handled

      // A day of the diary, if one was asked for. LAST, deliberately: the
      // status and every command reply are already out by this point, so a
      // transfer that gets cut short by its time limit has delayed nothing
      // that somebody was waiting on.
      if (mqttLogDate.length() && mqtt.connected()) {
        mqttStreamLog(mqtt, base);
        mqttLogDate = "";                          // one request, one pass
      }
      if (mqttZ.sending && mqtt.connected()) {
        mqttStreamLogZ(mqtt, base);                // compressed, carries on itself
      }

      if (mqtt.connected()) mqtt.disconnect();     // only if still there
    }
    mqttLastState = mqtt.state();                  // why, when it did not work
    tls.stop();                                    // close before the free
  }

  mqttLastMs = millis() - t0;
  mqttLastOk = ok;
  if (ok) {
    mqttPublished++;
    mqttFailStreak = 0;                            // the run of bad luck ended
    mqttRestUntil = 0;
  } else {
    mqttFailed++;
    mqttNoteFailure();                             // may buy a rest
  }
  return ok;
}


// -----------------------------------------------------------------------------
//  Called once per taskNet pass. Decides whether it is time, and does it.
//
//  [payload] is built by the caller only when this returns true for "due",
//  because serialising the status document is not free and most passes are not
//  due.
// -----------------------------------------------------------------------------
static bool mqttDue() {
  mqttZHousekeeping();                             // free a snapshot nobody wants
  if (!mqttEnabled()) return false;                // switched off
  if (WiFi.status() != WL_CONNECTED) return false; // nothing to publish over

  // Resting after a run of failures. Signed arithmetic so that millis()
  // wrapping after forty-nine days cannot leave this true forever.
  if (mqttRestUntil && (int32_t)(millis() - mqttRestUntil) < 0) return false;

  // A day of the diary is half sent. Go back in two seconds, not thirty -
  // this is the whole of the second half of the speed-up. It sits BELOW the
  // rest check on purpose: a broker that has refused three times in a row is
  // not given a fourth chance just because somebody wants a spreadsheet.
  if (mqttZ.sending && mqttZ.continueAt &&
      (int32_t)(millis() - mqttZ.continueAt) >= 0) return true;

  // An alarm started or ended, or a door alert went out, and the app has not
  // been told. No ten-second floor for this one, unlike the ordinary "something
  // changed" below: it is the reason a phone is listening at all. Two seconds
  // only, so a publish that keeps failing cannot become a handshake per pass.
  if (mqttAlarmSig() != mqttAlarmSent && millis() - mqttLastPublish > 2000UL) {
    return true;
  }

  // A command arrived after the last command loop and is still unanswered.
  // It was acknowledged to the broker, so nobody else will deliver it - the
  // panel owes the phone an answer, and the phone is waiting for one now,
  // not at the next heartbeat. Two seconds lets taskNet run a full loop first.
  if (mqttCmdCount > 0 && millis() - mqttLastPublish > 2000UL) return true;

  if (mqttLastPublish == 0) return true;           // nothing published yet

  uint32_t since = millis() - mqttLastPublish;     // since the last attempt

  // SOMETHING CHANGED THAT A WATCHER WOULD CARE ABOUT: go now, not in thirty
  // seconds. This is what makes an alert reach a phone abroad in a second or
  // two rather than at the next heartbeat - without it, the heartbeat would
  // be the latency of everything, including a fall.
  //
  // Floored at ten seconds all the same. A twitchy signal - presence flicking
  // as somebody sits at the edge of the radar's view - would otherwise mean a
  // TLS handshake every second, which is the one thing this design cannot
  // afford.
  if (mqttDirty && since > 10000UL) return true;

  uint32_t every = (uint32_t)cfgInt("api.mqtt_seconds", 30) * 1000UL;
  if (every < 15000UL) every = 15000UL;            // see the note in Storage.h
  return since > every;
}
