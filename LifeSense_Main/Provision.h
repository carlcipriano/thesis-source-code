// =============================================================================
//  Provision.h - set the Wi-Fi credentials from a phone.
//
//  WHY THIS EXISTS:
//  There are NO Wi-Fi credentials anywhere in the source code. A compiled SSID
//  works on one bench and nowhere else - it would not connect at the university
//  for the defense, it cannot follow a phone hotspot, and it puts a household's
//  password into a file that ends up in an appendix. The credentials live only
//  in config.json on the unit, and are set from any phone.
//
//  WHEN THE PORTAL OPENS - AND WHEN IT DELIBERATELY DOES NOT:
//
//    Button held at boot        -> portal. The way to change networks.
//    No credentials saved yet   -> portal. A brand-new unit has no network to
//                                  lose, so there is nothing to protect.
//    Credentials saved, network -> NO portal, ever. This is the important one.
//    missing or unreachable        A Wi-Fi failure is exactly when the household
//                                  most needs monitoring to continue: ESP-NOW,
//                                  the radar, the log and SMS all work with no
//                                  router at all. Dropping into access-point
//                                  mode would stop the mesh and turn a network
//                                  outage into a MONITORING outage.
//
//  IT IS ALSO TIME-BOXED. Five minutes, then reboot back to monitoring, whether
//  or not anyone saved anything. A unit left in setup mode is a unit that is not
//  watching anybody.
//
//  HOW A PERSON USES IT:
//    1. Hold the silence button while powering on, keep holding 3 seconds
//    2. On a phone, join the Wi-Fi network "LifeSense-Setup" (password below)
//    3. A page opens by itself; if not, visit http://192.168.4.1
//    4. Pick the network, type its password, Save
//    5. The unit reboots and joins it
// =============================================================================

#pragma once                                       // include once per build
#include <Arduino.h>                               // core types
#include <WiFi.h>                                  // station and access point
#include <WebServer.h>                             // the tiny form server
#include <DNSServer.h>                             // makes the page open by itself

#define PROV_AP_NAME   "LifeSense-Setup"           // what the phone will see
#define PROV_AP_PASS   "lifesense"                 // 8 chars minimum for WPA2
#define PROV_HOLD_MS   3000                        // hold this long at boot
#define PROV_TIMEOUT   300000UL                    // 5 minutes, then reboot
#define PROV_MAX_SCAN  15                          // networks listed on the page

static WebServer provServer(80);                   // serves the one page
static DNSServer provDns;                          // answers every lookup with us
static bool provSaved = false;                     // set when Save succeeds


// -----------------------------------------------------------------------------
//  The credentials actually used. There is no fallback and no default: an empty
//  SSID means this unit has never been told which network to join.
// -----------------------------------------------------------------------------
static String provSsid() {
  return cfgStr("wifi.ssid", "");                  // whatever the phone saved
}

static String provPass() {
  return cfgStr("wifi.pass", "");                  // may legitimately be empty
}

// True once a network has been chosen. An open network has no password, so the
// SSID alone decides this.
static bool provConfigured() {
  return provSsid().length() > 0;                  // a name is all that is needed
}


// -----------------------------------------------------------------------------
//  Write new credentials. cfgSet() deliberately refuses to create keys that do
//  not exist, so the first save has to touch the document directly.
// -----------------------------------------------------------------------------
static bool provSave(const String &ssid, const String &pass) {
  cfgDoc["wifi"]["ssid"] = ssid;                   // create or overwrite
  cfgDoc["wifi"]["pass"] = pass;                   // create or overwrite
  return saveJson(CONFIG_PATH, cfgDoc);            // atomic write, see Storage.h
}


// -----------------------------------------------------------------------------
//  Escape text before putting it in HTML. An SSID may legitimately contain
//  & < > or a quote, and without this the page silently breaks - or worse,
//  a crafted network name injects markup into the form.
// -----------------------------------------------------------------------------
static String provEscape(const String &in) {
  String out;                                      // the escaped copy
  out.reserve(in.length() + 8);                    // usually barely grows
  for (size_t i = 0; i < in.length(); i++) {       // one character at a time
    char c = in[i];                                // the character
    if      (c == '&')  out += "&amp;";            // must be first
    else if (c == '<')  out += "&lt;";             // no tag injection
    else if (c == '>')  out += "&gt;";             // likewise
    else if (c == '"')  out += "&quot;";           // attribute safety
    else if (c == '\'') out += "&#39;";            // attribute safety
    else                out += c;                  // ordinary character
  }
  return out;                                      // safe to embed
}


