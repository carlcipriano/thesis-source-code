// =============================================================================
//  Users.h
//
//  Recipient lists in plain text, so a family member can edit them in Notepad.
//
//  FILES
//    /telegram.usr   one @username per line   (hand-edited)
//    /sms.usr        one mobile number per line (hand-edited)
//    /telegram.map   @username=chat_id         (auto-generated, do not edit)
//
//  WHY THE .map FILE EXISTS
//  The Telegram Bot API can only send to a numeric chat id. There is no way to
//  look up a @username, and Telegram deliberately requires a person to message
//  the bot before the bot may message them. So a username alone cannot receive
//  anything.
//
//  The pairing flow keeps the friendly file format anyway:
//    1. Admin adds  @geraldcipriano  to telegram.usr
//    2. Gerald messages the bot:  /pair @geraldcipriano
//    3. The bot checks the allow-list, binds his chat id, writes telegram.map
//    4. He receives alerts from then on, permanently
//
//  LINE FORMAT (both .usr files)
//    Blank lines and lines beginning with # are ignored.
//    An optional number after the entry sets the minimum alert level:
//      1 = everything      2 = warnings and emergencies      3 = emergencies only
//    Default is 2 when no number is given.
// =============================================================================

#pragma once
#include <Arduino.h>
#include "Storage.h"                     // for FS_TARGET

#define TELEGRAM_USR "/telegram.usr"     // hand-edited allow-list
#define SMS_USR      "/sms.usr"          // hand-edited phone list
#define TELEGRAM_MAP "/telegram.map"     // auto-generated username -> chat id

#define MAX_USERS 16                     // sane cap for a household

// One parsed recipient.
struct Recipient {
  String handle;      // "@geraldcipriano" or "09635551234"
  String chatId;      // resolved chat id; empty until paired (Telegram only)
  uint8_t minLevel;   // 1, 2 or 3
  bool paired;        // true once a chat id is known
};

static Recipient tgUsers[MAX_USERS];     // Telegram recipients
static uint8_t tgCount = 0;              // how many are loaded
static Recipient smsUsers[MAX_USERS];    // SMS recipients
static uint8_t smsCount = 0;             // how many are loaded
static uint32_t usersVersion = 0;        // bumped on every load, so the app's copy follows


// -----------------------------------------------------------------------------
//  Normalise a Philippine mobile number to international format.
//
//  The GSM module wants +63..., but people naturally write 09... So accept both
//  and store whichever the user typed, converting only at send time.
// -----------------------------------------------------------------------------
static String normaliseMobile(const String &raw) {
  String s;                                        // cleaned digits
  for (unsigned i = 0; i < raw.length(); i++) {    // strip spaces and dashes
    char c = raw[i];                               // current character
    if (isdigit(c) || c == '+') s += c;            // keep digits and the plus
  }
  if (s.startsWith("09") && s.length() == 11) {    // local format 09xxxxxxxxx
    return "+63" + s.substring(1);                 // becomes +639xxxxxxxxx
  }
  if (s.startsWith("9") && s.length() == 10) {     // sometimes typed without 0
    return "+63" + s;                              // becomes +639xxxxxxxxx
  }
  return s;                                        // already international
}


// -----------------------------------------------------------------------------
//  Parse one line of a .usr file into a Recipient.
//  Returns false for blank lines and comments.
// -----------------------------------------------------------------------------
static bool parseUsrLine(String line, Recipient &out) {
  line.trim();                                     // remove stray whitespace
  if (line.length() == 0) return false;            // blank line
  if (line.startsWith("#")) return false;          // comment line

  int sp = line.indexOf(' ');                      // optional level separator
  if (sp > 0) {                                    // a level was supplied
    out.handle = line.substring(0, sp);            // text before the space
    String lvl = line.substring(sp + 1);           // text after it
    lvl.trim();                                    // tidy
    int v = lvl.toInt();                           // parse the number
    out.minLevel = (v >= 1 && v <= 3) ? v : 2;     // clamp, default 2
  } else {                                         // no level given
    out.handle = line;                             // whole line is the handle
    out.minLevel = 2;                              // default: warnings and up
  }
  out.chatId = "";                                 // filled in by pairing
  out.paired = false;                              // not yet resolved
  return true;                                     // valid entry
}


