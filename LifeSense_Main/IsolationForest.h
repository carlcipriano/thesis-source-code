// =============================================================================
//  IsolationForest.h - SCORING and TRAINING an Isolation Forest on the ESP32-S3.
//
//  WHY THIS FILE EXISTS
//  scikit-learn cannot run on a microcontroller. But scoring an Isolation
//  Forest is only walking binary trees, and GROWING one is only picking random
//  cuts - both easy for a microcontroller. So:
//    - the first model is trained on the PC (docs/iforest_pipeline.py) and
//      exported as C arrays (iforest_model.h);
//    - from then on the panel re-grows its own forest from its memory of the
//      household (Learn.h), with the trainer at the bottom of this file.
//  One scorer serves both: an IfModel is just pointers to the arrays.
//
//  THE IDEA IN ONE PARAGRAPH
//  Each tree cuts the training hours apart with random questions - "is
//  feature k below this value?" - until every hour stands alone. An ordinary
//  hour sits among many similar ones and takes many questions to separate; an
//  unusual hour is cut off in few. The score is built from how FEW questions
//  it takes, averaged over every tree: about 0.5 for an ordinary hour, towards
//  1 for a strange one.
//
//  THE ARRAY FORMAT
//  One node per entry. A SPLIT has a feature index, a threshold, and the
//  positions of its two children counted from the start of its tree. A LEAF
//  has feature -1, and its threshold slot carries c(n): the extra path length
//  the n points that stopped together in that leaf would still have needed.
//
//  PROVED, NOT ASSUMED - TWICE
//    ifSelfTest()     the PC model: the panel scores the pipeline's test hour
//                     and must get the pipeline's score.
//    ifTrainerTest()  the trainer (Learn.h): grown from the starting memory,
//                     the panel's forest must have exactly the node count and
//                     path length that docs/panel_learning.py computed with the
//                     same algorithm and the same random numbers.
// =============================================================================

#pragma once
#include <math.h>
#include <stdint.h>
#include "iforest_model.h"          // the PC's trees, usual values and lines
#include "iforest_learn.h"          // the starting memory and the trainer's proof

// -----------------------------------------------------------------------------
//  A model: usual values, forest, alert lines.
// -----------------------------------------------------------------------------
struct IfModel {
  const int8_t   *feat;              // per node: feature, -1 = leaf
  const float    *thr;               // per node: cut value, or c(n) at a leaf
  const int16_t  *left;              // per node: children, within the tree
  const int16_t  *right;
  const uint32_t *offs;              // per tree: its first node
  uint16_t nTrees;
  uint32_t nNodes;
  float    cNorm;                    // c(points per tree): the yardstick
  float    usual[IF_N_FEATURES][2][24];
  float    spread[IF_N_FEATURES][2][24];
  float    lines[3];                 // notice, warning, critical - always the PC's
  bool     fromPanel;                // false = the PC model in flash
};

static uint32_t ifPcOffs[IF_N_TREES];      // the PC's offsets, widened once
static IfModel  ifPc;                      // the PC model


// -----------------------------------------------------------------------------
//  Wrap the flash arrays as a model. Called once at start-up.
// -----------------------------------------------------------------------------
static void ifPcInit() {
  for (uint16_t t = 0; t < IF_N_TREES; t++) ifPcOffs[t] = if_tree_offset[t];
  ifPc.feat = if_feature; ifPc.thr = if_threshold;
  ifPc.left = if_left;    ifPc.right = if_right;
  ifPc.offs = ifPcOffs;
  ifPc.nTrees = IF_N_TREES; ifPc.nNodes = IF_N_NODES;
  ifPc.cNorm = IF_C_NORM;
  memcpy(ifPc.usual, IF_USUAL, sizeof(ifPc.usual));
  memcpy(ifPc.spread, IF_SPREAD, sizeof(ifPc.spread));
  ifPc.lines[0] = IF_THRESH_NOTICE;
  ifPc.lines[1] = IF_THRESH_WARNING;
  ifPc.lines[2] = IF_THRESH_CRITICAL;
  ifPc.fromPanel = false;
}


