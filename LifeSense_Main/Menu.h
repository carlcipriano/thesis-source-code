// =============================================================================
//  Menu.h
//
//  Telegram inline-button menus for the wall gateway.
//
//  WHY BUTTONS INSTEAD OF TYPED COMMANDS
//  The people who use this are a daughter, a son abroad, and a neighbour. None
//  of them should have to remember "/addtg @name 2". Buttons remove the syntax
//  entirely: tap People, tap Add, then just type the name when asked.
//
//  HOW IT WORKS
//  Telegram inline keyboards send back a short "callback_data" string when a
//  button is tapped. This file maps those strings to actions. Where free text
//  is genuinely needed - a username, a phone number, a threshold value - the
//  bot asks for it and remembers that it is waiting, so the next plain message
//  from that person is treated as the answer.
//
//  CALLBACK NAMESPACE (Telegram caps callback_data at 64 bytes)
//    m:<screen>          navigate to a menu screen
//    a:<action>          run a one-shot action
//    p:<action>          people management
//    d:tg:<handle>       delete a Telegram recipient
//    d:sms:<number>      delete an SMS recipient
//    s:<group>           show a settings group
//    sv:<group>.<key>    change one setting
//    lvl:<1|2|3>         answer a level question
//    x:                  cancel whatever is pending
//
//  NOTE ON LIBRARY VERSION
//  Requires UniversalTelegramBot v1.3 or later, which provides
//  sendMessageWithInlineKeyboard() and answerCallbackQuery().
// =============================================================================

#pragma once
#include <Arduino.h>
#include <UniversalTelegramBot.h>
#include "Storage.h"
#include "Users.h"
#include "Notify.h"

// ---- Pending input tracking -------------------------------------------------
// When the bot asks a question, it records what it is waiting for and from whom.
enum PendingKind {
  P_NONE = 0,        // not waiting for anything
  P_TG_HANDLE,       // waiting for an @username
  P_SMS_NUMBER,      // waiting for a mobile number
  P_SETTING_VALUE,   // waiting for a new value for cfgPath
  P_LEVEL,           // waiting for a level, though this normally arrives by button
  P_NODE_NAME        // waiting for a location name; scratch holds the node id
};

struct Pending {
  String chatId;     // who we are waiting on
  PendingKind kind;  // what we asked for
  String scratch;    // partial answer, e.g. the handle while we ask for a level
  String cfgPath;    // which setting is being changed
  uint32_t askedAt;  // millis(), so stale questions can expire
};

#define MAX_PENDING 4                        // a household will never need more
static Pending pendings[MAX_PENDING];        // simple fixed table
#define PENDING_TIMEOUT_MS 180000UL          // forget unanswered questions after 3 min


// Find the pending slot for a chat, or nullptr.
static Pending *pendingFor(const String &chatId) {
  uint32_t now = millis();                            // for expiry checks
  for (uint8_t i = 0; i < MAX_PENDING; i++) {         // scan the table
    if (pendings[i].kind == P_NONE) continue;         // empty slot
    if (now - pendings[i].askedAt > PENDING_TIMEOUT_MS) {   // gone stale
      pendings[i].kind = P_NONE;                      // release it
      continue;                                       // and skip
    }
    if (pendings[i].chatId == chatId) return &pendings[i];  // match
  }
  return nullptr;                                     // nothing pending
}

// Record that we are waiting for something from this chat.
static void pendingSet(const String &chatId, PendingKind kind,
                       const String &scratch = "", const String &path = "") {
  Pending *p = pendingFor(chatId);                    // reuse their slot
  if (!p) {                                           // otherwise find a free one
    for (uint8_t i = 0; i < MAX_PENDING; i++) {       // scan
      if (pendings[i].kind == P_NONE) { p = &pendings[i]; break; }
    }
  }
  if (!p) p = &pendings[0];                           // table full: overwrite oldest slot
  p->chatId = chatId;                                 // who
  p->kind = kind;                                     // what
  p->scratch = scratch;                               // partial answer so far
  p->cfgPath = path;                                  // which setting
  p->askedAt = millis();                              // when
}