// -----------------------------------------------------------------------------
//  Load a .usr file into an array. Creates the file with a header if missing,
//  so a fresh device explains its own format rather than failing silently.
// -----------------------------------------------------------------------------
static uint8_t loadUsrFile(const char *path, Recipient *arr, const char *header) {
  if (!FS_TARGET.exists(path)) {                   // first run
    File nf = FS_TARGET.open(path, "w");           // create it
    if (nf) {                                      // opened successfully
      nf.print(header);                            // write the explanation
      nf.close();                                  // done
      diagLog("[USR] created %s", path);           // log
    }
    return 0;                                      // no recipients yet
  }

  File f = FS_TARGET.open(path, "r");              // open for reading
  if (!f) return 0;                                // could not open

  uint8_t n = 0;                                   // how many parsed
  while (f.available() && n < MAX_USERS) {         // read line by line
    String line = f.readStringUntil('\n');         // one line
    if (parseUsrLine(line, arr[n])) n++;           // keep it if valid
  }
  f.close();                                       // release the handle
  diagLog("[USR] %s: %d entries", path, n);
  return n;                                        // count loaded
}


// -----------------------------------------------------------------------------
//  Load the username -> chat id bindings and apply them to the Telegram list.
// -----------------------------------------------------------------------------
static void loadTelegramMap() {
  if (!FS_TARGET.exists(TELEGRAM_MAP)) return;     // nobody has paired yet

  File f = FS_TARGET.open(TELEGRAM_MAP, "r");      // open the map
  if (!f) return;                                  // could not open

  while (f.available()) {                          // read line by line
    String line = f.readStringUntil('\n');         // one binding
    line.trim();                                   // tidy
    int eq = line.indexOf('=');                    // separator
    if (eq < 1) continue;                          // malformed, skip

    String handle = line.substring(0, eq);         // @username
    String id = line.substring(eq + 1);            // chat id
    handle.trim(); id.trim();                      // tidy both

    for (uint8_t i = 0; i < tgCount; i++) {        // find the matching entry
      if (tgUsers[i].handle.equalsIgnoreCase(handle)) {   // usernames are case-insensitive
        tgUsers[i].chatId = id;                    // bind it
        tgUsers[i].paired = true;                  // now reachable
        break;                                     // done with this line
      }
    }
  }
  f.close();                                       // release the handle
}


// -----------------------------------------------------------------------------
//  Append one binding to the map file.
// -----------------------------------------------------------------------------
static bool saveTelegramBinding(const String &handle, const String &chatId) {
  File f = FS_TARGET.open(TELEGRAM_MAP, "a");      // append mode
  if (!f) return false;                            // could not open
  f.println(handle + "=" + chatId);                // one binding per line
  f.close();                                       // flush
  diagLog("[USR] paired %s -> %s", handle.c_str(), chatId.c_str());
  return true;                                     // saved
}


// -----------------------------------------------------------------------------
//  Load everything. Call once in setup(), after storageBegin().
// -----------------------------------------------------------------------------
static void usersLoad() {
  const char *tgHeader =
    "# Telegram recipients - one @username per line.\n"
    "#\n"
    "# After adding a name here, that person must message the bot once with:\n"
    "#     /pair @theirusername\n"
    "# This is a one-time step. Telegram does not allow bots to message someone\n"
    "# who has never contacted them.\n"
    "#\n"
    "# Optional number after the name sets what they receive:\n"
    "#   1 = everything   2 = warnings and emergencies   3 = emergencies only\n"
    "# Leave it out and they get 2.\n"
    "#\n"
    "# Example:\n"
    "#   @geraldcipriano 1\n"
    "#   @hildabalaoro 3\n"
    "\n";

  const char *smsHeader =
    "# SMS recipients - one mobile number per line.\n"
    "#\n"
    "# Write them however is natural: 09171234567 or +639171234567.\n"
    "# No pairing step is needed for SMS.\n"
    "#\n"
    "# Optional number after the number sets what they receive:\n"
    "#   1 = everything   2 = warnings and emergencies   3 = emergencies only\n"
    "# Leave it out and they get 2.\n"
    "#\n"
    "# Example:\n"
    "#   09635551234 1\n"
    "#   09191112222 3\n"
    "\n";

  tgCount = loadUsrFile(TELEGRAM_USR, tgUsers, tgHeader);   // Telegram list
  smsCount = loadUsrFile(SMS_USR, smsUsers, smsHeader);     // SMS list
  loadTelegramMap();                                        // apply bindings
  usersVersion++;                                           // the app's copy is now old
}


