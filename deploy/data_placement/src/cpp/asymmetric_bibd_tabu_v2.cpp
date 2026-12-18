// Variant V2: sampling and scoring both biased toward the sparser endpoint.
//
// Focus-budget split (samples more from the sparser side):
//   num_hi = counts[lo] * (hi - mu)
//   num_lo = counts[hi] * (mu - lo)
//   w_hi   = num_hi / (num_hi + num_lo)
//
// dev2 tiebreaker (rewards sparser-side reductions with a soft anchor on the
// abundant side, so it does not drift arbitrarily):
//   term_hi = counts[lo] * |hi - mu|
//   term_lo = counts[hi] * |lo - mu|
//   dev2    = min(term_hi, term_lo) + kSoftAnchor * max(term_hi, term_lo)
//
// Since w_hi and dev2 share the same "opposite-count x this-side distance"
// factors, sampling and scoring pull in the same direction; the min form
// ensures dev2 improves only when the sparser endpoint's count shrinks.
// Everything else identical to asymmetric_bibd_tabu.cpp.
//
// Build:
//   g++ -O3 -std=c++17 -o asymmetric_bibd_tabu_v2 asymmetric_bibd_tabu_v2.cpp
//
// Run:
//   ./asymmetric_bibd_tabu_v2 --v 10 --b 15 --r 6 --k 4 --time-budget 30

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>
#include <map>
#include <random>
#include <string>
#include <utility>
#include <vector>

using Clock = std::chrono::steady_clock;
using Rng = std::mt19937_64;
using Bits = std::vector<uint64_t>;
using Counts = std::vector<int>;  // indexed by lambda value

// ---------- bitmap helpers ----------
static inline int bs_words(int nbits) { return (nbits + 63) >> 6; }
static inline void bs_set(Bits &b, int i) { b[i >> 6] |= static_cast<uint64_t>(1) << (i & 63); }
static inline void bs_clr(Bits &b, int i) { b[i >> 6] &= ~(static_cast<uint64_t>(1) << (i & 63)); }
static inline bool bs_test(const Bits &b, int i) { return (b[i >> 6] >> (i & 63)) & 1; }

struct Change {
  int row1, row2, old_val, new_val;
};

struct Score {
  int range;
  // Sparser-endpoint tiebreaker with a soft anchor on the abundant side:
  //   dev2 = min(counts[lo]*|hi-mu|, counts[hi]*|lo-mu|)
  //        + kSoftAnchor * max(...)
  // The min term is the primary pressure (reducing the sparser endpoint's
  // count), while kSoftAnchor keeps the abundant side from drifting.
  double dev2;
  bool operator<(const Score &o) const { return range < o.range || (range == o.range && dev2 < o.dev2); }
  bool operator>=(const Score &o) const { return !(*this < o); }
};

// ---------- utilities ----------
static inline int rand_range(Rng &rng, int n) {
  return static_cast<int>(std::uniform_int_distribution<int>(0, n - 1)(rng));
}

// Mean of lambda over all pairs, constant for a fixed (v, b, r, k). Used both
// by the search loop (as tie-break weight) and by verify().
static inline double lambda_mean(int v, int b, int k) {
  if (v <= 1) return 0.0;
  return static_cast<double>(b) * k * (k - 1) / (static_cast<double>(v) * (v - 1));
}

// Weight for the "hi" side of a hi/lo split, combining distance-from-mu and
// opposite-side sparsity. numerator_hi uses counts[lo]*(hi-mu) so that when
// counts[hi] is small the hi side dominates; distance scales the magnitude.
// Returns 0.5 when the denominator degenerates.
static inline double hi_weight(int lo, int hi, double mu, const Counts &counts) {
  double d_hi = static_cast<double>(hi) - mu;
  double d_lo = mu - static_cast<double>(lo);
  double num_hi = static_cast<double>(counts[lo]) * d_hi;
  double num_lo = static_cast<double>(counts[hi]) * d_lo;
  double denom = num_hi + num_lo;
  return (denom > 0) ? num_hi / denom : 0.5;
}

// Reservoir-sample from sparse vector `src`, keeping only elements NOT set in
// bitmap `excl`. Returns -1 if no candidate is available.
static inline int pick_and_not(const std::vector<int> &src, const Bits &excl, Rng &rng) {
  int chosen = -1, seen = 0;
  for (int x : src) {
    if (bs_test(excl, x)) continue;
    ++seen;
    if (rand_range(rng, seen) == 0) chosen = x;
  }
  return chosen;
}

