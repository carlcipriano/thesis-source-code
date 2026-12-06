// =============================================================================
//  Api.h - the panel's own JSON API, served on the household's network.
//
//  WHY THIS EXISTS, AND WHY IT IS NOT A CLOUD SERVICE
//
//  The phone app talks to THIS DEVICE, directly, over the house's own Wi-Fi.
//  Nothing is sent to a server of ours, because there is no server of ours.
//  Manual section 18 rejected a cloud dashboard on exactly those grounds -
//  accounts, servers, a subscription-shaped dependency - and none of that is
//  introduced here. It also keeps working with the internet unplugged, which
//  the Telegram path does not, so the app strengthens Objective 4 rather than
//  weakening Objective 1.
//
//  WHY THERE IS A TASK HERE, AND WHY IT SERVES A SNAPSHOT
//
//  The first version of this file called handleClient() from taskNet's own
//  loop. It worked, and it was unusable: measured on the bench, replies took
//  between 1.0 and 18.5 seconds. The reason is not the JSON - it is that a
//  taskNet pass is dominated by bot.getUpdates(), a blocking TLS round trip to
//  Telegram with a five-second timeout. An HTTP request that arrives just after
//  a poll begins waits for that poll, and a request needing more than one
//  handleClient() call waits for several. A phone refreshing its home screen
//  must not queue behind a conversation with a server in another country.
//
//  So the serving moved to its own task, and that immediately raises the
//  question this project has answered wrongly three times: who owns what.
//
//  THE ONE-OWNER RULE, APPLIED
//
//  taskApi owns the HTTP socket and nothing else. It never reads the node
//  table, the alarm record or the sensor values, because other tasks write
//  those. Instead the answer is BUILT elsewhere into apiStatusDoc and taskApi
//  only serves it, under a mutex.
//
//  Which task builds it is the subject of a long note above apiPublishStatus()
//  and is worth reading before changing anything here: it is taskIO, at 1 Hz,
//  because taskIO already reads every one of those variables to draw the OLED
//  and because taskNet is too slow by one to two orders of magnitude. However
//  old the snapshot is, the payload says so in stale_ms rather than hiding it.
//
//  Writes go the other way by the same rule. cfgSet() persists to FFat, which
//  is FatFs, which is the library whose missing reentrancy guard restarted the
//  panel in the middle of /status. A config write from this task would be that
//  bug again with a different caller. POST therefore raises a request, taskNet
//  performs it, and the handler waits for the answer - the same handshake
//  SelfTest.h uses for its SD probe.
//
//  SECURITY, STATED HONESTLY
//
//  THE PANEL ANSWERS ITS OWN NETWORK AND NOTHING ELSE.
//
//  Two conditions, both required. The request must come from inside the house -
//  the panel's own access point, or the network the panel is joined to - AND it
//  must carry the right api.key. Anything arriving from beyond the local
//  network is refused whatever it presents, because there is nothing it could
//  present that would help.
//
//  That is a decision rather than a default. The app works only when the phone
//  is near the panel; a family member abroad is reached by Telegram, which is
//  encrypted end to end and needs no port forwarded on anybody's router. An
//  earlier version of this file could be opened to the internet with a key, and
//  that capability is deliberately gone: the strongest thing that can be said
//  about a system is what it cannot do, and this one cannot be reached from
//  outside the house at all.
//
//  IT IS A SCOPE BOUNDARY, NOT A PERMANENT ONE, and the distinction belongs in
//  the code as much as in the paper. Remote viewing needs a relay server that
//  both the panel and the phone dial out to, because neither school Wi-Fi nor a
//  phone hotspot can accept an inbound connection. Running one has a cost, a
//  maintenance obligation and a privacy question attached, which is a product's
//  business and not a prototype's - so the door was shut deliberately rather
//  than left ajar. Manual 13.4.6 sets out what a future product would add, and
//  none of it is in this file: the JSON these endpoints serve is what a relay
//  would carry, unchanged.
//
//  WHY THE KEY IS STILL NEEDED, given the above.
//
//  Because "inside the house" is not always a small, trusted place. The panel
//  joins the household Wi-Fi, and during a demonstration it joins the school's
//  - a network with hundreds of devices on it. Treating everyone local as
//  trusted would publish the resident's movements to all of them. api.key is
//  what closes that, and it ships set rather than empty so a panel is never
//  briefly open while somebody gets round to configuring it.
//
//  A failed key costs 250 ms before the refusal, which turns an online guess
//  from thousands of attempts a second into four.
//
//  WHAT THE KEY IS NOT. It is a shared secret, not encryption. On the local
//  network the readings travel in clear, so another device on that same Wi-Fi
//  could in principle observe them. TLS is not an option on a device with this
//  much heap - an mbedTLS context is 30-45 KB and the panel already holds one
//  for Telegram - so the honest statement for Chapter III is: the API is
//  authenticated, local-only, and not encrypted.
// =============================================================================

#pragma once                                       // include once per build
#include <Arduino.h>                               // core types
#include <WebServer.h>                             // the same server Provision.h uses
#include <ArduinoJson.h>                           // config is already JSON

#define API_PORT        80                         // plain HTTP on the LAN
#define API_TASK_STACK  8192                       // BYTES of stack - see api_stack_free
// How long a POST waits for taskNet to perform it. Generous on purpose: a
// taskNet pass is short when all is well and long when the internet is sick,
// and a write that succeeded must never be reported as having failed just
// because the house's broadband is down. The request is serviced at the FRONT
// of the pass, so this is headroom rather than an expected wait.
#define API_WAIT_MS     8000

static WebServer apiServer(API_PORT);              // owned by taskApi alone
static TaskHandle_t hTaskApi = NULL;               // so the stack can be measured
static bool apiRunning = false;                    // false until apiBegin() succeeds
static uint32_t apiRequests = 0;                   // is the app actually talking?

// How many phones the access point actually accepted. Set by apBegin in the
// sketch, reported in the status payload, and not assumed: the driver may
// refuse the configured size and be given a smaller one.
static uint8_t apMaxClients = 0;

// ---- the published snapshot -------------------------------------------------
// apiStatusDoc is written by taskIO in apiPublishStatus(); apiConfigJson by
// taskNet in apiPublishConfig(). Both are read by taskApi in the handlers, and
// the mutex is the entire reason that is safe. Nothing else may touch either.
static SemaphoreHandle_t apiLock = NULL;           // guards the two below
static JsonDocument apiStatusDoc;                  // the whole status answer
static String apiConfigJson = "{}";                // config.json, serialised
static String apiHealthJson = "{}";                // the component register
static uint32_t apiPublishedAt = 0;                // millis() of the last publish

// ---- the config-write handshake ---------------------------------------------
// taskApi fills the two strings, then raises apiCfgRequest. taskNet performs
// the write and raises apiCfgDone. Only one request can be in flight because
// there is only one taskApi, so no queue is needed.
static volatile bool apiCfgRequest = false;        // a write is waiting
static volatile bool apiCfgDone    = false;        // taskNet has finished it
static volatile bool apiCfgOk      = false;        // and whether it worked
static String apiCfgPath;                          // group.key
static String apiCfgValue;                         // the new value, as text

// Acknowledging an alert is the same pattern, and for the same reason: taskNet
// is the only writer of activeAlarm. The relay's "ack" command raises the same
// flag, so both of the app's ways in are served by the one branch below.
static volatile bool apiAckRequest = false;        // set here, consumed by taskNet

