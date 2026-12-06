// =============================================================================
//  Storage.h
//
//  Parameter file management for the wall gateway.
//
//  DESIGN NOTE - why the config lives in internal flash, not on the SD card:
//  Config must survive an SD card failure. If the card corrupts or is removed,
//  the unit still needs to know its thresholds, its recipient list and who the
//  administrator is, so monitoring continues in a degraded state rather than
//  stopping. The SD card is reserved for append-only data instead: event logs,
//  and the Isolation Forest baseline records.
//
//  WHY FFat AND NOT LittleFS
//  The board is flashed with the "16M Flash (3MB APP/9.9MB FATFS)" partition
//  scheme, which allocates a FAT partition. LittleFS in the Arduino core mounts
//  a partition labelled "spiffs", which this scheme does not create. Changing
//  the scheme would reflash the whole layout and risk the OTA partition pair,
//  so FFat is used instead.
//
//  FAT is less resilient to power loss than LittleFS, but that matters little
//  here: config is written rarely - only when a setting is changed - and
//  saveJson() below writes atomically, which covers the failure FAT is weak
//  against.
//
//  RECIPIENT LISTS ARE NOT HERE. They live in Users.h as plain-text .usr files,
//  so a family member can edit them without touching JSON.
//
//  REQUIRES: ArduinoJson (v7.x) - install via Library Manager
// =============================================================================

#pragma once
#include <Arduino.h>
#include <ArduinoJson.h>
#include <FFat.h>

// ---- Storage backend --------------------------------------------------------
// Used by Users.h as well, so both share one filesystem definition.
#define FS_TARGET FFat

#define CONFIG_PATH "/config.json"       // the parameter file

// Kept in RAM so reads are fast and never touch flash. Written back only when
// something actually changes.
static JsonDocument cfgDoc;              // holds config.json


// -----------------------------------------------------------------------------
//  Mount the filesystem. Call once in setup(), before anything else.
// -----------------------------------------------------------------------------
static bool storageBegin() {
  // 'true' formats the partition automatically if it has never been used.
  if (!FS_TARGET.begin(true)) {          // mount, formatting on first run
    diagLog("[FS] mount failed"); // nothing else will work without this
    return false;                        // caller should treat this as fatal
  }
  diagLog("[FS] mounted");                         // confirm on the serial monitor
  return true;                           // ready to read files
}


// -----------------------------------------------------------------------------
//  Load a JSON file into a document. Returns false if missing or malformed.
// -----------------------------------------------------------------------------
static bool loadJson(const char *path, JsonDocument &doc) {
  File f = FS_TARGET.open(path, "r");    // open for reading
  if (!f) {                              // file does not exist yet
    diagLog("[FS] %s not found", path);
    return false;                        // caller will write defaults
  }
  DeserializationError err = deserializeJson(doc, f);  // parse the file
  f.close();                             // always close, even on error
  if (err) {                             // malformed JSON
    diagLog("[FS] %s parse error: %s", path, err.c_str());
    return false;                        // do not run on a half-parsed config
  }
  diagLog("[FS] loaded %s", path);
  return true;                           // document is ready to use
}


// -----------------------------------------------------------------------------
//  Write a document back to its file.
//
//  SAFETY: writes to a temporary file first, then renames. A power cut during
//  the write therefore leaves the old file intact rather than a truncated one.
//  Losing the config to a brownout mid-write would be a bad failure for a
//  safety device.
// -----------------------------------------------------------------------------
static bool saveJson(const char *path, JsonDocument &doc) {
  String tmp = String(path) + ".tmp";    // temporary file alongside the real one

  File f = FS_TARGET.open(tmp.c_str(), "w");  // open the temp file for writing
  if (!f) {                              // could not create it
    diagLog("[FS] cannot write %s", tmp.c_str());
    return false;                        // leave the existing file untouched
  }
  if (serializeJsonPretty(doc, f) == 0) {     // write formatted JSON
    f.close();                           // close before bailing out
    diagLog("[FS] serialize failed");
    return false;                        // again, the original file is safe
  }
  f.close();                             // flush and close the temp file

  FS_TARGET.remove(path);                // remove the old file
  FS_TARGET.rename(tmp.c_str(), path);   // swap the new one into place
  diagLog("[FS] saved %s", path);
  return true;                           // done
}


