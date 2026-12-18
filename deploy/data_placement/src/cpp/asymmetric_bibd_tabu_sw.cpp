// Switch-aware Nguyen-style interchange tabu search for almost-BIBD, with a
// max-flow-based feasible initial design. The initial construction hard-enforces
//   * row degree r, column size k
//   * per-(column, switch) load <= T (EC tolerance)
// so the search starts from violations == 0. Dinic augmentation order is
// randomised by shuffling adjacency lists using the run RNG, so different
// seeds explore different feasible starting points. If the max-flow is
// infeasible (parameters do not admit a legal solution under round-robin
// switching) we fall back to the original greedy initial design.
//
// Build:
//   g++ -O3 -std=c++17 -o asymmetric_bibd_tabu_sw asymmetric_bibd_tabu_sw.cpp
//
// Run:
//   ./asymmetric_bibd_tabu_sw --v 25 --b 25 --r 11 --k 11
//       --num-switches 5 --EC-tolerance 3 --time-budget 30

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
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

using Clock = std::chrono::steady_clock;
using Rng = std::mt19937_64;
using Bits = std::vector<uint64_t>;
using Counts = std::vector<int>;

// ---------- bitmap helpers ----------
static inline int bs_words(int nbits) { return (nbits + 63) >> 6; }
static inline void bs_set(Bits &b, int i) { b[i >> 6] |= static_cast<uint64_t>(1) << (i & 63); }
static inline void bs_clr(Bits &b, int i) { b[i >> 6] &= ~(static_cast<uint64_t>(1) << (i & 63)); }
static inline bool bs_test(const Bits &b, int i) { return (b[i >> 6] >> (i & 63)) & 1; }

struct Change {
  int row1, row2, old_val, new_val;
};

struct Score {
  int violations;
  int range;
  double dev2;
  bool operator<(const Score &o) const {
    if (violations != o.violations) return violations < o.violations;
    if (range != o.range) return range < o.range;
    return dev2 < o.dev2;
  }
  bool operator>=(const Score &o) const { return !(*this < o); }
};

// ---------- utilities ----------
static inline int rand_range(Rng &rng, int n) {
  return static_cast<int>(std::uniform_int_distribution<int>(0, n - 1)(rng));
}
static inline double lambda_mean(int v, int b, int k) {
  if (v <= 1) return 0.0;
  return static_cast<double>(b) * k * (k - 1) / (static_cast<double>(v) * (v - 1));
}
static inline double hi_weight(int lo, int hi, double mu) {
  double d_hi = std::abs(static_cast<double>(hi) - mu);
  double d_lo = std::abs(static_cast<double>(lo) - mu);
  double denom = d_hi + d_lo;
  return (denom > 0) ? d_hi / denom : 0.5;
}
static inline int pick_and_not(const std::vector<int> &src, const Bits &excl, Rng &rng) {
  int chosen = -1, seen = 0;
  for (int x : src) {
    if (bs_test(excl, x)) continue;
    ++seen;
    if (rand_range(rng, seen) == 0) chosen = x;
  }
  return chosen;
}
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
static inline void vec_erase_unordered(std::vector<int> &v, int old_val) {
  for (size_t k = 0; k < v.size(); ++k) {
    if (v[k] == old_val) {
      v[k] = v.back();
      v.pop_back();
      return;
    }
  }
}

// ---------- integer max-flow (Dinic, random adjacency order) ----------
struct MaxFlow {
  int N;
  std::vector<std::vector<int>> adj;  // adj[u] = ids of outgoing edges
  std::vector<int> eto;               // eto[e] = destination vertex
  std::vector<int> ecap;              // ecap[e] = residual capacity
  std::vector<int> level;
  std::vector<int> iter;

  explicit MaxFlow(int n)
      : N(n),
        adj(n),
        level(n),
        iter(n) {}

  // Returns the id of the forward edge (reverse edge = id ^ 1).
  int add_edge(int u, int v, int c) {
    int e = static_cast<int>(eto.size());
    eto.push_back(v);
    ecap.push_back(c);
    adj[u].push_back(e);
    eto.push_back(u);
    ecap.push_back(0);
    adj[v].push_back(e + 1);
    return e;
  }

  // Randomises augmenting order without touching edge pool / rev links.
  void shuffle_adjacency(Rng &rng) {
    for (auto &lst : adj) std::shuffle(lst.begin(), lst.end(), rng);
  }

  bool bfs(int s, int t) {
    std::fill(level.begin(), level.end(), -1);
    level[s] = 0;
    std::vector<int> q;
    q.reserve(N);
    q.push_back(s);
    for (size_t i = 0; i < q.size(); ++i) {
      int u = q[i];
      for (int e : adj[u]) {
        int v = eto[e];
        if (ecap[e] > 0 && level[v] < 0) {
          level[v] = level[u] + 1;
          q.push_back(v);
        }
      }
    }
    return level[t] >= 0;
  }

  int dfs(int u, int t, int pushed) {
    if (u == t) return pushed;
    for (int &i = iter[u]; i < static_cast<int>(adj[u].size()); ++i) {
      int e = adj[u][i];
      int v = eto[e];
      if (ecap[e] > 0 && level[v] == level[u] + 1) {
        int d = dfs(v, t, std::min(pushed, ecap[e]));
        if (d > 0) {
          ecap[e] -= d;
          ecap[e ^ 1] += d;
          return d;
        }
      }
    }
    return 0;
  }

  int max_flow(int s, int t) {
    int flow = 0;
    while (bfs(s, t)) {
      std::fill(iter.begin(), iter.end(), 0);
      int d;
      while ((d = dfs(s, t, INT32_MAX)) > 0) flow += d;
    }
    return flow;
  }
};