// Forget any question outstanding for this chat.
static void pendingClear(const String &chatId) {
  Pending *p = pendingFor(chatId);                    // find it
  if (p) p->kind = P_NONE;                            // release the slot
}


// -----------------------------------------------------------------------------
//  Small helpers for building inline keyboard JSON.
//
//  Telegram expects an array of rows, each row an array of buttons:
//    [[{"text":"A","callback_data":"a"}],[{"text":"B","callback_data":"b"}]]
// -----------------------------------------------------------------------------

// One button as a JSON object.
static String btn(const String &label, const String &data) {
  return "{\"text\":\"" + label + "\",\"callback_data\":\"" + data + "\"}";
}

// One row from up to three buttons. Pass empty strings for unused slots.
static String row(const String &a, const String &b = "", const String &c = "") {
  String r = "[" + a;                                 // open the row
  if (b.length()) r += "," + b;                       // second button
  if (c.length()) r += "," + c;                       // third button
  return r + "]";                                     // close the row
}

// Join rows into a complete keyboard.
static String keyboard(const String &rows) {
  return "[" + rows + "]";                            // wrap the row list
}


// -----------------------------------------------------------------------------
//  SCREENS
// -----------------------------------------------------------------------------

static void showMain(UniversalTelegramBot &bot, const String &chatId, bool admin) {
  String who = cfgStr("system.person_name", "the resident");    // for the header

  String text = "*Menu*\n\n";                                   // title
  text += "Watching over " + who + ".\n";                       // context
  if (activeAlarm.active) {                                     // urgent state
    text += "\n*An alert is active.* Tap Acknowledge if you are responding.";
  } else {
    text += "Everything is normal right now.";                  // reassurance
  }

  String rows;                                                  // build the grid
  rows += row(btn("Status", "a:status"), btn("Who gets alerts", "m:people"));

  if (activeAlarm.active) {                                     // only when needed
    rows += "," + row(btn("Acknowledge alert", "a:ack"));       // full-width
  }
  if (admin) {                                                  // admin extras
    rows += "," + row(btn("Settings", "m:set"), btn("Test alert", "a:test"));
    rows += "," + row(btn("Remote units", "n:list"),            // list and naming
                      btn("Data log", "lg:view"));              // recent rows
    rows += "," + row(btn("Appliance use", "ap:view"));         // sign-of-life chart
  } else {
    rows += "," + row(btn("Test alert", "a:test"));             // everyone may test
  }

  bot.sendMessageWithInlineKeyboard(chatId, text, "Markdown", keyboard(rows));
}


static void showPeople(UniversalTelegramBot &bot, const String &chatId, bool admin) {
  String text = usersShow();                                    // the two lists

  String rows;                                                  // build the grid
  if (admin) {                                                  // only admins edit
    rows += row(btn("Add Telegram", "p:addtg"), btn("Add SMS", "p:addsms"));
    rows += "," + row(btn("Remove someone", "p:del"));          // full-width
    rows += "," + row(btn("Reload files", "a:reload"));         // after hand-editing
    rows += "," + row(btn("Back", "m:main"));                   // navigation
  } else {
    rows += row(btn("Back", "m:main"));                         // view only
  }

  bot.sendMessageWithInlineKeyboard(chatId, text, "Markdown", keyboard(rows));
}