// -----------------------------------------------------------------------------
//  One tree: follow the questions from the root to a leaf, and return how many
//  were asked plus that leaf's correction. "<=" goes LEFT, as in sklearn.
// -----------------------------------------------------------------------------
// Returned in double: rounding each tree's length to float before summing
// cost 6 millionths over 200 trees, measured, and the trainer's proof is exact.
static double ifPathLength(const IfModel &m, uint16_t tree, const float *x) {
  const uint32_t base = m.offs[tree];
  uint32_t node = 0;
  uint16_t depth = 0;
  while (m.feat[base + node] >= 0) {
    const int8_t f = m.feat[base + node];
    node = (x[f] <= m.thr[base + node]) ? m.left[base + node] : m.right[base + node];
    depth++;
  }
  return (double)depth + (double)m.thr[base + node];
}

// The path lengths of every tree, summed in double, tree 0 first - the same
// order and precision as the Python, so the sum agrees to the last bit.
static double ifPathSum(const IfModel &m, const float *x) {
  double total = 0.0;
  for (uint16_t t = 0; t < m.nTrees; t++) total += ifPathLength(m, t, x);
  return total;
}

// The anomaly score of one hour: 2 ^ -(average path length / c(psi)).
static float ifScore(const IfModel &m, const float x[IF_N_FEATURES]) {
  return (float)pow(2.0, -(ifPathSum(m, x) / m.nTrees) / (double)m.cNorm);
}

// An hour's readings -> its features: how far from the usual for this hour,
// in spreads. Computed in double and rounded once, as the Python does.
static void ifFeatures(const IfModel &m, const float raw[IF_N_FEATURES],
                       uint8_t dt, uint8_t hr, float z[IF_N_FEATURES]) {
  for (uint8_t k = 0; k < IF_N_FEATURES; k++) {
    z[k] = (float)(((double)raw[k] - (double)m.usual[k][dt][hr]) / (double)m.spread[k][dt][hr]);
  }
}


// -----------------------------------------------------------------------------
//  The PC model's parity check: score the pipeline's test vector and compare
//  with the score the PC computed. Anything above 1e-5 means the panel is NOT
//  running the model that was trained, and its scores must not be trusted.
// -----------------------------------------------------------------------------
static float ifSelfTest(float *scoreOut = nullptr) {
  float s = ifScore(ifPc, IF_TEST_X);
  if (scoreOut) *scoreOut = s;
  return fabsf(s - IF_TEST_SCORE);
}


// =============================================================================
//  THE TRAINER - Liu, Ting & Zhou (2008), as docs/panel_learning.py runs it.
//  Each step is the twin of learn_fit() there; change one, change both, and
//  the start-up proof (ifTrainerTest in Learn.h) will say if they drifted.
// =============================================================================

#define IF_NODE_CAP ((uint32_t)IF_N_TREES * (2 * LEARN_PSI_MAX - 1))   // 511 per tree at most

// Storage for one grown forest, in PSRAM (about 0.9 MB at full size).
struct IfBuf {
  int8_t   *feat;
  float    *thr;
  int16_t  *left, *right;
  uint32_t *offs;
  uint32_t  n;                       // nodes used
};

static bool ifBufAlloc(IfBuf &b) {
  b.feat  = (int8_t *)  ps_malloc(IF_NODE_CAP);
  b.thr   = (float *)   ps_malloc(IF_NODE_CAP * sizeof(float));
  b.left  = (int16_t *) ps_malloc(IF_NODE_CAP * sizeof(int16_t));
  b.right = (int16_t *) ps_malloc(IF_NODE_CAP * sizeof(int16_t));
  b.offs  = (uint32_t *)ps_malloc(IF_N_TREES * sizeof(uint32_t));
  b.n = 0;
  return b.feat && b.thr && b.left && b.right && b.offs;
}

