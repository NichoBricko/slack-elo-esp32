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
// "> ▲ <@U1> → *1016*  (+16)" — arrow and sign follow the player's actual
// delta: with per-player K and set-counting, even a series winner can drop.
String ratingLine(const String& mention, float rating, float delta) {
  bool up = delta >= 0;
  int d = (int)lroundf(fabsf(delta));
  return String("> ") + (up ? "\xE2\x96\xB2 " : "\xE2\x96\xBC ") + mention + " \xE2\x86\x92 *" +
         String((int)lroundf(rating)) + "*  (" + (up ? "+" : "\xE2\x88\x92") + String(d) + ")";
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

// One cell of a Slack `table` block.
void addCell(JsonArray row, const String& text) {
  JsonObject c = row.add<JsonObject>();
  c["type"] = "raw_text";
  c["text"] = text;  // String → copied into the document
}

// ---- command handlers -----------------------------------------------------
// Scoreboard as Block Kit: a large header, a native `table` block (real
// columns — no monospace tricks, so alignment can't break), small footer.
void cmdScoreboard(const String& envId) {
  Row rows[MAX_PLAYERS];
  int n = dbCollectSorted(rows);
  if (n == 0) {
    ackWithText(envId, "No games played yet. Log one with `/score @you 3 @opp 2`.", false);
    return;
  }

  for (int i = 0; i < n; i++) rows[i].name = prettyName(rows[i].name);

  int totalGames = 0;  // wins count sets, so this sums to total sets played
  for (int i = 0; i < n; i++) totalGames += rows[i].wins;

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

  JsonObject t = blocks.add<JsonObject>();
  t["type"] = "table";
  JsonArray cs = t["column_settings"].to<JsonArray>();
  const char* aligns[5] = {"right", "left", "right", "right", "right"};
  for (int i = 0; i < 5; i++) cs.add<JsonObject>()["align"] = aligns[i];
  JsonArray trs = t["rows"].to<JsonArray>();
  JsonArray hr = trs.add<JsonArray>();
  addCell(hr, "#");
  addCell(hr, "Player");
  addCell(hr, "Elo");
  addCell(hr, "W");
  addCell(hr, "L");
  for (int i = 0; i < n; i++) {
    JsonArray tr = trs.add<JsonArray>();
    addCell(tr, String(i + 1));
    addCell(tr, rows[i].name);
    addCell(tr, String((int)lroundf(rows[i].rating)));
    addCell(tr, String(rows[i].wins));
    addCell(tr, String(rows[i].losses));
  }

  JsonObject c = blocks.add<JsonObject>();
  c["type"] = "context";
  JsonObject ce = c["elements"].to<JsonArray>().add<JsonObject>();
  ce["type"] = "mrkdwn";
  String footer = "_" + String(totalGames) + " games played_";
  if (totalGames > 0)
    footer = "\xF0\x9F\x91\x91 *" + rows[0].name + "* holds the top spot  \xC2\xB7  " + footer;
  ce["text"] = footer;

  String out;
  serializeJson(a, out);
  webSocket.sendTXT(out);
}

void cmdUndo(const String& envId) {
  UndoResult u = dbUndo();
  if (!u.ok) { ackWithText(envId, "Nothing to undo - no match recorded yet.", false); return; }
  String am = "<@" + u.aId + ">";
  String bm = "<@" + u.bId + ">";
  String msg = "\xE2\x86\xA9\xEF\xB8\x8F Match undone: " + am + " vs " + bm + "  *" +
               String(u.scoreA) + "\xE2\x80\x93" + String(u.scoreB) + "* is off the books\n";
  msg += "> " + am + " back to *" + String((int)lroundf(u.ratingA)) + "*  \xC2\xB7  " +
         bm + " back to *" + String((int)lroundf(u.ratingB)) + "*";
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
                "Usage: `/score @you 3 @opponent 2`\nGive both players and the *sets* each of them won.\n"
                "_Tip: pick each player from Slack's autocomplete popup - a typed @name that isn't autocompleted doesn't count as a mention._",
                false);
    return;
  }
  if (ids[0] == ids[1]) { ackWithText(envId, "A player can't play against themselves. \xF0\x9F\x8F\x93", false); return; }

  long setsA = vals[0], setsB = vals[1];
  if (setsA + setsB == 0) { ackWithText(envId, "Log at least one set - e.g. `/score @you 3 @opponent 2`.", false); return; }
  if (setsA > 9 || setsB > 9) {
    ackWithText(envId, "Scores are *sets won*, not points - a 3\xE2\x80\x93""2 series is `/score @you 3 @opponent 2`.", false);
    return;
  }

  String n0 = handles[0].length() ? handles[0] : ids[0];
  String n1 = handles[1].length() ? handles[1] : ids[1];
  if (!dbExists(ids[0].c_str())) dbRegister(ids[0].c_str(), n0.c_str());
  if (!dbExists(ids[1].c_str())) dbRegister(ids[1].c_str(), n1.c_str());

  MatchResult r = dbRecordSeries(ids[0].c_str(), ids[1].c_str(), setsA, setsB);

  // <@UID> renders as a real, clickable Slack mention of the player.
  String am = "<@" + ids[0] + ">";
  String bm = "<@" + ids[1] + ">";
  String head;
  if (setsA > setsB)
    head = "\xF0\x9F\x8F\x93 " + am + " defeated " + bm + "  *" + String(setsA) + "\xE2\x80\x93" + String(setsB) + "*";
  else if (setsB > setsA)
    head = "\xF0\x9F\x8F\x93 " + bm + " defeated " + am + "  *" + String(setsB) + "\xE2\x80\x93" + String(setsA) + "*";
  else
    head = "\xF0\x9F\x8F\x93 " + am + " and " + bm + " split the series  *" + String(setsA) + "\xE2\x80\x93" + String(setsB) + "*";
  String msg = head + "\n" + ratingLine(am, r.ratingA, r.deltaA) + "\n" + ratingLine(bm, r.ratingB, r.deltaB);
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
