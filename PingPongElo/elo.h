// Pure Elo rating math. No I/O, no Slack.
//
//   E = 1 / (1 + 10^((opp - you)/400))       expected score per game
//   new = old + K*(gamesWon - n*E)            over a series of n games
//
// K decays as a player gets established, FIDE-style: provisional players
// move fast, veterans stabilise. With per-player K the two rating changes
// are no longer exactly equal-and-opposite — same as chess.
#pragma once
#include <math.h>

inline float eloExpected(float a, float b) {
  return 1.0f / (1.0f + powf(10.0f, (b - a) / 400.0f));
}

// Rate a series of (setsA + setsB) games between A and B at fixed
// expectation. Updates *a/*b in place; each player's rating change lands in
// *deltaA/*deltaB. Note a favourite can lose points despite winning the
// series, if they won fewer games than their rating predicted.
inline void eloApplySeries(float* a, float* b, long setsA, long setsB,
                           int kA, int kB, float* deltaA, float* deltaB) {
  long n = setsA + setsB;
  float eA = eloExpected(*a, *b);
  *deltaA = kA * ((float)setsA - n * eA);
  *deltaB = kB * ((float)setsB - n * (1.0f - eA));
  *a += *deltaA;
  *b += *deltaB;
}