// List every recipient as a button, so removal never needs typing.
static void showRemove(UniversalTelegramBot &bot, const String &chatId) {
  String text = "*Remove a recipient*\n\nTap the person to remove.";  // instruction

  String rows;                                                  // build the list
  bool any = false;                                             // anything to show?

  for (uint8_t i = 0; i < tgCount; i++) {                       // Telegram entries
    if (rows.length()) rows += ",";                             // row separator
    rows += row(btn(tgUsers[i].handle + "  (Telegram)",         // readable label
                    "d:tg:" + tgUsers[i].handle));              // delete callback
    any = true;                                                 // we have entries
  }
  for (uint8_t i = 0; i < smsCount; i++) {                      // SMS entries
    if (rows.length()) rows += ",";                             // row separator
    rows += row(btn(smsUsers[i].handle + "  (SMS)",             // readable label
                    "d:sms:" + smsUsers[i].handle));            // delete callback
    any = true;                                                 // we have entries
  }

  if (!any) text = "*Remove a recipient*\n\nThere is nobody on the lists yet.";
  if (rows.length()) rows += ",";                               // separator
  rows += row(btn("Back", "m:people"));                         // navigation

  bot.sendMessageWithInlineKeyboard(chatId, text, "Markdown", keyboard(rows));
}


// The settings groups, taken straight from config.json so new groups appear
// automatically without touching this file.
static void showSettingGroups(UniversalTelegramBot &bot, const String &chatId) {
  String text = "*Settings*\n\nChoose a group.";                // instruction

  String rows;                                                  // build the grid
  String pair;                                                  // two per row
  for (JsonPair kv : cfgDoc.as<JsonObject>()) {                 // walk the file
    String name = kv.key().c_str();                             // group name
    if (name.startsWith("_")) continue;                         // skip comments

    String b = btn(name, "s:" + name);                          // one button
    if (pair.length() == 0) {                                   // first of a pair
      pair = b;                                                 // hold it
    } else {                                                    // second of a pair
      if (rows.length()) rows += ",";                           // separator
      rows += row(pair, b);                                     // emit the row
      pair = "";                                                // reset
    }
  }
  if (pair.length()) {                                          // odd one left over
    if (rows.length()) rows += ",";                             // separator
    rows += row(pair);                                          // emit alone
  }
  if (rows.length()) rows += ",";                               // separator
  rows += row(btn("Back", "m:main"));                           // navigation

  bot.sendMessageWithInlineKeyboard(chatId, text, "Markdown", keyboard(rows));
}


// Every setting inside one group, each as a button showing its current value.
static void showGroup(UniversalTelegramBot &bot, const String &chatId,
                      const String &group) {
  JsonObject obj = cfgDoc[group];                               // fetch the group
  if (obj.isNull()) {                                           // typo or removed
    bot.sendMessage(chatId, "No such settings group.", "");
    return;                                                     // done
  }

  String text = "*" + group + "*\n\nTap a setting to change it.";   // instruction
  String rows;                                                      // build list

  for (JsonPair kv : obj) {                                     // each key
    String key = kv.key().c_str();                              // its name
    if (key.startsWith("_")) continue;                          // skip notes

    // Show the value on the button itself, so the list doubles as a report.
    String label = key + " = " + kv.value().as<String>();       // "warn_index = 32"
    if (label.length() > 40) label = label.substring(0, 40);    // keep it readable

    if (rows.length()) rows += ",";                             // separator
    rows += row(btn(label, "sv:" + group + "." + key));         // one per row
  }
  if (group == "inactivity") {                                  // demo convenience
    if (rows.length()) rows += ",";                             // separator
    rows += row(btn("Demo: 2 min", "dm:demo"),                  // for the defense
                btn("Normal: 120 min", "dm:normal"));           // matches the documented default
  }
  if (rows.length()) rows += ",";                               // separator
  rows += row(btn("Back", "m:set"));                            // navigation

  bot.sendMessageWithInlineKeyboard(chatId, text, "Markdown", keyboard(rows));
}


// Ask which alert levels a new recipient should receive.
static void askLevel(UniversalTelegramBot &bot, const String &chatId,
                     const String &who) {
  String text = "*What should " + who + " receive?*\n\n";           // question
  text += "*Everything* - including routine updates\n";             // level 1
  text += "*Important* - warnings and emergencies\n";               // level 2
  text += "*Emergencies only* - nothing else\n";                    // level 3

  String rows = row(btn("Everything", "lvl:1"));                    // one per row
  rows += "," + row(btn("Important", "lvl:2"));                     // clearer than
  rows += "," + row(btn("Emergencies only", "lvl:3"));              // a 3-wide row
  rows += "," + row(btn("Cancel", "x:"));                           // escape hatch

  bot.sendMessageWithInlineKeyboard(chatId, text, "Markdown", keyboard(rows));
}