// ---------- max-flow-based initial design ----------
// Graph layout:
//   src -> node[i]         cap r
//   node[i] -> cs[j][sw[i]]  cap 1        (one for each column j)
//   cs[j][s] -> col[j]       cap T        (EC tolerance)
//   col[j] -> snk            cap k
// Max flow == v*r iff a legal placement exists under the given sw.
static bool maxflow_initial(int v,
                            int b,
                            int r,
                            int k,
                            int S,
                            int T,
                            Rng &rng,
                            const std::vector<int> &sw,
                            std::vector<std::vector<int>> &row_cols,
                            std::vector<Bits> &row_bits,
                            std::vector<std::vector<int>> &col_rows,
                            std::vector<Bits> &col_bits) {
  int src = 0;
  auto node = [&](int i) { return 1 + i; };
  auto cs = [&](int j, int s) { return 1 + v + j * S + s; };
  auto col = [&](int j) { return 1 + v + b * S + j; };
  int snk = 1 + v + b * S + b;
  int N = snk + 1;

  MaxFlow mf(N);
  std::vector<std::vector<int>> node_edge(v, std::vector<int>(b, -1));

  for (int i = 0; i < v; ++i) mf.add_edge(src, node(i), r);
  for (int i = 0; i < v; ++i) {
    int s = sw[i];
    for (int j = 0; j < b; ++j) node_edge[i][j] = mf.add_edge(node(i), cs(j, s), 1);
  }
  for (int j = 0; j < b; ++j)
    for (int s = 0; s < S; ++s) mf.add_edge(cs(j, s), col(j), T);
  for (int j = 0; j < b; ++j) mf.add_edge(col(j), snk, k);

  mf.shuffle_adjacency(rng);

  int flow = mf.max_flow(src, snk);
  if (flow != v * r) return false;

  int Wb = bs_words(b), Wv = bs_words(v);
  row_cols.assign(v, {});
  col_rows.assign(b, {});
  row_bits.assign(v, {});
  col_bits.assign(b, {});
  for (int i = 0; i < v; ++i) row_bits[i].assign(Wb, 0);
  for (int j = 0; j < b; ++j) col_bits[j].assign(Wv, 0);

  for (int i = 0; i < v; ++i) {
    for (int j = 0; j < b; ++j) {
      int e = node_edge[i][j];
      if (mf.ecap[e] == 0) {  // unit-cap forward edge saturated -> used
        row_cols[i].push_back(j);
        bs_set(row_bits[i], j);
        col_rows[j].push_back(i);
        bs_set(col_bits[j], i);
      }
    }
  }
  return true;
}

// ---------- initial design (greedy fallback) ----------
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

// ---------- switch initialisation (node-side, round-robin) ----------
static void init_switch_assignment(int v, int S, std::vector<int> &sw, std::vector<std::vector<int>> &sw_nodes) {
  sw.assign(v, 0);
  sw_nodes.assign(S, {});
  for (int i = 0; i < v; ++i) {
    sw[i] = i % S;
    sw_nodes[sw[i]].push_back(i);
  }
}

// ---------- concurrence matrix ----------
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

// ---------- per-EC-group switch counts ----------
static inline int &csc(std::vector<int> &v, int S, int j, int s) { return v[static_cast<std::size_t>(j) * S + s]; }
static inline int csc_r(const std::vector<int> &v, int S, int j, int s) {
  return v[static_cast<std::size_t>(j) * S + s];
}

static std::vector<int> compute_col_sw_cnt(const std::vector<std::vector<int>> &col_rows,
                                           const std::vector<int> &sw,
                                           int b,
                                           int S) {
  std::vector<int> arr(static_cast<std::size_t>(b) * S, 0);
  for (int j = 0; j < b; ++j) {
    for (int i : col_rows[j]) ++csc(arr, S, j, sw[i]);
  }
  return arr;
}

static int compute_violations(const std::vector<int> &arr, int b, int S, int T) {
  int viol = 0;
  for (int j = 0; j < b; ++j) {
    for (int s = 0; s < S; ++s) {
      int c = csc_r(arr, S, j, s);
      if (c > T) viol += c - T;
    }
  }
  return viol;
}

// ---------- lambda counts ----------
static Counts lambda_counts(const std::vector<std::vector<int>> &lam, int v, int cap) {
  Counts c(cap + 2, 0);
  for (int i = 0; i < v; ++i)
    for (int j = i + 1; j < v; ++j) ++c[lam[i][j]];
  return c;
}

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

static std::pair<int, double> lambda_range_dev2(const Counts &counts, double mu) {
  auto [lo, hi] = live_lo_hi(counts);
  if (lo > hi) return {0, 0.0};
  double d_lo = static_cast<double>(lo) - mu;
  double d_hi = static_cast<double>(hi) - mu;
  double dev2 = counts[lo] * d_lo * d_lo + counts[hi] * d_hi * d_hi;
  return {hi - lo, dev2};
}

static Score full_score(const Counts &counts, double mu, int violations) {
  auto [rng_, dev2] = lambda_range_dev2(counts, mu);
  return {violations, rng_, dev2};
}

// ---------- swap changes (lambda side) ----------
static std::vector<Change> swap_changes(const std::vector<std::vector<int>> &lam,
                                        const std::vector<std::vector<int>> &col_rows,
                                        const std::vector<Bits> &col_bits,
                                        int i1,
                                        int j1,
                                        int i2,
                                        int j2) {
  std::vector<Change> changes;
  changes.reserve((col_rows[j1].size() + col_rows[j2].size()) * 2);
  auto push = [&](int u, int w, int delta) {
    int p = std::min(u, w), q = std::max(u, w);
    changes.push_back({p, q, lam[p][q], lam[p][q] + delta});
  };
  for (int x : col_rows[j1]) {
    if (x == i1 || x == i2) continue;
    if (bs_test(col_bits[j2], x)) continue;
    push(i1, x, -1);
    push(i2, x, +1);
  }
  for (int x : col_rows[j2]) {
    if (x == i1 || x == i2) continue;
    if (bs_test(col_bits[j1], x)) continue;
    push(i1, x, +1);
    push(i2, x, -1);
  }
  return changes;
}

static inline int viol_bump(int old_c, int delta, int T) {
  int nc = old_c + delta;
  int a = old_c > T ? old_c - T : 0;
  int b = nc > T ? nc - T : 0;
  return b - a;
}

