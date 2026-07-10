// Ping Pong Elo — Slack bot on an ESP32 (Arduino framework).
//
// Connects OUTBOUND to Slack via Socket Mode (a single wss:// WebSocket),
// so no public URL / port forwarding / open firewall is needed. Slash
// commands arrive as JSON envelopes; we reply inside the WebSocket ack.
//
// Libraries (Arduino Library Manager):
//   - ArduinoJson        (v7+)   by Benoit Blanchon
//   - WebSockets         (arduinoWebSockets) by Markus Sattler / Links2004
// Built into the ESP32 core: WiFi, WiFiClientSecure, HTTPClient, LittleFS.
//
// See README.md for board settings and flashing steps.

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <WebSocketsClient.h>
#include <ArduinoJson.h>
#include <LittleFS.h>
#include <math.h>

#include "config.h"   // WIFI_SSID / WIFI_PASS / SLACK_APP_TOKEN (+ optional ELO_*)
#include "elo.h"
#include "store.h"

WebSocketsClient webSocket;
bool gConnected = false;
unsigned long gLastAttempt = 0;

// ---- text helpers ---------------------------------------------------------
String pad(const String& s, int w, bool right) {
  String r = s;
  while ((int)r.length() < w) r = right ? " " + r : r + " ";
  return r;
}

// for display. Dots/underscores become spaces; each word gets a capital.
// Non-ASCII bytes (UTF-8 continuations) are left untouched.
String prettyName(const String& raw) {
  String out = raw;
  bool cap = true;
  for (unsigned int i = 0; i < out.length(); i++) {
    char c = out.charAt(i);
    if (c == '.' || c == '_') { out.setCharAt(i, ' '); cap = true; }
    else if (c == ' ') cap = true;
    else if (cap) {
      if ((unsigned char)c < 0x80) out.setCharAt(i, toupper(c));
      cap = false;
    }
  }
  return out;
}

// Parse "<@U1|alice> 21 <@U2|bob> 15" into mentions + integers.
// Counts ALL occurrences (so callers can require exactly two of each);
// only the first `maxN` are stored.
void parseCommandText(const String& text,
                      String ids[], String handles[], int& mCount,
                      long vals[], int& vCount, int maxN) {
  mCount = 0;
  vCount = 0;
  int i = 0, n = text.length();
  while (i < n) {
    char c = text.charAt(i);
    if (c == '<' && i + 1 < n && text.charAt(i + 1) == '@') {
      int j = text.indexOf('>', i);
      if (j < 0) break;
      String inner = text.substring(i + 2, j);  // "U1|alice" or "U1"
      String id = inner, handle = "";
      int bar = inner.indexOf('|');
      if (bar >= 0) { id = inner.substring(0, bar); handle = inner.substring(bar + 1); }
      if (mCount < maxN) { ids[mCount] = id; handles[mCount] = handle; }
      mCount++;
      i = j + 1;
    } else if (c >= '0' && c <= '9') {
      long v = 0;
      while (i < n) {
        char d = text.charAt(i);
        if (d < '0' || d > '9') break;
        v = v * 10 + (d - '0');
        i++;
      }
      if (vCount < maxN) vals[vCount] = v;
      vCount++;
    } else {
      i++;
    }
  }
}

// ---- Socket Mode acks -----------------------------------------------------
void ackEnvelope(const String& envId) {
  JsonDocument a;
  a["envelope_id"] = envId;
  String s;
  serializeJson(a, s);
  webSocket.sendTXT(s);
}

// inChannel=true posts to the channel; false replies privately (ephemeral).
void ackWithText(const String& envId, const String& text, bool inChannel) {
  JsonDocument a;
  a["envelope_id"] = envId;
  JsonObject p = a["payload"].to<JsonObject>();
  if (inChannel) p["response_type"] = "in_channel";
  p["text"] = text;
  String s;
  serializeJson(a, s);
  webSocket.sendTXT(s);
}

