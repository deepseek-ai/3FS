// Nguyen-style interchange (tabu search) for Almost-BIBD, with a DUAL-UPLINK
// heterogeneous per-switch topology: every machine i is attached to TWO leaf
// switches sw1[i], sw2[i] (single-homed machines set sw1[i] == sw2[i]). A
// placement of machine i in column j contributes +1 to col_sw_cnt[j][sw1[i]]
// AND +1 to col_sw_cnt[j][sw2[i]] (only once if the two switches coincide).
// The EC constraint col_sw_cnt[j][s] <= T is enforced per (column, switch)
// with violation-aware scoring, so each switch's load per EC group is
// bounded regardless of which of its two uplinks a machine reaches it by.
//
// Modeled after src/cpp/asymmetric_bibd_tabu_sw_unbalanced.cpp; the swap
// bookkeeping is generalised to account for the two-switch contribution of
// each machine, and topology is parsed directly from the input topology file
// format (two lines per machine, "<name> nodeid=<n> leaf<N>").
//
// C++17 implementation. Build:
//   g++ -O3 -std=c++17 -o asymmetric_bibd_tabu_dual_uplink \
//       asymmetric_bibd_tabu_dual_uplink.cpp
//
// --b is the number of EC groups (columns) inside a single sub-group. The
// per-sub-group machine count group_size = b*k / r is derived from the BIBD
// counting identity, so the topology's v must be a multiple of group_size.
// Simulated annealing first partitions the v machines into v/group_size
// sub-groups so that each sub-group has <= CAP machines per leaf switch,
// then tabu search runs a full (b, r, k, T)-BIBD independently on each
// sub-group.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <random>
#include <sstream>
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
// endpoint-weighted deviation from the pair-lambda mean.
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

// ---------- dual-uplink topology ----------
// Machine i has switches sw1[i], sw2[i]. Single-homed machines set them
// equal so a placement adds +1 to that switch only once (see bump_machine).
struct Topo {
  std::vector<int> sw1, sw2;
  int S = 0;
  std::vector<std::vector<int>> sw_nodes;
  std::vector<std::string> machine_names;
  std::vector<std::string> leaf_names;
};

// The topology file contains two lines per machine, one per uplink.
//   <name> nodeid=<id> leaf<N>
// Machines and leaf switches are numbered in first-seen order.
static Topo parse_topology(const std::string &path) {
  std::ifstream fin(path);
  if (!fin) {
    std::fprintf(stderr, "Failed to open topology file: %s\n", path.c_str());
    std::exit(2);
  }
  std::unordered_map<std::string, int> mach_id, leaf_id;
  std::vector<std::vector<int>> per_machine_leaves;
  std::vector<std::string> mach_names, leaf_names;
  std::string line;
  while (std::getline(fin, line)) {
    if (line.empty()) continue;
    std::istringstream iss(line);
    std::string name, nid_field, leaf_field;
    if (!(iss >> name >> nid_field >> leaf_field)) continue;
    if (leaf_field.rfind("leaf", 0) != 0) continue;
    auto mit = mach_id.find(name);
    int mid;
    if (mit == mach_id.end()) {
      mid = static_cast<int>(mach_names.size());
      mach_id[name] = mid;
      mach_names.push_back(name);
      per_machine_leaves.push_back({});
    } else {
      mid = mit->second;
    }
    auto lit = leaf_id.find(leaf_field);
    int lid;
    if (lit == leaf_id.end()) {
      lid = static_cast<int>(leaf_names.size());
      leaf_id[leaf_field] = lid;
      leaf_names.push_back(leaf_field);
    } else {
      lid = lit->second;
    }
    auto &mv = per_machine_leaves[mid];
    if (std::find(mv.begin(), mv.end(), lid) == mv.end()) mv.push_back(lid);
  }
  Topo t;
  t.machine_names = std::move(mach_names);
  t.leaf_names = std::move(leaf_names);
  t.S = static_cast<int>(t.leaf_names.size());
  int V = static_cast<int>(t.machine_names.size());
  if (V == 0 || t.S == 0) {
    std::fprintf(stderr, "Topology file %s contains no valid leaf-switch entries\n", path.c_str());
    std::exit(2);
  }
  t.sw1.assign(V, -1);
  t.sw2.assign(V, -1);
  t.sw_nodes.assign(t.S, {});
  for (int i = 0; i < V; ++i) {
    const auto &lv = per_machine_leaves[i];
    if (lv.size() == 1) {
      t.sw1[i] = t.sw2[i] = lv[0];
    } else if (lv.size() == 2) {
      t.sw1[i] = lv[0];
      t.sw2[i] = lv[1];
    } else {
      std::fprintf(stderr, "Machine %s has %zu switches (expected 1 or 2)\n", t.machine_names[i].c_str(), lv.size());
      std::exit(2);
    }
    t.sw_nodes[t.sw1[i]].push_back(i);
    if (t.sw2[i] != t.sw1[i]) t.sw_nodes[t.sw2[i]].push_back(i);
  }
  return t;
}

// ---------- per-(column, switch) count helpers ----------
static inline int &csc(std::vector<int> &v, int S, int j, int s) { return v[static_cast<std::size_t>(j) * S + s]; }
static inline int csc_r(const std::vector<int> &v, int S, int j, int s) {
  return v[static_cast<std::size_t>(j) * S + s];
}

// Bump both switches of machine i for column j by delta. Single-homed
// machines (sw1 == sw2) are bumped once so they count as one uplink.
static inline void bump_machine(std::vector<int> &arr, int S, int j, int s1, int s2, int delta) {
  csc(arr, S, j, s1) += delta;
  if (s2 != s1) csc(arr, S, j, s2) += delta;
}