// Defined in LifeSense_Main.ino, which is where /ack lives too.
static void standDown(const String &who);
// Also there: the inactivity preset and Telegram's /test, shared with the app.
static void applyInactivityPreset(bool demo);
static void actionTest(const String &chatId);

// ---- the node rename / forget handshake -------------------------------------
// Both write the name file on FFat, so both belong to taskNet for exactly the
// reason a config write does.
static volatile bool apiNodeRequest = false;       // a node change is waiting
static volatile bool apiNodeDone    = false;       // taskNet has finished it
static volatile bool apiNodeOk      = false;       // and whether it worked
static volatile bool apiNodeForget  = false;       // forget it, rather than rename
static volatile uint8_t apiNodeId   = 0;           // which node
static String apiNodeName;                         // the new name, when renaming

// The status document is assembled in the .ino, where the watch state and the
// alarm latch actually live. Declared here so apiPublish() can call it; defined
// further down the sketch, which is legal because the Arduino build compiles
// every header and the .ino as one translation unit.
static void apiFillStatus(JsonDocument &doc);
static void apiFillHealth(JsonDocument &doc);


static uint32_t apiRefused = 0;                    // failed authorisations, for /status

// ---- who is actually using the app ------------------------------------------
// The access point's station count answers "how many phones joined the panel's
// own Wi-Fi", which is zero for a phone that reached us over the household
// network - so the settings screen said "0 of 8 phones" to somebody who was
// plainly connected. This counts distinct addresses that have ASKED FOR
// SOMETHING recently, which is the question the household meant.
#define API_SEEN_MAX   8                           // addresses remembered
#define API_SEEN_MS    90000UL                     // forgotten after this

struct ApiSeen { uint32_t ip; uint32_t at; };      // address, and when last heard
static ApiSeen apiSeen[API_SEEN_MAX] = {};         // small, fixed, no allocation

// Called on every served request, from taskApi and nowhere else.
static void apiNoteClient() {
  uint32_t ip = (uint32_t)apiServer.client().remoteIP();
  if (ip == 0) return;                             // nothing to record
  uint32_t now = millis();

  int spare = -1;                                  // an empty or expired slot
  for (int i = 0; i < API_SEEN_MAX; i++) {
    if (apiSeen[i].ip == ip) {                     // already known
      apiSeen[i].at = now;                         // just refresh it
      return;
    }
    if (spare < 0 && (apiSeen[i].ip == 0 || now - apiSeen[i].at > API_SEEN_MS)) {
      spare = i;                                   // reuse this one
    }
  }
  if (spare >= 0) { apiSeen[spare].ip = ip; apiSeen[spare].at = now; }
}

// How many distinct phones have asked for something in the last 90 seconds.
static uint8_t apiClientCount() {
  uint8_t n = 0;                                   // running total
  uint32_t now = millis();
  for (int i = 0; i < API_SEEN_MAX; i++) {
    if (apiSeen[i].ip && now - apiSeen[i].at <= API_SEEN_MS) n++;
  }
  return n;
}

// -----------------------------------------------------------------------------
//  Did this request come from inside the house?
//
//  "Inside" means either the household network the panel is joined to, or the
//  panel's own access point. Both are behind a Wi-Fi password. Anything else -
//  in practice, something arriving through a forwarded port - is outside, and
//  outside has to prove who it is.
//
//  Compared against the STATION interface's real netmask rather than a guess at
//  /24, because a household on 10.x with a /16 would otherwise have half its
//  own devices treated as strangers.
// -----------------------------------------------------------------------------
static bool apiClientIsLocal() {
  IPAddress c = apiServer.client().remoteIP();     // who is asking

  if (WiFi.status() == WL_CONNECTED) {             // joined the household network
    IPAddress ip = WiFi.localIP();                 // our address on it
    IPAddress mask = WiFi.subnetMask();            // and its shape
    bool same = true;                              // until a byte disagrees
    for (uint8_t i = 0; i < 4; i++) {              // compare the network parts
      if ((c[i] & mask[i]) != (ip[i] & mask[i])) same = false;
    }
    if (same) return true;                         // a neighbour on the LAN
  }

  IPAddress ap = WiFi.softAPIP();                  // the panel's own network
  if (ap[0] && c[0] == ap[0] && c[1] == ap[1] && c[2] == ap[2]) {
    return true;                                   // joined to us directly
  }
  return false;                                    // from beyond the house
}


// -----------------------------------------------------------------------------
//  Is this request allowed?
//
//  cfgStr() reads cfgDoc, which taskNet can be writing. It is read here anyway
//  rather than snapshotted, because the alternative - a stale copy of the key -
//  would lock the app out for as long as the snapshot lasted after a key
//  change. A torn read costs one rejected request and a retry.
// -----------------------------------------------------------------------------
static bool apiAuthorised() {
  // FIRST, AND WITHOUT EXCEPTION: it has to have come from inside the house.
  // There is no key, no header and no configuration that lets a request in from
  // beyond the local network, because the app does not work from there by
  // design. A port forwarded by an enthusiastic helper therefore cannot expose
  // anything - the panel simply will not answer.
  if (!apiClientIsLocal()) return false;

  // SECOND: the password. Local is not the same as trusted - the panel joins
  // the household network, and at a demonstration it joins the school's, which
  // has hundreds of devices on it.
  String want = cfgStr("api.key", "");             // what the panel expects
  if (want.length() == 0) return true;             // no password set: open locally
  return apiServer.header("X-LifeSense-Key") == want;
}

static bool apiRefuseUnauthorised() {
  if (apiAuthorised()) { apiNoteClient(); return false; }   // carry on, and count it
  apiRefused++;                                    // visible in the status payload

  // A quarter of a second before answering. Nothing legitimate notices, and it
  // turns an online guess at the key from thousands of attempts a second into
  // four - which is the difference between a short key being weak and being
  // merely short. It runs on taskApi, so nothing else on the panel waits.
  vTaskDelay(pdMS_TO_TICKS(250));

  apiServer.send(401, "application/json",
                 "{\"ok\":false,\"error\":"
                 "\"wrong password, or not on this panel's own network\"}");
  return true;                                     // handled, stop here
}


// -----------------------------------------------------------------------------
//  Who is asking: an administrator, the owner, or anyone else in the house?
//
//  Decided on EVERY request from the two headers a phone sends after Admin
//  Login - nothing is remembered between requests, so there is no session to
//  steal and nothing to expire. A phone that has never logged in sends neither
//  header and is simply a user.
// -----------------------------------------------------------------------------
static AdminRole apiRole() {
  return adminCheck(apiServer.header("X-LifeSense-User"),
                    apiServer.header("X-LifeSense-Pass"));
}

// Refuse a change from somebody who is not an administrator. The APP hides
// these controls from a user as well, but the panel is the one that decides:
// a hidden button is a convenience, and a refusal here is the actual rule.
static bool apiRefuseNotAdmin() {
  if (apiRole() >= ROLE_ADMIN) return false;       // carry on
  apiServer.send(403, "application/json",
                 "{\"ok\":false,\"error\":\"only an administrator can do that\"}");
  return true;                                     // handled
}