// Scoreboard reply as Block Kit: a large header, the monospace table in a
// section (its code fence guarantees aligned columns), and a small footer.
void ackScoreboard(const String& envId, const String& table, const String& footer) {
  JsonDocument a;
  a["envelope_id"] = envId;
  JsonObject p = a["payload"].to<JsonObject>();
  p["response_type"] = "in_channel";
  p["text"] = "Ping Pong Elo scoreboard";  // notification/accessibility fallback
  JsonArray blocks = p["blocks"].to<JsonArray>();

  JsonObject h = blocks.add<JsonObject>();
  h["type"] = "header";
  JsonObject ht = h["text"].to<JsonObject>();
  ht["type"] = "plain_text";
  ht["text"] = "\xF0\x9F\x8F\x93 Ping Pong Elo";
  ht["emoji"] = true;

  JsonObject s = blocks.add<JsonObject>();
  s["type"] = "section";
  JsonObject st = s["text"].to<JsonObject>();
  st["type"] = "mrkdwn";
  st["text"] = table;

  JsonObject c = blocks.add<JsonObject>();
  c["type"] = "context";
  JsonObject ce = c["elements"].to<JsonArray>().add<JsonObject>();
  ce["type"] = "mrkdwn";
  ce["text"] = footer;

  String out;
  serializeJson(a, out);
  webSocket.sendTXT(out);
}

// ---- command handlers -----------------------------------------------------
void cmdScoreboard(const String& envId) {
  Row rows[MAX_PLAYERS];
  int n = dbCollectSorted(rows);
  if (n == 0) {
    ackWithText(envId, "No games played yet. Log one with `/score @you 21 @opp 15`.", false);
    return;
  }

  for (int i = 0; i < n; i++) rows[i].name = prettyName(rows[i].name);

  int nameW = 6;  // name column stretches to the longest player name
  for (int i = 0; i < n; i++)
    if ((int)rows[i].name.length() > nameW) nameW = rows[i].name.length();

  int totalGames = 0;  // every match adds exactly one win
  for (int i = 0; i < n; i++) totalGames += rows[i].wins;

  const char* GAP = "    ";  // 4-space gutter between columns
  String header = pad("#", 2, true) + GAP + pad("Player", nameW, false) + GAP +
                  pad("Elo", 4, true) + GAP + pad("W", 2, true) + GAP + pad("L", 2, true);
  String sep = "";
  for (int i = 0; i < (int)header.length(); i++) sep += "-";

  String table = "```\n" + header + "\n" + sep + "\n";
  for (int i = 0; i < n; i++) {
    table += pad(String(i + 1), 2, true) + GAP + pad(rows[i].name, nameW, false) + GAP +
             pad(String((int)lroundf(rows[i].rating)), 4, true) + GAP +
             pad(String(rows[i].wins), 2, true) + GAP + pad(String(rows[i].losses), 2, true) + "\n";
  }
  table += "```";

  String footer = "_" + String(totalGames) + " games played_";
  if (totalGames > 0)
    footer = "\xF0\x9F\x91\x91 *" + rows[0].name + "* holds the top spot  \xC2\xB7  " + footer;
  ackScoreboard(envId, table, footer);
}

void cmdUndo(const String& envId) {
  UndoResult u = dbUndo();
  if (!u.ok) { ackWithText(envId, "Nothing to undo - no match recorded yet.", false); return; }
  String wm = "<@" + u.winnerId + ">";
  String lm = "<@" + u.loserId + ">";
  String msg = "\xE2\x86\xA9\xEF\xB8\x8F Match undone: " + wm + " vs " + lm + "  *" +
               String(u.winnerScore) + "\xE2\x80\x93" + String(u.loserScore) + "* is off the books\n";
  msg += "> " + wm + " back to *" + String((int)lroundf(u.winnerRating)) + "*  \xC2\xB7  " +
         lm + " back to *" + String((int)lroundf(u.loserRating)) + "*";
  ackWithText(envId, msg, true);
}