// ---------- score after column swap ----------
static Score score_after_col_swap(const Counts &counts,
                                  double mu,
                                  int violations,
                                  const std::vector<int> &col_sw_cnt,
                                  int S,
                                  int T,
                                  const std::vector<int> &sw,
                                  int i1,
                                  int j1,
                                  int i2,
                                  int j2,
                                  const std::vector<Change> &changes) {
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
    result = {0, 0, 0.0};
  } else {
    double d_lo = static_cast<double>(lo) - mu;
    double d_hi = static_cast<double>(hi) - mu;
    int c_lo = counts[lo] + delta[lo];
    int c_hi = counts[hi] + delta[hi];
    double dev2 = c_lo * d_lo * d_lo + c_hi * d_hi * d_hi;
    result = {0, hi - lo, dev2};
  }

  int s1 = sw[i1], s2 = sw[i2];
  int vdelta = 0;
  if (s1 != s2) {
    int c11 = csc_r(col_sw_cnt, S, j1, s1);
    int c12 = csc_r(col_sw_cnt, S, j1, s2);
    int c21 = csc_r(col_sw_cnt, S, j2, s1);
    int c22 = csc_r(col_sw_cnt, S, j2, s2);
    vdelta += viol_bump(c11, -1, T);
    vdelta += viol_bump(c12, +1, T);
    vdelta += viol_bump(c22, -1, T);
    vdelta += viol_bump(c21, +1, T);
  }
  result.violations = violations + vdelta;

  for (const auto &c : changes) {
    ++delta[c.old_val];
    --delta[c.new_val];
  }
  return result;
}

// Violations delta for a sw-swap between nodes i1 and i2 (sw[i1] <-> sw[i2]).
static int score_after_sw_swap_vdelta(const std::vector<int> &col_sw_cnt,
                                      int S,
                                      int T,
                                      const std::vector<int> &sw,
                                      const std::vector<std::vector<int>> &row_cols,
                                      const std::vector<Bits> &row_bits,
                                      int i1,
                                      int i2) {
  int s1 = sw[i1], s2 = sw[i2];
  if (s1 == s2) return 0;
  int vdelta = 0;
  for (int j : row_cols[i1]) {
    if (bs_test(row_bits[i2], j)) continue;
    int c1 = csc_r(col_sw_cnt, S, j, s1);
    int c2 = csc_r(col_sw_cnt, S, j, s2);
    vdelta += viol_bump(c1, -1, T);
    vdelta += viol_bump(c2, +1, T);
  }
  for (int j : row_cols[i2]) {
    if (bs_test(row_bits[i1], j)) continue;
    int c1 = csc_r(col_sw_cnt, S, j, s1);
    int c2 = csc_r(col_sw_cnt, S, j, s2);
    vdelta += viol_bump(c2, -1, T);
    vdelta += viol_bump(c1, +1, T);
  }
  return vdelta;
}