// -----------------------------------------------------------------------------
//  The page. Everything is inline - no fonts, no CDN, no external anything.
//  The phone is joined to an access point with NO INTERNET, so any external
//  resource would simply hang and leave a half-drawn form.
// -----------------------------------------------------------------------------
static String provPage(const String &notice) {
  String h;                                        // the whole document
  h.reserve(4096);                                 // avoid repeated reallocation

  h += "<!DOCTYPE html><html><head><meta charset='utf-8'>";
  h += "<meta name='viewport' content='width=device-width,initial-scale=1'>";
  h += "<title>LifeSense setup</title><style>";
  h += "body{font-family:system-ui,sans-serif;margin:0;padding:20px;";
  h += "background:#f4f6f8;color:#1a1a1a}";
  h += "h1{font-size:20px;margin:0 0 4px}";
  h += "p.sub{margin:0 0 20px;color:#555;font-size:14px}";
  h += "label{display:block;margin:14px 0 6px;font-size:14px;font-weight:600}";
  h += "select,input{width:100%;padding:12px;font-size:16px;border:1px solid #ccc;";
  h += "border-radius:8px;box-sizing:border-box;background:#fff}";
  h += "button{width:100%;padding:14px;margin-top:20px;font-size:16px;";
  h += "font-weight:600;border:0;border-radius:8px;background:#1769aa;color:#fff}";
  h += ".note{margin-top:18px;padding:12px;background:#fff;border-radius:8px;";
  h += "font-size:13px;color:#555;line-height:1.5}";
  h += ".warn{background:#fdecea;color:#8a1c1c;padding:12px;border-radius:8px;";
  h += "margin-bottom:16px;font-size:14px}";
  h += "</style></head><body>";

  h += "<h1>LifeSense</h1>";
  h += "<p class='sub'>Choose the Wi-Fi network this unit should use.</p>";
  if (notice.length()) h += "<div class='warn'>" + notice + "</div>";

  h += "<form method='POST' action='/save'>";
  h += "<label for='s'>Network</label><select id='s' name='ssid'>";

  // Scan live so the list reflects where the unit actually is, not where it was
  // when the firmware was written. This is the whole point of the exercise.
  int n = WiFi.scanNetworks(false, false, false, 200);   // sync, 200 ms per channel
  if (n <= 0) {                                    // nothing in range
    h += "<option value=''>No networks found</option>";
  } else {
    int shown = (n > PROV_MAX_SCAN) ? PROV_MAX_SCAN : n;   // cap the list
    for (int i = 0; i < shown; i++) {              // strongest first, as scanned
      String ss = WiFi.SSID(i);                    // the name
      if (ss.length() == 0) continue;              // hidden network, skip
      h += "<option value='" + provEscape(ss) + "'>";
      h += provEscape(ss);
      h += " (" + String(WiFi.RSSI(i)) + " dBm)";  // help pick the strong one
      h += "</option>";
    }
  }
  WiFi.scanDelete();                               // release the scan buffer
  h += "</select>";

  // The stored password is never rendered back into the page. Displaying a
  // saved credential to anyone who joins the setup network would be careless.
  h += "<label for='p'>Password</label>";
  h += "<input id='p' name='pass' type='password' placeholder='Network password'>";
  h += "<button type='submit'>Save and restart</button></form>";

  h += "<div class='note'>The unit restarts and joins the network you chose. ";
  h += "Monitoring is paused while this page is open, and resumes automatically ";
  h += "after five minutes even if nothing is saved.</div>";

  h += "</body></html>";
  return h;                                        // ready to serve
}


// -----------------------------------------------------------------------------
//  Should we enter the portal? Called once, early in setup().
//  The button is held to GND, so LOW means pressed.
// -----------------------------------------------------------------------------
static bool provRequested(uint8_t pin) {
  pinMode(pin, INPUT_PULLUP);                      // idle high, pressed low
  delay(20);                                       // let the pin settle
  if (digitalRead(pin) != LOW) return false;       // not held, carry on booting

  // Held at the moment of boot. Require it to STAY held, so a stuck or noisy
  // button cannot strand the unit in setup mode.
  Serial.println("[PROV] button held - keep holding for setup mode");
  uint32_t t0 = millis();                          // start the clock
  while (millis() - t0 < PROV_HOLD_MS) {           // for the full hold time
    if (digitalRead(pin) != LOW) {                 // released early
      Serial.println("[PROV] released - normal boot");
      return false;                                // ordinary startup
    }
    delay(50);                                     // cheap poll
  }
  Serial.println("[PROV] entering setup mode");
  return true;                                     // run the portal
}