// Reservoir-sample from sparse vector `src`, keeping only elements that ARE
// set in bitmap `incl`. Returns -1 if no candidate is available.
static inline int pick_and(const std::vector<int> &src, const Bits &incl, Rng &rng) {
  int chosen = -1, seen = 0;
  for (int x : src) {
    if (!bs_test(incl, x)) continue;
    ++seen;
    if (rand_range(rng, seen) == 0) chosen = x;
  }
  return chosen;
}

static inline int pick_excluding(const std::vector<int> &src, int excl, Rng &rng) {
  int chosen = -1, seen = 0;
  for (int x : src) {
    if (x == excl) continue;
    ++seen;
    if (rand_range(rng, seen) == 0) chosen = x;
  }
  return chosen;
}

// Remove first occurrence of `old_val` via swap-with-back + pop_back.
static inline void vec_erase_unordered(std::vector<int> &v, int old_val) {
  for (size_t k = 0; k < v.size(); ++k) {
    if (v[k] == old_val) {
      v[k] = v.back();
      v.pop_back();
      return;
    }
  }
}

// ---------- initial design ----------
static void greedy_balanced_initial(int v,
                                    int b,
                                    int r,
                                    int k,
                                    Rng &rng,
                                    std::vector<std::vector<int>> &row_cols,
                                    std::vector<Bits> &row_bits,
                                    std::vector<std::vector<int>> &col_rows,
                                    std::vector<Bits> &col_bits) {
  row_cols.assign(v, {});
  col_rows.assign(b, {});
  row_bits.assign(v, {});
  col_bits.assign(b, {});
  int Wb = bs_words(b), Wv = bs_words(v);
  for (int i = 0; i < v; ++i) row_bits[i].assign(Wb, 0);
  for (int j = 0; j < b; ++j) col_bits[j].assign(Wv, 0);

  std::vector<int> remaining(v, r);
  std::vector<std::pair<int, double>> eligible;
  eligible.reserve(v);
  std::uniform_real_distribution<double> ur(0.0, 1.0);

  for (int j = 0; j < b; ++j) {
    eligible.clear();
    for (int i = 0; i < v; ++i) {
      if (remaining[i] > 0) eligible.emplace_back(i, ur(rng));
    }
    std::sort(eligible.begin(), eligible.end(), [&](const auto &x, const auto &y) {
      int rx = remaining[x.first];
      int ry = remaining[y.first];
      if (rx != ry) return rx > ry;
      return x.second < y.second;
    });
    int take = std::min(k, static_cast<int>(eligible.size()));
    for (int t = 0; t < take; ++t) {
      int i = eligible[t].first;
      row_cols[i].push_back(j);
      bs_set(row_bits[i], j);
      col_rows[j].push_back(i);
      bs_set(col_bits[j], i);
      --remaining[i];
    }
  }
}

// ---------- concurrence matrix (Optimization 2: by column) ----------
// Complexity: O(b * k^2) instead of O(v^2) set intersections.
static std::vector<std::vector<int>> compute_lambda(const std::vector<std::vector<int>> &col_rows, int v) {
  std::vector<std::vector<int>> lam(v, std::vector<int>(v, 0));
  for (const auto &members : col_rows) {
    int m = static_cast<int>(members.size());
    for (int a = 0; a < m; ++a) {
      int ia = members[a];
      auto &row_ia = lam[ia];
      for (int c = a + 1; c < m; ++c) {
        int ib = members[c];
        ++row_ia[ib];
        ++lam[ib][ia];
      }
    }
  }
  return lam;
}

// ---------- counts (vector-indexed by lambda value) ----------
// cap is an upper bound on any lambda value (r suffices in a valid design).
static Counts lambda_counts(const std::vector<std::vector<int>> &lam, int v, int cap) {
  Counts c(cap + 2, 0);  // +2 padding for safety
  for (int i = 0; i < v; ++i)
    for (int j = i + 1; j < v; ++j) ++c[lam[i][j]];
  return c;
}

// Returns (lo, hi) over indices with positive count. If no positive count
// exists, returns (INT32_MAX, INT32_MIN).
static inline std::pair<int, int> live_lo_hi(const Counts &counts) {
  int lo = INT32_MAX, hi = INT32_MIN;
  int n = static_cast<int>(counts.size());
  for (int i = 0; i < n; ++i) {
    if (counts[i] > 0) {
      lo = i;
      break;
    }
  }
  if (lo == INT32_MAX) return {INT32_MAX, INT32_MIN};
  for (int i = n - 1; i >= lo; --i) {
    if (counts[i] > 0) {
      hi = i;
      break;
    }
  }
  return {lo, hi};
}

// Soft anchor strength for the abundant-side max term in dev2. Kept small so
// the sparser side (min term) still dominates the priority, but non-zero to
// prevent the abundant side from drifting freely once the min plateaus.
static constexpr double kSoftAnchor = 0.1;