// ---------- apply moves ----------
static void apply_col_swap(std::vector<std::vector<int>> &row_cols,
                           std::vector<Bits> &row_bits,
                           std::vector<std::vector<int>> &col_rows,
                           std::vector<Bits> &col_bits,
                           std::vector<std::vector<int>> &lam,
                           Counts &counts,
                           std::vector<int> &col_sw_cnt,
                           int S,
                           int T,
                           int &violations,
                           const std::vector<int> &sw,
                           int i1,
                           int j1,
                           int i2,
                           int j2,
                           const std::vector<Change> &changes) {
  int s1 = sw[i1], s2 = sw[i2];
  if (s1 != s2) {
    int c11 = csc_r(col_sw_cnt, S, j1, s1);
    int c12 = csc_r(col_sw_cnt, S, j1, s2);
    int c21 = csc_r(col_sw_cnt, S, j2, s1);
    int c22 = csc_r(col_sw_cnt, S, j2, s2);
    int vdelta = 0;
    vdelta += viol_bump(c11, -1, T);
    vdelta += viol_bump(c12, +1, T);
    vdelta += viol_bump(c22, -1, T);
    vdelta += viol_bump(c21, +1, T);
    violations += vdelta;
    --csc(col_sw_cnt, S, j1, s1);
    ++csc(col_sw_cnt, S, j1, s2);
    --csc(col_sw_cnt, S, j2, s2);
    ++csc(col_sw_cnt, S, j2, s1);
  }

  vec_erase_unordered(row_cols[i1], j1);
  row_cols[i1].push_back(j2);
  bs_clr(row_bits[i1], j1);
  bs_set(row_bits[i1], j2);
  vec_erase_unordered(row_cols[i2], j2);
  row_cols[i2].push_back(j1);
  bs_clr(row_bits[i2], j2);
  bs_set(row_bits[i2], j1);
  vec_erase_unordered(col_rows[j1], i1);
  col_rows[j1].push_back(i2);
  bs_clr(col_bits[j1], i1);
  bs_set(col_bits[j1], i2);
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

static void apply_sw_swap(std::vector<int> &sw,
                          std::vector<std::vector<int>> &sw_nodes,
                          std::vector<int> &col_sw_cnt,
                          int S,
                          int T,
                          int &violations,
                          const std::vector<std::vector<int>> &row_cols,
                          const std::vector<Bits> &row_bits,
                          int i1,
                          int i2) {
  int s1 = sw[i1], s2 = sw[i2];
  if (s1 == s2) return;

  int vdelta = 0;
  for (int j : row_cols[i1]) {
    if (bs_test(row_bits[i2], j)) continue;
    int c1 = csc_r(col_sw_cnt, S, j, s1);
    int c2 = csc_r(col_sw_cnt, S, j, s2);
    vdelta += viol_bump(c1, -1, T);
    vdelta += viol_bump(c2, +1, T);
    --csc(col_sw_cnt, S, j, s1);
    ++csc(col_sw_cnt, S, j, s2);
  }
  for (int j : row_cols[i2]) {
    if (bs_test(row_bits[i1], j)) continue;
    int c1 = csc_r(col_sw_cnt, S, j, s1);
    int c2 = csc_r(col_sw_cnt, S, j, s2);
    vdelta += viol_bump(c2, -1, T);
    vdelta += viol_bump(c1, +1, T);
    --csc(col_sw_cnt, S, j, s2);
    ++csc(col_sw_cnt, S, j, s1);
  }
  violations += vdelta;

  sw[i1] = s2;
  sw[i2] = s1;
  vec_erase_unordered(sw_nodes[s1], i1);
  sw_nodes[s1].push_back(i2);
  vec_erase_unordered(sw_nodes[s2], i2);
  sw_nodes[s2].push_back(i1);
}

// ---------- neighborhood sampling ----------
struct ExtremeInfo {
  std::vector<int> hi_rows;
  std::vector<int> lo_rows;
  double w_hi;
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
  out.w_hi = hi_weight(lo, hi, mu);
  return out;
}

enum class MoveType { Col, Sw };
struct Candidate {
  MoveType type;
  int i1, j1, i2, j2;
};

static void collect_hot_cells(const std::vector<int> &col_sw_cnt,
                              int b,
                              int S,
                              int T,
                              std::vector<std::pair<int, int>> &hot) {
  hot.clear();
  for (int j = 0; j < b; ++j) {
    for (int s = 0; s < S; ++s) {
      if (csc_r(col_sw_cnt, S, j, s) > T) hot.emplace_back(j, s);
    }
  }
}

static bool try_hot_col(const std::vector<std::vector<int>> &row_cols,
                        const std::vector<Bits> &row_bits,
                        const std::vector<std::vector<int>> &col_rows,
                        const std::vector<Bits> &col_bits,
                        const std::vector<int> &sw,
                        int j,
                        int s,
                        Rng &rng,
                        Candidate &out) {
  int i1 = -1, seen = 0;
  for (int x : col_rows[j]) {
    if (sw[x] != s) continue;
    ++seen;
    if (rand_range(rng, seen) == 0) i1 = x;
  }
  if (i1 < 0) return false;
  int i2 = -1;
  seen = 0;
  int v = static_cast<int>(row_cols.size());
  for (int x = 0; x < v; ++x) {
    if (x == i1) continue;
    if (sw[x] == s) continue;
    if (bs_test(col_bits[j], x)) continue;
    ++seen;
    if (rand_range(rng, seen) == 0) i2 = x;
  }
  if (i2 < 0) return false;
  int j2 = pick_and_not(row_cols[i2], row_bits[i1], rng);
  if (j2 < 0) return false;
  out = {MoveType::Col, i1, j, i2, j2};
  return true;
}

static bool try_hot_sw(const std::vector<int> &col_sw_cnt,
                       int S,
                       const std::vector<std::vector<int>> &col_rows,
                       const std::vector<int> &sw,
                       const std::vector<std::vector<int>> &sw_nodes,
                       int j,
                       int s,
                       Rng &rng,
                       Candidate &out) {
  int i1 = -1, seen = 0;
  for (int x : col_rows[j]) {
    if (sw[x] != s) continue;
    ++seen;
    if (rand_range(rng, seen) == 0) i1 = x;
  }
  if (i1 < 0) return false;
  int best_s = -1, best_cnt = INT32_MAX;
  for (int ss = 0; ss < S; ++ss) {
    if (ss == s) continue;
    int c = csc_r(col_sw_cnt, S, j, ss);
    if (c < best_cnt) {
      best_cnt = c;
      best_s = ss;
    }
  }
  if (best_s < 0 || sw_nodes[best_s].empty()) return false;
  int i2 = sw_nodes[best_s][rand_range(rng, static_cast<int>(sw_nodes[best_s].size()))];
  if (i2 == i1) return false;
  out = {MoveType::Sw, i1, 0, i2, 0};
  return true;
}

static void sample_col_random(const std::vector<std::vector<int>> &row_cols,
                              const std::vector<Bits> &row_bits,
                              const ExtremeInfo &info,
                              int v,
                              const std::vector<int> &sw,
                              const std::vector<std::vector<int>> &sw_nodes,
                              int budget,
                              Rng &rng,
                              std::vector<Candidate> &cands,
                              double focus = 0.7,
                              double same_sw_bias = 0.85) {
  int S = static_cast<int>(sw_nodes.size());
  // hi_by_sw[s] / lo_by_sw[s]: hi/lo focus nodes that live on switch s.
  std::vector<std::vector<int>> hi_by_sw(S), lo_by_sw(S);
  for (int i : info.hi_rows) hi_by_sw[sw[i]].push_back(i);
  for (int i : info.lo_rows) lo_by_sw[sw[i]].push_back(i);
  std::uniform_real_distribution<double> ur01(0.0, 1.0);

  int n_focus = static_cast<int>(budget * focus);
  int n_explore = budget - n_focus;
  auto try_pair = [&](int i1, int i2) {
    if (i1 == i2) return;
    int j1 = pick_and_not(row_cols[i1], row_bits[i2], rng);
    if (j1 < 0) return;
    int j2 = pick_and_not(row_cols[i2], row_bits[i1], rng);
    if (j2 < 0) return;
    cands.push_back({MoveType::Col, i1, j1, i2, j2});
  };
  // Partner picker: with same_sw_bias prefer a node on the same switch.
  // Prefers same-switch AND focus-list; else falls back to same-switch
  // pool; else any focus node; else any node in [0, v).
  auto partner = [&](int i1, const std::vector<int> &focus_pool, const std::vector<int> &focus_same_sw) -> int {
    bool want_same = ur01(rng) < same_sw_bias;
    if (want_same) {
      if (!focus_same_sw.empty()) return focus_same_sw[rand_range(rng, static_cast<int>(focus_same_sw.size()))];
      const auto &pool = sw_nodes[sw[i1]];
      if (pool.size() > 1) return pool[rand_range(rng, static_cast<int>(pool.size()))];
    }
    if (!focus_pool.empty()) return focus_pool[rand_range(rng, static_cast<int>(focus_pool.size()))];
    return rand_range(rng, v);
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
    n_explore = budget;
  }
  if (n_hi > 0 && has_hi) {
    int eh = static_cast<int>(info.hi_rows.size());
    for (int t = 0; t < n_hi; ++t) {
      int i1 = info.hi_rows[rand_range(rng, eh)];
      int i2 = partner(i1, info.hi_rows, hi_by_sw[sw[i1]]);
      try_pair(i1, i2);
    }
  }
  if (n_lo > 0 && has_lo) {
    int el = static_cast<int>(info.lo_rows.size());
    for (int t = 0; t < n_lo; ++t) {
      int i1 = info.lo_rows[rand_range(rng, el)];
      int i2 = partner(i1, info.lo_rows, lo_by_sw[sw[i1]]);
      try_pair(i1, i2);
    }
  }
  for (int t = 0; t < n_explore; ++t) {
    int i1 = rand_range(rng, v);
    bool want_same = ur01(rng) < same_sw_bias;
    int i2;
    if (want_same && sw_nodes[sw[i1]].size() > 1) {
      const auto &pool = sw_nodes[sw[i1]];
      i2 = pool[rand_range(rng, static_cast<int>(pool.size()))];
    } else {
      i2 = rand_range(rng, v);
    }
    try_pair(i1, i2);
  }
}

static void repair_lambda(const std::vector<std::vector<int>> &row_cols,
                          const std::vector<Bits> &row_bits,
                          const std::vector<std::vector<int>> &col_rows,
                          const std::vector<Bits> &col_bits,
                          const std::vector<std::vector<int>> &lam,
                          int v,
                          const Counts &counts,
                          double mu,
                          int budget,
                          const std::vector<int> &sw,
                          const std::vector<std::vector<int>> &sw_nodes,
                          Rng &rng,
                          std::vector<Candidate> &cands,
                          double same_sw_bias = 0.85) {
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
  std::uniform_real_distribution<double> ur01(0.0, 1.0);
  double w_hi = hi_weight(lo, hi, mu);
  int per_hi = std::max(1, static_cast<int>(budget * w_hi));
  int per_lo = std::max(1, budget - per_hi);
  int added = 0;
  int lim = std::min(per_hi, static_cast<int>(max_pairs.size()));
  for (int t = 0; t < lim && added < budget; ++t) {
    int a = max_pairs[t].first, b = max_pairs[t].second;
    int j = pick_and(row_cols[a], row_bits[b], rng);
    if (j < 0) continue;
    int x = -1, seen = 0;
    bool want_same = ur01(rng) < same_sw_bias;
    if (want_same) {
      // Prefer x on the same switch as a (col-swap will not change
      // col_sw_cnt so violations are preserved).
      for (int xx : sw_nodes[sw[a]]) {
        if (xx == a || xx == b) continue;
        if (bs_test(col_bits[j], xx)) continue;
        ++seen;
        if (rand_range(rng, seen) == 0) x = xx;
      }
    }
    if (x < 0) {
      seen = 0;
      for (int xx = 0; xx < v; ++xx) {
        if (xx == a || xx == b) continue;
        if (bs_test(col_bits[j], xx)) continue;
        ++seen;
        if (rand_range(rng, seen) == 0) x = xx;
      }
    }
    if (x < 0) continue;
    int jp = pick_and_not(row_cols[x], row_bits[a], rng);
    if (jp < 0) continue;
    cands.push_back({MoveType::Col, a, j, x, jp});
    ++added;
  }
  lim = std::min(per_lo, static_cast<int>(min_pairs.size()));
  for (int t = 0; t < lim && added < budget; ++t) {
    int a = min_pairs[t].first, b = min_pairs[t].second;
    int j = pick_and_not(row_cols[b], row_bits[a], rng);
    if (j < 0) continue;
    int x = -1;
    bool want_same = ur01(rng) < same_sw_bias;
    if (want_same) {
      int seen = 0;
      for (int xx : col_rows[j]) {
        if (xx == a) continue;
        if (sw[xx] != sw[a]) continue;
        ++seen;
        if (rand_range(rng, seen) == 0) x = xx;
      }
    }
    if (x < 0) x = pick_excluding(col_rows[j], a, rng);
    if (x < 0) continue;
    int jp = pick_and_not(row_cols[a], row_bits[x], rng);
    if (jp < 0) continue;
    cands.push_back({MoveType::Col, a, jp, x, j});
    ++added;
  }
}

// ---------- snapshot / restore / perturb ----------
struct Snapshot {
  std::vector<std::vector<int>> row_cols;
  std::vector<std::vector<int>> lam;
  Counts counts;
  std::vector<int> sw;
  std::vector<int> col_sw_cnt;
  int violations;
};

static Snapshot snapshot(const std::vector<std::vector<int>> &row_cols,
                         const std::vector<std::vector<int>> &lam,
                         const Counts &counts,
                         const std::vector<int> &sw,
                         const std::vector<int> &col_sw_cnt,
                         int violations) {
  return {row_cols, lam, counts, sw, col_sw_cnt, violations};
}

static void restore(const Snapshot &snap,
                    int v,
                    int b,
                    int S,
                    std::vector<std::vector<int>> &row_cols,
                    std::vector<Bits> &row_bits,
                    std::vector<std::vector<int>> &col_rows,
                    std::vector<Bits> &col_bits,
                    std::vector<std::vector<int>> &lam,
                    Counts &counts,
                    std::vector<int> &sw,
                    std::vector<std::vector<int>> &sw_nodes,
                    std::vector<int> &col_sw_cnt,
                    int &violations) {
  row_cols = snap.row_cols;
  lam = snap.lam;
  counts = snap.counts;
  sw = snap.sw;
  col_sw_cnt = snap.col_sw_cnt;
  violations = snap.violations;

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
  sw_nodes.assign(S, {});
  for (int i = 0; i < v; ++i) sw_nodes[sw[i]].push_back(i);
}

static void perturb(std::vector<std::vector<int>> &row_cols,
                    std::vector<Bits> &row_bits,
                    std::vector<std::vector<int>> &col_rows,
                    std::vector<Bits> &col_bits,
                    std::vector<std::vector<int>> &lam,
                    Counts &counts,
                    std::vector<int> &sw,
                    std::vector<std::vector<int>> &sw_nodes,
                    std::vector<int> &col_sw_cnt,
                    int S,
                    int T,
                    int &violations,
                    int strength,
                    Rng &rng,
                    bool feasible,
                    double same_sw_bias = 0.85) {
  int v = static_cast<int>(row_cols.size());
  int applied = 0;
  int budget = strength * 5;
  std::uniform_real_distribution<double> ur01(0.0, 1.0);
  for (int t = 0; t < budget && applied < strength; ++t) {
    bool do_sw = !feasible ? (rand_range(rng, 3) < 2) : (rand_range(rng, 5) == 0);
    if (do_sw) {
      int i1 = rand_range(rng, v);
      int i2 = rand_range(rng, v);
      if (i1 == i2 || sw[i1] == sw[i2]) continue;
      apply_sw_swap(sw, sw_nodes, col_sw_cnt, S, T, violations, row_cols, row_bits, i1, i2);
      ++applied;
    } else {
      int i1 = rand_range(rng, v);
      int i2;
      // Prefer same-switch col-swap when feasible so violations stay 0.
      if (feasible && ur01(rng) < same_sw_bias && sw_nodes[sw[i1]].size() > 1) {
        const auto &pool = sw_nodes[sw[i1]];
        i2 = pool[rand_range(rng, static_cast<int>(pool.size()))];
      } else {
        i2 = rand_range(rng, v);
      }
      if (i1 == i2) continue;
      int j1 = pick_and_not(row_cols[i1], row_bits[i2], rng);
      if (j1 < 0) continue;
      int j2 = pick_and_not(row_cols[i2], row_bits[i1], rng);
      if (j2 < 0) continue;
      auto changes = swap_changes(lam, col_rows, col_bits, i1, j1, i2, j2);
      apply_col_swap(row_cols,
                     row_bits,
                     col_rows,
                     col_bits,
                     lam,
                     counts,
                     col_sw_cnt,
                     S,
                     T,
                     violations,
                     sw,
                     i1,
                     j1,
                     i2,
                     j2,
                     changes);
      ++applied;
    }
  }
}

// ---------- one search run ----------
struct RunResult {
  std::vector<std::vector<int>> row_cols;
  std::vector<int> sw;
  int lam_range;
  int violations;
  std::map<int, int> dist;
};

static inline std::int64_t tkey(int i, int j, int mod) { return static_cast<std::int64_t>(i) * (mod + 1) + j; }

// Build the initial (row_cols, sw) pair. Tries max-flow first (giving a
// legal violation-free start under round-robin sw); on infeasibility of
// the flow we fall back to the pre-existing greedy design (which may
// start with violations > 0).
static void build_initial(int v,
                          int b,
                          int r,
                          int k,
                          int S,
                          int T,
                          Rng &rng,
                          std::vector<std::vector<int>> &row_cols,
                          std::vector<Bits> &row_bits,
                          std::vector<std::vector<int>> &col_rows,
                          std::vector<Bits> &col_bits,
                          std::vector<int> &sw,
                          std::vector<std::vector<int>> &sw_nodes) {
  init_switch_assignment(v, S, sw, sw_nodes);
  if (maxflow_initial(v, b, r, k, S, T, rng, sw, row_cols, row_bits, col_rows, col_bits)) return;
  greedy_balanced_initial(v, b, r, k, rng, row_cols, row_bits, col_rows, col_bits);
}

static RunResult
one_run(int v, int b, int r, int k, int S, int T, Rng &rng, Clock::time_point deadline, int candidates_per_iter = -1) {
  std::vector<std::vector<int>> row_cols, col_rows;
  std::vector<Bits> row_bits, col_bits;
  std::vector<int> sw;
  std::vector<std::vector<int>> sw_nodes;
  build_initial(v, b, r, k, S, T, rng, row_cols, row_bits, col_rows, col_bits, sw, sw_nodes);

  auto lam = compute_lambda(col_rows, v);
  int cap = std::max(r, 1);
  Counts counts = lambda_counts(lam, v, cap);
  auto col_sw_cnt = compute_col_sw_cnt(col_rows, sw, b, S);
  int violations = compute_violations(col_sw_cnt, b, S, T);

  double mu = lambda_mean(v, b, k);
  Score cur = full_score(counts, mu, violations);
  Score best = cur;
  Snapshot best_snap = snapshot(row_cols, lam, counts, sw, col_sw_cnt, violations);

  if (candidates_per_iter < 0) candidates_per_iter = std::max(200, (v * b) / 2);
  int repair_budget = std::max(40, (v * v) / 4);
  int hot_budget = std::max(40, (b * S) / 2);

  std::unordered_map<std::int64_t, int> tabu_col;
  std::unordered_map<std::int64_t, int> tabu_sw;
  int tabu_tenure = std::max(7, v / 2);
  int non_improve = 0;
  int it = 0;
  int perturb_base = std::max(10, (v * b) / 30);
  int perturb_cap = std::max(perturb_base, (v * b) / 3);
  int perturb_strength = perturb_base;
  int restart_threshold = std::max(400, 20 * v);
  int stuck_restarts = 0;
  const int fresh_every = 5;

  std::vector<Candidate> candidates;
  std::vector<std::pair<int, int>> hot;
  candidates.reserve(candidates_per_iter + repair_budget + hot_budget);

  while (true) {
    if (Clock::now() >= deadline) break;
    if (best.violations == 0 && best.range <= 1) break;

    int budget = candidates_per_iter;
    if (non_improve > restart_threshold / 4) budget *= 2;
    if (non_improve > restart_threshold / 2) budget *= 2;

    auto info = extreme_info(lam, v, counts, mu);
    candidates.clear();
    sample_col_random(row_cols, row_bits, info, v, sw, sw_nodes, budget, rng, candidates);
    repair_lambda(row_cols,
                  row_bits,
                  col_rows,
                  col_bits,
                  lam,
                  v,
                  counts,
                  mu,
                  repair_budget,
                  sw,
                  sw_nodes,
                  rng,
                  candidates);

    if (violations > 0) {
      collect_hot_cells(col_sw_cnt, b, S, T, hot);
      std::shuffle(hot.begin(), hot.end(), rng);
      int lim = std::min(static_cast<int>(hot.size()), hot_budget);
      for (int t = 0; t < lim; ++t) {
        int j = hot[t].first, s = hot[t].second;
        Candidate c;
        if (try_hot_sw(col_sw_cnt, S, col_rows, sw, sw_nodes, j, s, rng, c)) candidates.push_back(c);
        if (try_hot_col(row_cols, row_bits, col_rows, col_bits, sw, j, s, rng, c)) candidates.push_back(c);
      }
    } else {
      int extras = std::max(8, hot_budget / 4);
      for (int t = 0; t < extras; ++t) {
        int i1 = rand_range(rng, v);
        int i2 = rand_range(rng, v);
        if (i1 == i2 || sw[i1] == sw[i2]) continue;
        candidates.push_back({MoveType::Sw, i1, 0, i2, 0});
      }
    }

    bool have_move = false;
    Candidate best_move{MoveType::Col, 0, 0, 0, 0};
    std::vector<Change> best_changes;
    Score best_key{INT32_MAX, INT32_MAX, std::numeric_limits<double>::infinity()};

    for (const auto &c : candidates) {
      Score key;
      std::vector<Change> changes;
      bool is_tabu = false;
      if (c.type == MoveType::Col) {
        changes = swap_changes(lam, col_rows, col_bits, c.i1, c.j1, c.i2, c.j2);
        key = score_after_col_swap(counts, mu, violations, col_sw_cnt, S, T, sw, c.i1, c.j1, c.i2, c.j2, changes);
        auto it1 = tabu_col.find(tkey(c.i1, c.j2, b));
        auto it2 = tabu_col.find(tkey(c.i2, c.j1, b));
        is_tabu = (it1 != tabu_col.end() && it1->second >= it) || (it2 != tabu_col.end() && it2->second >= it);
      } else {
        int vdelta = score_after_sw_swap_vdelta(col_sw_cnt, S, T, sw, row_cols, row_bits, c.i1, c.i2);
        auto [lr, ldev] = lambda_range_dev2(counts, mu);
        key = {violations + vdelta, lr, ldev};
        auto it1 = tabu_sw.find(tkey(c.i1, sw[c.i2], S));
        auto it2 = tabu_sw.find(tkey(c.i2, sw[c.i1], S));
        is_tabu = (it1 != tabu_sw.end() && it1->second >= it) || (it2 != tabu_sw.end() && it2->second >= it);
      }
      if (is_tabu && key >= best) continue;
      if (key < best_key) {
        best_key = key;
        best_move = c;
        best_changes = std::move(changes);
        have_move = true;
      }
    }

    if (!have_move) {
      perturb(row_cols,
              row_bits,
              col_rows,
              col_bits,
              lam,
              counts,
              sw,
              sw_nodes,
              col_sw_cnt,
              S,
              T,
              violations,
              perturb_strength,
              rng,
              violations == 0);
      cur = full_score(counts, mu, violations);
      perturb_strength = std::min(perturb_strength + 5, perturb_cap);
      non_improve = 0;
      ++it;
      continue;
    }

    if (best_move.type == MoveType::Col) {
      apply_col_swap(row_cols,
                     row_bits,
                     col_rows,
                     col_bits,
                     lam,
                     counts,
                     col_sw_cnt,
                     S,
                     T,
                     violations,
                     sw,
                     best_move.i1,
                     best_move.j1,
                     best_move.i2,
                     best_move.j2,
                     best_changes);
      tabu_col[tkey(best_move.i1, best_move.j1, b)] = it + tabu_tenure;
      tabu_col[tkey(best_move.i2, best_move.j2, b)] = it + tabu_tenure;
      if (static_cast<int>(tabu_col.size()) > 4 * tabu_tenure * v) {
        for (auto tt = tabu_col.begin(); tt != tabu_col.end();) {
          if (tt->second < it)
            tt = tabu_col.erase(tt);
          else
            ++tt;
        }
      }
    } else {
      int old_s1 = sw[best_move.i1], old_s2 = sw[best_move.i2];
      apply_sw_swap(sw, sw_nodes, col_sw_cnt, S, T, violations, row_cols, row_bits, best_move.i1, best_move.i2);
      tabu_sw[tkey(best_move.i1, old_s1, S)] = it + tabu_tenure;
      tabu_sw[tkey(best_move.i2, old_s2, S)] = it + tabu_tenure;
      if (static_cast<int>(tabu_sw.size()) > 4 * tabu_tenure * v) {
        for (auto tt = tabu_sw.begin(); tt != tabu_sw.end();) {
          if (tt->second < it)
            tt = tabu_sw.erase(tt);
          else
            ++tt;
        }
      }
    }
    cur = best_key;

    bool improved = cur < best;
    if (improved) {
      best = cur;
      best_snap = snapshot(row_cols, lam, counts, sw, col_sw_cnt, violations);
      non_improve = 0;
      perturb_strength = perturb_base;
    } else {
      ++non_improve;
    }

    if (non_improve > restart_threshold) {
      ++stuck_restarts;
      if (stuck_restarts % fresh_every == 0) {
        build_initial(v, b, r, k, S, T, rng, row_cols, row_bits, col_rows, col_bits, sw, sw_nodes);
        lam = compute_lambda(col_rows, v);
        counts = lambda_counts(lam, v, cap);
        col_sw_cnt = compute_col_sw_cnt(col_rows, sw, b, S);
        violations = compute_violations(col_sw_cnt, b, S, T);
        perturb_strength = perturb_base;
      } else {
        restore(best_snap,
                v,
                b,
                S,
                row_cols,
                row_bits,
                col_rows,
                col_bits,
                lam,
                counts,
                sw,
                sw_nodes,
                col_sw_cnt,
                violations);
        perturb(row_cols,
                row_bits,
                col_rows,
                col_bits,
                lam,
                counts,
                sw,
                sw_nodes,
                col_sw_cnt,
                S,
                T,
                violations,
                perturb_strength,
                rng,
                violations == 0);
        perturb_strength = std::min(perturb_strength * 2, perturb_cap);
      }
      cur = full_score(counts, mu, violations);
      non_improve = 0;
      tabu_col.clear();
      tabu_sw.clear();
    }
    ++it;
  }

  restore(best_snap,
          v,
          b,
          S,
          row_cols,
          row_bits,
          col_rows,
          col_bits,
          lam,
          counts,
          sw,
          sw_nodes,
          col_sw_cnt,
          violations);
  RunResult res;
  res.row_cols = std::move(row_cols);
  res.sw = std::move(sw);
  res.lam_range = best.range;
  res.violations = best.violations;
  for (int i = 0; i < static_cast<int>(counts.size()); ++i)
    if (counts[i] > 0) res.dist[i] = counts[i];
  return res;
}

// ---------- public API ----------
struct SearchResult {
  std::vector<std::vector<int>> row_cols;
  std::vector<int> sw;
  int lam_range;
  int violations;
  std::map<int, int> dist;
  bool ok;
};

static SearchResult
tabu_search(int v, int b, int r, int k, int S, int T, double time_budget = 30.0, std::uint64_t seed0 = 0) {
  if (v * r != b * k) {
    std::fprintf(stderr, "Infeasible: v*r=%d != b*k=%d\n", v * r, b * k);
    std::exit(2);
  }
  if (S <= 0) {
    std::fprintf(stderr, "Invalid --num-switches\n");
    std::exit(2);
  }
  if (T <= 0) {
    std::fprintf(stderr, "Invalid --EC-tolerance\n");
    std::exit(2);
  }

  auto t0 = Clock::now();
  auto deadline = t0 + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(time_budget));

  SearchResult best{{}, {}, INT32_MAX, INT32_MAX, {}, false};
  std::uint64_t seed = seed0;
  while (Clock::now() < deadline) {
    Rng rng(seed * 137ULL + 42ULL);
    auto run = one_run(v, b, r, k, S, T, rng, deadline);
    bool better = false;
    if (run.violations < best.violations)
      better = true;
    else if (run.violations == best.violations && run.lam_range < best.lam_range)
      better = true;
    if (better) {
      best.row_cols = std::move(run.row_cols);
      best.sw = std::move(run.sw);
      best.lam_range = run.lam_range;
      best.violations = run.violations;
      best.dist = std::move(run.dist);
      best.ok = true;
    }
    if (best.violations == 0 && best.lam_range <= 1) break;
    ++seed;
  }
  return best;
}

