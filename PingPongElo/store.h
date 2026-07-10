// Player store, persisted to the ESP32 flash (LittleFS) as /elo.json.
// Held in one in-memory JSON document; re-serialised on every change.
// Shape: { "players": { "<slackId>": {name,rating,wins,losses} },
//          "lastMatch": {a,b,score_a,score_b,ratings_before} }   // for /undo
//
// Scores are SETS: "/score @a 3 @b 2" is five rated games. wins/losses
// count sets won/lost. A player's K factor starts at ELO_K_NEW and drops to
// ELO_K_ESTABLISHED once they have ELO_PROVISIONAL_GAMES sets behind them.
//
// NOTE on ArduinoJson: it stores `const char*` keys and values BY POINTER
// (no copy). Anything that must outlive the caller (player keys, names, the
// lastMatch ids) is therefore written as an Arduino `String`, which forces a
// copy into the document. Lookups may use `const char*` freely.
#pragma once
#include <ArduinoJson.h>   // v7+
#include <LittleFS.h>
#include <math.h>
#include "elo.h"

#ifndef ELO_START
#define ELO_START 1000
#endif
#ifndef ELO_K_NEW
#define ELO_K_NEW 32             // K while provisional
#endif
#ifndef ELO_K_ESTABLISHED
#define ELO_K_ESTABLISHED 16     // K once established
#endif
#ifndef ELO_PROVISIONAL_GAMES
#define ELO_PROVISIONAL_GAMES 20 // sets played before a player is established
#endif

#define MAX_PLAYERS 40
static const char* DB_PATH = "/elo.json";

JsonDocument gDB;  // { "players": {...}, "lastMatch": {...} }

struct Row {
  String name;
  float rating;
  int wins;
  int losses;
};

struct MatchResult {
  float ratingA;
  float ratingB;
  float deltaA;
  float deltaB;
};

struct UndoResult {
  bool ok;
  String aId;   // Slack user ids, for <@id> mentions in the reply
  String bId;
  long scoreA;
  long scoreB;
  float ratingA;  // restored (pre-match) ratings
  float ratingB;
};

inline int kFor(int games) {
  return games < ELO_PROVISIONAL_GAMES ? ELO_K_NEW : ELO_K_ESTABLISHED;
}

inline void dbLoad() {
  if (LittleFS.exists(DB_PATH)) {
    File f = LittleFS.open(DB_PATH, "r");
    if (f) {
      DeserializationError e = deserializeJson(gDB, f);
      f.close();
      if (!e && gDB["players"].is<JsonObject>()) return;
    }
  }
  gDB.clear();
  gDB["players"].to<JsonObject>();
}

inline void dbSave() {
  File f = LittleFS.open(DB_PATH, "w");
  if (!f) { Serial.println("dbSave: open failed"); return; }
  serializeJson(gDB, f);
  f.close();
}

inline bool dbExists(const char* id) {
  return gDB["players"][id].is<JsonObject>();
}

// Returns true if newly created, false if already present (name refreshed).
inline bool dbRegister(const char* id, const char* name) {
  JsonObject players = gDB["players"].as<JsonObject>();
  if (players[id].is<JsonObject>()) {
    players[id]["name"] = String(name);  // copy
    dbSave();
    return false;
  }
  JsonObject p = players[String(id)].to<JsonObject>();  // copy key
  p["name"] = String(name);                             // copy value
  p["rating"] = (float)ELO_START;
  p["wins"] = 0;
  p["losses"] = 0;
  dbSave();
  return true;
}