static Score range_extreme(const Counts &counts, double mu) {
  auto [lo, hi] = live_lo_hi(counts);
  if (lo > hi) return {0, 0.0};
  double d_hi = std::abs(static_cast<double>(hi) - mu);
  double d_lo = std::abs(static_cast<double>(lo) - mu);
  double term_hi = static_cast<double>(counts[lo]) * d_hi;
  double term_lo = static_cast<double>(counts[hi]) * d_lo;
  double dev2 = std::min(term_hi, term_lo) + kSoftAnchor * std::max(term_hi, term_lo);
  return {hi - lo, dev2};
}

// ---------- swap move ----------
// Enumerate all lambda changes induced by swap (i1 leaves j1 to j2, i2 leaves
// j2 to j1). See derivation:
//   delta(i1, x) = [x in col[j2]] - [x in col[j1]]
//   delta(i2, x) = [x in col[j1]] - [x in col[j2]]
// so only x with membership differing between the two columns contribute.
// Writes the swap's lambda changes into `changes` (cleared first). Passing an
// output vector lets callers reuse capacity across the candidate loop instead
// of doing one malloc/free per candidate.
static void swap_changes(const std::vector<std::vector<int>> &lam,
                         const std::vector<std::vector<int>> &col_rows,
                         const std::vector<Bits> &col_bits,
                         int i1,
                         int j1,
                         int i2,
                         int j2,
                         std::vector<Change> &changes) {
  changes.clear();
  changes.reserve((col_rows[j1].size() + col_rows[j2].size()) * 2);

  auto push = [&](int u, int w, int delta) {
    int p = std::min(u, w), q = std::max(u, w);
    changes.push_back({p, q, lam[p][q], lam[p][q] + delta});
  };

  // x in col[j1] but not col[j2], excluding i1 (leaves j1) and i2 (delta 0).
  for (int x : col_rows[j1]) {
    if (x == i1 || x == i2) continue;
    if (bs_test(col_bits[j2], x)) continue;
    push(i1, x, -1);
    push(i2, x, +1);
  }
  // x in col[j2] but not col[j1], excluding i2 (leaves j2) and i1 (delta 0).
  for (int x : col_rows[j2]) {
    if (x == i1 || x == i2) continue;
    if (bs_test(col_bits[j1], x)) continue;
    push(i1, x, +1);
    push(i2, x, -1);
  }
}

// Compute Score of counts after applying `changes`, without materialising the
// new counts. Uses thread_local delta buffer to avoid heap allocation and
// resets it by re-applying the reverse update.
static Score score_after(const Counts &counts, const std::vector<Change> &changes, double mu) {
  thread_local std::vector<int> delta;
  if (delta.size() < counts.size()) delta.assign(counts.size(), 0);

  for (const auto &c : changes) {
    --delta[c.old_val];
    ++delta[c.new_val];
  }

  int lo = INT32_MAX, hi = INT32_MIN;
  int n = static_cast<int>(counts.size());
  for (int i = 0; i < n; ++i) {
    int total = counts[i] + delta[i];
    if (total > 0) {
      if (lo == INT32_MAX) lo = i;
      hi = i;
    }
  }

  Score result;
  if (lo > hi) {
    result = {0, 0.0};
  } else {
    double d_hi = std::abs(static_cast<double>(hi) - mu);
    double d_lo = std::abs(static_cast<double>(lo) - mu);
    int c_lo = counts[lo] + delta[lo];
    int c_hi = counts[hi] + delta[hi];
    double term_hi = static_cast<double>(c_lo) * d_hi;
    double term_lo = static_cast<double>(c_hi) * d_lo;
    double dev2 = std::min(term_hi, term_lo) + kSoftAnchor * std::max(term_hi, term_lo);
    result = {hi - lo, dev2};
  }

  // Reset delta by re-applying the reverse update.
  for (const auto &c : changes) {
    ++delta[c.old_val];
    --delta[c.new_val];
  }

  return result;
}