// -----------------------------------------------------------------------------
//  Read and parse a POST body, or answer with something that names the cause.
//
//  THE EMPTY BODY IS ALMOST ALWAYS ONE PARTICULAR MISTAKE, and it is worth
//  saying so rather than making the next person find it the hard way.
//
//  WebServer sizes its read from Content-Length. A client that sends
//  Transfer-Encoding: chunked instead - which is what Dart's HttpClient does by
//  default, and what several HTTP libraries do - gets its body silently
//  discarded, and the handler is handed an empty string. The old message for
//  that was "body is not JSON", which is true and useless: it sent us looking
//  at the JSON, which was perfectly well formed.
//
//  It cost an entire round of testing with six controls in the app apparently
//  broken. An empty body now says what to check.
// -----------------------------------------------------------------------------
static bool apiReadBody(JsonDocument &doc) {
  String raw = apiServer.arg("plain");             // the body, if there is one

  if (raw.length() == 0) {                         // nothing arrived
    apiServer.send(400, "application/json",
                   "{\"ok\":false,\"error\":\"empty body - this server needs "
                   "Content-Length and cannot read a chunked request\"}");
    return false;                                  // handled
  }

  if (deserializeJson(doc, raw)) {                 // genuinely malformed
    apiServer.send(400, "application/json",
                   "{\"ok\":false,\"error\":\"body is not JSON\"}");
    return false;                                  // handled
  }
  return true;                                     // usable
}


// -----------------------------------------------------------------------------
//  GET /api/status - everything the app's screens render, in one request.
//
//  ONE REQUEST, NOT SEVEN. The app refreshes every few seconds; seven round
//  trips each time would spend more of the panel's attention on HTTP than on
//  watching the house. Every screen is fed from this single document.
// -----------------------------------------------------------------------------
static void apiHandleStatus() {
  if (apiRefuseUnauthorised()) return;             // key set and wrong
  apiRequests++;                                   // visible in the payload

  // Nothing has been published yet. This happens for the first second or two
  // after a boot, and saying so is better than serving a document with three
  // fields in it that the app would have to treat as a special case.
  if (apiPublishedAt == 0) {
    apiServer.send(503, "application/json",
                   "{\"ok\":false,\"error\":\"panel is still starting up\"}");
    return;                                        // the app retries
  }

  String out;                                      // the rendered answer
  if (xSemaphoreTake(apiLock, pdMS_TO_TICKS(500)) == pdTRUE) {
    // How old the snapshot is, written in at the moment of serving rather than
    // at the moment of building - the two differ by exactly the delay worth
    // reporting. If taskNet ever stops publishing, this number grows and the
    // app can say so instead of showing stale readings as live.
    apiStatusDoc["stale_ms"] = millis() - apiPublishedAt;
    apiStatusDoc["requests"] = apiRequests;        // how much the app has asked
    // Spare stack on this task, in bytes. Reported because API_TASK_STACK was
    // chosen by estimate, and an estimate that is never measured is a guess.
    //
    // NOT multiplied by four. The usual FreeRTOS advice is that this returns
    // words, but on the ESP32 StackType_t is a byte, so xTaskCreate's depth and
    // this figure are both already bytes. The first version of this line
    // scaled it and reported 22 KB free from an 8 KB stack, which is the kind
    // of impossible number that is only ever noticed if someone reads it.
    apiStatusDoc["api_stack_free"] =
        hTaskApi ? uxTaskGetStackHighWaterMark(hTaskApi) : 0;
    serializeJson(apiStatusDoc, out);              // compact, not pretty
    xSemaphoreGive(apiLock);                       // release promptly
  }

  if (out.length() == 0) {                         // taskNet held it too long
    apiServer.send(503, "application/json",
                   "{\"ok\":false,\"error\":\"panel busy, try again\"}");
    return;                                        // the app retries
  }
  apiServer.send(200, "application/json", out);    // hand it over
}


// -----------------------------------------------------------------------------
//  GET /api/config - the whole parameter file, exactly as stored.
//
//  No translation layer: config.json IS the settings screen. Anything the panel
//  can be told from Telegram can be told from the app, and neither can drift
//  from the other because there is only one copy.
// -----------------------------------------------------------------------------
static void apiHandleGetConfig() {
  if (apiRefuseUnauthorised()) return;             // key set and wrong
  apiRequests++;                                   // count it

  String out;                                      // the rendered answer
  if (xSemaphoreTake(apiLock, pdMS_TO_TICKS(500)) == pdTRUE) {
    // "{}" is the value it starts life with, so an empty document means taskNet
    // has not published yet rather than a panel with no settings.
    if (apiConfigJson.length() > 2) out = apiConfigJson;                           // copy while the lock is held
    xSemaphoreGive(apiLock);                       // release promptly
  }

  if (out.length() == 0) {                         // taskNet held it too long
    apiServer.send(503, "application/json",
                   "{\"ok\":false,\"error\":\"panel busy, try again\"}");
    return;                                        // the app retries
  }
  apiServer.send(200, "application/json", out);    // hand it over
}


// -----------------------------------------------------------------------------
//  POST /api/config  {"path":"heat.warn_index","value":"33"}
//
//  Handed to taskNet, because cfgSet() writes FFat and this task must not.
//  The reply waits for the real answer rather than reporting optimistic
//  success: a setting the panel refused must look refused in the app, or the
//  household will believe a threshold changed when it did not.
// -----------------------------------------------------------------------------
static void apiHandleSetConfig() {
  if (apiRefuseUnauthorised()) return;             // key set and wrong
  if (apiRefuseNotAdmin()) return;                 // settings are read-only to users
  apiRequests++;                                   // count it

  JsonDocument body;                               // the request
  if (!apiReadBody(body)) return;                  // it explained itself

  String path  = body["path"]  | "";               // group.key
  String value = body["value"] | "";               // as text, like the menu
  if (path.length() == 0) {                        // nothing to set
    apiServer.send(400, "application/json",
                   "{\"ok\":false,\"error\":\"path is required\"}");
    return;                                        // done
  }

  if (apiCfgRequest) {                             // one already in flight
    apiServer.send(409, "application/json",
                   "{\"ok\":false,\"error\":\"a setting is already being saved\"}");
    return;                                        // the app retries
  }

  apiCfgPath  = path;                              // fill the request BEFORE
  apiCfgValue = value;                             // raising the flag
  apiCfgDone  = false;                             // no answer yet
  apiCfgRequest = true;                            // taskNet takes it from here

  // Wait for taskNet to come round. A pass can be long when Telegram is being
  // polled, which is exactly why this waits seconds rather than milliseconds.
  uint32_t began = millis();                       // start of the wait
  while (!apiCfgDone && millis() - began < API_WAIT_MS) {
    vTaskDelay(pdMS_TO_TICKS(20));                 // yield, do not spin
  }

  if (!apiCfgDone) {
    // NOT AN ERROR, AND IT MUST NOT BE REPORTED AS ONE.
    //
    // The request is still queued and taskNet will perform it - on the bench
    // the first write after a restart took eight seconds and then applied
    // perfectly. Answering 504 told the app the write had failed, which was
    // simply untrue, and the app then showed a failure for a setting that had
    // in fact changed. Worse, the request stayed pending, so the next four
    // writes were refused with 409 by a panel that was working fine.
    //
    // 202 says what is actually true: accepted, outcome not yet known. The app
    // re-reads the settings after every write anyway, so the panel's own copy
    // is what ends up on screen either way. The flag is deliberately LEFT SET,
    // because taskNet is mid-handshake with it and clearing it here would be a
    // second writer of the very thing this pattern exists to protect.
    apiServer.send(202, "application/json",
                   "{\"ok\":true,\"queued\":true,"
                   "\"note\":\"the panel is busy; re-read the settings to see it land\"}");
    return;                                        // taskNet finishes the job
  }

  if (!apiCfgOk) {                                 // refused: unknown or bad type
    apiServer.send(400, "application/json",
                   "{\"ok\":false,\"error\":\"no such setting, or value rejected\"}");
    return;                                        // done
  }
  apiServer.send(200, "application/json", "{\"ok\":true}");
}


