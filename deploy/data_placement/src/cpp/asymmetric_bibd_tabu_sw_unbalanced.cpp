// Nguyen-style interchange (tabu search) for Almost-BIBD, with a FIXED
// heterogeneous per-switch topology: switch s owns a contiguous machine-id
// range [prefix[s], prefix[s+1]), where prefix[s] = sum_{j<s} v_j. Compared
// with asymmetric_bibd_tabu_sw.cpp (which optimises switch assignment), here
// sw[i] is determined by input and never changes; only column-swap moves are
// considered. The hard EC constraint per-(column, switch) load <= T is kept
// throughout the search via violation-aware scoring.
//
// C++17 implementation invoked via src/model/asymmetric_bibd_tabu_sw_unbalanced_cpp.py.
//
// Build:
//   g++ -O3 -std=c++17 -o asymmetric_bibd_tabu_sw_unbalanced asymmetric_bibd_tabu_sw_unbalanced.cpp
//
// Run:
//   ./asymmetric_bibd_tabu_sw_unbalanced --v-list 5,5,5,5,5 --b 25 --r 11 --k 11
//       --EC-tolerance 3 --time-budget 30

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

// Lexicographic score: minimise violations first, then lambda range, then
// endpoint-weighted deviation from the pair-lambda mean. Matches the sw
// variant's tie-breaking so numerical behaviour is comparable.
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
  for (size_t idx = 0; idx < v.size(); ++idx) {
    if (v[idx] == old_val) {
      v[idx] = v.back();
      v.pop_back();
      return;
    }
  }
}

// ---------- switch topology from v-list ----------
// Populates sw[i] = switch of machine i using the prefix-sum interpretation
// of the input v_1,...,v_S. Also caches sw_nodes[s] = ordered id range.
static void build_switch_topology(const std::vector<int> &v_list,
                                  std::vector<int> &sw,
                                  std::vector<std::vector<int>> &sw_nodes) {
  int S = static_cast<int>(v_list.size());
  int v = 0;
  for (int x : v_list) v += x;
  sw.assign(v, 0);
  sw_nodes.assign(S, {});
  int cur = 0;
  for (int s = 0; s < S; ++s) {
    for (int t = 0; t < v_list[s]; ++t) {
      sw[cur] = s;
      sw_nodes[s].push_back(cur);
      ++cur;
    }
  }
}

// ---------- per-(column, switch) count helpers ----------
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

static inline int viol_bump(int old_c, int delta, int T) {
  int nc = old_c + delta;
  int a = old_c > T ? old_c - T : 0;
  int b = nc > T ? nc - T : 0;
  return b - a;
}

// ---------- integer max-flow (Dinic, random adjacency order) ----------
struct MaxFlow {
  int N;
  std::vector<std::vector<int>> adj;
  std::vector<int> eto;
  std::vector<int> ecap;
  std::vector<int> level;
  std::vector<int> iter;