// -----------------------------------------------------------------------------
//  Pairing. Called when someone sends /pair @theirusername.
//
//  Returns:
//     1 = paired successfully
//     0 = that username is not in telegram.usr
//    -1 = already paired to a different chat id
// -----------------------------------------------------------------------------
static int userPair(const String &handle, const String &chatId) {
  for (uint8_t i = 0; i < tgCount; i++) {                   // search the list
    if (!tgUsers[i].handle.equalsIgnoreCase(handle)) continue;   // not this one

    if (tgUsers[i].paired && tgUsers[i].chatId != chatId) {
      return -1;                                            // claimed by someone else
    }
    tgUsers[i].chatId = chatId;                             // bind
    tgUsers[i].paired = true;                               // reachable now
    saveTelegramBinding(handle, chatId);                    // persist
    return 1;                                               // success
  }
  return 0;                                                 // not on the list
}


// -----------------------------------------------------------------------------
//  Is this chat id a known, paired recipient?
// -----------------------------------------------------------------------------
static bool isKnownChat(const String &chatId) {
  for (uint8_t i = 0; i < tgCount; i++) {                   // walk the list
    if (tgUsers[i].paired && tgUsers[i].chatId == chatId)   // match
      return true;                                          // yes
  }
  return false;                                             // unknown
}

// Display name for a chat id, for use in acknowledgement messages.
static String handleForChat(const String &chatId) {
  for (uint8_t i = 0; i < tgCount; i++) {                   // walk the list
    if (tgUsers[i].paired && tgUsers[i].chatId == chatId)   // match
      return tgUsers[i].handle;                             // their @name
  }
  return "someone";                                         // fallback
}


// -----------------------------------------------------------------------------
//  Append a line to a .usr file, so recipients can be added over Telegram as
//  well as by editing the file directly.
// -----------------------------------------------------------------------------
static bool usrAppend(const char *path, const String &entry, uint8_t level) {
  File f = FS_TARGET.open(path, "a");              // append mode
  if (!f) return false;                            // could not open
  f.println(entry + " " + String(level));          // handle then level
  f.close();                                       // flush
  return true;                                     // saved
}


// -----------------------------------------------------------------------------
//  Rewrite a .usr file without one entry. Used by the removal command.
//  Comment lines are preserved so the file keeps explaining itself.
// -----------------------------------------------------------------------------
static bool usrRemove(const char *path, const String &entry) {
  File in = FS_TARGET.open(path, "r");             // read the current file
  if (!in) return false;                           // nothing to do

  String keep;                                     // rebuilt contents
  bool found = false;                              // did we match anything

  while (in.available()) {                         // walk every line
    String line = in.readStringUntil('\n');        // one line
    String probe = line;                           // copy for testing
    probe.trim();                                  // tidy the copy

    int sp = probe.indexOf(' ');                   // strip any level suffix
    String handle = (sp > 0) ? probe.substring(0, sp) : probe;

    if (!probe.startsWith("#") && handle.equalsIgnoreCase(entry)) {
      found = true;                                // drop this line
      continue;                                    // do not copy it across
    }
    keep += line + "\n";                           // keep everything else
  }
  in.close();                                      // done reading

  if (!found) return false;                        // entry was not present

  File out = FS_TARGET.open(path, "w");            // truncate and rewrite
  if (!out) return false;                          // could not open
  out.print(keep);                                 // write the kept lines
  out.close();                                     // flush
  return true;                                     // removed
}


// -----------------------------------------------------------------------------
//  Render both lists for Telegram, showing pairing state clearly.
// -----------------------------------------------------------------------------
static String usersShow() {
  String out = "*Telegram recipients*\n";                       // header
  if (tgCount == 0) out += "_none yet_\n";                      // empty list
  for (uint8_t i = 0; i < tgCount; i++) {                       // each entry
    out += tgUsers[i].handle;                                   // @username
    out += " (level " + String(tgUsers[i].minLevel) + ")";      // threshold
    out += tgUsers[i].paired ? " ✅\n" : " ⚠️ _not paired_\n";   // state
  }

  out += "\n*SMS recipients*\n";                                // header
  if (smsCount == 0) out += "_none yet_\n";                     // empty list
  for (uint8_t i = 0; i < smsCount; i++) {                      // each entry
    out += smsUsers[i].handle;                                  // number
    out += " (level " + String(smsUsers[i].minLevel) + ")\n";   // threshold
  }

  // Explain the warning symbol rather than leaving it mysterious.
  bool anyUnpaired = false;                                     // scan for it
  for (uint8_t i = 0; i < tgCount; i++)                         // check each
    if (!tgUsers[i].paired) anyUnpaired = true;                 // found one
  if (anyUnpaired) {
    out += "\n⚠️ _Unpaired people cannot receive alerts yet._\n";
    out += "_They must message this bot once with_ `/pair @theirname`";
  }
  return out;                                                   // formatted
}