void cmdRegister(const String& envId, const String& text) {
  String ids[8], handles[8];
  long vals[8];
  int mc, vc;
  parseCommandText(text, ids, handles, mc, vals, vc, 8);

  if (mc == 0) {  // no mentions => list current players
    Row rows[MAX_PLAYERS];
    int n = dbCollectSorted(rows);
    if (n == 0) { ackWithText(envId, "No players registered yet. Try `/register @alice @bob`.", false); return; }
    String out = "*Registered players:*";
    for (int i = 0; i < n; i++)
      out += "\n\xE2\x80\xA2 " + prettyName(rows[i].name) + "  (" + String((int)lroundf(rows[i].rating)) + ")";
    ackWithText(envId, out, false);
    return;
  }

  String added = "", already = "";
  int cap = mc < 8 ? mc : 8;
  for (int i = 0; i < cap; i++) {
    String nm = handles[i].length() ? handles[i] : ids[i];
    String men = "<@" + ids[i] + ">";  // proper Slack mention in the reply
    if (dbRegister(ids[i].c_str(), nm.c_str())) added += (added.length() ? ", " : "") + men;
    else already += (already.length() ? ", " : "") + men;
  }
  String out = "";
  if (added.length()) out += "Registered: " + added;
  if (already.length()) { if (out.length()) out += "\n"; out += "Already tracked: " + already; }
  ackWithText(envId, out, false);
}

void cmdScore(const String& envId, const String& text) {
  String ids[4], handles[4];
  long vals[4];
  int mc, vc;
  parseCommandText(text, ids, handles, mc, vals, vc, 4);

  if (mc != 2 || vc != 2) {
    ackWithText(envId,
                "Usage: `/score @you 21 @opponent 15`\nGive exactly two players and two scores.\n"
                "_Tip: pick each player from Slack's autocomplete popup - a typed @name that isn't autocompleted doesn't count as a mention._",
                false);
    return;
  }
  if (ids[0] == ids[1]) { ackWithText(envId, "A player can't play against themselves. \xF0\x9F\x8F\x93", false); return; }
  if (vals[0] == vals[1]) { ackWithText(envId, "Ping pong games can't tie - one score must be higher.", false); return; }

  String n0 = handles[0].length() ? handles[0] : ids[0];
  String n1 = handles[1].length() ? handles[1] : ids[1];
  if (!dbExists(ids[0].c_str())) dbRegister(ids[0].c_str(), n0.c_str());
  if (!dbExists(ids[1].c_str())) dbRegister(ids[1].c_str(), n1.c_str());

  String winId, loseId;
  long ws, ls;
  if (vals[0] > vals[1]) { winId = ids[0]; loseId = ids[1]; ws = vals[0]; ls = vals[1]; }
  else { winId = ids[1]; loseId = ids[0]; ws = vals[1]; ls = vals[0]; }

  MatchResult r = dbRecord(winId.c_str(), loseId.c_str(), ws, ls);
  int d = (int)lroundf(r.delta);

  // <@UID> renders as a real, clickable Slack mention of the player.
  String wm = "<@" + winId + ">";
  String lm = "<@" + loseId + ">";
  String msg = "\xF0\x9F\x8F\x93 " + wm + " defeated " + lm + "  *" + String(ws) + "\xE2\x80\x93" + String(ls) + "*\n";
  msg += "> \xE2\x96\xB2 " + wm + " \xE2\x86\x92 *" + String((int)lroundf(r.winnerRating)) + "*  (+" + String(d) + ")\n";
  msg += "> \xE2\x96\xBC " + lm + " \xE2\x86\x92 *" + String((int)lroundf(r.loserRating)) + "*  (\xE2\x88\x92" + String(d) + ")";
  ackWithText(envId, msg, true);
}