// -----------------------------------------------------------------------------
//  CONFIG ACCESSORS
//
//  Always read through these rather than touching cfgDoc directly. Each takes a
//  fallback value used when the key is missing, so a partially-written config
//  file can never leave a threshold undefined.
//
//  Path form is "section.key", e.g. "heat.warn_index".
// -----------------------------------------------------------------------------
static JsonVariant cfgLookup(const String &path) {
  int dot = path.indexOf('.');           // find the section separator
  if (dot < 0) return cfgDoc[path];      // no dot: treat as a top-level key
  String section = path.substring(0, dot);      // text before the dot
  String key = path.substring(dot + 1);         // text after the dot
  return cfgDoc[section][key];           // two-level lookup
}

static float cfgFloat(const String &path, float fallback) {
  JsonVariant v = cfgLookup(path);       // find the value
  return v.isNull() ? fallback : v.as<float>();  // fallback if absent
}

static int cfgInt(const String &path, int fallback) {
  JsonVariant v = cfgLookup(path);       // find the value
  return v.isNull() ? fallback : v.as<int>();    // fallback if absent
}

static bool cfgBool(const String &path, bool fallback) {
  JsonVariant v = cfgLookup(path);       // find the value
  return v.isNull() ? fallback : v.as<bool>();   // fallback if absent
}

static String cfgStr(const String &path, const String &fallback) {
  JsonVariant v = cfgLookup(path);       // find the value
  return v.isNull() ? fallback : v.as<String>(); // fallback if absent
}


// -----------------------------------------------------------------------------
//  Batched writes. A menu preset changes three values at once; writing flash
//  three times for one button press is wasteful. Set cfgDefer, make the
//  changes, then cfgFlush() once.
// -----------------------------------------------------------------------------
static bool cfgDefer = false;            // true while a batch of changes is in flight
static bool cfgDirty = false;            // something changed and needs writing

static bool cfgFlush() {                 // write once at the end of a batch
  if (!cfgDirty) return true;            // nothing to do
  cfgDirty = false;                      // clear first
  return saveJson(CONFIG_PATH, cfgDoc);  // one write
}