// =============================================================================
//  ADD, REMOVE AND LIST - ONE WAY FOR EVERYONE
//
//  The Telegram menu, the app near the panel and the app through the relay all
//  come here (22 Oct), so the three can never disagree about what a valid entry
//  is. These write FFat, so they are taskNet's alone - the app's requests are
//  handed over to it, exactly as a settings change is.
//
//  Each returns "" on success, or the reason in words, which the app shows.
// =============================================================================

// A Telegram username: @ plus 5-32 letters, digits or underscores. The same
// rule the administrator list uses.
static bool usrValidTelegram(const String &h) {
  if (h.length() < 6 || h.length() > 33 || h[0] != '@') return false;
  for (unsigned i = 1; i < h.length(); i++) {
    char c = h[i];
    if (!isalnum((unsigned char)c) && c != '_') return false;
  }
  return true;
}

// Add one recipient at a level (1 everything, 2 important, 3 emergencies).
// A word or an @name is a Telegram username; anything else is a mobile number.
static String recipientAdd(String who, int level) {
  who.trim();
  if (level < 1 || level > 3) return "level must be 1, 2 or 3";
  if (who.length() == 0) return "nothing to add";

  const bool isTg = who.startsWith("@") || isalpha((unsigned char)who[0]);
  if (isTg) {
    if (!who.startsWith("@")) who = "@" + who;              // be forgiving
    if (!usrValidTelegram(who)) return "that does not look like a Telegram username";
    for (uint8_t i = 0; i < tgCount; i++)
      if (tgUsers[i].handle.equalsIgnoreCase(who)) return "already on the Telegram list";
    if (tgCount >= MAX_USERS) return "the Telegram list is full";
  } else {
    // Stored in +639... form. Saving what was typed broke on a space: the
    // file's format ends the number at the first space, so "0917 123 4567"
    // became "0917" with a nonsense level.
    who = normaliseMobile(who);
    if (who.length() < 11) return "that does not look like a mobile number";
    for (uint8_t i = 0; i < smsCount; i++)
      if (normaliseMobile(smsUsers[i].handle) == who) return "already on the SMS list";
    if (smsCount >= MAX_USERS) return "the SMS list is full";
  }

  if (!usrAppend(isTg ? TELEGRAM_USR : SMS_USR, who, level)) return "could not save the list";
  usersLoad();                                              // the lists now include it
  diagLog("[USR] added %s, level %d", who.c_str(), level);
  return "";
}

// Remove one recipient, given exactly as the list shows it.
static String recipientRemove(String who) {
  who.trim();
  const bool isTg = who.startsWith("@");
  if (!usrRemove(isTg ? TELEGRAM_USR : SMS_USR, who)) return "not on the list";
  usersLoad();                                              // re-read
  diagLog("[USR] removed %s", who.c_str());
  return "";
}

// The chat a paired @username receives on, or "" if it cannot receive.
static String chatForHandle(const String &handle) {
  for (uint8_t i = 0; i < tgCount; i++)
    if (tgUsers[i].paired && tgUsers[i].handle.equalsIgnoreCase(handle))
      return tgUsers[i].chatId;
  return "";
}

// Both lists, for the app: {"telegram":[{who,level,paired}],"sms":[{who,number,level}]}.
// "who" is exactly what Remove needs; "number" is how texts are addressed.
static String recipientsJson() {
  JsonDocument d;
  JsonArray tg = d["telegram"].to<JsonArray>();
  for (uint8_t i = 0; i < tgCount; i++) {
    JsonObject o = tg.add<JsonObject>();
    o["who"]    = tgUsers[i].handle;
    o["level"]  = tgUsers[i].minLevel;
    o["paired"] = tgUsers[i].paired;
  }
  JsonArray sm = d["sms"].to<JsonArray>();
  for (uint8_t i = 0; i < smsCount; i++) {
    JsonObject o = sm.add<JsonObject>();
    o["who"]    = smsUsers[i].handle;
    o["number"] = normaliseMobile(smsUsers[i].handle);
    o["level"]  = smsUsers[i].minLevel;
  }
  String out;
  serializeJson(d, out);
  return out;
}