static std::vector<int> compute_col_sw_cnt(const std::vector<std::vector<int>> &col_rows,
                                           const std::vector<int> &sw1,
                                           const std::vector<int> &sw2,
                                           int b,
                                           int S) {
  std::vector<int> arr(static_cast<std::size_t>(b) * S, 0);
  for (int j = 0; j < b; ++j)
    for (int i : col_rows[j]) bump_machine(arr, S, j, sw1[i], sw2[i], +1);
  return arr;
}

static int compute_violations(const std::vector<int> &arr, int b, int S, int T) {
  int viol = 0;
  for (int j = 0; j < b; ++j)
    for (int s = 0; s < S; ++s) {
      int c = csc_r(arr, S, j, s);
      if (c > T) viol += c - T;
    }
  return viol;
}

static inline int viol_bump(int old_c, int delta, int T) {
  int nc = old_c + delta;
  int a = old_c > T ? old_c - T : 0;
  int b = nc > T ? nc - T : 0;
  return b - a;
}

// True iff machines a and b share at least one uplink switch. Same-switch
// swaps that only involve machines from a shared switch set are more likely
// to preserve violations, so we bias sampling toward them when feasible.
static inline bool shares_switch(const std::vector<int> &sw1, const std::vector<int> &sw2, int a, int b) {
  return sw1[a] == sw1[b] || sw1[a] == sw2[b] || sw2[a] == sw1[b] || sw2[a] == sw2[b];
}

// True iff swapping machines a and b between columns is switch-neutral:
// their two-switch multisets are identical, so col_sw_cnt is unchanged
// (violations delta guaranteed zero).
static inline bool same_switch_set(const std::vector<int> &sw1, const std::vector<int> &sw2, int a, int b) {
  int a1 = sw1[a], a2 = sw2[a], b1 = sw1[b], b2 = sw2[b];
  if (a1 > a2) std::swap(a1, a2);
  if (b1 > b2) std::swap(b1, b2);
  return a1 == b1 && a2 == b2;
}

// ---------- initial design (greedy round-robin, ignores T) ----------
// Produces a valid BIBD structure (r placements per row, k rows per column);
// EC violations are repaired by tabu search downstream.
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
    for (int i = 0; i < v; ++i)
      if (remaining[i] > 0) eligible.emplace_back(i, ur(rng));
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

// ---------- swap move (column-swap only; topology is fixed) ----------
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

// Compute the violation delta when swapping (i1, j1) <-> (i2, j2). Up to 8
// (j, s) cells are affected (both switches of i1 and i2 across columns j1
// and j2); shared switches on i1/i2 partially cancel and we accumulate
// per-(j, s) deltas before applying viol_bump exactly once per cell.
static int violation_delta(const std::vector<int> &col_sw_cnt,
                           int S,
                           int T,
                           const std::vector<int> &sw1,
                           const std::vector<int> &sw2,
                           int i1,
                           int j1,
                           int i2,
                           int j2) {
  int aj[8], as[8], ad[8];
  int n = 0;
  auto add = [&](int j, int s, int d) {
    for (int q = 0; q < n; ++q)
      if (aj[q] == j && as[q] == s) {
        ad[q] += d;
        return;
      }
    aj[n] = j;
    as[n] = s;
    ad[n] = d;
    ++n;
  };
  int a1 = sw1[i1], b1 = sw2[i1];
  add(j1, a1, -1);
  if (b1 != a1) add(j1, b1, -1);
  add(j2, a1, +1);
  if (b1 != a1) add(j2, b1, +1);
  int a2 = sw1[i2], b2 = sw2[i2];
  add(j2, a2, -1);
  if (b2 != a2) add(j2, b2, -1);
  add(j1, a2, +1);
  if (b2 != a2) add(j1, b2, +1);
  int vdelta = 0;
  for (int q = 0; q < n; ++q) {
    if (ad[q] == 0) continue;
    int c = csc_r(col_sw_cnt, S, aj[q], as[q]);
    vdelta += viol_bump(c, ad[q], T);
  }
  return vdelta;
}

