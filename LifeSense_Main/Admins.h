// =============================================================================
//  Admins.h - who may change the system. ONE list, for the app and Telegram.
//
//  THREE KINDS OF PERSON
//
//    owner   @geraldcipriano, compiled in below. Always an administrator, and
//            the only one who can remove an administrator. Cannot be removed.
//    admin   anyone on the list. Can change settings, rename and forget
//            modules, read and download any day of the diary, and appoint
//            further administrators.
//    user    everyone else who has the household password. Sees everything on
//            Home, can acknowledge an alert, sees Settings read-only and only
//            today's two charts on Data. The same split as manual 13.1 has
//            always drawn for Telegram: alerting is shared, control is not.
//
//  ONE LIST, TWO DOORS
//
//  An administrator is a Telegram @username plus a password. The app asks for
//  both at "Admin Login"; Telegram knows who is writing from the pairing map
//  (telegram.map binds each paired @username to its chat id), so a person on
//  this list is an administrator in both places without being set up twice.
//  Either door can appoint: "Add Admin and Password" in the app, /addadmin in
//  Telegram. Both call adminAdd() below.
//
//  WHY TELEGRAM NEEDS THE PAIRING MAP. The bot library hands the panel the
//  sender's FIRST NAME, not their @username (UniversalTelegramBot.cpp sets
//  from_name from from.first_name). So the only way to know that chat id
//  8740460159 is @geraldcipriano is the map pairing built. An administrator
//  who has never paired is an administrator in the app, and becomes one in
//  Telegram the moment they pair - which they need to anyway, to get alerts.
//
//  WHAT IS STORED. /admins.json on the panel's own flash, NOT config.json:
//  the Settings screen reads config.json, and every phone in the house would
//  otherwise be handed the list. Each password is stored as a SHA-256 of
//  "@username:password", never as the password itself, so reading the file
//  does not reveal anybody's password. It costs one library call - mbedTLS is
//  already on the panel for TLS.
//
//  WHAT IS NOT CLAIMED. This demonstrates designating administrators; it is
//  not a security design, and the manual says so. The app cannot prove that
//  the person typing @geraldcipriano owns that Telegram account; passwords
//  travel the way the household password already does; and the lockout after
//  five wrong attempts is kept by the app, so restarting it resets the count.
//  A product would confirm identity through Telegram itself and count failed
//  attempts on the panel.
//
//  ONE WRITER. The list lives in RAM and in the file. Only taskNet changes
//  it - Telegram and MQTT commands already run there, and the app's HTTP
//  requests are handed across by the handshake in Api.h, exactly as settings
//  writes are. taskApi reads it to check a password, so reads and writes both
//  take adminLock.
// =============================================================================

#pragma once
#include <Arduino.h>
#include <mbedtls/sha256.h>

// The owner. The username matches OWNER_CHAT_ID's account in Telegram. The
// password is only for the app's Admin Login - Telegram recognises the owner
// by chat id and never asks. It is written here in plain text on purpose, so
// that it can be looked up by reading this file; change it here and reflash.
#define OWNER_USERNAME "@geraldcipriano"
#define OWNER_PASS     "sunflower-72"

#define ADMINS_FILE "/admins.json"
#define MAX_ADMINS  8                      // plenty for one household

enum AdminRole : uint8_t { ROLE_USER = 0, ROLE_ADMIN = 1, ROLE_OWNER = 2 };

struct AdminEntry {
  String handle;                           // "@username", lower case
  String hash;                             // SHA-256 of "@username:password", hex
};

static AdminEntry admins[MAX_ADMINS];
static uint8_t adminCount = 0;
static SemaphoreHandle_t adminLock = NULL; // guards the two above

// "GeraldCipriano", " @geraldcipriano " -> "@geraldcipriano". Telegram
// usernames are case-insensitive, so the list is kept in one case.
static String adminNormalise(String h) {
  h.trim();
  h.toLowerCase();
  if (h.length() && h[0] != '@') h = "@" + h;
  return h;
}

// A Telegram username is 5 to 32 letters, digits and underscores. Checked so
// that a typo cannot become an administrator nobody can ever log in as.
static bool adminValidHandle(const String &h) {
  if (h.length() < 6 || h.length() > 33 || h[0] != '@') return false;
  for (size_t i = 1; i < h.length(); i++) {
    char c = h[i];
    if (!(isalnum((unsigned char)c) || c == '_')) return false;
  }
  return true;
}

static String adminHash(const String &handle, const String &pass) {
  String in = handle + ":" + pass;
  uint8_t out[32];
  mbedtls_sha256((const unsigned char *)in.c_str(), in.length(), out, 0);
  static const char hex[] = "0123456789abcdef";
  String s;
  s.reserve(64);
  for (uint8_t b : out) { s += hex[b >> 4]; s += hex[b & 15]; }
  return s;
}

// -----------------------------------------------------------------------------
//  Load the list. Called once from setup(), before any task starts.
// -----------------------------------------------------------------------------
static void adminBegin() {
  adminLock = xSemaphoreCreateMutex();
  adminCount = 0;
  if (!FS_TARGET.exists(ADMINS_FILE)) {
    diagLog("[ADMIN] no %s yet - the owner only", ADMINS_FILE);
    return;
  }
  File f = FS_TARGET.open(ADMINS_FILE, "r");
  JsonDocument doc;
  if (!f || deserializeJson(doc, f)) {
    if (f) f.close();
    diagLog("[ADMIN] %s unreadable - the owner only", ADMINS_FILE);
    return;
  }
  f.close();
  for (JsonObject a : doc["admins"].as<JsonArray>()) {
    if (adminCount >= MAX_ADMINS) break;
    String h = adminNormalise(a["user"] | "");
    String p = a["hash"] | "";
    if (!adminValidHandle(h) || p.length() != 64) continue;
    admins[adminCount++] = { h, p };
  }
  diagLog("[ADMIN] %u administrator(s) besides the owner", adminCount);
}

