// Pure Elo rating math. No I/O, no Slack.
//
//   E = 1 / (1 + 10^((opp - you)/400))      expected score (0..1)
//   new = old + K*(result - E)               result = 1 win, 0 loss
// Winner gains exactly what the loser drops.
#pragma once
#include <math.h>

inline float eloExpected(float a, float b) {
  return 1.0f / (1.0f + powf(10.0f, (b - a) / 400.0f));
}

// Updates *winner and *loser in place; returns points the winner gained.
inline float eloApply(float* winner, float* loser, int k) {
  float e = eloExpected(*winner, *loser);
  float delta = k * (1.0f - e);
  *winner += delta;
  *loser -= delta;
  return delta;
}