// Score after applying `changes` and the col-swap of (i1,j1)/(i2,j2).
static Score score_after(const Counts &counts,
                         double mu,
                         int violations,
                         const std::vector<int> &col_sw_cnt,
                         int S,
                         int T,
                         const std::vector<int> &sw1,
                         const std::vector<int> &sw2,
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

  result.violations = violations + violation_delta(col_sw_cnt, S, T, sw1, sw2, i1, j1, i2, j2);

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
                       const std::vector<int> &sw1,
                       const std::vector<int> &sw2,
                       int i1,
                       int j1,
                       int i2,
                       int j2,
                       const std::vector<Change> &changes) {
  violations += violation_delta(col_sw_cnt, S, T, sw1, sw2, i1, j1, i2, j2);
  bump_machine(col_sw_cnt, S, j1, sw1[i1], sw2[i1], -1);
  bump_machine(col_sw_cnt, S, j2, sw1[i1], sw2[i1], +1);
  bump_machine(col_sw_cnt, S, j2, sw1[i2], sw2[i2], -1);
  bump_machine(col_sw_cnt, S, j1, sw1[i2], sw2[i2], +1);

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

// Enumerate (column, switch) cells over the EC tolerance.
static void collect_hot_cells(const std::vector<int> &col_sw_cnt,
                              int b,
                              int S,
                              int T,
                              std::vector<std::pair<int, int>> &hot) {
  hot.clear();
  for (int j = 0; j < b; ++j)
    for (int s = 0; s < S; ++s)
      if (csc_r(col_sw_cnt, S, j, s) > T) hot.emplace_back(j, s);
}

// Guaranteed-reduces-(j,s) candidate: pick i1 in col_rows[j] contributing to
// switch s (i.e., sw1[i1]==s or sw2[i1]==s), and i2 NOT in column j whose
// two switches both differ from s (so replacing i1 with i2 strictly lowers
// col_sw_cnt[j][s]).
static bool try_hot_col(const std::vector<std::vector<int>> &row_cols,
                        const std::vector<Bits> &row_bits,
                        const std::vector<std::vector<int>> &col_rows,
                        const std::vector<Bits> &col_bits,
                        const std::vector<int> &sw1,
                        const std::vector<int> &sw2,
                        int v,
                        int j,
                        int s,
                        Rng &rng,
                        Candidate &out) {
  int i1 = -1, seen = 0;
  for (int x : col_rows[j]) {
    if (sw1[x] != s && sw2[x] != s) continue;
    ++seen;
    if (rand_range(rng, seen) == 0) i1 = x;
  }
  if (i1 < 0) return false;
  int i2 = -1;
  seen = 0;
  for (int x = 0; x < v; ++x) {
    if (x == i1) continue;
    if (sw1[x] == s || sw2[x] == s) continue;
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

// Same-switch-set bias: swaps between machines with identical two-switch
// sets are switch-neutral (see same_switch_set), so they never regress
// violations. When feasible we prefer them; when infeasible we prefer
// disjoint-switch partners so col_sw_cnt can actually change.
static void sample_candidates(const std::vector<std::vector<int>> &row_cols,
                              const std::vector<Bits> &row_bits,
                              const ExtremeInfo &info,
                              int v,
                              const std::vector<int> &sw1,
                              const std::vector<int> &sw2,
                              int budget,
                              Rng &rng,
                              std::vector<Candidate> &cands,
                              double focus = 0.7,
                              double same_sw_bias = 0.7) {
  std::uniform_real_distribution<double> ur01(0.0, 1.0);
  auto try_pair = [&](int i1, int i2) {
    if (i1 == i2) return;
    int j1 = pick_and_not(row_cols[i1], row_bits[i2], rng);
    if (j1 < 0) return;
    int j2 = pick_and_not(row_cols[i2], row_bits[i1], rng);
    if (j2 < 0) return;
    cands.push_back({i1, j1, i2, j2});
  };
  auto pick_partner = [&](int i1, const std::vector<int> &focus_pool) -> int {
    bool want_same = ur01(rng) < same_sw_bias;
    for (int attempt = 0; attempt < 6; ++attempt) {
      int i2;
      if (!focus_pool.empty() && ur01(rng) < 0.5)
        i2 = focus_pool[rand_range(rng, static_cast<int>(focus_pool.size()))];
      else
        i2 = rand_range(rng, v);
      if (i2 == i1) continue;
      bool sh = shares_switch(sw1, sw2, i1, i2);
      if (sh == want_same) return i2;
    }
    if (!focus_pool.empty()) return focus_pool[rand_range(rng, static_cast<int>(focus_pool.size()))];
    return rand_range(rng, v);
  };

  int n_focus = static_cast<int>(budget * focus);
  int n_explore = budget - n_focus;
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
      int i2 = pick_partner(i1, info.hi_rows);
      try_pair(i1, i2);
    }
  }
  if (n_lo > 0 && has_lo) {
    int el = static_cast<int>(info.lo_rows.size());
    for (int t = 0; t < n_lo; ++t) {
      int i1 = info.lo_rows[rand_range(rng, el)];
      int i2 = pick_partner(i1, info.lo_rows);
      try_pair(i1, i2);
    }
  }
  for (int t = 0; t < n_explore; ++t) {
    int i1 = rand_range(rng, v);
    int i2 = pick_partner(i1, {});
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
                              const std::vector<int> &sw1,
                              const std::vector<int> &sw2,
                              const std::vector<std::vector<int>> &sw_nodes,
                              Rng &rng,
                              std::vector<Candidate> &cands,
                              double same_sw_bias = 0.7) {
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

  // Iterate all machines sharing at least one switch with `a` exactly once,
  // by scanning sw_nodes[sw1[a]] then sw_nodes[sw2[a]] with O(1) dedup:
  // a machine xx in sw_nodes[sw2[a]] was already visited iff xx also has
  // sw1[a] as one of its uplinks, i.e. sw1[xx] == s1 or sw2[xx] == s1.
  auto for_each_shared = [&](int a, auto &&fn) {
    int s1 = sw1[a], s2 = sw2[a];
    for (int xx : sw_nodes[s1]) fn(xx);
    if (s2 == s1) return;
    for (int xx : sw_nodes[s2]) {
      if (sw1[xx] == s1 || sw2[xx] == s1) continue;
      fn(xx);
    }
  };

  int lim = std::min(per_hi, static_cast<int>(max_pairs.size()));
  for (int t = 0; t < lim && added < budget; ++t) {
    int a = max_pairs[t].first, bb = max_pairs[t].second;
    int j = pick_and(row_cols[a], row_bits[bb], rng);
    if (j < 0) continue;
    int x = -1, seen = 0;
    bool want_same = ur01(rng) < same_sw_bias;
    if (want_same) {
      for_each_shared(a, [&](int xx) {
        if (xx == a || xx == bb) return;
        if (bs_test(col_bits[j], xx)) return;
        ++seen;
        if (rand_range(rng, seen) == 0) x = xx;
      });
    } else {
      for (int xx = 0; xx < v; ++xx) {
        if (xx == a || xx == bb) continue;
        if (bs_test(col_bits[j], xx)) continue;
        ++seen;
        if (rand_range(rng, seen) == 0) x = xx;
      }
    }
    if (x < 0 && want_same) {
      // Same-switch pool was empty; fall back to any partner.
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
    int x = -1, seen = 0;
    bool want_same = ur01(rng) < same_sw_bias;
    for (int xx : col_rows[j]) {
      if (xx == a) continue;
      if (want_same && !shares_switch(sw1, sw2, a, xx)) continue;
      ++seen;
      if (rand_range(rng, seen) == 0) x = xx;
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

// Perturb by random col-swaps. When feasible, prefer same-switch-set pairs
// (switch-neutral) so violations remain zero.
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
                    const std::vector<int> &sw1,
                    const std::vector<int> &sw2,
                    int strength,
                    Rng &rng,
                    bool feasible) {
  int v = static_cast<int>(row_cols.size());
  int applied = 0;
  int budget = strength * 5;
  for (int t = 0; t < budget && applied < strength; ++t) {
    int i1 = rand_range(rng, v);
    int i2 = -1;
    if (feasible) {
      // Try to find a same-switch-set partner in a bounded number of
      // attempts; otherwise skip. Switch-neutral swaps guarantee
      // violations stays at zero.
      for (int attempt = 0; attempt < 12; ++attempt) {
        int cand = rand_range(rng, v);
        if (cand == i1) continue;
        if (same_switch_set(sw1, sw2, i1, cand)) {
          i2 = cand;
          break;
        }
      }
      if (i2 < 0) continue;
    } else {
      int cand = rand_range(rng, v);
      if (cand == i1) continue;
      i2 = cand;
    }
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
               sw1,
               sw2,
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
                         const std::vector<int> &sw1,
                         const std::vector<int> &sw2,
                         const std::vector<std::vector<int>> &sw_nodes,
                         Rng &rng,
                         Clock::time_point deadline,
                         int candidates_per_iter = -1) {
  std::vector<std::vector<int>> row_cols, col_rows;
  std::vector<Bits> row_bits, col_bits;
  greedy_balanced_initial(v, b, r, k, rng, row_cols, row_bits, col_rows, col_bits);

  auto lam = compute_lambda(col_rows, v);
  int cap = std::max(r, 1);
  Counts counts = lambda_counts(lam, v, cap);
  auto col_sw_cnt = compute_col_sw_cnt(col_rows, sw1, sw2, b, S);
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

    // Infeasible -> prefer disjoint-switch partners (col_sw_cnt can move);
    // feasible -> prefer shared-switch partners (fewer regressions).
    double sw_bias = (violations > 0) ? 0.15 : 0.7;

    auto info = extreme_info(lam, v, counts, mu);
    candidates.clear();
    sample_candidates(row_cols, row_bits, info, v, sw1, sw2, budget, rng, candidates, 0.7, sw_bias);
    repair_candidates(row_cols,
                      row_bits,
                      col_rows,
                      col_bits,
                      lam,
                      v,
                      counts,
                      mu,
                      repair_budget,
                      sw1,
                      sw2,
                      sw_nodes,
                      rng,
                      candidates,
                      sw_bias);
    // Directly steer at least one candidate per overflowing (j, s) cell.
    if (violations > 0) {
      collect_hot_cells(col_sw_cnt, b, S, T, hot_cells);
      std::shuffle(hot_cells.begin(), hot_cells.end(), rng);
      for (const auto &jsp : hot_cells) {
        Candidate c;
        if (try_hot_col(row_cols, row_bits, col_rows, col_bits, sw1, sw2, v, jsp.first, jsp.second, rng, c))
          candidates.push_back(c);
      }
    }

    bool have_move = false;
    Candidate best_move{0, 0, 0, 0};
    std::vector<Change> best_changes;
    Score best_key{INT32_MAX, INT32_MAX, std::numeric_limits<double>::infinity()};

    for (const auto &c : candidates) {
      auto changes = swap_changes(lam, col_rows, col_bits, c.i1, c.j1, c.i2, c.j2);
      Score key = score_after(counts, mu, violations, col_sw_cnt, S, T, sw1, sw2, c.i1, c.j1, c.i2, c.j2, changes);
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
              sw1,
              sw2,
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
               sw1,
               sw2,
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

    if (cur < best) {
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
        greedy_balanced_initial(v, b, r, k, rng, row_cols, row_bits, col_rows, col_bits);
        lam = compute_lambda(col_rows, v);
        counts = lambda_counts(lam, v, cap);
        col_sw_cnt = compute_col_sw_cnt(col_rows, sw1, sw2, b, S);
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
                sw1,
                sw2,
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
                                const std::vector<int> &sw1,
                                const std::vector<int> &sw2,
                                const std::vector<std::vector<int>> &sw_nodes,
                                double time_budget,
                                std::uint64_t seed0) {
  if (v * r != b * k) {
    std::fprintf(stderr, "Infeasible: v*r=%d != b*k=%d\n", v * r, b * k);
    std::exit(2);
  }
  if (S <= 0) {
    std::fprintf(stderr, "Invalid topology (S=0)\n");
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
    auto run = one_run(v, b, r, k, S, T, sw1, sw2, sw_nodes, rng, deadline);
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
                           const std::vector<int> &sw1,
                           const std::vector<int> &sw2,
                           int v,
                           int b,
                           int r,
                           int k,
                           int S,
                           int T) {
  VerifyResult vr{{}, 0, 0, 0, 0, {}};
  if (static_cast<int>(row_cols.size()) != v)
    vr.errors.push_back("Expected " + std::to_string(v) + " rows, got " + std::to_string(row_cols.size()));
  for (int i = 0; i < v && i < static_cast<int>(row_cols.size()); ++i)
    if (static_cast<int>(row_cols[i].size()) != r)
      vr.errors.push_back("Row " + std::to_string(i) + ": expected " + std::to_string(r) + " cols, got " +
                          std::to_string(row_cols[i].size()));
  std::vector<int> col_cnt(b, 0);
  std::vector<std::vector<int>> col_rows(b);
  for (int i = 0; i < static_cast<int>(row_cols.size()); ++i) {
    std::vector<int> seen_cols;
    seen_cols.reserve(row_cols[i].size());
    for (int j : row_cols[i]) {
      if (std::find(seen_cols.begin(), seen_cols.end(), j) != seen_cols.end()) {
        vr.errors.push_back("Row " + std::to_string(i) + ": duplicate column " + std::to_string(j));
        continue;
      }
      seen_cols.push_back(j);
      if (0 <= j && j < b) {
        ++col_cnt[j];
        col_rows[j].push_back(i);
      } else
        vr.errors.push_back("Row " + std::to_string(i) + ": column " + std::to_string(j) + " out of range");
    }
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

  auto arr = compute_col_sw_cnt(col_rows, sw1, sw2, b, S);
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

// ---------- SA-based partitioning ----------
// Partition v machines into G groups of exactly group_size each. The primary
// hard objective is per-(group, switch) overflow above CAP:
//    overflow = Σ_{g,s} max(0, load[g][s] - CAP)
// where load[g][s] = |{i in group g : sw1[i]==s or sw2[i]==s}|, counting a
// single-homed machine (sw1[i]==sw2[i]) once. Once overflow=0 is reached the
// SA continues to minimise a secondary "switch spread" penalty
//    sw_sos = Σ_g n_g^2,    n_g = |{s : load[g][s] > 0}|
// i.e. the sum of squared distinct-switch counts per sub-group. Squaring
// biases toward evenly distributing switches so no group ends up touching
// many more leaves than its peers. Combined cost is
//    cost = W * overflow + sw_sos,  W = G * S * S + 1
// so an increase in overflow always outweighs any sw_sos decrease.
// Simulated annealing on the swap neighbourhood keeps group cardinalities
// invariant.
struct Partition {
  std::vector<std::vector<int>> groups;
  int total_overflow;
  int max_load;
  long long sw_sos;  // Σ_g (distinct switches in group g)^2
};

// Bump load[g][sw1[i]] and load[g][sw2[i]] by delta; single-homed bumped once.
static inline void bump_group(std::vector<int> &load, int s1, int s2, int delta) {
  load[s1] += delta;
  if (s2 != s1) load[s2] += delta;
}

static std::vector<std::vector<int>> compute_group_loads(const std::vector<std::vector<int>> &groups,
                                                         const std::vector<int> &sw1,
                                                         const std::vector<int> &sw2,
                                                         int S) {
  int G = static_cast<int>(groups.size());
  std::vector<std::vector<int>> load(G, std::vector<int>(S, 0));
  for (int g = 0; g < G; ++g)
    for (int i : groups[g]) bump_group(load[g], sw1[i], sw2[i], +1);
  return load;
}

static int compute_group_overflow(const std::vector<std::vector<int>> &load, int CAP) {
  int total = 0;
  for (const auto &row : load)
    for (int c : row)
      if (c > CAP) total += c - CAP;
  return total;
}

// Delta from swapping i1 (in g1) with i2 (in g2). At most 8 (g, s) cells are
// touched; deduped and viol-bumped against CAP exactly once each, mirroring
// violation_delta's structure. In addition to the CAP-overflow delta we also
// report the per-group change in the number of distinct switches, from which
// the caller derives the sw_sos delta. Only groups g1 and g2 are affected.
struct SwapDelta {
  int overflow_delta;
  int delta_n_distinct[2];  // [0] -> g1, [1] -> g2
};

static SwapDelta swap_cost_delta(const std::vector<std::vector<int>> &load,
                                 int CAP,
                                 const std::vector<int> &sw1,
                                 const std::vector<int> &sw2,
                                 int g1,
                                 int i1,
                                 int g2,
                                 int i2) {
  int ag[8], as_[8], ad[8];
  int n = 0;
  auto add = [&](int g, int s, int d) {
    for (int q = 0; q < n; ++q)
      if (ag[q] == g && as_[q] == s) {
        ad[q] += d;
        return;
      }
    ag[n] = g;
    as_[n] = s;
    ad[n] = d;
    ++n;
  };
  int a1 = sw1[i1], b1 = sw2[i1];
  add(g1, a1, -1);
  if (b1 != a1) add(g1, b1, -1);
  add(g2, a1, +1);
  if (b1 != a1) add(g2, b1, +1);
  int a2 = sw1[i2], b2 = sw2[i2];
  add(g2, a2, -1);
  if (b2 != a2) add(g2, b2, -1);
  add(g1, a2, +1);
  if (b2 != a2) add(g1, b2, +1);
  SwapDelta out{0, {0, 0}};
  for (int q = 0; q < n; ++q) {
    if (ad[q] == 0) continue;
    int c = load[ag[q]][as_[q]];
    int nc = c + ad[q];
    int oa = c > CAP ? c - CAP : 0;
    int ob = nc > CAP ? nc - CAP : 0;
    out.overflow_delta += ob - oa;
    int op = c > 0 ? 1 : 0;
    int np = nc > 0 ? 1 : 0;
    int dp = np - op;
    if (dp != 0) {
      int which = (ag[q] == g1) ? 0 : 1;
      out.delta_n_distinct[which] += dp;
    }
  }
  return out;
}

// Distinct-switch count per group and total sum-of-squares of those counts.
static long long compute_group_sw_sos(const std::vector<std::vector<int>> &load,
                                      std::vector<int> *n_distinct_out = nullptr) {
  long long sum = 0;
  if (n_distinct_out) n_distinct_out->assign(load.size(), 0);
  for (std::size_t g = 0; g < load.size(); ++g) {
    int n = 0;
    for (int c : load[g])
      if (c > 0) ++n;
    if (n_distinct_out) (*n_distinct_out)[g] = n;
    sum += static_cast<long long>(n) * n;
  }
  return sum;
}

static Partition partition_by_sa(const Topo &topo, int group_size, int CAP, double time_budget, std::uint64_t seed) {
  int v = static_cast<int>(topo.machine_names.size());
  int S = topo.S;
  if (v % group_size != 0) {
    std::fprintf(stderr, "v=%d not divisible by group_size=%d\n", v, group_size);
    std::exit(2);
  }
  int G = v / group_size;
  Rng rng(seed * 991ULL + 17ULL);
  std::vector<int> perm(v);
  for (int i = 0; i < v; ++i) perm[i] = i;
  std::shuffle(perm.begin(), perm.end(), rng);
  std::vector<std::vector<int>> groups(G);
  for (int g = 0; g < G; ++g) {
    groups[g].reserve(group_size);
    for (int t = 0; t < group_size; ++t) groups[g].push_back(perm[g * group_size + t]);
  }
  auto load = compute_group_loads(groups, topo.sw1, topo.sw2, S);
  int overflow = compute_group_overflow(load, CAP);
  std::vector<int> n_distinct;
  long long sw_sos = compute_group_sw_sos(load, &n_distinct);
  // Overflow weight makes any 1-unit increase in overflow dominate any
  // conceivable decrease in sw_sos (max sw_sos = G * S^2, so W = G*S^2 + 1
  // is strictly larger). All arithmetic stays in long long to be safe.
  const long long W = static_cast<long long>(G) * static_cast<long long>(S) * S + 1;
  long long cost = W * static_cast<long long>(overflow) + sw_sos;
  long long best_cost = cost;
  int best_overflow = overflow;
  long long best_sw_sos = sw_sos;
  auto best_groups = groups;
  if (G <= 1) {
    int mx = 0;
    for (const auto &row : load)
      for (int c : row)
        if (c > mx) mx = c;
    return {std::move(best_groups), overflow, mx, sw_sos};
  }

  auto t0 = Clock::now();
  auto deadline = t0 + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(time_budget));
  // Two-scale temperature: dominated by W while overflow > 0, then drops to
  // the sw_sos scale once overflow reaches 0. Geometric cooling over the
  // whole budget still applies; we just re-anchor T_start when the cost
  // regime switches so sw_sos moves see reasonable acceptance probability.
  double T_start = std::max(1.0, static_cast<double>(cost) / 4.0);
  double T_end = std::max(0.1, static_cast<double>(std::max<long long>(sw_sos, 1)) / 400.0);
  bool overflow_phase = (overflow > 0);
  auto t_phase_start = t0;
  std::uniform_real_distribution<double> ur01(0.0, 1.0);

  // Number of sawtooth cooling cycles in phase 2 (overflow=0). Multiple
  // cycles avoid the "geometric cooling stuck at local minimum" pathology
  // by re-heating T back to T_start_phase2 periodically.
  const int PHASE2_CYCLES = 4;
  while (Clock::now() < deadline) {
    // Re-anchor annealing once the overflow phase ends: from that point
    // on the cost is pure sw_sos, and we want T_start/T_end calibrated to
    // typical sos deltas (a few units), not to the huge W-scale.
    if (overflow_phase && overflow == 0) {
      overflow_phase = false;
      t_phase_start = Clock::now();
      T_start = std::max(1.0, static_cast<double>(std::max<long long>(sw_sos, 1)) / 4.0);
      T_end = 0.05;
    }
    auto now = Clock::now();
    double phase_elapsed = std::chrono::duration<double>(now - t_phase_start).count();
    double phase_budget = std::chrono::duration<double>(deadline - t_phase_start).count();
    double frac = std::min(1.0, phase_elapsed / std::max(1e-9, phase_budget));
    // Sawtooth cooling in phase 2: repeat the geometric cool-down
    // PHASE2_CYCLES times so we get multiple exploration/convergence
    // passes rather than a single monotone descent.
    double cycle_frac = overflow_phase ? frac : std::fmod(frac * static_cast<double>(PHASE2_CYCLES), 1.0);
    double Tk = T_start * std::pow(T_end / T_start, cycle_frac);
    // Directed sampling in phase 2: with prob 0.5 pick g1 = a group with
    // the current maximum n_distinct (breaking ties by hash of iteration
    // count is not needed; first-max is fine) and pick i1 that has at
    // least one *singleton* switch in g1 (load[g1][s]==1). Such a swap-
    // out is the only way to shrink n_distinct[g1] by 1. Both g2 and i2
    // remain uniformly random; SA acceptance still filters bad moves.
    int g1, g2, idx1, idx2, i1, i2;
    bool directed = !overflow_phase && ur01(rng) < 0.5;
    if (directed) {
      int max_n = -1;
      g1 = 0;
      for (int g = 0; g < G; ++g)
        if (n_distinct[g] > max_n) {
          max_n = n_distinct[g];
          g1 = g;
        }
      idx1 = rand_range(rng, group_size);
      for (int attempt = 0; attempt < 16; ++attempt) {
        int cand = rand_range(rng, group_size);
        int m = groups[g1][cand];
        int a = topo.sw1[m], b_ = topo.sw2[m];
        if (load[g1][a] == 1 || (b_ != a && load[g1][b_] == 1)) {
          idx1 = cand;
          break;
        }
      }
      g2 = rand_range(rng, G);
      if (g2 == g1) g2 = (g2 + 1) % G;
    } else {
      g1 = rand_range(rng, G);
      g2 = rand_range(rng, G);
      if (g1 == g2) continue;
      idx1 = rand_range(rng, group_size);
    }
    idx2 = rand_range(rng, group_size);
    i1 = groups[g1][idx1];
    i2 = groups[g2][idx2];
    SwapDelta sd = swap_cost_delta(load, CAP, topo.sw1, topo.sw2, g1, i1, g2, i2);
    long long n1 = n_distinct[g1];
    long long n2 = n_distinct[g2];
    long long new_n1 = n1 + sd.delta_n_distinct[0];
    long long new_n2 = n2 + sd.delta_n_distinct[1];
    long long sos_delta = (new_n1 * new_n1 - n1 * n1) + (new_n2 * new_n2 - n2 * n2);
    long long combined_delta = W * static_cast<long long>(sd.overflow_delta) + sos_delta;
    bool accept = (combined_delta <= 0) || (ur01(rng) < std::exp(-static_cast<double>(combined_delta) / Tk));
    if (!accept) continue;
    bump_group(load[g1], topo.sw1[i1], topo.sw2[i1], -1);
    bump_group(load[g2], topo.sw1[i1], topo.sw2[i1], +1);
    bump_group(load[g2], topo.sw1[i2], topo.sw2[i2], -1);
    bump_group(load[g1], topo.sw1[i2], topo.sw2[i2], +1);
    groups[g1][idx1] = i2;
    groups[g2][idx2] = i1;
    overflow += sd.overflow_delta;
    n_distinct[g1] = static_cast<int>(new_n1);
    n_distinct[g2] = static_cast<int>(new_n2);
    sw_sos += sos_delta;
    cost += combined_delta;
    if (cost < best_cost) {
      best_cost = cost;
      best_overflow = overflow;
      best_sw_sos = sw_sos;
      best_groups = groups;
    }
  }
  auto best_load = compute_group_loads(best_groups, topo.sw1, topo.sw2, S);
  int mx = 0;
  for (const auto &row : best_load)
    for (int c : row)
      if (c > mx) mx = c;
  return {std::move(best_groups), best_overflow, mx, best_sw_sos};
}

// ---------- CLI ----------
static void usage() {
  std::fprintf(stderr,
               "Usage: asymmetric_bibd_tabu_dual_uplink --topology-file PATH "
               "--b B --r R --k K --EC-tolerance T "
               "[--CAP CAP] "
               "[--time-budget SEC] [--sa-budget SEC] [--seed U]\n"
               "  --b is the number of EC groups (columns) per sub-group. Machines\n"
               "  per sub-group is derived as group_size = b*k / r, so the topology\n"
               "  v must be divisible by group_size and b*k must be divisible by r.\n"
               "  Simulated annealing partitions the v machines into v/group_size\n"
               "  sub-groups so that each sub-group has <= CAP machines per leaf\n"
               "  switch (default CAP=8). Per-group tabu search then runs on each\n"
               "  sub-group with the given (b, r, k, T).\n"
               "  The topology file contains two lines per machine, one per uplink.\n"
               "    <machine> nodeid=<id> leaf<N>\n");
}

int main(int argc, char **argv) {
  int b = -1, r = -1, k = -1, T = -1;
  int CAP = 8;
  std::string topo_path;
  double time_budget = 30.0;
  double sa_budget = -1.0;  // auto: min(10, time_budget/4)
  std::uint64_t seed0 = 0;
  for (int i = 1; i < argc;) {
    if (i + 1 < argc && !std::strcmp(argv[i], "--topology-file")) {
      topo_path = argv[i + 1];
      i += 2;
    } else if (i + 1 < argc && !std::strcmp(argv[i], "--b")) {
      b = std::atoi(argv[i + 1]);
      i += 2;
    } else if (i + 1 < argc && !std::strcmp(argv[i], "--r")) {
      r = std::atoi(argv[i + 1]);
      i += 2;
    } else if (i + 1 < argc && !std::strcmp(argv[i], "--k")) {
      k = std::atoi(argv[i + 1]);
      i += 2;
    } else if (i + 1 < argc && !std::strcmp(argv[i], "--EC-tolerance")) {
      T = std::atoi(argv[i + 1]);
      i += 2;
    } else if (i + 1 < argc && !std::strcmp(argv[i], "--CAP")) {
      CAP = std::atoi(argv[i + 1]);
      i += 2;
    } else if (i + 1 < argc && !std::strcmp(argv[i], "--sa-budget")) {
      sa_budget = std::atof(argv[i + 1]);
      i += 2;
    } else if (i + 1 < argc && !std::strcmp(argv[i], "--time-budget")) {
      time_budget = std::atof(argv[i + 1]);
      i += 2;
    } else if (i + 1 < argc && !std::strcmp(argv[i], "--seed")) {
      seed0 = std::strtoull(argv[i + 1], nullptr, 10);
      i += 2;
    } else {
      usage();
      return 2;
    }
  }
  if (topo_path.empty() || b <= 0 || r <= 0 || k <= 0 || T <= 0 || CAP <= 0) {
    usage();
    return 2;
  }
  if (sa_budget < 0.0) sa_budget = std::min(10.0, time_budget / 4.0);
  // b is the number of EC groups PER sub-group (columns per sub-group BIBD).
  // Machines-per-sub-group (== v of tabu_search) is then derived so that
  // group_size * r == b * k (BIBD counting identity).
  if ((b * k) % r != 0) {
    std::fprintf(stderr, "Per-group BIBD infeasible: b*k=%d not divisible by r=%d\n", b * k, r);
    return 2;
  }
  int group_size = (b * k) / r;

  Topo topo = parse_topology(topo_path);
  int v = static_cast<int>(topo.machine_names.size());
  int S = topo.S;
  if (v % group_size != 0) {
    std::fprintf(stderr, "v=%d not divisible by derived group_size=b*k/r=%d\n", v, group_size);
    return 2;
  }
  int G = v / group_size;
  int dual = 0, single = 0;
  for (int i = 0; i < v; ++i) (topo.sw1[i] == topo.sw2[i] ? single : dual)++;

  double tabu_total = std::max(0.0, time_budget - sa_budget);
  double per_group_budget = tabu_total / G;
  std::printf("v=%d, S=%d, groups=%d, group_size=%d, CAP=%d\n", v, S, G, group_size, CAP);
  std::printf("per-group BIBD: b=%d, r=%d, k=%d, T=%d\n", b, r, k, T);
  std::printf("time: total=%.1fs, sa=%.1fs, per-group tabu=%.1fs, seed=%llu\n",
              time_budget,
              sa_budget,
              per_group_budget,
              static_cast<unsigned long long>(seed0));
  std::printf("topology: %d dual-uplink, %d single-uplink\n", dual, single);

  // ---- SA partition ----
  auto t_sa0 = Clock::now();
  Partition part = partition_by_sa(topo, group_size, CAP, sa_budget, seed0);
  double sa_elapsed = std::chrono::duration<double>(Clock::now() - t_sa0).count();
  std::printf(
      "SA partition: overflow=%d, max_group_switch_load=%d, "
      "sw_sos=%lld, elapsed=%.2fs\n",
      part.total_overflow,
      part.max_load,
      static_cast<long long>(part.sw_sos),
      sa_elapsed);
  if (part.total_overflow > 0) {
    std::fprintf(stderr,
                 "SA failed to satisfy CAP=%d (overflow=%d). Try a larger\n"
                 "--CAP or --sa-budget.\n",
                 CAP,
                 part.total_overflow);
    return 3;
  }

  // Emit partition for downstream tooling.
  std::printf("PARTITION_BEGIN\n");
  for (int g = 0; g < G; ++g) {
    std::printf("GROUP %d:", g);
    for (int i : part.groups[g]) std::printf(" %d", i);
    std::printf("\n");
  }
  std::printf("PARTITION_END\n");

  // ---- Per-group tabu search ----
  int agg_violations = 0;
  int agg_lam_range_max = 0;
  std::vector<SearchResult> group_results;
  group_results.reserve(G);
  for (int g = 0; g < G; ++g) {
    int vg = group_size;
    std::vector<int> sw1_g(vg), sw2_g(vg);
    std::vector<std::vector<int>> sw_nodes_g(S);
    for (int t = 0; t < vg; ++t) {
      int gi = part.groups[g][t];
      sw1_g[t] = topo.sw1[gi];
      sw2_g[t] = topo.sw2[gi];
      sw_nodes_g[sw1_g[t]].push_back(t);
      if (sw2_g[t] != sw1_g[t]) sw_nodes_g[sw2_g[t]].push_back(t);
    }
    auto t_g0 = Clock::now();
    auto res = tabu_search(vg,
                           b,
                           r,
                           k,
                           S,
                           T,
                           sw1_g,
                           sw2_g,
                           sw_nodes_g,
                           per_group_budget,
                           seed0 + static_cast<std::uint64_t>(g));
    double g_elapsed = std::chrono::duration<double>(Clock::now() - t_g0).count();
    std::printf(
        "GROUP %d: elapsed=%.2fs, violations=%d, lambda_range=%d, "
        "dist={",
        g,
        g_elapsed,
        res.violations,
        res.lam_range);
    bool first = true;
    for (const auto &kv : res.dist) {
      if (!first) std::printf(", ");
      std::printf("%d: %d", kv.first, kv.second);
      first = false;
    }
    std::printf("}\n");
    agg_violations += res.violations;
    if (res.lam_range > agg_lam_range_max) agg_lam_range_max = res.lam_range;
    group_results.push_back(std::move(res));
  }

  std::printf("AGGREGATE: violations=%d, max_lambda_range=%d\n", agg_violations, agg_lam_range_max);

  // ---- Emit per-group ROW_SETS with global machine ids ----
  std::printf("ROW_SETS_BEGIN\n");
  for (int g = 0; g < G; ++g) {
    const auto &res = group_results[g];
    if (!res.ok) continue;
    for (int local_i = 0; local_i < static_cast<int>(res.row_cols.size()); ++local_i) {
      int global_i = part.groups[g][local_i];
      std::printf("GROUP %d NODE %d:", g, global_i);
      for (int j : res.row_cols[local_i]) std::printf(" %d", j);
      std::printf("\n");
    }
  }
  std::printf("ROW_SETS_END\n");

  std::printf("SW_ASSIGN_BEGIN\n");
  for (int i = 0; i < v; ++i) std::printf("NODE %d SW1 %d SW2 %d\n", i, topo.sw1[i], topo.sw2[i]);
  std::printf("SW_ASSIGN_END\n");
  std::printf("MACHINE_NAMES_BEGIN\n");
  for (int i = 0; i < v; ++i) std::printf("NODE %d NAME %s\n", i, topo.machine_names[i].c_str());
  std::printf("MACHINE_NAMES_END\n");
  std::printf("LEAF_NAMES_BEGIN\n");
  for (int s = 0; s < S; ++s) std::printf("SW %d NAME %s\n", s, topo.leaf_names[s].c_str());
  std::printf("LEAF_NAMES_END\n");

  // ---- Verification ----
  int ver_errors = 0;
  for (int g = 0; g < G; ++g) {
    const auto &res = group_results[g];
    if (!res.ok) {
      ++ver_errors;
      continue;
    }
    int vg = group_size;
    std::vector<int> sw1_g(vg), sw2_g(vg);
    for (int t = 0; t < vg; ++t) {
      int gi = part.groups[g][t];
      sw1_g[t] = topo.sw1[gi];
      sw2_g[t] = topo.sw2[gi];
    }
    auto vr = verify(res.row_cols, sw1_g, sw2_g, vg, b, r, k, S, T);
    if (!vr.errors.empty()) {
      std::printf("GROUP %d VERIFICATION ERRORS:\n", g);
      for (const auto &e : vr.errors) std::printf("  %s\n", e.c_str());
      ++ver_errors;
    }
  }
  if (ver_errors == 0)
    std::printf("Verification: OK (all %d groups)\n", G);
  else
    std::printf("Verification: %d group(s) had errors\n", ver_errors);
  return (agg_violations == 0 && ver_errors == 0) ? 0 : 1;
}