// -----------------------------------------------------------------------------
//  GET /api/health - every component, with its verdict.
//
//  A SEPARATE ENDPOINT, NOT PART OF /api/status, and the reason is the polling
//  rate. The app asks for the status every three seconds; the component
//  register is a kilobyte that changes on the timescale of a sensor failing.
//  Folding it into the hot path would more than double what every phone
//  downloads all day to carry something nobody is looking at. This is fetched
//  when somebody opens the screen that shows it.
// -----------------------------------------------------------------------------
static void apiHandleHealth() {
  if (apiRefuseUnauthorised()) return;             // wrong password or not local
  apiRequests++;                                   // count it

  String out;                                      // the rendered answer
  if (xSemaphoreTake(apiLock, pdMS_TO_TICKS(500)) == pdTRUE) {
    if (apiHealthJson.length() > 2) out = apiHealthJson;   // "{}" means not yet
    xSemaphoreGive(apiLock);                       // release promptly
  }
  if (out.length() == 0) {                         // nothing published yet
    apiServer.send(503, "application/json",
                   "{\"ok\":false,\"error\":\"panel is still starting up\"}");
    return;                                        // the app retries
  }
  apiServer.send(200, "application/json", out);    // hand it over
}


// -----------------------------------------------------------------------------
//  POST /api/node  {"id":1,"name":"Sala"}  or  {"id":1,"action":"forget"}
//
//  Handed to taskNet, because naming a node rewrites the name file on FFat and
//  this task must not touch it. Same handshake as a settings write, including
//  waiting for the real answer rather than reporting optimistic success.
// -----------------------------------------------------------------------------
static void apiHandleNode() {
  if (apiRefuseUnauthorised()) return;             // wrong password or not local
  if (apiRefuseNotAdmin()) return;                 // rename and forget: admins
  apiRequests++;                                   // count it

  JsonDocument body;                               // the request
  if (!apiReadBody(body)) return;                  // it explained itself

  uint8_t id = body["id"] | 0;                     // which node
  if (id == 0) {                                   // ids start at 1
    apiServer.send(400, "application/json",
                   "{\"ok\":false,\"error\":\"id is required\"}");
    return;                                        // done
  }

  bool forget = (String(body["action"] | "") == "forget");
  String name = body["name"] | "";                 // ignored when forgetting
  if (!forget && name.length() == 0) {             // nothing to do
    apiServer.send(400, "application/json",
                   "{\"ok\":false,\"error\":\"name is required\"}");
    return;                                        // done
  }

  if (apiNodeRequest) {                            // one already in flight
    apiServer.send(409, "application/json",
                   "{\"ok\":false,\"error\":\"a change is already being saved\"}");
    return;                                        // the app retries
  }

  apiNodeId     = id;                              // fill the request BEFORE
  apiNodeName   = name;                            // raising the flag
  apiNodeForget = forget;                          // rename or remove
  apiNodeDone   = false;                           // no answer yet
  apiNodeRequest = true;                           // taskNet takes it from here

  uint32_t began = millis();                       // start of the wait
  while (!apiNodeDone && millis() - began < API_WAIT_MS) {
    vTaskDelay(pdMS_TO_TICKS(20));                 // yield, do not spin
  }

  if (!apiNodeDone) {                              // taskNet did not arrive
    apiServer.send(202, "application/json",
                   "{\"ok\":true,\"queued\":true}");
    return;                                        // it will be performed
  }
  if (!apiNodeOk) {                                // no such node
    apiServer.send(400, "application/json",
                   "{\"ok\":false,\"error\":\"no module with that number\"}");
    return;                                        // done
  }
  apiServer.send(200, "application/json", "{\"ok\":true}");
}


// =============================================================================
//  THE ADMINISTRATOR LIST - login, list, appoint, remove.
//
//  The app's four doors onto Admins.h. Telegram has the same four (/whoami,
//  /admins, /addadmin, /removeadmin) and they call the same functions.
// =============================================================================

// POST /api/admin/login  {"user":"@someone","pass":"..."}
//
// Answers with the role, and nothing is remembered: the phone keeps the two
// and sends them as headers from then on. A wrong pair is answered with 403,
// NOT 401 - 401 is what the app reads as "the household password is wrong",
// and a mistyped admin password must not send somebody back to the start.
static void apiHandleAdminLogin() {
  if (apiRefuseUnauthorised()) return;             // the household key first
  apiRequests++;

  JsonDocument body;
  if (!apiReadBody(body)) return;
  AdminRole r = adminCheck(body["user"] | "", body["pass"] | "");
  if (r == ROLE_USER) {
    vTaskDelay(pdMS_TO_TICKS(250));                // slow a guess, as for the key
    apiServer.send(403, "application/json",
                   "{\"ok\":false,\"error\":\"wrong username or password\"}");
    return;
  }
  apiServer.send(200, "application/json",
                 String("{\"ok\":true,\"role\":\"") + adminRoleName(r) + "\"}");
}

// GET /api/admin/list - administrators only, owner first.
static void apiHandleAdminList() {
  if (apiRefuseUnauthorised()) return;
  AdminRole r = apiRole();
  if (r < ROLE_ADMIN) { apiRefuseNotAdmin(); return; }
  apiRequests++;
  apiServer.send(200, "application/json",
                 String("{\"ok\":true,\"role\":\"") + adminRoleName(r) +
                 "\",\"admins\":" + adminListJson() + "}");
}

// ---- appoint and remove: the same handshake as a settings write ------------
// Both write /admins.json on FFat, which is taskNet's alone. This task fills
// the request and waits; taskNet performs it in apiServiceRequests().
static volatile bool apiAdmRequest = false;        // a change is waiting
static volatile bool apiAdmDone    = false;        // taskNet has finished it
static bool   apiAdmRemove = false;                // remove, rather than appoint
static String apiAdmUser;                          // who
static String apiAdmPass;                          // their password, appointing
static String apiAdmResult;                        // "" or the reason it failed

// POST /api/admin/add     {"user":"@someone","pass":"..."}  - any administrator
// POST /api/admin/remove  {"user":"@someone"}               - the owner only
static void apiHandleAdminChange(bool remove) {
  if (apiRefuseUnauthorised()) return;
  AdminRole r = apiRole();
  if (r < (remove ? ROLE_OWNER : ROLE_ADMIN)) {
    apiServer.send(403, "application/json", remove
        ? "{\"ok\":false,\"error\":\"only the owner can remove an administrator\"}"
        : "{\"ok\":false,\"error\":\"only an administrator can do that\"}");
    return;
  }
  apiRequests++;

  JsonDocument body;
  if (!apiReadBody(body)) return;
  String user = body["user"] | "";
  String pass = body["pass"] | "";

  if (apiAdmRequest) {                             // one already in flight
    apiServer.send(409, "application/json",
                   "{\"ok\":false,\"error\":\"a change is already being saved\"}");
    return;
  }
  apiAdmUser   = user;                             // fill the request BEFORE
  apiAdmPass   = pass;                             // raising the flag
  apiAdmRemove = remove;
  apiAdmDone   = false;
  apiAdmRequest = true;                            // taskNet takes it from here

  uint32_t began = millis();
  while (!apiAdmDone && millis() - began < API_WAIT_MS) {
    vTaskDelay(pdMS_TO_TICKS(20));                 // yield, do not spin
  }
  if (!apiAdmDone) {
    apiServer.send(202, "application/json", "{\"ok\":true,\"queued\":true}");
    return;
  }
  if (apiAdmResult.length()) {
    apiServer.send(400, "application/json",
                   "{\"ok\":false,\"error\":\"" + apiAdmResult + "\"}");
    return;
  }
  apiServer.send(200, "application/json", "{\"ok\":true}");
}