// -----------------------------------------------------------------------------
//  Change one config value at runtime, then persist it.
//
//  The value arrives from Telegram as text, so the type is worked out by
//  inspecting it: "true"/"false" become boolean, anything numeric becomes a
//  number, everything else stays a string. This keeps the menu simple.
// -----------------------------------------------------------------------------
static bool cfgSet(const String &path, const String &value) {
  int dot = path.indexOf('.');           // split section from key
  if (dot < 0) return false;             // require the "section.key" form
  String section = path.substring(0, dot);      // e.g. "heat"
  String key = path.substring(dot + 1);         // e.g. "warn_index"

  // Refuse to create new keys. Only existing parameters may be changed, so a
  // typo produces an error rather than a silently ignored setting.
  if (cfgDoc[section][key].isNull()) return false;

  // STORE THE VALUE AS THE TYPE THE SETTING ALREADY HAS.
  //
  // This used to guess the type from the text instead, and the guess was wrong
  // for exactly one setting that matters: system.admin_id. A Telegram chat id
  // is a ten-digit number, so the old code took the "looks numeric, has no
  // decimal point" branch and did `= (int)num`. int is 32 bits on this chip, so
  // any chat id above 2,147,483,647 - which is most of them - was saturated to
  // INT32_MAX on the way IN. isAdmin() then compared the real chat id against
  // "2147483647", never matched, and the appointment silently did nothing.
  //
  // cfgSet() already refuses to create keys that do not exist, so the setting
  // always has a type to preserve. admin_id, wifi.ssid and wifi.pass default to
  // "" and are therefore strings; thresholds are numbers; switches are bools.
  // Honouring that removes the guess entirely.
  JsonVariant cur = cfgDoc[section][key];             // what it is today

  if (cur.is<bool>()) {                               // a switch
    // Accept the words a person would type as well as the JSON literals.
    cfgDoc[section][key] = (value == "true" || value == "1" ||
                            value == "yes"  || value == "on");
  } else if (cur.is<const char *>()) {                // a text setting
    cfgDoc[section][key] = value;                     // keep every digit, verbatim
  } else if (cur.is<int>() || cur.is<long>()) {       // a whole number
    char *endInt;                                     // strtoll writes here
    long long whole = strtoll(value.c_str(), &endInt, 10);      // 64-bit parse
    if (*endInt != '\0' || endInt == value.c_str()) return false;   // not a number
    // Refuse rather than saturate. A threshold that silently becomes
    // 2147483647 is worse than a value the menu says it would not accept.
    if (whole < INT32_MIN || whole > INT32_MAX) {
      diagLog("[CFG] %s.%s rejected: %s does not fit in 32 bits",
              section.c_str(), key.c_str(), value.c_str());
      return false;                                   // the menu re-prompts
    }
    cfgDoc[section][key] = (int32_t)whole;            // safe, in range
  } else {                                            // a decimal number
    char *endNum;                                     // strtod writes here
    double num = strtod(value.c_str(), &endNum);      // parse it
    if (*endNum != '\0' || endNum == value.c_str()) return false;   // not a number
    cfgDoc[section][key] = (float)num;                // store as written
  }
  if (!cfgDefer) return saveJson(CONFIG_PATH, cfgDoc);   // persist immediately
  cfgDirty = true;                                       // batched caller will save
  return true;                                           // value is live in RAM already
}


// -----------------------------------------------------------------------------
//  Render one config section as readable text for Telegram.
// -----------------------------------------------------------------------------
static String cfgShow(const String &section) {
  String out;                                    // accumulates the reply

  if (section.length() == 0) {                   // no section given: list them
    out = "*Sections*\n";                        // header
    for (JsonPair kv : cfgDoc.as<JsonObject>()) {          // walk top level
      String name = kv.key().c_str();            // section name
      if (name.startsWith("_")) continue;        // skip comment keys
      out += "  `" + name + "`\n";               // one per line
    }
    out += "\nUse `/get <section>` to see values.";
    return out;                                  // done
  }

  JsonObject obj = cfgDoc[section];              // fetch the section
  if (obj.isNull()) return "No such section: " + section;  // typo guard

  out = "*" + section + "*\n";                   // section header
  for (JsonPair kv : obj) {                      // walk its keys
    String key = kv.key().c_str();               // key name
    if (key.startsWith("_")) continue;           // skip notes and comments
    out += "`" + key + "` = " + kv.value().as<String>() + "\n";  // key = value
  }
  return out;                                    // formatted for Telegram
}