  explicit MaxFlow(int n)
      : N(n),
        adj(n),
        level(n),
        iter(n) {}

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
// Graph:
//   src -> node[i]           cap r
//   node[i] -> cs[j][sw[i]]  cap 1   (for each column j)
//   cs[j][s] -> col[j]       cap T
//   col[j] -> snk            cap k
// Max flow == v*r iff a legal placement respecting sw and T exists.
static bool maxflow_initial(int v,
                            int b,
                            int r,
                            int k,
                            int S,
                            int T,
                            const std::vector<int> &sw,
                            Rng &rng,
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
// Same round-robin heuristic as the base variant; may violate T. Used only
// when the max-flow initialiser cannot produce a feasible placement.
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

// ---------- swap move (column-swap only; sw is fixed) ----------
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

// Score after applying `changes` and the (fixed-sw) col-swap of (i1,j1)/(i2,j2).
static Score score_after(const Counts &counts,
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

  // Violations delta from the col-swap (identical to sw variant since sw is
  // fixed): only the four (j, s) cells (j1,s1), (j1,s2), (j2,s1), (j2,s2)
  // can move when s1 != s2. If s1 == s2 the swap is switch-neutral.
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

static void apply_swap(std::vector<std::vector<int>> &row_cols,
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

struct Candidate {
  int i1, j1, i2, j2;
};

// Enumerate (column, switch) cells that exceed the EC tolerance. Used to
// steer candidate generation toward violation-fixing moves when the search
// is still infeasible.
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

// Build a col-swap candidate that guarantees to reduce col_sw_cnt[j][s]:
// pick i1 in col_rows[j] with sw[i1] == s, and i2 outside switch s not in
// col_rows[j]. Because sw is fixed in v3 (no sw-swap fallback), this is the
// only mechanism the search has to actively repair EC violations.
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
  out = {i1, j, i2, j2};
  return true;
}

// Same-switch bias: exchanges between nodes on the same switch never touch
// col_sw_cnt, so they preserve violations exactly. This lets the search
// polish lambda structure without ever regressing on the hard constraint.
// When the search is still infeasible, callers should pass a low bias so
// cross-switch moves (which are the only ones that can reduce violations)
// dominate candidate generation.
static void sample_candidates(const std::vector<std::vector<int>> &row_cols,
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
    cands.push_back({i1, j1, i2, j2});
  };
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

static void repair_candidates(const std::vector<std::vector<int>> &row_cols,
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
    int a = max_pairs[t].first, bb = max_pairs[t].second;
    int j = pick_and(row_cols[a], row_bits[bb], rng);
    if (j < 0) continue;
    int x = -1, seen = 0;
    bool want_same = ur01(rng) < same_sw_bias;
    if (want_same) {
      for (int xx : sw_nodes[sw[a]]) {
        if (xx == a || xx == bb) continue;
        if (bs_test(col_bits[j], xx)) continue;
        ++seen;
        if (rand_range(rng, seen) == 0) x = xx;
      }
    }
    if (x < 0) {
      seen = 0;
      for (int xx = 0; xx < v; ++xx) {
        if (xx == a || xx == bb) continue;
        if (bs_test(col_bits[j], xx)) continue;
        ++seen;
        if (rand_range(rng, seen) == 0) x = xx;
      }
    }
    if (x < 0) continue;
    int jp = pick_and_not(row_cols[x], row_bits[a], rng);
    if (jp < 0) continue;
    cands.push_back({a, j, x, jp});
    ++added;
  }
  lim = std::min(per_lo, static_cast<int>(min_pairs.size()));
  for (int t = 0; t < lim && added < budget; ++t) {
    int a = min_pairs[t].first, bb = min_pairs[t].second;
    int j = pick_and_not(row_cols[bb], row_bits[a], rng);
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
    cands.push_back({a, jp, x, j});
    ++added;
  }
}

// ---------- snapshot / restore / perturb ----------
struct Snapshot {
  std::vector<std::vector<int>> row_cols;
  std::vector<std::vector<int>> lam;
  Counts counts;
  std::vector<int> col_sw_cnt;
  int violations;
};

static Snapshot snapshot(const std::vector<std::vector<int>> &row_cols,
                         const std::vector<std::vector<int>> &lam,
                         const Counts &counts,
                         const std::vector<int> &col_sw_cnt,
                         int violations) {
  return {row_cols, lam, counts, col_sw_cnt, violations};
}

static void restore(const Snapshot &snap,
                    int v,
                    int b,
                    std::vector<std::vector<int>> &row_cols,
                    std::vector<Bits> &row_bits,
                    std::vector<std::vector<int>> &col_rows,
                    std::vector<Bits> &col_bits,
                    std::vector<std::vector<int>> &lam,
                    Counts &counts,
                    std::vector<int> &col_sw_cnt,
                    int &violations) {
  row_cols = snap.row_cols;
  lam = snap.lam;
  counts = snap.counts;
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
}

// Perturb by random column-swaps. When feasible (violations == 0), prefer
// same-switch swaps to keep the constraint intact.
static void perturb(std::vector<std::vector<int>> &row_cols,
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
                    const std::vector<std::vector<int>> &sw_nodes,
                    int strength,
                    Rng &rng,
                    bool feasible) {
  int v = static_cast<int>(row_cols.size());
  int applied = 0;
  int budget = strength * 5;
  std::uniform_real_distribution<double> ur01(0.0, 1.0);
  for (int t = 0; t < budget && applied < strength; ++t) {
    int i1 = rand_range(rng, v);
    int i2;
    // If feasible, prefer same-switch swaps to keep violations at zero.
    // Guard against the singleton-switch case (v_s == 1) that heterogeneous
    // v_list allows: in feasible mode, skip such iterations rather than
    // falling through to a cross-switch swap that could raise violations.
    bool want_same = feasible || ur01(rng) < 0.85;
    if (want_same) {
      const auto &pool = sw_nodes[sw[i1]];
      if (pool.size() > 1) {
        i2 = pool[rand_range(rng, static_cast<int>(pool.size()))];
      } else if (feasible) {
        continue;
      } else {
        i2 = rand_range(rng, v);
      }
    } else {
      i2 = rand_range(rng, v);
    }
    if (i1 == i2) continue;
    int j1 = pick_and_not(row_cols[i1], row_bits[i2], rng);
    if (j1 < 0) continue;
    int j2 = pick_and_not(row_cols[i2], row_bits[i1], rng);
    if (j2 < 0) continue;
    auto changes = swap_changes(lam, col_rows, col_bits, i1, j1, i2, j2);
    apply_swap(row_cols,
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

// ---------- one search run ----------
struct RunResult {
  std::vector<std::vector<int>> row_cols;
  int lam_range;
  int violations;
  std::map<int, int> dist;
};

static inline std::int64_t tkey(int i, int j, int b) { return static_cast<std::int64_t>(i) * (b + 1) + j; }

static RunResult one_run(int v,
                         int b,
                         int r,
                         int k,
                         int S,
                         int T,
                         const std::vector<int> &sw,
                         const std::vector<std::vector<int>> &sw_nodes,
                         Rng &rng,
                         Clock::time_point deadline,
                         int candidates_per_iter = -1) {
  std::vector<std::vector<int>> row_cols, col_rows;
  std::vector<Bits> row_bits, col_bits;

  bool feasible_init = maxflow_initial(v, b, r, k, S, T, sw, rng, row_cols, row_bits, col_rows, col_bits);
  if (!feasible_init) {
    greedy_balanced_initial(v, b, r, k, rng, row_cols, row_bits, col_rows, col_bits);
  }

  auto lam = compute_lambda(col_rows, v);
  int cap = std::max(r, 1);
  Counts counts = lambda_counts(lam, v, cap);
  auto col_sw_cnt = compute_col_sw_cnt(col_rows, sw, b, S);
  int violations = compute_violations(col_sw_cnt, b, S, T);

  double mu = lambda_mean(v, b, k);
  Score cur = full_score(counts, mu, violations);
  Score best = cur;
  Snapshot best_snap = snapshot(row_cols, lam, counts, col_sw_cnt, violations);

  if (candidates_per_iter < 0) candidates_per_iter = std::max(200, (v * b) / 2);
  int repair_budget = std::max(40, (v * v) / 4);

  std::unordered_map<std::int64_t, int> tabu;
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
  candidates.reserve(candidates_per_iter + repair_budget);
  std::vector<std::pair<int, int>> hot_cells;

  while (true) {
    if (Clock::now() >= deadline) break;
    if (best.violations == 0 && best.range <= 1) break;

    int budget = candidates_per_iter;
    if (non_improve > restart_threshold / 4) budget *= 2;
    if (non_improve > restart_threshold / 2) budget *= 2;

    // When still infeasible, prefer cross-switch moves so col_sw_cnt can
    // actually change; once feasible, prefer same-switch moves so we
    // never regress on violations.
    double sw_bias = (violations > 0) ? 0.15 : 0.85;

    auto info = extreme_info(lam, v, counts, mu);
    candidates.clear();
    sample_candidates(row_cols, row_bits, info, v, sw, sw_nodes, budget, rng, candidates, 0.7, sw_bias);
    repair_candidates(row_cols,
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
                      candidates,
                      sw_bias);
    // Inject one hot-cell candidate per violating (j, s): with sw fixed,
    // col-swap is the only knob for reducing violations, and unguided
    // sampling almost never hits the right rows for large b*S.
    if (violations > 0) {
      collect_hot_cells(col_sw_cnt, b, S, T, hot_cells);
      std::shuffle(hot_cells.begin(), hot_cells.end(), rng);
      for (const auto &jsp : hot_cells) {
        Candidate c;
        if (try_hot_col(row_cols, row_bits, col_rows, col_bits, sw, jsp.first, jsp.second, rng, c)) {
          candidates.push_back(c);
        }
      }
    }

    bool have_move = false;
    Candidate best_move{0, 0, 0, 0};
    std::vector<Change> best_changes;
    Score best_key{INT32_MAX, INT32_MAX, std::numeric_limits<double>::infinity()};

    for (const auto &c : candidates) {
      auto changes = swap_changes(lam, col_rows, col_bits, c.i1, c.j1, c.i2, c.j2);
      Score key = score_after(counts, mu, violations, col_sw_cnt, S, T, sw, c.i1, c.j1, c.i2, c.j2, changes);
      auto it1 = tabu.find(tkey(c.i1, c.j2, b));
      auto it2 = tabu.find(tkey(c.i2, c.j1, b));
      bool is_tabu = (it1 != tabu.end() && it1->second >= it) || (it2 != tabu.end() && it2->second >= it);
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
              col_sw_cnt,
              S,
              T,
              violations,
              sw,
              sw_nodes,
              perturb_strength,
              rng,
              violations == 0);
      cur = full_score(counts, mu, violations);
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
    tabu[tkey(best_move.i1, best_move.j1, b)] = it + tabu_tenure;
    tabu[tkey(best_move.i2, best_move.j2, b)] = it + tabu_tenure;
    if (static_cast<int>(tabu.size()) > 4 * tabu_tenure * v) {
      for (auto tt = tabu.begin(); tt != tabu.end();) {
        if (tt->second < it)
          tt = tabu.erase(tt);
        else
          ++tt;
      }
    }
    cur = best_key;

    bool improved = cur < best;
    if (improved) {
      best = cur;
      best_snap = snapshot(row_cols, lam, counts, col_sw_cnt, violations);
      non_improve = 0;
      perturb_strength = perturb_base;
    } else {
      ++non_improve;
    }

    if (non_improve > restart_threshold) {
      ++stuck_restarts;
      if (stuck_restarts % fresh_every == 0) {
        bool ok = maxflow_initial(v, b, r, k, S, T, sw, rng, row_cols, row_bits, col_rows, col_bits);
        if (!ok) {
          greedy_balanced_initial(v, b, r, k, rng, row_cols, row_bits, col_rows, col_bits);
        }
        lam = compute_lambda(col_rows, v);
        counts = lambda_counts(lam, v, cap);
        col_sw_cnt = compute_col_sw_cnt(col_rows, sw, b, S);
        violations = compute_violations(col_sw_cnt, b, S, T);
        perturb_strength = perturb_base;
      } else {
        restore(best_snap, v, b, row_cols, row_bits, col_rows, col_bits, lam, counts, col_sw_cnt, violations);
        perturb(row_cols,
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
                sw_nodes,
                perturb_strength,
                rng,
                violations == 0);
        perturb_strength = std::min(perturb_strength * 2, perturb_cap);
      }
      cur = full_score(counts, mu, violations);
      non_improve = 0;
      tabu.clear();
    }
    ++it;
  }

  restore(best_snap, v, b, row_cols, row_bits, col_rows, col_bits, lam, counts, col_sw_cnt, violations);
  RunResult res;
  res.row_cols = std::move(row_cols);
  res.lam_range = best.range;
  res.violations = best.violations;
  for (int i = 0; i < static_cast<int>(counts.size()); ++i)
    if (counts[i] > 0) res.dist[i] = counts[i];
  return res;
}

// ---------- public API ----------
struct SearchResult {
  std::vector<std::vector<int>> row_cols;
  int lam_range;
  int violations;
  std::map<int, int> dist;
  bool ok;
};

static SearchResult tabu_search(int v,
                                int b,
                                int r,
                                int k,
                                int S,
                                int T,
                                const std::vector<int> &sw,
                                const std::vector<std::vector<int>> &sw_nodes,
                                double time_budget = 30.0,
                                std::uint64_t seed0 = 0) {
  if (v * r != b * k) {
    std::fprintf(stderr, "Infeasible: v*r=%d != b*k=%d\n", v * r, b * k);
    std::exit(2);
  }
  if (S <= 0) {
    std::fprintf(stderr, "Invalid --v-list (S=0)\n");
    std::exit(2);
  }
  if (T <= 0) {
    std::fprintf(stderr, "Invalid --EC-tolerance\n");
    std::exit(2);
  }

  auto t0 = Clock::now();
  auto deadline = t0 + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(time_budget));

  SearchResult best{{}, INT32_MAX, INT32_MAX, {}, false};
  std::uint64_t seed = seed0;
  while (Clock::now() < deadline) {
    Rng rng(seed * 137ULL + 42ULL);
    auto run = one_run(v, b, r, k, S, T, sw, sw_nodes, rng, deadline);
    bool better = false;
    if (run.violations < best.violations)
      better = true;
    else if (run.violations == best.violations && run.lam_range < best.lam_range)
      better = true;
    if (better) {
      best.row_cols = std::move(run.row_cols);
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
};

static VerifyResult verify(const std::vector<std::vector<int>> &row_cols,
                           const std::vector<int> &sw,
                           int v,
                           int b,
                           int r,
                           int k,
                           int S,
                           int T) {
  VerifyResult vr{{}, 0, 0, 0, 0, {}};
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
               "Usage: asymmetric_bibd_tabu_sw_unbalanced --v-list v1,v2,...,vS "
               "--b B --r R --k K --EC-tolerance T "
               "[--time-budget SEC] [--seed U]\n");
}

// Parse a comma-separated list of positive integers into `out`.
static bool parse_int_list(const char *s, std::vector<int> &out) {
  out.clear();
  const char *p = s;
  while (*p) {
    char *end = nullptr;
    long val = std::strtol(p, &end, 10);
    if (end == p || val <= 0) return false;
    out.push_back(static_cast<int>(val));
    p = end;
    if (*p == ',')
      ++p;
    else if (*p == '\0')
      break;
    else
      return false;
  }
  return !out.empty();
}

int main(int argc, char **argv) {
  int b = -1, r = -1, k = -1, T = -1;
  std::vector<int> v_list;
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
  auto want_list = [&](const char *name, std::vector<int> &dst, int i) -> int {
    if (std::strcmp(argv[i], name) != 0) return 0;
    if (i + 1 >= argc) {
      usage();
      std::exit(2);
    }
    if (!parse_int_list(argv[i + 1], dst)) {
      usage();
      std::exit(2);
    }
    return 2;
  };
  for (int i = 1; i < argc;) {
    int step = 0;
    if ((step = want_list("--v-list", v_list, i))) {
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
  if (v_list.empty() || b <= 0 || r <= 0 || k <= 0 || T <= 0) {
    usage();
    return 2;
  }

  int v = 0;
  for (int x : v_list) v += x;
  int S = static_cast<int>(v_list.size());

  std::vector<int> sw;
  std::vector<std::vector<int>> sw_nodes;
  build_switch_topology(v_list, sw, sw_nodes);

  std::printf(
      "v=%d (from v-list of length S=%d), b=%d, r=%d, k=%d, "
      "T=%d, budget=%.1fs, seed=%llu\n",
      v,
      S,
      b,
      r,
      k,
      T,
      time_budget,
      static_cast<unsigned long long>(seed0));
  std::printf("v_list:");
  for (int x : v_list) std::printf(" %d", x);
  std::printf("\n");

  auto t0 = Clock::now();
  auto res = tabu_search(v, b, r, k, S, T, sw, sw_nodes, time_budget, seed0);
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
  // sw is fully determined by --v-list, but we emit it for downstream
  // consumers that expect the SW_ASSIGN block (same format as sw variant).
  std::printf("SW_ASSIGN_BEGIN\n");
  for (int i = 0; i < v; ++i) std::printf("NODE %d SW %d\n", i, sw[i]);
  std::printf("SW_ASSIGN_END\n");

  auto vr = verify(res.row_cols, sw, v, b, r, k, S, T);
  if (!vr.errors.empty()) {
    std::printf("VERIFICATION ERRORS:\n");
    for (const auto &e : vr.errors) std::printf("  %s\n", e.c_str());
  } else {
    std::printf("Verification: OK\n");
  }
  return 0;
}