// ---------- verification ----------
struct VerifyResult {
  std::vector<std::string> errors;
  int lam_range, lo, hi;
  int violations;
  std::map<int, int> dist;
  int sw_min_load, sw_max_load;
};

static VerifyResult verify(const std::vector<std::vector<int>> &row_cols,
                           const std::vector<int> &sw,
                           int v,
                           int b,
                           int r,
                           int k,
                           int S,
                           int T) {
  VerifyResult vr{{}, 0, 0, 0, 0, {}, 0, 0};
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
  auto [lr, ldev] = lambda_range_dev2(counts, mu);
  (void)ldev;
  auto [lo, hi] = live_lo_hi(counts);
  if (lo == INT32_MAX) {
    lo = 0;
    hi = 0;
  }
  vr.lam_range = lr;
  vr.lo = lo;
  vr.hi = hi;
  for (int i = 0; i < static_cast<int>(counts.size()); ++i)
    if (counts[i] > 0) vr.dist[i] = counts[i];

  if (static_cast<int>(sw.size()) != v) {
    vr.errors.push_back("Switch assignment size mismatch");
    return vr;
  }
  std::vector<int> load(S, 0);
  for (int i = 0; i < v; ++i) {
    if (sw[i] < 0 || sw[i] >= S) {
      vr.errors.push_back("Node " + std::to_string(i) + ": switch " + std::to_string(sw[i]) + " out of range");
    } else {
      ++load[sw[i]];
    }
  }
  int lo_load = *std::min_element(load.begin(), load.end());
  int hi_load = *std::max_element(load.begin(), load.end());
  vr.sw_min_load = lo_load;
  vr.sw_max_load = hi_load;
  if (hi_load - lo_load > 1) {
    vr.errors.push_back("Switch load imbalance: " + std::to_string(lo_load) + ".." + std::to_string(hi_load));
  }
  auto arr = compute_col_sw_cnt(col_rows, sw, b, S);
  vr.violations = compute_violations(arr, b, S, T);
  if (vr.violations > 0) {
    int over_cells = 0;
    for (int j = 0; j < b; ++j)
      for (int s = 0; s < S; ++s)
        if (csc_r(arr, S, j, s) > T) ++over_cells;
    vr.errors.push_back("EC-tolerance violations: " + std::to_string(vr.violations) + " excess placements over " +
                        std::to_string(over_cells) + " (j,s) cells");
  }
  return vr;
}