// -----------------------------------------------------------------------------
//  Write a default config on first run, so the device is usable out of the box.
//  Only called when the file is missing or corrupt.
// -----------------------------------------------------------------------------
static void cfgFillDefaults(JsonDocument &doc) {
  doc.clear();                                       // start from empty
  doc["system"]["site_name"] = "Home";            // shown in alerts
  doc["system"]["person_name"] = "the resident";  // used in alert wording
  doc["system"]["timezone_offset"] = 8;           // Philippines, UTC+8
  // The resident's own number, so that "Call now" on an alert screen has
  // something to dial. Stored as TEXT, never a number: a Philippine mobile
  // number begins with a zero, and any numeric type would eat it.
  doc["system"]["person_phone"] = "";             // e.g. 09171234567
  // There used to be a system.admin_id here: ONE second administrator, by chat
  // id. Administrators are now a list shared by the app and Telegram, kept in
  // its own file - see Admins.h - and cfgRepairTypes() removes the old key.
  // Wi-Fi credentials live here, not in the sketch. Empty means "fall back to
  // the compiled constants", so an un-provisioned unit behaves exactly as it
  // did before. Set them from a phone - see Provision.h.
  doc["wifi"]["ssid"] = "";                       // set via the setup portal
  doc["wifi"]["pass"] = "";                       // never shown back on screen
  doc["fall"]["enabled"] = true;                  // safety on by default
  doc["fall"]["confirm_seconds"] = 5;             // C1001 confirmation delay
  doc["inactivity"]["enabled"] = true;            // deterministic rule
  doc["inactivity"]["warn_minutes"] = 120;        // 2 hours
  doc["inactivity"]["urgent_minutes"] = 240;      // 4 hours
  // Door alerting. OFF by default - most households do not want to be messaged
  // every time the door opens. Turned on for a resident at risk of wandering,
  // where an opened door with nobody detected inside is the thing that matters.
  doc["door"]["alert_enabled"] = false;           // opt in per household
  doc["door"]["alert_level"] = 2;                 // 2 = warning, so SMS goes too
  doc["door"]["alert_gap_minutes"] = 5;           // do not repeat inside this
  doc["heat"]["enabled"] = true;                  // heat index monitoring
  doc["heat"]["warn_index"] = 32.0;               // PAGASA-aligned
  doc["heat"]["urgent_index"] = 36.0;             // escalate
  doc["heat"]["emergency_index"] = 42.0;          // PAGASA Danger
  doc["alerts"]["escalate_seconds"] = 120;        // repeat interval
  doc["alerts"]["max_repeats"] = 4;               // resends, when resend is on
  doc["alerts"]["resend"] = false;                // resend unanswered alarms? off by default
  doc["alerts"]["beep_seconds"] = 120;            // the fall tone, then silence (light stays red)
  doc["alerts"]["heartbeat_minutes"] = 30;        // liveness ping
  doc["alerts"]["sms_fallback"] = true;           // master switch for SMS
  doc["alerts"]["sms_min_level"] = 2;             // 1 = everything, 2 = warnings up, 3 = emergencies only
  doc["ac"]["min_amps"] = 0.5;                    // below this is noise, not an appliance
  doc["ac"]["noise_counts"] = 4.0;                // reading with nothing flowing
  doc["ac"]["counts_per_amp"] = 100.0;            // from calibration, see sheet 5
  doc["voice"]["volume"] = 25;                    // 0-30, clips are normalised
  doc["logging"]["snapshot_seconds"] = 60;        // 20 during a compressed run
  doc["zeroui"]["enabled"] = true;                // voice and light
  doc["zeroui"]["response_window_seconds"] = 60;  // wait before escalating
  // The phone app's way in. See Api.h for what each of these does and, more
  // importantly, what api.key does NOT do - it is a shared secret, not
  // encryption, and the difference matters once the panel is reachable from
  // outside the house.
  // The password the app asks for, once, on a first launch. Set out of the
  // box rather than empty: the panel also sits on the household or school
  // Wi-Fi, and on a network like that "anyone local is trusted" is not a
  // safe default. Same word as the access point's own password so there is
  // one thing to remember. Changed from Telegram (/set api.key) - NOT from the
  // app, whose Password row only says whether one is set: changing it there
  // would lock out the very phone making the change.
  doc["api"]["key"] = "lifesense";
  doc["api"]["ap_enabled"] = true;                   // the panel's own Wi-Fi
  doc["api"]["ap_name"] = "LifeSense-Panel";         // what the family looks for
  doc["api"]["ap_pass"] = "lifesense";               // WPA2 needs 8 characters
  // How many phones may be joined to the panel at once. The Arduino default
  // is FOUR, which is fine for a household and not enough for a defence
  // panel passing phones around. Config rather than a constant so it can be
  // raised on the day without a reflash.
  doc["api"]["ap_max_clients"] = 8;                  // driver ceiling is 10

  // ---- the way in from outside the house, when the phone is not near ------
  //
  // OFF BY DEFAULT, and that is the point. With this clear the panel behaves
  // exactly as it did before any of this existed - one comparison per pass and
  // nothing else. It is turned on deliberately, and it can be turned off again
  // in one setting if it ever misbehaves.
  doc["api"]["mqtt_enabled"] = false;                // opt in
  doc["api"]["mqtt_host"] = "";                      // e.g. abc123.s1.eu.hivemq.cloud
  doc["api"]["mqtt_port"] = 8883;                    // MQTT over TLS
  doc["api"]["mqtt_user"] = "";                      // a PUBLISH-ONLY credential
  doc["api"]["mqtt_pass"] = "";                      // never the app's credential
  doc["api"]["mqtt_topic"] = "";                     // set per panel, and secret
  // How often to publish when nothing is happening. Anything that changes -
  // an alert, a door, a power cut - publishes at once regardless, so this is
  // the heartbeat rather than the latency of anything that matters.
  //
  // Fifteen seconds is the floor. Each publish is a TLS handshake that
  // allocates and frees 45 KB, and four of those a minute is churn this panel
  // has to survive for ten unattended days.
  doc["api"]["mqtt_seconds"] = 30;                   // floor is 15
}