static void apply_swap(std::vector<std::vector<int>> &row_cols,
                       std::vector<Bits> &row_bits,
                       std::vector<std::vector<int>> &col_rows,
                       std::vector<Bits> &col_bits,
                       std::vector<std::vector<int>> &lam,
                       Counts &counts,
                       int i1,
                       int j1,
                       int i2,
                       int j2,
                       const std::vector<Change> &changes) {
  // row i1: j1 -> j2
  vec_erase_unordered(row_cols[i1], j1);
  row_cols[i1].push_back(j2);
  bs_clr(row_bits[i1], j1);
  bs_set(row_bits[i1], j2);
  // row i2: j2 -> j1
  vec_erase_unordered(row_cols[i2], j2);
  row_cols[i2].push_back(j1);
  bs_clr(row_bits[i2], j2);
  bs_set(row_bits[i2], j1);
  // col j1: i1 -> i2
  vec_erase_unordered(col_rows[j1], i1);
  col_rows[j1].push_back(i2);
  bs_clr(col_bits[j1], i1);
  bs_set(col_bits[j1], i2);
  // col j2: i2 -> i1
  vec_erase_unordered(col_rows[j2], i2);
  col_rows[j2].push_back(i1);
  bs_clr(col_bits[j2], i2);
  bs_set(col_bits[j2], i1);

  for (const auto &c : changes) {
    lam[c.row1][c.row2] = c.new_val;
    lam[c.row2][c.row1] = c.new_val;
    --counts[c.old_val];
    ++counts[c.new_val];
  }
}

// ---------- neighborhood sampling ----------
// Mean-aware extreme rows. Splits the "focus" pool into rows involved in hi
// pairs vs lo pairs, and weights sampling by distance from the lambda mean mu.
// If both pools are empty (degenerate or perfect distribution), the caller
// falls back to full-random exploration.
struct ExtremeInfo {
  std::vector<int> hi_rows;
  std::vector<int> lo_rows;
  double w_hi;  // fraction of focus budget for hi side
};

static ExtremeInfo extreme_info(const std::vector<std::vector<int>> &lam, int v, const Counts &counts, double mu) {
  ExtremeInfo out;
  out.w_hi = 0.5;
  auto [lo, hi] = live_lo_hi(counts);
  if (lo > hi || lo == hi) return out;

  std::vector<char> mark_hi(v, 0), mark_lo(v, 0);
  for (int i = 0; i < v; ++i) {
    const auto &row = lam[i];
    for (int j = i + 1; j < v; ++j) {
      int val = row[j];
      if (val == hi) {
        mark_hi[i] = mark_hi[j] = 1;
      } else if (val == lo) {
        mark_lo[i] = mark_lo[j] = 1;
      }
    }
  }
  for (int i = 0; i < v; ++i) {
    if (mark_hi[i]) out.hi_rows.push_back(i);
    if (mark_lo[i]) out.lo_rows.push_back(i);
  }
  out.w_hi = hi_weight(lo, hi, mu, counts);
  return out;
}

struct Candidate {
  int i1, j1, i2, j2;
};

static void sample_candidates(const std::vector<std::vector<int>> &row_cols,
                              const std::vector<Bits> &row_bits,
                              const ExtremeInfo &info,
                              int v,
                              int budget,
                              Rng &rng,
                              std::vector<Candidate> &cands,
                              double focus = 0.7) {
  int n_focus = static_cast<int>(budget * focus);
  int n_explore = budget - n_focus;

  auto try_pair = [&](int i1, int i2) {
    if (i1 == i2) return;
    int j1 = pick_and_not(row_cols[i1], row_bits[i2], rng);
    if (j1 < 0) return;
    int j2 = pick_and_not(row_cols[i2], row_bits[i1], rng);
    if (j2 < 0) return;
    cands.push_back({i1, j1, i2, j2});
  };

  bool has_hi = !info.hi_rows.empty();
  bool has_lo = !info.lo_rows.empty();
  int n_hi = 0, n_lo = 0;
  if (has_hi && has_lo) {
    n_hi = static_cast<int>(n_focus * info.w_hi);
    n_lo = n_focus - n_hi;
  } else if (has_hi) {
    n_hi = n_focus;
  } else if (has_lo) {
    n_lo = n_focus;
  } else {
    // Degenerate / perfect: dump the focus budget into explore.
    n_explore = budget;
  }

  if (n_hi > 0 && has_hi) {
    int eh = static_cast<int>(info.hi_rows.size());
    for (int t = 0; t < n_hi; ++t) {
      int i1 = info.hi_rows[rand_range(rng, eh)];
      int i2 = info.hi_rows[rand_range(rng, eh)];
      try_pair(i1, i2);
    }
  }
  if (n_lo > 0 && has_lo) {
    int el = static_cast<int>(info.lo_rows.size());
    for (int t = 0; t < n_lo; ++t) {
      int i1 = info.lo_rows[rand_range(rng, el)];
      int i2 = info.lo_rows[rand_range(rng, el)];
      try_pair(i1, i2);
    }
  }
  for (int t = 0; t < n_explore; ++t) {
    try_pair(rand_range(rng, v), rand_range(rng, v));
  }
}