// -----------------------------------------------------------------------------
//  Run the portal. BLOCKS until saved, or until the five-minute timeout.
//  Blocking is correct here: the tasks have not been created yet, and there is
//  nothing else this unit should be doing while somebody is reconfiguring it.
//
//  A save always reboots, so the new credentials take effect.
//  A TIMEOUT depends on why we are here:
//    continueOnTimeout = false  the unit already had a network; reboot back into
//                               monitoring, exactly as before.
//    continueOnTimeout = true   a first-run unit with no credentials. Return and
//                               let setup() finish, so it monitors OFFLINE -
//                               radar, mesh, voice, SD and SMS all work. Never
//                               loop back into the portal: a unit sitting in
//                               setup mode is watching nobody.
// -----------------------------------------------------------------------------
static void provRun(bool continueOnTimeout = false) {
  WiFi.mode(WIFI_AP);                              // access point only
  WiFi.softAP(PROV_AP_NAME, PROV_AP_PASS);         // WPA2, not open
  delay(300);                                      // let the AP come up
  IPAddress ip = WiFi.softAPIP();                  // almost always 192.168.4.1

  Serial.printf("[PROV] join '%s' (password %s) then open http://%s\n",
                PROV_AP_NAME, PROV_AP_PASS, ip.toString().c_str());

  // Answer every DNS query with our own address, so the phone's connectivity
  // check fails over to our page and it opens by itself.
  provDns.start(53, "*", ip);                      // captive portal behaviour

  provServer.on("/", HTTP_GET, []() {              // the form
    provServer.send(200, "text/html", provPage(""));
  });

  provServer.on("/save", HTTP_POST, []() {         // the submission
    String ssid = provServer.arg("ssid");          // chosen network
    String pass = provServer.arg("pass");          // typed password

    if (ssid.length() == 0) {                      // nothing selected
      provServer.send(200, "text/html",
                      provPage("Please choose a network."));
      return;                                      // stay on the form
    }
    if (!provSave(ssid, pass)) {                   // could not write flash
      provServer.send(200, "text/html",
                      provPage("Could not save. Please try again."));
      return;                                      // do not reboot on a failure
    }
    provSaved = true;                              // caller reboots us

    String done = "<!DOCTYPE html><html><head><meta charset='utf-8'>";
    done += "<meta name='viewport' content='width=device-width,initial-scale=1'>";
    done += "<style>body{font-family:system-ui,sans-serif;padding:24px;";
    done += "background:#f4f6f8}h1{font-size:20px}</style></head><body>";
    done += "<h1>Saved</h1><p>The unit is restarting and will join <b>";
    done += provEscape(ssid);
    done += "</b>.</p><p>You can close this page and rejoin your normal Wi-Fi.</p>";
    done += "</body></html>";
    provServer.send(200, "text/html", done);       // confirm before rebooting
  });

  // Anything else - including the phone's connectivity probe - gets the form.
  provServer.onNotFound([]() {
    provServer.send(200, "text/html", provPage(""));
  });

  provServer.begin();                              // start listening

  uint32_t t0 = millis();                          // portal deadline
  while (millis() - t0 < PROV_TIMEOUT) {           // five minutes maximum
    provDns.processNextRequest();                  // captive portal redirect
    provServer.handleClient();                     // serve the form
    if (provSaved) {                               // credentials written
      delay(600);                                  // let the reply reach the phone
      Serial.println("[PROV] saved - restarting");
      ESP.restart();                               // come back on the new network
    }
    delay(10);                                     // yield, never spin
  }

  // Nobody finished. Do NOT stay here - a unit in setup mode watches nobody.
  WiFi.softAPdisconnect(true);                     // drop the access point
  provServer.stop();                               // and stop serving
  provDns.stop();                                  // and answering DNS

  if (continueOnTimeout) {                         // first run, no credentials
    Serial.println("[PROV] timed out - continuing offline; hold the button to retry");
    return;                                        // setup() carries on
  }
  Serial.println("[PROV] timed out - restarting into normal monitoring");
  ESP.restart();                                   // back to work
}