// Rate a series: setsA/setsB are the sets each player won.
inline MatchResult dbRecordSeries(const char* idA, const char* idB,
                                  long setsA, long setsB) {
  JsonObject players = gDB["players"].as<JsonObject>();
  float ra = players[idA]["rating"] | (float)ELO_START;
  float rb = players[idB]["rating"] | (float)ELO_START;
  float raBefore = ra, rbBefore = rb;
  int gamesA = (int)(players[idA]["wins"] | 0) + (int)(players[idA]["losses"] | 0);
  int gamesB = (int)(players[idB]["wins"] | 0) + (int)(players[idB]["losses"] | 0);

  float da, db;
  eloApplySeries(&ra, &rb, setsA, setsB, kFor(gamesA), kFor(gamesB), &da, &db);

  players[idA]["rating"] = ra;
  players[idB]["rating"] = rb;
  players[idA]["wins"] = (long)(players[idA]["wins"] | 0) + setsA;
  players[idA]["losses"] = (long)(players[idA]["losses"] | 0) + setsB;
  players[idB]["wins"] = (long)(players[idB]["wins"] | 0) + setsB;
  players[idB]["losses"] = (long)(players[idB]["losses"] | 0) + setsA;

  // Remember this series so /undo can reverse it (single-level).
  JsonObject lm = gDB["lastMatch"].to<JsonObject>();
  lm["a"] = String(idA);   // copy
  lm["b"] = String(idB);   // copy
  lm["score_a"] = setsA;
  lm["score_b"] = setsB;
  lm["a_rating_before"] = raBefore;
  lm["b_rating_before"] = rbBefore;

  dbSave();
  return {ra, rb, da, db};
}

// Reverse the most recent series (if any). Restores exact pre-match ratings.
inline UndoResult dbUndo() {
  UndoResult u;
  u.ok = false;
  if (!gDB["lastMatch"].is<JsonObject>()) return u;

  JsonObject m = gDB["lastMatch"].as<JsonObject>();
  String aId, bId;
  long sa, sb, winsA, lossesA, winsB, lossesB;
  float raBefore, rbBefore;

  if (m["a"].is<const char*>()) {  // current format: sets
    aId = String((const char*)m["a"]);
    bId = String((const char*)m["b"]);
    sa = m["score_a"] | 0;
    sb = m["score_b"] | 0;
    raBefore = m["a_rating_before"] | (float)ELO_START;
    rbBefore = m["b_rating_before"] | (float)ELO_START;
    winsA = sa; lossesA = sb; winsB = sb; lossesB = sa;
  } else {  // legacy format (pre-sets firmware): winner/loser, one game
    aId = String((const char*)(m["winner"] | ""));
    bId = String((const char*)(m["loser"] | ""));
    sa = m["winner_score"] | 0;
    sb = m["loser_score"] | 0;
    raBefore = m["winner_rating_before"] | (float)ELO_START;
    rbBefore = m["loser_rating_before"] | (float)ELO_START;
    winsA = 1; lossesA = 0; winsB = 0; lossesB = 1;
  }

  JsonObject players = gDB["players"].as<JsonObject>();
  if (players[aId].is<JsonObject>()) {
    players[aId]["rating"] = raBefore;
    long w = players[aId]["wins"] | 0;
    long l = players[aId]["losses"] | 0;
    players[aId]["wins"] = w > winsA ? w - winsA : 0;
    players[aId]["losses"] = l > lossesA ? l - lossesA : 0;
  }
  if (players[bId].is<JsonObject>()) {
    players[bId]["rating"] = rbBefore;
    long w = players[bId]["wins"] | 0;
    long l = players[bId]["losses"] | 0;
    players[bId]["wins"] = w > winsB ? w - winsB : 0;
    players[bId]["losses"] = l > lossesB ? l - lossesB : 0;
  }

  u.aId = aId;
  u.bId = bId;
  u.scoreA = sa;
  u.scoreB = sb;
  u.ratingA = raBefore;
  u.ratingB = rbBefore;
  u.ok = true;
  gDB.as<JsonObject>().remove("lastMatch");
  dbSave();
  return u;
}

// Fill rows[] sorted by rating desc; returns count.
inline int dbCollectSorted(Row rows[]) {
  JsonObject players = gDB["players"].as<JsonObject>();
  int n = 0;
  for (JsonPair kv : players) {
    if (n >= MAX_PLAYERS) break;
    JsonObject p = kv.value().as<JsonObject>();
    rows[n].name = String((const char*)(p["name"] | ""));
    rows[n].rating = p["rating"] | (float)ELO_START;
    rows[n].wins = p["wins"] | 0;
    rows[n].losses = p["losses"] | 0;
    n++;
  }
  for (int i = 1; i < n; i++) {  // insertion sort, desc by rating
    Row key = rows[i];
    int j = i - 1;
    while (j >= 0 && rows[j].rating < key.rating) {
      rows[j + 1] = rows[j];
      j--;
    }
    rows[j + 1] = key;
  }
  return n;
}