static void repair_candidates(const std::vector<std::vector<int>> &row_cols,
                              const std::vector<Bits> &row_bits,
                              const std::vector<std::vector<int>> &col_rows,
                              const std::vector<Bits> &col_bits,
                              const std::vector<std::vector<int>> &lam,
                              int v,
                              const Counts &counts,
                              double mu,
                              int budget,
                              Rng &rng,
                              std::vector<Candidate> &cands) {
  auto [lo, hi] = live_lo_hi(counts);
  if (lo >= hi) return;

  std::vector<std::pair<int, int>> max_pairs, min_pairs;
  for (int i = 0; i < v; ++i) {
    const auto &row = lam[i];
    for (int j = i + 1; j < v; ++j) {
      int val = row[j];
      if (val == hi)
        max_pairs.emplace_back(i, j);
      else if (val == lo)
        min_pairs.emplace_back(i, j);
    }
  }
  std::shuffle(max_pairs.begin(), max_pairs.end(), rng);
  std::shuffle(min_pairs.begin(), min_pairs.end(), rng);

  // Weight repair budget by distance from mean: side farther from mu gets
  // more attempts.
  double w_hi = hi_weight(lo, hi, mu, counts);
  int per_hi = std::max(1, static_cast<int>(budget * w_hi));
  int per_lo = std::max(1, budget - per_hi);
  int added = 0;

  // Reduce max pairs: break a shared column.
  int lim = std::min(per_hi, static_cast<int>(max_pairs.size()));
  for (int t = 0; t < lim && added < budget; ++t) {
    int a = max_pairs[t].first, b = max_pairs[t].second;
    int j = pick_and(row_cols[a], row_bits[b], rng);
    if (j < 0) continue;
    // Random x: x != a, x != b, x not in col[j].
    int x = -1, seen = 0;
    for (int xx = 0; xx < v; ++xx) {
      if (xx == a || xx == b) continue;
      if (bs_test(col_bits[j], xx)) continue;
      ++seen;
      if (rand_range(rng, seen) == 0) x = xx;
    }
    if (x < 0) continue;
    int jp = pick_and_not(row_cols[x], row_bits[a], rng);
    if (jp < 0) continue;
    cands.push_back({a, j, x, jp});
    ++added;
  }

  // Raise min pairs: create a shared column.
  lim = std::min(per_lo, static_cast<int>(min_pairs.size()));
  for (int t = 0; t < lim && added < budget; ++t) {
    int a = min_pairs[t].first, b = min_pairs[t].second;
    int j = pick_and_not(row_cols[b], row_bits[a], rng);
    if (j < 0) continue;
    // a is not in col[j] (since j not in cols(a)); pick x from col[j].
    int x = pick_excluding(col_rows[j], a, rng);
    if (x < 0) continue;
    int jp = pick_and_not(row_cols[a], row_bits[x], rng);
    if (jp < 0) continue;
    cands.push_back({a, jp, x, j});
    ++added;
  }
}

// ---------- snapshot / restore / perturb ----------
struct Snapshot {
  std::vector<std::vector<int>> row_cols;
  std::vector<std::vector<int>> lam;
  Counts counts;
};

static Snapshot snapshot(const std::vector<std::vector<int>> &row_cols,
                         const std::vector<std::vector<int>> &lam,
                         const Counts &counts) {
  return {row_cols, lam, counts};
}

static void restore(const Snapshot &snap,
                    int v,
                    int b,
                    std::vector<std::vector<int>> &row_cols,
                    std::vector<Bits> &row_bits,
                    std::vector<std::vector<int>> &col_rows,
                    std::vector<Bits> &col_bits,
                    std::vector<std::vector<int>> &lam,
                    Counts &counts) {
  row_cols = snap.row_cols;
  lam = snap.lam;
  counts = snap.counts;
  int Wb = bs_words(b), Wv = bs_words(v);
  row_bits.assign(v, {});
  for (int i = 0; i < v; ++i) row_bits[i].assign(Wb, 0);
  col_rows.assign(b, {});
  col_bits.assign(b, {});
  for (int j = 0; j < b; ++j) col_bits[j].assign(Wv, 0);
  for (int i = 0; i < v; ++i) {
    for (int j : row_cols[i]) {
      bs_set(row_bits[i], j);
      col_rows[j].push_back(i);
      bs_set(col_bits[j], i);
    }
  }
}

