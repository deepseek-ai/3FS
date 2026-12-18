#include "ChainTableDiff.h"

#include <algorithm>
#include <fmt/format.h>
#include <optional>
#include <utility>

namespace hf3fs::client::cli {
namespace {
constexpr size_t kContextLines = 3;
constexpr size_t kRunEdgeLines = 3;

class ChainDiffer {
 public:
  ChainDiffer(std::span<const flat::ChainId> a, std::span<const flat::ChainId> b, uint64_t maxSteps)
      : a_(a),
        b_(b),
        maxSteps_(maxSteps) {
    ops_.reserve(a.size() + b.size());
  }

  std::vector<ChainDiffOp> run() && {
    diff(0, a_.size(), 0, b_.size());
    return std::move(ops_);
  }

 private:
  void diff(size_t aBeg, size_t aEnd, size_t bBeg, size_t bEnd) {
    size_t prefix = 0;
    while (aBeg + prefix < aEnd && bBeg + prefix < bEnd && a_[aBeg + prefix] == b_[bBeg + prefix]) ++prefix;
    aBeg += prefix;
    bBeg += prefix;
    size_t suffix = 0;
    while (aBeg + suffix < aEnd && bBeg + suffix < bEnd && a_[aEnd - suffix - 1] == b_[bEnd - suffix - 1]) ++suffix;
    aEnd -= suffix;
    bEnd -= suffix;

    ops_.insert(ops_.end(), prefix, ChainDiffOp::kKeep);
    std::optional<std::pair<size_t, size_t>> split;
    if (aBeg < aEnd && bBeg < bEnd) split = bisect(aBeg, aEnd, bBeg, bEnd);
    // A corner split would not shrink the problem; it is not expected once the common ends are trimmed.
    if (split && *split != std::pair(aBeg, bBeg) && *split != std::pair(aEnd, bEnd)) {
      diff(aBeg, split->first, bBeg, split->second);
      diff(split->first, aEnd, split->second, bEnd);
    } else {
      ops_.insert(ops_.end(), aEnd - aBeg, ChainDiffOp::kRemove);
      ops_.insert(ops_.end(), bEnd - bBeg, ChainDiffOp::kAdd);
    }
    ops_.insert(ops_.end(), suffix, ChainDiffOp::kKeep);
  }

  // Middle snake of Myers' linear space diff, structured as diff-match-patch's diff_bisect. Returns a point on a
  // shortest edit path, or nullopt if the ranges share no chain or the search budget runs out.
  std::optional<std::pair<size_t, size_t>> bisect(size_t aBeg, size_t aEnd, size_t bBeg, size_t bEnd) {
    const auto n = static_cast<int64_t>(aEnd - aBeg);
    const auto m = static_cast<int64_t>(bEnd - bBeg);
    const int64_t maxD = (n + m + 1) / 2;
    const int64_t offset = maxD;
    // Diagonals -maxD..maxD plus the start entry at offset + 1, which is past them when maxD is 1.
    const int64_t length = 2 * maxD + 2;
    // Furthest x reached on each diagonal, from the top-left (v1) and from the bottom-right (v2).
    std::vector<int64_t> v1(length, -1), v2(length, -1);
    v1[offset + 1] = 0;
    v2[offset + 1] = 0;
    const int64_t delta = n - m;
    // With an odd delta the paths meet while extending forward, otherwise while extending backward.
    const bool front = delta % 2 != 0;
    // Diagonals that left the grid are skipped from then on.
    int64_t k1start = 0, k1end = 0, k2start = 0, k2end = 0;
    auto a = [&](int64_t i) { return a_[aBeg + i]; };
    auto b = [&](int64_t j) { return b_[bBeg + j]; };

    for (int64_t d = 0; d < maxD; ++d) {
      for (int64_t k1 = -d + k1start; k1 <= d - k1end; k1 += 2) {
        if (++steps_ > maxSteps_) return std::nullopt;
        const int64_t k1Offset = offset + k1;
        int64_t x1 =
            (k1 == -d || (k1 != d && v1[k1Offset - 1] < v1[k1Offset + 1])) ? v1[k1Offset + 1] : v1[k1Offset - 1] + 1;
        int64_t y1 = x1 - k1;
        while (x1 < n && y1 < m && a(x1) == b(y1)) {
          ++x1;
          ++y1;
          ++steps_;
        }
        v1[k1Offset] = x1;
        if (x1 > n) {
          k1end += 2;
        } else if (y1 > m) {
          k1start += 2;
        } else if (front) {
          const int64_t k2Offset = offset + delta - k1;
          if (k2Offset >= 0 && k2Offset < length && v2[k2Offset] != -1 && x1 >= n - v2[k2Offset]) {
            return std::pair(aBeg + static_cast<size_t>(x1), bBeg + static_cast<size_t>(y1));
          }
        }
      }

      for (int64_t k2 = -d + k2start; k2 <= d - k2end; k2 += 2) {
        if (++steps_ > maxSteps_) return std::nullopt;
        const int64_t k2Offset = offset + k2;
        int64_t x2 =
            (k2 == -d || (k2 != d && v2[k2Offset - 1] < v2[k2Offset + 1])) ? v2[k2Offset + 1] : v2[k2Offset - 1] + 1;
        int64_t y2 = x2 - k2;
        while (x2 < n && y2 < m && a(n - x2 - 1) == b(m - y2 - 1)) {
          ++x2;
          ++y2;
          ++steps_;
        }
        v2[k2Offset] = x2;
        if (x2 > n) {
          k2end += 2;
        } else if (y2 > m) {
          k2start += 2;
        } else if (!front) {
          const int64_t k1Offset = offset + delta - k2;
          if (k1Offset >= 0 && k1Offset < length && v1[k1Offset] != -1) {
            const int64_t x1 = v1[k1Offset];
            const int64_t y1 = x1 - (k1Offset - offset);
            if (x1 >= n - x2) return std::pair(aBeg + static_cast<size_t>(x1), bBeg + static_cast<size_t>(y1));
          }
        }
      }
    }
    return std::nullopt;
  }