// =============================================================================
//  WHO GETS ALERTS, THE INACTIVITY PRESET AND THE TEST MESSAGE (22 Oct)
//
//  Telegram's "Who gets alerts", "Demo: 2 min" and /test, for the app. Each one
//  writes FFat or sends to Telegram, so each is taskNet's: this task fills one
//  request and waits, the same handshake as a settings write. Administrators
//  only - the lists hold the family's phone numbers.
//
//    GET  /api/people                                  the two lists
//    POST /api/people  {"action":"add","who":"09171234567","level":2}
//                      {"action":"remove","who":"+639171234567"}
//                      {"action":"test"}               a test to YOUR Telegram
//    POST /api/preset  {"name":"demo"}  or  {"name":"normal"}
//
//  The relay's "people" and "preset" commands (Mqtt.h) call the same functions.
// =============================================================================
enum ApiPplAction : uint8_t { PPL_ADD, PPL_REMOVE, PPL_TEST, PPL_PRESET_DEMO, PPL_PRESET_NORMAL };
static volatile bool apiPplRequest = false;        // a request is waiting
static volatile bool apiPplDone    = false;        // taskNet has finished it
static ApiPplAction  apiPplAction  = PPL_ADD;      // which
static String apiPplWho;                           // the entry; for a test, who asked
static int    apiPplLevel = 2;                     // 1, 2 or 3, adding
static String apiPplResult;                        // "" or the reason it failed

// The lists as taskNet last published them, so this task never reads the
// arrays while taskNet is rewriting them. Read under apiLock.
static String   apiPeopleJson    = "{}";
static uint32_t apiPeopleVersion = 0xFFFFFFFF;     // nothing published yet

// A test message waiting to go. Sent at the end of apiServiceRequests() -
// after the reply, and after any relay session has closed, as an
// acknowledgement is.
static String apiTestChat;

// taskNet: copy the lists out for the app.
static void apiPublishPeople() {
  String j = recipientsJson();
  if (apiLock && xSemaphoreTake(apiLock, pdMS_TO_TICKS(500)) == pdTRUE) {
    apiPeopleJson = j;
    apiPeopleVersion = usersVersion;
    xSemaphoreGive(apiLock);
  }
}

// taskNet: the test goes to the asking administrator's own Telegram, if they
// are on the alert list and have paired - the app's version of "/test answers
// whoever sent it".
static String apiTestFor(const String &user) {
  String h = adminNormalise(user);
  String chat = chatForHandle(h);
  if (chat.length() == 0) return h + " is not on the Telegram alert list, or has not paired";
  apiTestChat = chat;
  diagLog("[API] test message for %s", h.c_str());
  return "";
}

static void apiHandleGetPeople() {
  if (apiRefuseUnauthorised()) return;
  if (apiRefuseNotAdmin()) return;
  apiRequests++;
  String body;
  if (xSemaphoreTake(apiLock, pdMS_TO_TICKS(500)) == pdTRUE) {
    body = apiPeopleJson;                          // copy while the lock is held
    xSemaphoreGive(apiLock);
  }
  if (body.length() <= 2) {                        // not published yet
    apiServer.send(503, "application/json",
                   "{\"ok\":false,\"error\":\"panel busy, try again\"}");
    return;
  }
  apiServer.send(200, "application/json", "{\"ok\":true,\"people\":" + body + "}");
}

// Fill the request, raise the flag, wait for taskNet - see apiHandleSetConfig().
static void apiRunPeople(ApiPplAction a, const String &who, int level) {
  if (apiPplRequest) {                             // one already in flight
    apiServer.send(409, "application/json",
                   "{\"ok\":false,\"error\":\"a change is already being saved\"}");
    return;
  }
  apiPplAction = a;                                // fill the request BEFORE
  apiPplWho    = who;                              // raising the flag
  apiPplLevel  = level;
  apiPplDone   = false;
  apiPplRequest = true;                            // taskNet takes it from here

  uint32_t began = millis();
  while (!apiPplDone && millis() - began < API_WAIT_MS) {
    vTaskDelay(pdMS_TO_TICKS(20));                 // yield, do not spin
  }
  if (!apiPplDone) {                               // still queued: not a failure
    apiServer.send(202, "application/json", "{\"ok\":true,\"queued\":true}");
    return;
  }
  if (apiPplResult.length()) {
    apiServer.send(400, "application/json",
                   "{\"ok\":false,\"error\":\"" + apiPplResult + "\"}");
    return;
  }
  apiServer.send(200, "application/json", "{\"ok\":true}");
}

static void apiHandlePeople() {
  if (apiRefuseUnauthorised()) return;
  if (apiRefuseNotAdmin()) return;
  apiRequests++;
  JsonDocument body;
  if (!apiReadBody(body)) return;
  String act = body["action"] | "";
  if (act == "add")         apiRunPeople(PPL_ADD, body["who"] | "", body["level"] | 2);
  else if (act == "remove") apiRunPeople(PPL_REMOVE, body["who"] | "", 0);
  else if (act == "test")   apiRunPeople(PPL_TEST, apiServer.header("X-LifeSense-User"), 0);
  else apiServer.send(400, "application/json",
                      "{\"ok\":false,\"error\":\"action must be add, remove or test\"}");
}

static void apiHandlePreset() {
  if (apiRefuseUnauthorised()) return;
  if (apiRefuseNotAdmin()) return;
  apiRequests++;
  JsonDocument body;
  if (!apiReadBody(body)) return;
  String name = body["name"] | "";
  if (name == "demo")        apiRunPeople(PPL_PRESET_DEMO, "", 0);
  else if (name == "normal") apiRunPeople(PPL_PRESET_NORMAL, "", 0);
  else apiServer.send(400, "application/json",
                      "{\"ok\":false,\"error\":\"name must be demo or normal\"}");
}


// -----------------------------------------------------------------------------
//  THE LOG, THREE WAYS.
//
//  WHY IT IS SAFE TO READ THE CARD FROM HERE, when config writes are not.
//
//  Every access to the SD card already goes through sdLock - taskIO takes it to
//  flush a batch, and logTail() has always taken it to read from taskNet. The
//  discipline is established and complete, so a third reader that honours the
//  same lock is not a second owner; it is another participant in an existing
//  protocol. That is the difference from config, where FFat has no lock at all
//  and the only safe answer was to hand the work to one task.
//
//  The timeout is short on purpose. taskApi waiting on the card is a phone
//  waiting for a screen; taskIO waiting on the card is a row of the diary not
//  being written. If they collide, the phone loses.
//
//  WHY PAGING RATHER THAN THE WHOLE FILE.
//
//  A day is around 1,400 rows and 170 KB against 86 KB of free heap, so the
//  panel cannot assemble it. It does not have to: the screen shows a window,
//  so the app asks for a window and says where to continue from. The byte
//  offset is what makes that cheap - skipping N rows would mean reading N rows.
// -----------------------------------------------------------------------------