static void perturb(std::vector<std::vector<int>> &row_cols,
                    std::vector<Bits> &row_bits,
                    std::vector<std::vector<int>> &col_rows,
                    std::vector<Bits> &col_bits,
                    std::vector<std::vector<int>> &lam,
                    Counts &counts,
                    int strength,
                    Rng &rng) {
  int v = static_cast<int>(row_cols.size());
  int applied = 0;
  int budget = strength * 5;
  std::vector<Change> changes;
  for (int t = 0; t < budget && applied < strength; ++t) {
    int i1 = rand_range(rng, v);
    int i2 = rand_range(rng, v);
    if (i1 == i2) continue;
    int j1 = pick_and_not(row_cols[i1], row_bits[i2], rng);
    if (j1 < 0) continue;
    int j2 = pick_and_not(row_cols[i2], row_bits[i1], rng);
    if (j2 < 0) continue;
    swap_changes(lam, col_rows, col_bits, i1, j1, i2, j2, changes);
    apply_swap(row_cols, row_bits, col_rows, col_bits, lam, counts, i1, j1, i2, j2, changes);
    ++applied;
  }
}

// ---------- one search run ----------
struct RunResult {
  std::vector<std::vector<int>> row_cols;
  int lam_range;
  std::map<int, int> dist;
};

static inline std::int64_t tkey(int i, int j, int b) { return static_cast<std::int64_t>(i) * (b + 1) + j; }

static RunResult
one_run(int v, int b, int r, int k, Rng &rng, Clock::time_point deadline, int candidates_per_iter = -1) {
  std::vector<std::vector<int>> row_cols, col_rows;
  std::vector<Bits> row_bits, col_bits;
  greedy_balanced_initial(v, b, r, k, rng, row_cols, row_bits, col_rows, col_bits);
  auto lam = compute_lambda(col_rows, v);
  int cap = std::max(r, 1);
  Counts counts = lambda_counts(lam, v, cap);

  // Mean of lambda over all pairs (constant for a fixed (v,b,r,k)).
  double mu = lambda_mean(v, b, k);

  Score cur = range_extreme(counts, mu);
  Score best = cur;
  Snapshot best_snap = snapshot(row_cols, lam, counts);

  if (candidates_per_iter < 0) candidates_per_iter = std::max(200, (v * b) / 2);
  int repair_budget = std::max(40, (v * v) / 4);

  // Dense tabu: index = tkey(i, j, b) = i*(b+1)+j, so size v*(b+1) covers
  // all (row, column) pairs. Value is the iteration at which the tabu
  // expires; sentinel -1 (< any it >= 0) means "not tabu". Since `it`
  // increases monotonically, stale entries auto-expire without cleanup.
  std::vector<int> tabu(static_cast<size_t>(v) * (b + 1), -1);
  int tabu_tenure = std::max(7, v / 2);
  int non_improve = 0;
  int it = 0;
  int perturb_base = std::max(10, (v * b) / 15);
  int perturb_cap = std::max(perturb_base, (2 * v * b) / 3);
  int perturb_strength = perturb_base;
  int restart_threshold = std::max(400, 20 * v);
  int stuck_restarts = 0;
  const int fresh_every = 5;

  std::vector<Candidate> candidates;
  candidates.reserve(candidates_per_iter + repair_budget);
  // Scratch buffer for the per-candidate swap_changes; hoisted out of the
  // hot loop so we amortise one allocation across the whole run instead of
  // one malloc/free per candidate.
  std::vector<Change> changes_scratch;
  std::vector<Change> best_changes;

  while (true) {
    if (Clock::now() >= deadline) break;
    if (best.range <= 1) break;

    int budget = candidates_per_iter;
    if (non_improve > restart_threshold / 4) budget *= 2;
    if (non_improve > restart_threshold / 2) budget *= 2;

    auto info = extreme_info(lam, v, counts, mu);
    candidates.clear();
    sample_candidates(row_cols, row_bits, info, v, budget, rng, candidates);
    repair_candidates(row_cols, row_bits, col_rows, col_bits, lam, v, counts, mu, repair_budget, rng, candidates);

    bool have_move = false;
    Candidate best_move{0, 0, 0, 0};
    best_changes.clear();
    Score best_key{INT32_MAX, std::numeric_limits<double>::infinity()};

    for (const auto &c : candidates) {
      swap_changes(lam, col_rows, col_bits, c.i1, c.j1, c.i2, c.j2, changes_scratch);
      Score key = score_after(counts, changes_scratch, mu);
      bool is_tabu = tabu[tkey(c.i1, c.j2, b)] >= it || tabu[tkey(c.i2, c.j1, b)] >= it;
      if (is_tabu && key >= best) continue;
      if (key < best_key) {
        best_key = key;
        best_move = c;
        // O(1) buffer swap: winning changes move into best_changes,
        // the old best_changes contents flow back into scratch (its
        // capacity is retained for the next candidate's clear+fill).
        std::swap(best_changes, changes_scratch);
        have_move = true;
      }
    }

    if (!have_move) {
      perturb(row_cols, row_bits, col_rows, col_bits, lam, counts, perturb_strength, rng);
      cur = range_extreme(counts, mu);
      perturb_strength = std::min(perturb_strength + 5, perturb_cap);
      non_improve = 0;
      ++it;
      continue;
    }

    apply_swap(row_cols,
               row_bits,
               col_rows,
               col_bits,
               lam,
               counts,
               best_move.i1,
               best_move.j1,
               best_move.i2,
               best_move.j2,
               best_changes);
    tabu[tkey(best_move.i1, best_move.j1, b)] = it + tabu_tenure;
    tabu[tkey(best_move.i2, best_move.j2, b)] = it + tabu_tenure;
    cur = best_key;

    bool improved = cur < best;
    if (improved) {
      best = cur;
      best_snap = snapshot(row_cols, lam, counts);
      non_improve = 0;
      perturb_strength = perturb_base;
    } else {
      ++non_improve;
    }

    if (non_improve > restart_threshold) {
      ++stuck_restarts;
      if (stuck_restarts % fresh_every == 0) {
        greedy_balanced_initial(v, b, r, k, rng, row_cols, row_bits, col_rows, col_bits);
        lam = compute_lambda(col_rows, v);
        counts = lambda_counts(lam, v, cap);
        perturb_strength = perturb_base;
      } else {
        restore(best_snap, v, b, row_cols, row_bits, col_rows, col_bits, lam, counts);
        perturb(row_cols, row_bits, col_rows, col_bits, lam, counts, perturb_strength, rng);
        perturb_strength = std::min(perturb_strength * 2, perturb_cap);
      }
      cur = range_extreme(counts, mu);
      non_improve = 0;
      std::fill(tabu.begin(), tabu.end(), -1);
    }
    ++it;
  }

  restore(best_snap, v, b, row_cols, row_bits, col_rows, col_bits, lam, counts);
  RunResult res;
  res.row_cols = std::move(row_cols);
  res.lam_range = best.range;
  for (int i = 0; i < static_cast<int>(counts.size()); ++i)
    if (counts[i] > 0) res.dist[i] = counts[i];
  return res;
}