// ---------- CLI ----------
static void usage() {
  std::fprintf(stderr,
               "Usage: asymmetric_bibd_tabu_sw --v V --b B --r R --k K "
               "--num-switches S --EC-tolerance T [--time-budget SEC] [--seed U]\n");
}

int main(int argc, char **argv) {
  int v = -1, b = -1, r = -1, k = -1, S = -1, T = -1;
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
    if ((step = want_int("--num-switches", S, i))) {
      i += step;
      continue;
    }
    if ((step = want_int("--EC-tolerance", T, i))) {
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
  if (v <= 0 || b <= 0 || r <= 0 || k <= 0 || S <= 0 || T <= 0) {
    usage();
    return 2;
  }

  std::printf("v=%d, b=%d, r=%d, k=%d, S=%d, T=%d, budget=%.1fs, seed=%llu\n",
              v,
              b,
              r,
              k,
              S,
              T,
              time_budget,
              static_cast<unsigned long long>(seed0));
  auto t0 = Clock::now();
  auto res = tabu_search(v, b, r, k, S, T, time_budget, seed0);
  double elapsed = std::chrono::duration<double>(Clock::now() - t0).count();

  if (!res.ok) {
    std::printf("No feasible solution.\n");
    return 1;
  }
  std::printf("Elapsed: %.2fs\n", elapsed);
  std::printf("Violations: %d\n", res.violations);
  std::printf("Lambda range: %d\n", res.lam_range);
  std::printf("Distribution: {");
  bool first = true;
  for (const auto &kv : res.dist) {
    if (!first) std::printf(", ");
    std::printf("%d: %d", kv.first, kv.second);
    first = false;
  }
  std::printf("}\n");

  std::printf("ROW_SETS_BEGIN\n");
  for (int i = 0; i < static_cast<int>(res.row_cols.size()); ++i) {
    std::printf("ROW %d:", i);
    for (int j : res.row_cols[i]) std::printf(" %d", j);
    std::printf("\n");
  }
  std::printf("ROW_SETS_END\n");
  std::printf("SW_ASSIGN_BEGIN\n");
  for (int i = 0; i < static_cast<int>(res.sw.size()); ++i) std::printf("NODE %d SW %d\n", i, res.sw[i]);
  std::printf("SW_ASSIGN_END\n");

  auto vr = verify(res.row_cols, res.sw, v, b, r, k, S, T);
  std::printf("Switch load: [%d..%d]\n", vr.sw_min_load, vr.sw_max_load);
  if (!vr.errors.empty()) {
    std::printf("VERIFICATION ERRORS:\n");
    for (const auto &e : vr.errors) std::printf("  %s\n", e.c_str());
  } else {
    std::printf("Verification: OK\n");
  }
  return 0;
}