// -----------------------------------------------------------------------------
//  Write a default config on first run, so the device is usable out of the box.
//  Only called when the file is missing or corrupt.
// -----------------------------------------------------------------------------
static void writeDefaultConfig() {
  cfgFillDefaults(cfgDoc);                           // the list above
  saveJson(CONFIG_PATH, cfgDoc);                     // write it out
}


// -----------------------------------------------------------------------------
//  ADD SETTINGS THAT A NEWER BUILD KNOWS ABOUT AND THE STORED FILE DOES NOT.
//
//  writeDefaultConfig() only runs when config.json is missing entirely, so a
//  panel that has been running since before a feature existed has never seen
//  that feature's settings - and cfgSet() deliberately refuses to CREATE keys,
//  so neither the menu nor the app can add them. The setting is simply
//  unreachable, and the only symptom is a flat refusal with no explanation.
//
//  This was hand-written twice, once for the ac section and once for
//  system.admin_id, and it was missed the third time: the whole api section,
//  including api.key, was invisible on this panel until the refusal was traced
//  back here. Doing it from the defaults means there is no fourth time.
//
//  It only ADDS. A key already present keeps its stored value whatever that
//  value is, because the household's own settings must survive an update - and
//  a key whose TYPE is wrong is a different problem, handled below.
// -----------------------------------------------------------------------------
static bool cfgAddMissingKeys() {
  JsonDocument def;                                  // what this build knows of
  cfgFillDefaults(def);                              // the single source

  bool changed = false;                              // anything to save?

  for (JsonPair section : def.as<JsonObject>()) {    // every group
    const char *sec = section.key().c_str();         // e.g. "api"
    for (JsonPair entry : section.value().as<JsonObject>()) {
      const char *key = entry.key().c_str();         // e.g. "key"
      if (!cfgDoc[sec][key].isNull()) continue;      // already there, leave it
      cfgDoc[sec][key] = entry.value();              // adopt the default
      diagLog("[CFG] added %s.%s (new in this build)", sec, key);
      changed = true;                                // needs writing out
    }
  }

  if (changed) saveJson(CONFIG_PATH, cfgDoc);        // one write, not one per key
  return changed;                                    // so the caller can log it
}