// Called with adminLock held.
static bool adminSaveLocked() {
  JsonDocument doc;
  JsonArray list = doc["admins"].to<JsonArray>();
  for (uint8_t i = 0; i < adminCount; i++) {
    JsonObject a = list.add<JsonObject>();
    a["user"] = admins[i].handle;
    a["hash"] = admins[i].hash;
  }
  return saveJson(ADMINS_FILE, doc);       // temp file then rename, as config is
}

// -----------------------------------------------------------------------------
//  Who is this? For the app, which sends a username and a password.
//  Safe from any task.
// -----------------------------------------------------------------------------
static AdminRole adminCheck(const String &user, const String &pass) {
  String h = adminNormalise(user);
  if (h.length() == 0 || pass.length() == 0) return ROLE_USER;
  if (h == OWNER_USERNAME && pass == OWNER_PASS) return ROLE_OWNER;

  String want = adminHash(h, pass);
  AdminRole r = ROLE_USER;
  if (adminLock && xSemaphoreTake(adminLock, pdMS_TO_TICKS(200)) == pdTRUE) {
    for (uint8_t i = 0; i < adminCount; i++) {
      if (admins[i].handle == h && admins[i].hash == want) { r = ROLE_ADMIN; break; }
    }
    xSemaphoreGive(adminLock);
  }
  return r;
}

// -----------------------------------------------------------------------------
//  Is this @username an administrator at all? For Telegram, which knows who
//  is writing but never has a password. Safe from any task.
// -----------------------------------------------------------------------------
static bool adminIsListed(const String &user) {
  String h = adminNormalise(user);
  if (h == OWNER_USERNAME) return true;
  bool found = false;
  if (adminLock && xSemaphoreTake(adminLock, pdMS_TO_TICKS(200)) == pdTRUE) {
    for (uint8_t i = 0; i < adminCount; i++) {
      if (admins[i].handle == h) { found = true; break; }
    }
    xSemaphoreGive(adminLock);
  }
  return found;
}

// -----------------------------------------------------------------------------
//  Appoint, or give an existing administrator a new password.
//  taskNet ONLY. Returns "" on success, or the reason in words.
// -----------------------------------------------------------------------------
static String adminAdd(const String &user, const String &pass) {
  String h = adminNormalise(user);
  if (!adminValidHandle(h)) return "that is not a Telegram username";
  if (h == OWNER_USERNAME)  return "the owner's password is set in the firmware";
  if (pass.length() < 4)    return "the password must be at least 4 characters";
  if (pass.indexOf(' ') >= 0) return "the password cannot contain spaces";

  if (!adminLock || xSemaphoreTake(adminLock, pdMS_TO_TICKS(500)) != pdTRUE) {
    return "the panel is busy, try again";
  }
  String hash = adminHash(h, pass);
  int8_t at = -1;
  for (uint8_t i = 0; i < adminCount; i++) if (admins[i].handle == h) at = i;
  if (at < 0 && adminCount >= MAX_ADMINS) {
    xSemaphoreGive(adminLock);
    return "the list is full";
  }
  if (at < 0) admins[adminCount++] = { h, hash };   // a new administrator
  else        admins[at].hash = hash;               // a new password
  bool saved = adminSaveLocked();
  xSemaphoreGive(adminLock);
  diagLog("[ADMIN] %s %s", h.c_str(), at < 0 ? "appointed" : "given a new password");
  return saved ? "" : "could not save the list";
}

// -----------------------------------------------------------------------------
//  Remove an administrator. taskNet ONLY, and the caller must be the owner -
//  checked by whoever calls this, since each door knows its caller its own way.
// -----------------------------------------------------------------------------
static String adminRemove(const String &user) {
  String h = adminNormalise(user);
  if (h == OWNER_USERNAME) return "the owner cannot be removed";
  if (!adminLock || xSemaphoreTake(adminLock, pdMS_TO_TICKS(500)) != pdTRUE) {
    return "the panel is busy, try again";
  }
  int8_t at = -1;
  for (uint8_t i = 0; i < adminCount; i++) if (admins[i].handle == h) at = i;
  if (at < 0) {
    xSemaphoreGive(adminLock);
    return "that person is not an administrator";
  }
  for (uint8_t i = at; i + 1 < adminCount; i++) admins[i] = admins[i + 1];
  adminCount--;
  admins[adminCount] = {};
  bool saved = adminSaveLocked();
  xSemaphoreGive(adminLock);
  diagLog("[ADMIN] %s removed", h.c_str());
  return saved ? "" : "could not save the list";
}

// The list as JSON, owner first: ["@geraldcipriano","@someone"]. Any task.
static String adminListJson() {
  String out = String("[\"") + OWNER_USERNAME + "\"";
  if (adminLock && xSemaphoreTake(adminLock, pdMS_TO_TICKS(200)) == pdTRUE) {
    for (uint8_t i = 0; i < adminCount; i++) out += ",\"" + admins[i].handle + "\"";
    xSemaphoreGive(adminLock);
  }
  return out + "]";
}

static const char *adminRoleName(AdminRole r) {
  return r == ROLE_OWNER ? "owner" : r == ROLE_ADMIN ? "admin" : "user";
}
