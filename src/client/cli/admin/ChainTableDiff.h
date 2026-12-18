#pragma once

#include <span>
#include <string>
#include <vector>

#include "fbs/mgmtd/MgmtdTypes.h"

namespace hf3fs::client::cli {
enum class ChainDiffOp : uint8_t { kKeep, kRemove, kAdd };

// Bounds the search for a minimal edit script, which costs O((N + M) * D) for tables differing in D chains; the
// default stops after about 2 seconds on 200k-chain tables with nothing in common.
constexpr uint64_t kChainDiffMaxSearchSteps = uint64_t(1) << 30;

// Edit script turning `from` into `to`: one op per kept, removed or added chain, removals before additions within a
// change. It is minimal unless the search runs out of steps, after which the remaining changes are reported as whole
// removed and added blocks.
std::vector<ChainDiffOp> diffChainLists(std::span<const flat::ChainId> from,
                                        std::span<const flat::ChainId> to,
                                        uint64_t maxSearchSteps = kChainDiffMaxSearchSteps);

// Renders `ops` as unified-diff hunks with 3 context lines; hunk positions are 1-based chain indices. A run of more
// than 7 consecutive removed or added chains shows only its first and last 3 chains around a line giving its size.
std::vector<std::string> formatChainListDiff(std::span<const flat::ChainId> from,
                                             std::span<const flat::ChainId> to,
                                             std::span<const ChainDiffOp> ops);
}  // namespace hf3fs::client::cli