// -----------------------------------------------------------------------------
//  CALLBACK DISPATCH - runs when a button is tapped.
// -----------------------------------------------------------------------------
static void handleCallback(UniversalTelegramBot &bot, const String &chatId,
                           const String &data, bool admin,
                           void (*doStatus)(const String &),
                           void (*doAck)(const String &),
                           void (*doTest)(const String &)) {

  // ---- Navigation ---------------------------------------------------------
  if (data == "m:main")   { pendingClear(chatId); showMain(bot, chatId, admin); return; }
  if (data == "m:people") { pendingClear(chatId); showPeople(bot, chatId, admin); return; }
  if (data == "x:")       { pendingClear(chatId);
                            bot.sendMessage(chatId, "Cancelled.", "");
                            showMain(bot, chatId, admin); return; }

  // ---- One-shot actions ---------------------------------------------------
  if (data == "a:status") { doStatus(chatId); return; }         // reuse /status
  if (data == "a:ack")    { doAck(chatId); return; }            // reuse /ack
  if (data == "a:test")   { doTest(chatId); return; }           // reuse /test

  // ---- Everything below is for administrators only ------------------------
  if (!admin) {                                                 // permission gate
    bot.sendMessage(chatId, "Only the administrator can change this.", "");
    return;                                                     // refuse
  }

  if (data == "a:reload") {                                     // re-read files
    usersLoad();                                                // reload
    bot.sendMessage(chatId, "Recipient files reloaded.", "");   // confirm
    showPeople(bot, chatId, admin);                             // show result
    return;                                                     // done
  }

  // ---- People management --------------------------------------------------
  if (data == "p:addtg") {                                      // add Telegram
    pendingSet(chatId, P_TG_HANDLE);                            // now waiting
    String m = "*Add a Telegram recipient*\n\n";                // instruction
    m += "Send their Telegram username now, for example:\n";    // example
    m += "`@geraldcipriano`\n\n";                               // format
    m += "_Send_ /cancel _to stop._";                           // escape
    bot.sendMessage(chatId, m, "Markdown");                     // ask
    return;                                                     // done
  }

  if (data == "p:addsms") {                                     // add SMS
    pendingSet(chatId, P_SMS_NUMBER);                           // now waiting
    String m = "*Add an SMS recipient*\n\n";                    // instruction
    m += "Send their mobile number now, for example:\n";        // example
    m += "`09171234567`\n\n";                                   // format
    m += "_Send_ /cancel _to stop._";                           // escape
    bot.sendMessage(chatId, m, "Markdown");                     // ask
    return;                                                     // done
  }

  if (data == "p:del")    { showRemove(bot, chatId); return; }  // removal list

  if (data.startsWith("d:tg:")) {                               // delete Telegram
    String handle = data.substring(5);                          // the @username
    if (usrRemove(TELEGRAM_USR, handle)) {                      // removed
      usersLoad();                                              // re-read
      bot.sendMessage(chatId, handle + " will no longer receive alerts.", "");
    } else {
      bot.sendMessage(chatId, "Could not remove " + handle, ""); // failure
    }
    showPeople(bot, chatId, admin);                             // back to the list
    return;                                                     // done
  }

  if (data.startsWith("d:sms:")) {                              // delete SMS
    String number = data.substring(6);                          // the number
    if (usrRemove(SMS_USR, number)) {                           // removed
      usersLoad();                                              // re-read
      bot.sendMessage(chatId, number + " will no longer receive texts.", "");
    } else {
      bot.sendMessage(chatId, "Could not remove " + number, ""); // failure
    }
    showPeople(bot, chatId, admin);                             // back to the list
    return;                                                     // done
  }

  // ---- Settings -----------------------------------------------------------
  if (data == "m:set") { showSettingGroups(bot, chatId); return; }   // group list

  if (data.startsWith("s:")) {                                  // one group
    showGroup(bot, chatId, data.substring(2));                  // its settings
    return;                                                     // done
  }

  if (data.startsWith("sv:")) {                                 // change a setting
    String path = data.substring(3);                            // group.key
    JsonVariant cur = cfgLookup(path);                          // current value

    pendingSet(chatId, P_SETTING_VALUE, "", path);              // now waiting

    String m = "*" + path + "*\n\n";                            // which setting
    m += "Currently: *" + cur.as<String>() + "*\n\n";           // present value
    m += "Send the new value now.\n";                           // instruction
    if (cur.is<bool>()) m += "_Send_ `true` _or_ `false`";      // type hint
    else if (cur.is<const char *>()) m += "_Send the new text._";   // a text setting
    else m += "_Send a number._";                               // type hint
    m += "\n_Send_ /cancel _to stop._";                         // escape

    // A CLEAR BUTTON, BECAUSE TELEGRAM CANNOT SEND AN EMPTY MESSAGE.
    //
    // The manual told an administrator to revoke a second administrator by
    // "clearing the value" of system.admin_id. There was no way to do that:
    // this prompt waits for a text reply, and Telegram provides no way to send
    // a blank one. The instruction was unfollowable, and the only workaround -
    // typing a 0 - is not what the manual said and not what anyone would guess.
    //
    // Offered on text settings only. Emptying a threshold would leave a number
    // undefined; emptying the resident's phone number is a real thing to want.
    // (system.admin_id, the setting that exposed this, has since been retired
    // in favour of the administrator list in Admins.h.)
    String rows;                                                // build a keyboard
    if (cur.is<const char *>()) {                               // a text setting
      rows += row(btn("Clear this setting", "sx:" + path));     // full width
      rows += ",";                                              // row separator
    }
    rows += row(btn("Cancel", "x:"));                           // always a way out
    bot.sendMessageWithInlineKeyboard(chatId, m, "Markdown", keyboard(rows));
    return;                                                     // done
  }

  // ---- Clear one text setting ---------------------------------------------
  if (data.startsWith("sx:")) {                                 // the Clear button
    String path = data.substring(3);                            // group.key
    pendingClear(chatId);                                       // no longer waiting

    if (cfgSet(path, "")) {                                     // store an empty string
      diagLog("[CFG] %s cleared", path.c_str());                // visible in /serial
      String group = path.substring(0, path.indexOf('.'));      // parent group
      bot.sendMessage(chatId, "`" + path + "` is now empty.", "Markdown");
      showGroup(bot, chatId, group);                            // back to the group
    } else {
      bot.sendMessage(chatId, "That setting cannot be cleared.", "");
    }
    return;                                                     // done
  }

  // ---- Level chosen for a new recipient -----------------------------------
  if (data.startsWith("lvl:")) {                                // 1, 2 or 3
    uint8_t lvl = data.substring(4).toInt();                    // parse it
    if (lvl < 1 || lvl > 3) lvl = 2;                            // clamp

    Pending *p = pendingFor(chatId);                            // what were we adding?
    if (!p || p->scratch.length() == 0) {                       // lost the thread
      bot.sendMessage(chatId, "That request expired. Please start again.", "");
      showPeople(bot, chatId, admin);                           // recover
      return;                                                   // done
    }

    String who = p->scratch;                                    // handle or number
    bool isTg = who.startsWith("@");                            // which list

    // The same function the app uses, so both refuse a duplicate or a
    // malformed entry in the same words.
    String why = recipientAdd(who, lvl);                        // validated and saved
    if (why.length() == 0) {                                    // written
      String m = who + " added.\n\n";                           // confirm
      if (isTg) {                                               // pairing needed
        m += "*One more step.* They must open this bot and send:\n";
        m += "`/pair " + who + "`\n\n";                         // the command
        m += "Telegram does not allow a bot to message someone who has never ";
        m += "contacted it. This only has to be done once.";    // explain why
      } else {                                                  // SMS is immediate
        m += "Texts will be sent to " + normaliseMobile(who) + ".";
      }
      bot.sendMessage(chatId, m, "Markdown");                   // reply
    } else {
      bot.sendMessage(chatId, "Not added: " + why + ".", "");   // the reason
    }
    pendingClear(chatId);                                       // done waiting
    showPeople(bot, chatId, admin);                             // show the result
    return;                                                     // done
  }

  bot.sendMessage(chatId, "That button is no longer valid. Send /menu.", "");
}