// xorshift32 (Marsaglia 2003) - identical to Rng in panel_learning.py.
static uint32_t ifRand(uint32_t &s) {
  s ^= s << 13;
  s ^= s >> 17;
  s ^= s << 5;
  return s;
}

// Grow one node, and everything below it, from rows[0..n). Returns the node's
// position within its tree. rows is re-ordered in place: left part, then right.
static int16_t ifGrow(IfBuf &b, uint32_t base, const float (*X)[IF_N_FEATURES],
                      uint16_t *rows, uint16_t n, uint8_t depth, uint8_t limit,
                      uint32_t &rng) {
  const uint32_t me = b.n++;
  b.feat[me] = -1; b.left[me] = -1; b.right[me] = -1;
  if (depth >= limit || n <= 1) {                  // deep enough, or alone: a leaf
    b.thr[me] = LEARN_CN[n];
    return (int16_t)(me - base);
  }

  const uint8_t f0 = ifRand(rng) % IF_N_FEATURES;  // a random question...
  int8_t f = -1;
  float lo = 0, hi = 0;
  for (uint8_t k = 0; k < IF_N_FEATURES; k++) {    // ...about a feature that varies here
    const uint8_t c = (f0 + k) % IF_N_FEATURES;
    lo = hi = X[rows[0]][c];
    for (uint16_t i = 1; i < n; i++) {
      const float v = X[rows[i]][c];
      if (v < lo) lo = v;
      if (v > hi) hi = v;
    }
    if (hi > lo) { f = c; break; }
  }
  if (f < 0) {                                     // every point identical: a leaf
    b.thr[me] = LEARN_CN[n];
    return (int16_t)(me - base);
  }

  // A random cut between the lowest and highest value. In double, rounded
  // once to float - so C and Python land on the same float.
  const double u = ifRand(rng) / 4294967296.0;     // [0, 1)
  float p = (float)((double)lo + u * ((double)hi - (double)lo));
  if (p >= hi) p = nextafterf(hi, -INFINITY);      // rounding must not reach the top

  uint16_t nl = 0;                                 // partition: <= p to the front
  for (uint16_t i = 0; i < n; i++) {
    if (X[rows[i]][f] <= p) {
      const uint16_t t = rows[i]; rows[i] = rows[nl]; rows[nl] = t;
      nl++;
    }
  }
  b.feat[me] = f;
  b.thr[me] = p;
  b.left[me]  = ifGrow(b, base, X, rows,      nl,     depth + 1, limit, rng);
  b.right[me] = ifGrow(b, base, X, rows + nl, n - nl, depth + 1, limit, rng);
  return (int16_t)(me - base);
}

// Grow the whole forest from n rows. idx is scratch space for n entries.
// Returns c(psi), the yardstick the scores are divided by.
static float ifFit(IfBuf &b, const float (*X)[IF_N_FEATURES], uint16_t n,
                   uint16_t *idx, uint32_t seed) {
  uint32_t rng = seed ? seed : 1;
  const uint16_t psi = n < LEARN_PSI_MAX ? n : LEARN_PSI_MAX;
  uint8_t limit = 0;
  while ((1u << limit) < psi) limit++;             // ceil(log2(psi)): 8 for 256
  b.n = 0;
  for (uint16_t t = 0; t < IF_N_TREES; t++) {
    for (uint16_t i = 0; i < n; i++) idx[i] = i;
    for (uint16_t i = 0; i < psi; i++) {           // partial Fisher-Yates: psi rows
      const uint16_t j = i + ifRand(rng) % (n - i);
      const uint16_t tmp = idx[i]; idx[i] = idx[j]; idx[j] = tmp;
    }
    b.offs[t] = b.n;
    ifGrow(b, b.n, X, idx, psi, 0, limit, rng);
  }
  return LEARN_CN[psi];
}