// ---------- public API ----------
struct SearchResult {
  std::vector<std::vector<int>> row_cols;
  int lam_range;
  std::map<int, int> dist;
  bool ok;
};

static SearchResult tabu_search(int v, int b, int r, int k, double time_budget = 30.0, std::uint64_t seed0 = 0) {
  if (v * r != b * k) {
    std::fprintf(stderr, "Infeasible: v*r=%d != b*k=%d\n", v * r, b * k);
    std::exit(2);
  }
  auto t0 = Clock::now();
  auto deadline = t0 + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(time_budget));

  SearchResult best{{}, INT32_MAX, {}, false};
  std::uint64_t seed = seed0;
  while (Clock::now() < deadline) {
    Rng rng(seed * 137ULL + 42ULL);
    auto run = one_run(v, b, r, k, rng, deadline);
    if (run.lam_range < best.lam_range) {
      best.row_cols = std::move(run.row_cols);
      best.lam_range = run.lam_range;
      best.dist = std::move(run.dist);
      best.ok = true;
    }
    if (best.lam_range <= 1) break;
    ++seed;
  }
  return best;
}

// ---------- verification ----------
struct VerifyResult {
  std::vector<std::string> errors;
  int lam_range, lo, hi;
  std::map<int, int> dist;
};

static VerifyResult verify(const std::vector<std::vector<int>> &row_cols, int v, int b, int r, int k) {
  VerifyResult vr{{}, 0, 0, 0, {}};
  if (static_cast<int>(row_cols.size()) != v)
    vr.errors.push_back("Expected " + std::to_string(v) + " rows, got " + std::to_string(row_cols.size()));
  for (int i = 0; i < v && i < static_cast<int>(row_cols.size()); ++i) {
    if (static_cast<int>(row_cols[i].size()) != r)
      vr.errors.push_back("Row " + std::to_string(i) + ": expected " + std::to_string(r) + " cols, got " +
                          std::to_string(row_cols[i].size()));
  }
  std::vector<int> col_cnt(b, 0);
  std::vector<std::vector<int>> col_rows(b);
  for (int i = 0; i < static_cast<int>(row_cols.size()); ++i)
    for (int j : row_cols[i]) {
      if (0 <= j && j < b) {
        ++col_cnt[j];
        col_rows[j].push_back(i);
      } else
        vr.errors.push_back("Row " + std::to_string(i) + ": column " + std::to_string(j) + " out of range");
    }
  for (int j = 0; j < b; ++j)
    if (col_cnt[j] != k)
      vr.errors.push_back("Column " + std::to_string(j) + ": expected " + std::to_string(k) + ", got " +
                          std::to_string(col_cnt[j]));

  auto lam = compute_lambda(col_rows, v);
  int cap = std::max(r, 1);
  Counts counts = lambda_counts(lam, v, cap);
  double mu = lambda_mean(v, b, k);
  Score s = range_extreme(counts, mu);
  auto [lo, hi] = live_lo_hi(counts);
  if (lo == INT32_MAX) {
    lo = 0;
    hi = 0;
  }
  vr.lam_range = s.range;
  vr.lo = lo;
  vr.hi = hi;
  for (int i = 0; i < static_cast<int>(counts.size()); ++i)
    if (counts[i] > 0) vr.dist[i] = counts[i];
  return vr;
}