// -----------------------------------------------------------------------------
//  REPAIR SETTINGS THAT WERE STORED AS THE WRONG TYPE.
//
//  cfgSet() stores a value as the type the setting already has, which is what
//  stops a ten-digit chat id being truncated. But it can only preserve the type
//  it finds, and an older build guessed the type from the text instead. A file
//  written by that build carries the guess forever, because defaults are only
//  written when the file is missing entirely.
//
//  Two of those guesses were found on the bench panel on 21 September 2026, and
//  neither announced itself:
//
//    door.alert_enabled was the STRING "True" rather than the boolean true.
//    ArduinoJson converts any non-empty string to true, so the wandering watch
//    was permanently on and could not be switched off - writing "false" simply
//    stored the string "false", which also converts to true. A switch that
//    cannot be turned off is worse than one that does not work, because it
//    looks like it worked.
//
//    system.admin_id was the INTEGER 2147483647, the saturated remains of a
//    chat id from before that bug was fixed. isAdmin() compares it as text, so
//    it matched nobody - and because cfgSet() now honours the stored integer
//    type, setting a real chat id was REFUSED for not fitting in 32 bits. The
//    appointment could never be repaired from the menu.
//
//  Only two classes are repaired, and deliberately only two. A default that is
//  a boolean or a string carries meaning that JSON records faithfully, so a
//  mismatch there is always a fault. Whole numbers and decimals are NOT
//  compared, because JSON does not distinguish 38 from 38.0 and "repairing"
//  that would rewrite the file on every boot for no gain.
//
//  Values are converted, not discarded. admin_id becomes the string
//  "2147483647" - still the wrong id, but now a string, so the menu can finally
//  replace it with a real one.
// -----------------------------------------------------------------------------
static bool cfgRepairTypes() {
  JsonDocument def;                                  // what each setting SHOULD be
  cfgFillDefaults(def);                              // same list, fresh copy

  bool changed = false;                              // anything to save?

  for (JsonPair section : def.as<JsonObject>()) {    // every group
    const char *sec = section.key().c_str();         // e.g. "door"
    for (JsonPair entry : section.value().as<JsonObject>()) {
      const char *key = entry.key().c_str();         // e.g. "alert_enabled"
      JsonVariant want = entry.value();              // the default
      JsonVariant have = cfgDoc[sec][key];           // what is stored
      if (have.isNull()) continue;                   // missing keys are handled elsewhere

      if (want.is<bool>() && !have.is<bool>()) {
        // Accept the words a person would type, exactly as cfgSet() does, so a
        // string written by the old menu means here what it meant there.
        String t = have.as<String>();                // whatever it was
        t.toLowerCase();                             // "True" and "true" alike
        bool v = (t == "true" || t == "1" || t == "yes" || t == "on");
        cfgDoc[sec][key] = v;                        // store it as a boolean
        diagLog("[CFG] repaired %s.%s: was the text \"%s\", now %s",
                sec, key, have.as<String>().c_str(), v ? "true" : "false");
        changed = true;                              // needs writing out
      } else if (want.is<const char *>() && !have.is<const char *>()) {
        String v = have.as<String>();                // keep every digit
        diagLog("[CFG] repaired %s.%s: was a number, now the text \"%s\"",
                sec, key, v.c_str());
        cfgDoc[sec][key] = v;                        // store it as text
        changed = true;                              // needs writing out
      }
    }
  }

  // ---------------------------------------------------------------------------
  //  AND ONE KEY THAT IS RETIRED RATHER THAN REPAIRED.
  //
  //  system.admin_id named a single second administrator by chat id. That job
  //  now belongs to the administrator list in Admins.h, which the app and
  //  Telegram share. Left in place it would still appear in the Settings
  //  screen and the Telegram menu as something that looks settable and does
  //  nothing - the worst kind of setting. So it is taken out of the file.
  //
  //  (It was also where the saturation bug left its fingerprint: 2147483647,
  //  INT32_MAX exactly, which the old cfgSet() made of any chat id above it.
  //  Removing the key removes that too.)
  // ---------------------------------------------------------------------------
  if (!cfgDoc["system"]["admin_id"].isNull()) {
    cfgDoc["system"].remove("admin_id");
    diagLog("[CFG] system.admin_id retired - administrators are now a list "
            "shared with the app (Admins.h)");
    changed = true;                                 // needs writing out
  }

  if (changed) saveJson(CONFIG_PATH, cfgDoc);        // one write, not one per key
  return changed;                                    // so the caller can log it
}