// ---- incoming WebSocket messages -----------------------------------------
void handleText(uint8_t* payload, size_t length) {
  JsonDocument doc;
  DeserializationError e = deserializeJson(doc, payload, length);
  if (e) { Serial.printf("json parse error: %s\n", e.c_str()); return; }

  String type = String((const char*)(doc["type"] | ""));
  if (type == "hello") { Serial.println("Slack hello - ready for commands."); return; }
  if (type == "disconnect") {  // Slack rotates connections periodically
    Serial.println("Slack requested reconnect.");
    webSocket.disconnect();
    gConnected = false;
    return;
  }
  if (!doc["envelope_id"].is<const char*>()) return;
  String envId = String((const char*)doc["envelope_id"]);

  if (type == "slash_commands") {
    JsonObject p = doc["payload"].as<JsonObject>();
    String command = String((const char*)(p["command"] | ""));
    String text = String((const char*)(p["text"] | ""));
    if (command == "/scoreboard") cmdScoreboard(envId);
    else if (command == "/register") cmdRegister(envId, text);
    else if (command == "/score") cmdScore(envId, text);
    else if (command == "/undo") cmdUndo(envId);
    else ackEnvelope(envId);
  } else {
    ackEnvelope(envId);  // ack anything else so Slack doesn't retry it
  }
}

void webSocketEvent(WStype_t type, uint8_t* payload, size_t length) {
  switch (type) {
    case WStype_CONNECTED:    gConnected = true;  Serial.println("WSS connected."); break;
    case WStype_DISCONNECTED: gConnected = false; Serial.println("WSS disconnected."); break;
    case WStype_TEXT:         handleText(payload, length); break;
    case WStype_ERROR:        Serial.println("WSS error."); break;
    default: break;
  }
}

// ---- connection setup -----------------------------------------------------
// Ask Slack for a fresh wss:// URL (single-use, short-lived).
bool slackGetWsUrl(String& host, String& path) {
  WiFiClientSecure client;
  client.setInsecure();  // NOTE: skips TLS cert verification (see README)
  HTTPClient https;
  if (!https.begin(client, "https://slack.com/api/apps.connections.open")) return false;
  https.addHeader("Authorization", String("Bearer ") + SLACK_APP_TOKEN);
  https.addHeader("Content-Type", "application/x-www-form-urlencoded");
  int code = https.POST("");
  String body = https.getString();
  https.end();
  if (code != 200) { Serial.printf("connections.open HTTP %d: %s\n", code, body.c_str()); return false; }

  JsonDocument doc;
  if (deserializeJson(doc, body) || !(doc["ok"] | false)) {
    Serial.printf("connections.open error: %s\n", body.c_str());
    return false;
  }
  String url = String((const char*)(doc["url"] | ""));
  if (!url.startsWith("wss://")) return false;
  String rest = url.substring(6);
  int slash = rest.indexOf('/');
  if (slash < 0) return false;
  host = rest.substring(0, slash);
  path = rest.substring(slash);
  return true;
}

void connectSocket() {
  gLastAttempt = millis();
  String host, path;
  if (!slackGetWsUrl(host, path)) { Serial.println("Could not get WSS url; will retry."); return; }
  Serial.printf("Connecting WSS to %s\n", host.c_str());
  webSocket.beginSSL(host.c_str(), 443, path.c_str());
  webSocket.enableHeartbeat(20000, 5000, 2);
  webSocket.setReconnectInterval(15000);
}

void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.println("\nPing Pong Elo (ESP32) starting...");

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.print("WiFi");
  while (WiFi.status() != WL_CONNECTED) { delay(400); Serial.print("."); }
  Serial.printf("\nWiFi OK, IP %s\n", WiFi.localIP().toString().c_str());

  if (!LittleFS.begin(true)) Serial.println("LittleFS mount failed!");
  dbLoad();

  webSocket.onEvent(webSocketEvent);
  connectSocket();
}

void loop() {
  webSocket.loop();
  if (!gConnected && millis() - gLastAttempt > 5000) connectSocket();
}