  std::span<const flat::ChainId> a_;
  std::span<const flat::ChainId> b_;
  const uint64_t maxSteps_;
  std::vector<ChainDiffOp> ops_;
  uint64_t steps_ = 0;
};

// GNU unified format: a range is "start,count", with a count of 1 omitted and an empty range starting at the line
// before it.
std::string formatRange(size_t begin, size_t count) {
  if (count == 0) return fmt::format("{},0", begin);
  if (count == 1) return fmt::format("{}", begin + 1);
  return fmt::format("{},{}", begin + 1, count);
}

void appendRun(std::vector<std::string> &lines, char sign, std::span<const flat::ChainId> chains) {
  auto append = [&](std::span<const flat::ChainId> part) {
    for (auto chain : part) lines.push_back(fmt::format("{}{}", sign, chain.toUnderType()));
  };
  if (chains.size() <= 2 * kRunEdgeLines + 1) {
    append(chains);
    return;
  }
  append(chains.first(kRunEdgeLines));
  lines.push_back(
      fmt::format("... {}{} lines, {} omitted ...", sign, chains.size(), chains.size() - 2 * kRunEdgeLines));
  append(chains.last(kRunEdgeLines));
}
}  // namespace

std::vector<ChainDiffOp> diffChainLists(std::span<const flat::ChainId> from,
                                        std::span<const flat::ChainId> to,
                                        uint64_t maxSearchSteps) {
  auto ops = ChainDiffer(from, to, maxSearchSteps).run();
  // Adjacent subproblems may leave an addition before a removal inside one change.
  for (size_t p = 0; p < ops.size();) {
    if (ops[p] == ChainDiffOp::kKeep) {
      ++p;
      continue;
    }
    size_t q = p, removed = 0;
    for (; q < ops.size() && ops[q] != ChainDiffOp::kKeep; ++q) removed += ops[q] == ChainDiffOp::kRemove;
    std::fill(ops.begin() + p, ops.begin() + p + removed, ChainDiffOp::kRemove);
    std::fill(ops.begin() + p + removed, ops.begin() + q, ChainDiffOp::kAdd);
    p = q;
  }
  return ops;
}

std::vector<std::string> formatChainListDiff(std::span<const flat::ChainId> from,
                                             std::span<const flat::ChainId> to,
                                             std::span<const ChainDiffOp> ops) {
  // Maximal runs of non-keep ops, as [begin, end) op indices.
  std::vector<std::pair<size_t, size_t>> changes;
  for (size_t p = 0; p < ops.size();) {
    if (ops[p] == ChainDiffOp::kKeep) {
      ++p;
      continue;
    }
    auto q = p;
    while (q < ops.size() && ops[q] != ChainDiffOp::kKeep) ++q;
    changes.emplace_back(p, q);
    p = q;
  }

  std::vector<std::string> lines;
  size_t cursor = 0, i = 0, j = 0;  // op index and the matching positions in `from` and `to`
  for (size_t g = 0; g < changes.size();) {
    // Changes whose context lines touch or overlap share a hunk.
    auto h = g;
    while (h + 1 < changes.size() && changes[h + 1].first - changes[h].second <= 2 * kContextLines) ++h;
    const auto begin = changes[g].first - std::min(changes[g].first, kContextLines);
    const auto end = std::min(ops.size(), changes[h].second + kContextLines);
    g = h + 1;

    for (; cursor < begin; ++cursor) {
      i += ops[cursor] != ChainDiffOp::kAdd;
      j += ops[cursor] != ChainDiffOp::kRemove;
    }
    const auto hunk = ops.subspan(begin, end - begin);
    const auto oldCount =
        static_cast<size_t>(std::ranges::count_if(hunk, [](auto op) { return op != ChainDiffOp::kAdd; }));
    const auto newCount =
        static_cast<size_t>(std::ranges::count_if(hunk, [](auto op) { return op != ChainDiffOp::kRemove; }));
    lines.push_back(fmt::format("@@ -{} +{} @@", formatRange(i, oldCount), formatRange(j, newCount)));

    while (cursor < end) {
      auto runEnd = cursor;
      while (runEnd < end && ops[runEnd] == ops[cursor]) ++runEnd;
      const auto count = runEnd - cursor;
      switch (ops[cursor]) {
        case ChainDiffOp::kKeep:
          for (auto chain : from.subspan(i, count)) lines.push_back(fmt::format(" {}", chain.toUnderType()));
          i += count;
          j += count;
          break;
        case ChainDiffOp::kRemove:
          appendRun(lines, '-', from.subspan(i, count));
          i += count;
          break;
        case ChainDiffOp::kAdd:
          appendRun(lines, '+', to.subspan(j, count));
          j += count;
          break;
      }
      cursor = runEnd;
    }
  }
  return lines;
}
}  // namespace hf3fs::client::cli
