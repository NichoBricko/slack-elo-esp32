// Player store, persisted to the ESP32 flash (LittleFS) as /elo.json.
// Held in one in-memory JSON document; re-serialised on every change.
// Shape: { "players": { "<slackId>": {name,rating,wins,losses} },
//          "lastMatch": {winner,loser,scores,ratings_before} }   // for /undo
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
#ifndef ELO_K
#define ELO_K 32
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
  float winnerRating;
  float loserRating;
  float delta;
};

struct UndoResult {
  bool ok;
  String winnerId;   // Slack user ids, for <@id> mentions in the reply
  String loserId;
  String winnerName;
  String loserName;
  long winnerScore;
  long loserScore;
  float winnerRating;
  float loserRating;
};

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

inline MatchResult dbRecord(const char* winId, const char* loseId, long ws, long ls) {
  JsonObject players = gDB["players"].as<JsonObject>();
  float wBefore = players[winId]["rating"] | (float)ELO_START;
  float lBefore = players[loseId]["rating"] | (float)ELO_START;
  float wr = wBefore, lr = lBefore;
  float delta = eloApply(&wr, &lr, ELO_K);
  players[winId]["rating"] = wr;
  players[loseId]["rating"] = lr;
  players[winId]["wins"] = (int)(players[winId]["wins"] | 0) + 1;
  players[loseId]["losses"] = (int)(players[loseId]["losses"] | 0) + 1;

  // Remember this match so /undo can reverse it (single-level).
  JsonObject lm = gDB["lastMatch"].to<JsonObject>();
  lm["winner"] = String(winId);   // copy
  lm["loser"] = String(loseId);   // copy
  lm["winner_score"] = ws;
  lm["loser_score"] = ls;
  lm["winner_rating_before"] = wBefore;
  lm["loser_rating_before"] = lBefore;

  dbSave();
  return {wr, lr, delta};
}

// Reverse the most recent match (if any). Restores exact pre-match ratings.
inline UndoResult dbUndo() {
  UndoResult u;
  u.ok = false;
  if (!gDB["lastMatch"].is<JsonObject>()) return u;

  JsonObject m = gDB["lastMatch"].as<JsonObject>();
  String winId = String((const char*)(m["winner"] | ""));
  String loseId = String((const char*)(m["loser"] | ""));
  float wBefore = m["winner_rating_before"] | (float)ELO_START;
  float lBefore = m["loser_rating_before"] | (float)ELO_START;
  u.winnerScore = m["winner_score"] | 0;
  u.loserScore = m["loser_score"] | 0;

  JsonObject players = gDB["players"].as<JsonObject>();
  if (players[winId].is<JsonObject>()) {
    players[winId]["rating"] = wBefore;
    int w = players[winId]["wins"] | 0;
    players[winId]["wins"] = w > 0 ? w - 1 : 0;
    u.winnerName = String((const char*)(players[winId]["name"] | winId.c_str()));
  } else {
    u.winnerName = winId;
  }
  if (players[loseId].is<JsonObject>()) {
    players[loseId]["rating"] = lBefore;
    int l = players[loseId]["losses"] | 0;
    players[loseId]["losses"] = l > 0 ? l - 1 : 0;
    u.loserName = String((const char*)(players[loseId]["name"] | loseId.c_str()));
  } else {
    u.loserName = loseId;
  }

  u.winnerId = winId;
  u.loserId = loseId;
  u.winnerRating = wBefore;
  u.loserRating = lBefore;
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