// The header this build writes, kept here so a reply can label its columns
// without reading the file twice.
#define API_LOG_HEADER "ts,hour,dow,node,present,motion,level,quiet_s,fall,dwell," \
                       "tempC,humidity,heatIdx,amps,mains,pir,door,event"

// A date as the app sends it, turned into the path Log.h writes.
static String apiLogPath(const String &date) {
  if (date.length() != 10) return String("");      // YYYY-MM-DD, or nothing
  for (uint8_t i = 0; i < 10; i++) {               // refuse anything else
    char c = date[i];                              // no slashes, no dots, no ..
    bool ok = (i == 4 || i == 7) ? (c == '-') : (c >= '0' && c <= '9');
    if (!ok) return String("");                    // a path is not a free text field
  }
  return String(LOG_DIR "/") + date + ".csv";
}


// -----------------------------------------------------------------------------
//  GET /api/log/dates - which days have a file, and how big it is.
// -----------------------------------------------------------------------------
static void apiHandleLogDates() {
  if (apiRefuseUnauthorised()) return;             // wrong password or not local
  if (apiRefuseNotAdmin()) return;                 // choosing a day is for admins
  apiRequests++;                                   // count it

  if (!logReady) {                                 // no card fitted
    apiServer.send(200, "application/json",
                   "{\"ok\":true,\"card\":false,\"dates\":[]}");
    return;                                        // an honest empty answer
  }

  JsonDocument doc;                                // the reply
  doc["ok"] = true;
  doc["card"] = true;
  JsonArray days = doc["dates"].to<JsonArray>();   // one entry per file

  if (xSemaphoreTake(sdLock, pdMS_TO_TICKS(400)) == pdTRUE) {
    File dir = SD.open(LOG_DIR);                   // the folder Log.h makes
    if (dir) {
      for (File f = dir.openNextFile(); f; f = dir.openNextFile()) {
        String n = f.name();                       // may include the path
        int slash = n.lastIndexOf('/');            // keep the basename
        if (slash >= 0) n = n.substring(slash + 1);
        if (n.endsWith(".csv")) {
          JsonObject d = days.add<JsonObject>();
          d["date"] = n.substring(0, n.length() - 4);
          d["bytes"] = (uint32_t)f.size();
          // A file that holds only its header has no readings in it. Saying
          // so here means the app can grey out the export before somebody
          // taps it and gets an empty file.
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
  apiServer.send(200, "application/json", out);
}


// -----------------------------------------------------------------------------
//  GET /api/log?date=YYYY-MM-DD&from=0&limit=60 - a window of rows.
// -----------------------------------------------------------------------------
static void apiHandleLog() {
  if (apiRefuseUnauthorised()) return;             // wrong password or not local
  apiRequests++;                                   // count it

  String path = apiLogPath(apiServer.arg("date")); // validated, never raw

  // A user sees today and only today - the two charts on Data. Any other day
  // is the household's record, and reading the record is an administrator's
  // right (manual 13.1). Today is allowed because those two charts are drawn
  // from today's readings, and a user is entitled to see them.
  if (path.length() && path != logPathNow() && apiRole() < ROLE_ADMIN) {
    apiServer.send(403, "application/json",
                   "{\"ok\":false,\"error\":\"only an administrator can read "
                   "another day\"}");
    return;
  }
  if (path.length() == 0) {
    apiServer.send(400, "application/json",
                   "{\"ok\":false,\"error\":\"date must be YYYY-MM-DD\"}");
    return;
  }
  uint32_t from = (uint32_t)apiServer.arg("from").toInt();   // byte offset
  int limit = apiServer.arg("limit").toInt();                // rows wanted
  if (limit <= 0 || limit > 120) limit = 60;       // a screenful, bounded

  if (!logReady) {
    apiServer.send(200, "application/json",
                   "{\"ok\":true,\"card\":false,\"rows\":[],\"more\":false}");
    return;
  }

  if (xSemaphoreTake(sdLock, pdMS_TO_TICKS(400)) != pdTRUE) {
    apiServer.send(503, "application/json",
                   "{\"ok\":false,\"error\":\"the card is busy, try again\"}");
    return;
  }

  File f = SD.open(path.c_str(), FILE_READ);       // the day asked for
  if (!f) {                                        // no such day
    xSemaphoreGive(sdLock);
    apiServer.send(404, "application/json",
                   "{\"ok\":false,\"error\":\"no readings for that date\"}");
    return;
  }

  JsonDocument doc;                                // the reply
  doc["ok"] = true;
  doc["card"] = true;
  doc["date"] = apiServer.arg("date");
  doc["bytes"] = (uint32_t)f.size();
  if (from == 0) doc["header"] = API_LOG_HEADER;   // only worth sending once

  if (from == 0) f.readStringUntil('\n');          // step over the header row
  else f.seek(from);                               // continue where we left off

  JsonArray rows = doc["rows"].to<JsonArray>();    // the window
  int n = 0;                                       // rows added
  while (n < limit && f.available()) {
    String line = f.readStringUntil('\n');
    line.trim();                                   // drop the carriage return
    if (line.length() == 0) continue;              // blank line at the end
    rows.add(line);                                // raw CSV, split by the app
    n++;
  }

  doc["next"] = (uint32_t)f.position();            // where to continue from
  doc["more"] = f.available() > 0;                 // is there another page
  f.close();
  xSemaphoreGive(sdLock);                          // release the card

  String out;
  serializeJson(doc, out);
  apiServer.send(200, "application/json", out);
}


// -----------------------------------------------------------------------------
//  GET /api/log/raw?date=YYYY-MM-DD&key=... - the whole day, as a download.
//
//  WHY THE KEY MAY COME IN THE URL HERE, AND ONLY HERE.
//
//  This is the one endpoint meant to be opened by a browser rather than by the
//  app, because a browser is what turns a response into a file in the phone's
//  Downloads folder - somewhere the household can actually find it, attach it
//  to an email or copy it to a laptop. A browser will not send a custom header,
//  so the key has to travel as a query parameter or not at all.
//
//  The cost, stated: a key in a URL is a key in a browser's history. Against a
//  link that only works from inside the house, on a panel that refuses every
//  request from outside it, that is a trade worth making for a file the family
//  can actually use. The header is still the only way in everywhere else.
// -----------------------------------------------------------------------------
static void apiHandleLogRaw() {
  // Not apiRefuseUnauthorised(): that one reads the header. Same two rules -
  // inside the house, and the right key - just spelled with the URL.
  String want = cfgStr("api.key", "");
  bool ok = apiClientIsLocal() &&
            (want.length() == 0 || apiServer.arg("key") == want);
  if (!ok) {
    apiRefused++;
    vTaskDelay(pdMS_TO_TICKS(250));                // slow a guess right down
    apiServer.send(401, "text/plain",
                   "wrong password, or not on this panel's own network\n");
    return;
  }
  apiNoteClient();
  apiRequests++;

  // Downloading the file is an administrator's, on any day including today.
  // The app sends the credentials as headers, as it does everywhere else.
  if (apiRefuseNotAdmin()) return;

  String date = apiServer.arg("date");
  String path = apiLogPath(date);
  if (path.length() == 0 || !logReady) {
    apiServer.send(404, "text/plain", "no readings for that date\n");
    return;
  }

  if (xSemaphoreTake(sdLock, pdMS_TO_TICKS(1000)) != pdTRUE) {
    apiServer.send(503, "text/plain", "the card is busy, try again\n");
    return;
  }
  File f = SD.open(path.c_str(), FILE_READ);
  if (!f) {
    xSemaphoreGive(sdLock);
    apiServer.send(404, "text/plain", "no readings for that date\n");
    return;
  }

  // Named, so the browser saves it as something recognisable rather than
  // "log" or "download".
  apiServer.sendHeader("Content-Disposition",
                       "attachment; filename=\"lifesense-" + date + ".csv\"");
  // streamFile sends it in pieces, so the whole day never has to fit in RAM.
  apiServer.streamFile(f, "text/csv");
  f.close();
  xSemaphoreGive(sdLock);                          // release the card
}


// -----------------------------------------------------------------------------
//  POST /api/ack - acknowledge the live alarm, exactly as /ack does.
//
//  Unlike a config write this replies at once. Acknowledging is idempotent and
//  cannot fail in a way the household needs to see: either an alert was live
//  and is now closed, or there was nothing to close.
// -----------------------------------------------------------------------------
static void apiHandleAck() {
  if (apiRefuseUnauthorised()) return;             // key set and wrong
  apiRequests++;                                   // count it

  apiAckRequest = true;                            // taskNet closes it
  apiServer.send(200, "application/json", "{\"ok\":true}");
}


// -----------------------------------------------------------------------------
//  The serving loop. This task does nothing else, ever.
// -----------------------------------------------------------------------------
static void taskApi(void *param) {
  for (;;) {                                       // run forever
    apiServer.handleClient();                      // at most one request
    vTaskDelay(pdMS_TO_TICKS(10));                 // yield; 10 ms is the latency
  }
}


// -----------------------------------------------------------------------------
//  Publish the status snapshot. Called by taskIO, and by nobody else.
//
//  WHY taskIO AND NOT taskNet
//
//  The first version published from taskNet, at the end of its pass. Measured
//  over a minute of ordinary running, the snapshot the app received was a
//  median of 10.5 seconds old, with a ninetieth percentile of 32.8 s. The
//  cause is POLL_MS: taskNet asks Telegram for updates every second, and that
//  call performs a TLS handshake which the code's own comment already warns
//  "can block for ten seconds". A pass is therefore mostly spent waiting on a
//  server in another country, and anything published at the end of it inherits
//  that delay. An app showing a fall alert half a minute late is not an app
//  anyone should rely on.
//
//  taskIO runs at 50 Hz and never makes a network call, so it is published
//  from there instead - and this is safe for a specific reason rather than a
//  hopeful one. Every variable apiFillStatus() reads, taskIO ALREADY reads on
//  every single pass to build the OLED frame: activeAlarm for the alert line,
//  watchState for the check-in indicator, lastMotionAt for the stillness
//  counter, nodes[] for presence, and cfgInt()/cfgBool() for the door rules.
//  This adds no new class of access. It reads the same things the display has
//  been reading all along.
//
//  ONCE A SECOND, NOT FIFTY TIMES
//
//  Building the document allocates and frees roughly two kilobytes. At 50 Hz
//  that is churn this system cannot afford over a ten-day collection run; at
//  1 Hz it is comparable to what one Telegram poll already costs, and the app
//  never asks for a reading more often than every few seconds anyway.
// -----------------------------------------------------------------------------
static void apiPublishStatus() {
  if (!apiLock) return;                            // apiBegin() has not run

  static uint32_t lastPublish = 0;                 // when the last one was built
  if (millis() - lastPublish < 1000) return;       // 1 Hz is plenty
  lastPublish = millis();                          // count the attempt either way

  // Zero timeout, deliberately. taskIO is the sensing loop and must never wait
  // on anything; if taskApi happens to be serialising this instant, the publish
  // is simply skipped and the next one is a second away.
  if (xSemaphoreTake(apiLock, 0) != pdTRUE) return;
  apiStatusDoc.clear();                            // discard the previous answer
  apiFillStatus(apiStatusDoc);                     // the .ino fills it
  apiPublishedAt = millis();                       // stamp it for stale_ms
  xSemaphoreGive(apiLock);                         // readers may proceed
}


// -----------------------------------------------------------------------------
//  Publish the component register. Called by taskIO, every five seconds.
//
//  Slower than the status on purpose. A component's verdict changes when a
//  sensor fails or comes back, which is a thing that happens a few times a
//  year, not a few times a second - and this document is over a kilobyte, so
//  rebuilding it at 1 Hz would be a kilobyte of allocation a second for nothing.
// -----------------------------------------------------------------------------
static void apiPublishHealth() {
  if (!apiLock) return;                            // apiBegin() has not run

  static uint32_t lastPublish = 0;                 // when the last one was built
  if (lastPublish && millis() - lastPublish < 5000) return;   // 0.2 Hz is plenty
  lastPublish = millis();                          // count the attempt either way

  JsonDocument doc;                                // built outside the lock
  apiFillHealth(doc);                              // the .ino fills it
  String out;                                      // rendered once
  serializeJson(doc, out);                         // ~1 KB

  if (xSemaphoreTake(apiLock, 0) != pdTRUE) return;   // taskIO never waits
  apiHealthJson = out;                             // swap it in
  xSemaphoreGive(apiLock);                         // readers may proceed
}


// -----------------------------------------------------------------------------
//  Publish the parameter file. Called by taskNet, which owns cfgDoc.
//
//  Left on the slow task on purpose. Serialising the whole document is a much
//  wider read than the single-key cfgInt() calls taskIO makes, so it belongs
//  with the task that does the writing - and a settings screen that is a few
//  seconds behind is a settings screen nobody notices, because settings only
//  change when somebody changes them.
//
//  THE Wi-Fi PASSWORD NEVER LEAVES THE PANEL.
//
//  config.json holds wifi.pass in clear, because the panel has to be able to
//  rejoin the network by itself. Serving that to anything that asks would hand
//  the household's Wi-Fi password to every device on the household's Wi-Fi -
//  which sounds circular until you remember that people reuse passwords, and
//  that a guest phone, a smart TV or a compromised bulb all count as "on the
//  network". The app has no use for it, so it is blanked on the way out.
//  Provision.h already refuses to show it back on its own setup page; this is
//  the same rule applied to the same secret through a different door.
// -----------------------------------------------------------------------------
static void apiPublishConfig() {
  if (!apiLock) return;                            // apiBegin() has not run

  // Built OUTSIDE the lock. This runs on taskNet, which owns cfgDoc, so no
  // lock is needed to read it - and holding one across a document copy would
  // stall taskApi for no reason.
  JsonDocument safe;                               // what the app may see
  safe.set(cfgDoc);                                // a deep copy
  if (!safe["wifi"]["pass"].isNull()) {            // only if the key exists
    safe["wifi"]["pass"] = "";                     // blanked, not omitted, so
  }                                                // the field still shows as set

  // AND THE BROKER PASSWORD, for a reason worth spelling out.
  //
  // api.mqtt_pass is the PUBLISH credential. Anything holding it can put
  // messages on the panel's topic - a fake all-clear during a real fall, or a
  // fake fall alert - and the entire point of splitting the broker credentials
  // in two was that only the panel may write. Serving it here would have
  // handed that away to anyone on the household Wi-Fi holding the API key,
  // and the API key is the same word as the Wi-Fi password and is printed in
  // the manual.
  //
  // The consequence is deliberate: the broker password cannot be read back
  // out of the panel once it is set. It is written in, never out.
  if (!safe["api"]["mqtt_pass"].isNull()) {        // only if the key exists
    safe["api"]["mqtt_pass"] = "";                 // write-only, from here on
  }

  String out;                                      // rendered once
  serializeJson(safe, out);                        // the redacted document

  if (xSemaphoreTake(apiLock, pdMS_TO_TICKS(50)) != pdTRUE) return;  // try next pass
  apiConfigJson = out;                             // swap it in
  xSemaphoreGive(apiLock);                         // readers may proceed
}


// -----------------------------------------------------------------------------
//  Perform whatever the app asked for. Called by taskNet, once per pass.
//
//  Both branches exist because taskApi may not do these things itself: cfgSet()
//  writes FFat and activeAlarm has exactly one writer. This is that writer.
// -----------------------------------------------------------------------------
static void apiServiceRequests() {
  if (apiCfgRequest) {                             // the app asked to save a setting
    apiCfgOk = cfgSet(apiCfgPath, apiCfgValue);    // validates, types and persists
    diagLog("[API] %s = %s %s", apiCfgPath.c_str(), apiCfgValue.c_str(),
            apiCfgOk ? "" : "(refused)");          // same line the menu logs
    apiCfgRequest = false;                         // request consumed

    // REPUBLISH BEFORE RELEASING THE HANDLER, not after. The app re-reads the
    // settings the moment its POST returns, precisely so it displays what the
    // panel stored rather than what it asked for. Releasing first would let
    // that read land before this republish and show the OLD value - which
    // would look exactly like the write having been ignored.
    apiPublishConfig();                            // the app will ask in a moment

    apiCfgDone = true;                             // release the waiting handler
  }

  if (apiNodeRequest) {                            // rename or forget a module
    apiNodeOk = apiNodeForget ? nodeForget(apiNodeId)
                              : nodeSetLocation(apiNodeId, apiNodeName);
    diagLog("[API] node %d %s %s", apiNodeId,
            apiNodeForget ? "forgotten" : apiNodeName.c_str(),
            apiNodeOk ? "" : "(no such node)");    // visible in /serial
    apiNodeRequest = false;                        // request consumed
    apiNodeDone = true;                            // release the waiting handler
  }

  if (apiAdmRequest) {                             // appoint or remove an admin
    apiAdmResult = apiAdmRemove ? adminRemove(apiAdmUser)
                                : adminAdd(apiAdmUser, apiAdmPass);
    apiAdmPass = "";                               // not kept a moment longer
    apiAdmRequest = false;                         // request consumed
    apiAdmDone = true;                             // release the waiting handler
  }

  if (apiAckRequest) {                             // the app acknowledged an alert
    apiAckRequest = false;                         // request consumed
    if (activeAlarm.active) {                      // still live
      // The whole stand-down, exactly as /ack does it - see standDown().
      standDown("Someone using the LifeSense app");
      diagLog("[API] alert acknowledged from the app");   // visible in /serial
    }
  }

  if (apiPplRequest) {                             // recipients, preset or a test
    switch (apiPplAction) {
      case PPL_ADD:    apiPplResult = recipientAdd(apiPplWho, apiPplLevel); break;
      case PPL_REMOVE: apiPplResult = recipientRemove(apiPplWho);           break;
      case PPL_TEST:   apiPplResult = apiTestFor(apiPplWho);                break;
      default:
        applyInactivityPreset(apiPplAction == PPL_PRESET_DEMO);
        apiPublishConfig();                        // the app re-reads at once
        apiPplResult = "";
        break;
    }
    apiPublishPeople();                            // republish BEFORE releasing
    apiPplRequest = false;                         // request consumed
    apiPplDone = true;                             // release the waiting handler
  }

  // Changed from Telegram, or the very first pass: bring the app's copy up.
  if (usersVersion != apiPeopleVersion) apiPublishPeople();

  if (apiTestChat.length()) {                      // a test is waiting to go
    String chat = apiTestChat;
    apiTestChat = "";                              // once only
    actionTest(chat);                              // exactly what /test sends
  }
}


// -----------------------------------------------------------------------------
//  Start serving. Call from setup(), after Wi-Fi has been attempted.
//
//  Starting with no network is harmless: the listener binds and simply never
//  receives anything until an address arrives. That matters because setup() must
//  finish and the house must be watched whether or not the router is up.
// -----------------------------------------------------------------------------
static void apiBegin() {
  apiLock = xSemaphoreCreateMutex();               // before anything can publish
  if (!apiLock) {                                  // out of heap, which would be news
    diagLog("[API] no heap for the lock - the app interface is OFF");
    return;                                        // apiRunning stays false
  }

  // Only these headers are ever read, so only these are collected. The server
  // discards the rest, which keeps the per-request allocation small. The key
  // is the household's; the user and password are an administrator's, sent by
  // a phone that has done Admin Login, and absent otherwise.
  static const char *wanted[] = { "X-LifeSense-Key", "X-LifeSense-User",
                                  "X-LifeSense-Pass" };
  apiServer.collectHeaders(wanted, 3);

  apiServer.on("/api/status", HTTP_GET,  apiHandleStatus);
  apiServer.on("/api/config", HTTP_GET,  apiHandleGetConfig);
  apiServer.on("/api/config", HTTP_POST, apiHandleSetConfig);
  apiServer.on("/api/ack",    HTTP_POST, apiHandleAck);
  apiServer.on("/api/health", HTTP_GET,  apiHandleHealth);
  apiServer.on("/api/node",   HTTP_POST, apiHandleNode);
  apiServer.on("/api/log",        HTTP_GET, apiHandleLog);
  apiServer.on("/api/log/dates",  HTTP_GET, apiHandleLogDates);
  apiServer.on("/api/log/raw",    HTTP_GET, apiHandleLogRaw);

  apiServer.on("/api/admin/login",  HTTP_POST, apiHandleAdminLogin);
  apiServer.on("/api/admin/list",   HTTP_GET,  apiHandleAdminList);
  apiServer.on("/api/admin/add",    HTTP_POST, []() { apiHandleAdminChange(false); });
  apiServer.on("/api/admin/remove", HTTP_POST, []() { apiHandleAdminChange(true); });
  apiServer.on("/api/people", HTTP_GET,  apiHandleGetPeople);
  apiServer.on("/api/people", HTTP_POST, apiHandlePeople);
  apiServer.on("/api/preset", HTTP_POST, apiHandlePreset);

  // A readable answer for anything else, so a person poking at the address in a
  // browser learns what is here instead of seeing a bare 404.
  apiServer.onNotFound([]() {
    apiServer.send(404, "application/json",
      "{\"ok\":false,\"error\":\"not found\",\"endpoints\":["
      "\"GET /api/status\",\"GET /api/health\",\"GET /api/config\","
      "\"GET /api/log\",\"GET /api/log/dates\",\"GET /api/log/raw\","
      "\"POST /api/config\",\"POST /api/ack\",\"POST /api/node\","
      "\"POST /api/admin/login\",\"GET /api/admin/list\","
      "\"POST /api/admin/add\",\"POST /api/admin/remove\","
      "\"GET /api/people\",\"POST /api/people\",\"POST /api/preset\"]}");
  });

  apiServer.begin();                               // start listening

  // Core 0, beside taskNet, so the sensing loop on core 1 is never competed
  // with. Priority 1 is below taskNet's 3 and taskIO's 5: an alert being sent
  // always outranks a phone refreshing its screen, which is the correct order.
  xTaskCreatePinnedToCore(taskApi, "T_Api", API_TASK_STACK, NULL, 1, &hTaskApi, 0);

  apiRunning = true;                               // fully up
  diagLog("[API] listening on port %d", API_PORT);
}