// -----------------------------------------------------------------------------
//  TEXT INPUT - runs when a plain message arrives while a question is pending.
//  Returns true if the message was consumed as an answer.
// -----------------------------------------------------------------------------
static bool handlePendingText(UniversalTelegramBot &bot, const String &chatId,
                              const String &text, bool admin) {
  Pending *p = pendingFor(chatId);                              // anything waiting?
  if (!p) return false;                                         // no, treat normally

  if (text == "/cancel") {                                      // user backed out
    pendingClear(chatId);                                       // forget it
    bot.sendMessage(chatId, "Cancelled.", "");                  // confirm
    showMain(bot, chatId, admin);                               // back to the menu
    return true;                                                // consumed
  }

  // ---- A Telegram username ------------------------------------------------
  if (p->kind == P_TG_HANDLE) {
    String handle = text;                                       // what they sent
    handle.trim();                                              // tidy
    if (!handle.startsWith("@")) handle = "@" + handle;         // be forgiving

    if (handle.length() < 4) {                                  // clearly wrong
      bot.sendMessage(chatId, "That does not look like a username. Try again, "
                              "or send /cancel.", "");
      return true;                                              // stay waiting
    }
    p->scratch = handle;                                        // remember it
    p->kind = P_LEVEL;                                          // now ask the level
    p->askedAt = millis();                                      // reset the timer
    askLevel(bot, chatId, handle);                              // show the buttons
    return true;                                                // consumed
  }

  // ---- A mobile number ----------------------------------------------------
  if (p->kind == P_SMS_NUMBER) {
    String num = text;                                          // what they sent
    num.trim();                                                 // tidy

    String norm = normaliseMobile(num);                         // 09xx -> +639xx
    if (norm.length() < 11) {                                   // clearly wrong
      bot.sendMessage(chatId, "That does not look like a mobile number. "
                              "Try again, or send /cancel.", "");
      return true;                                              // stay waiting
    }
    p->scratch = num;                                           // remember it
    p->kind = P_LEVEL;                                          // now ask the level
    p->askedAt = millis();                                      // reset the timer
    askLevel(bot, chatId, num);                                 // show the buttons
    return true;                                                // consumed
  }

  // ---- A new value for a setting ------------------------------------------
  if (p->kind == P_SETTING_VALUE) {
    String value = text;                                        // what they sent
    value.trim();                                               // tidy

    if (cfgSet(p->cfgPath, value)) {                            // applied and saved
      diagLog("[CFG] %s = %s", p->cfgPath.c_str(), value.c_str());
      // No separate confirmation message: showGroup() below already displays the
      // new value on its button, and one TLS send is roughly a second faster.

      String group = p->cfgPath.substring(0, p->cfgPath.indexOf('.'));  // parent
      pendingClear(chatId);                                     // done waiting
      showGroup(bot, chatId, group);                            // back to the group
    } else {
      bot.sendMessage(chatId, "That value was not accepted. Try again, "
                              "or send /cancel.", "");
      // Deliberately stay in the pending state so they can simply retype it.
    }
    return true;                                                // consumed
  }

  return false;                                                 // nothing matched
}