// ---------- CLI ----------
static void usage() {
  std::fprintf(stderr,
               "Usage: asymmetric_bibd_tabu --v V --b B --r R --k K "
               "[--time-budget SEC]\n");
}

int main(int argc, char **argv) {
  int v = -1, b = -1, r = -1, k = -1;
  double time_budget = 30.0;
  std::uint64_t seed0 = 0;
  auto want_int = [&](const char *name, int &dst, int i) -> int {
    if (std::strcmp(argv[i], name) != 0) return 0;
    if (i + 1 >= argc) {
      usage();
      std::exit(2);
    }
    char *end = nullptr;
    long val = std::strtol(argv[i + 1], &end, 10);
    if (end == argv[i + 1] || *end != '\0') {
      usage();
      std::exit(2);
    }
    dst = static_cast<int>(val);
    return 2;
  };
  auto want_u64 = [&](const char *name, std::uint64_t &dst, int i) -> int {
    if (std::strcmp(argv[i], name) != 0) return 0;
    if (i + 1 >= argc) {
      usage();
      std::exit(2);
    }
    char *end = nullptr;
    unsigned long long val = std::strtoull(argv[i + 1], &end, 10);
    if (end == argv[i + 1] || *end != '\0') {
      usage();
      std::exit(2);
    }
    dst = static_cast<std::uint64_t>(val);
    return 2;
  };
  auto want_double = [&](const char *name, double &dst, int i) -> int {
    if (std::strcmp(argv[i], name) != 0) return 0;
    if (i + 1 >= argc) {
      usage();
      std::exit(2);
    }
    char *end = nullptr;
    double val = std::strtod(argv[i + 1], &end);
    if (end == argv[i + 1] || *end != '\0') {
      usage();
      std::exit(2);
    }
    dst = val;
    return 2;
  };
  for (int i = 1; i < argc;) {
    int step = 0;
    if ((step = want_int("--v", v, i))) {
      i += step;
      continue;
    }
    if ((step = want_int("--b", b, i))) {
      i += step;
      continue;
    }
    if ((step = want_int("--r", r, i))) {
      i += step;
      continue;
    }
    if ((step = want_int("--k", k, i))) {
      i += step;
      continue;
    }
    if ((step = want_double("--time-budget", time_budget, i))) {
      i += step;
      continue;
    }
    if ((step = want_u64("--seed", seed0, i))) {
      i += step;
      continue;
    }
    usage();
    return 2;
  }
  if (v <= 0 || b <= 0 || r <= 0 || k <= 0) {
    usage();
    return 2;
  }

  std::printf("v=%d, b=%d, r=%d, k=%d, budget=%.1fs, seed=%llu\n",
              v,
              b,
              r,
              k,
              time_budget,
              static_cast<unsigned long long>(seed0));
  auto t0 = Clock::now();
  auto res = tabu_search(v, b, r, k, time_budget, seed0);
  double elapsed = std::chrono::duration<double>(Clock::now() - t0).count();

  if (!res.ok) {
    std::printf("No feasible solution.\n");
    return 1;
  }
  std::printf("Elapsed: %.2fs\n", elapsed);
  std::printf("Lambda range: %d\n", res.lam_range);
  std::printf("Distribution: {");
  bool first = true;
  for (const auto &kv : res.dist) {
    if (!first) std::printf(", ");
    std::printf("%d: %d", kv.first, kv.second);
    first = false;
  }
  std::printf("}\n");

  // Machine-parseable row-set dump for programmatic callers.
  std::printf("ROW_SETS_BEGIN\n");
  for (int i = 0; i < static_cast<int>(res.row_cols.size()); ++i) {
    std::printf("ROW %d:", i);
    for (int j : res.row_cols[i]) std::printf(" %d", j);
    std::printf("\n");
  }
  std::printf("ROW_SETS_END\n");

  auto vr = verify(res.row_cols, v, b, r, k);
  if (!vr.errors.empty()) {
    std::printf("VERIFICATION ERRORS:\n");
    for (const auto &e : vr.errors) std::printf("  %s\n", e.c_str());
  } else {
    std::printf("Verification: OK\n");
  }
  return 0;
}
