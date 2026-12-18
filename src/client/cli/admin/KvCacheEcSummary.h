#pragma once

#include "client/kvcache/KvCacheChainMapping.h"
#include "client/kvcache/KvCacheClient.h"

namespace hf3fs::client::cli {

/// EC placement summary for a single blob: its actual EC group (if any) and, when the
/// table is configured for deterministic per-blob EC, the group the blob is expected to
/// select for a NEW write. Agreement is not a validity check: historical layouts remain readable.
/// Used by kvcache-list / kvcache-get.
struct KvBlobEcSummary {
  enum class Mode { CR, Implicit, PerBlob };
  enum class Match { NotApplicable, Yes, No };

  Mode mode = Mode::CR;

  // Actual per-blob group (group[0]); only meaningful when mode == PerBlob.
  size_t numGroups = 0;
  uint32_t actualGroupId = 0;
  uint32_t ecChainTable = 0;
  uint32_t ecChainTableVer = 0;
  uint8_t k = 0;
  uint8_t m = 0;
  erasure_coding::EncodingType encoding = erasure_coding::EncodingType::ISA_L_RS_CAUCHY;

  // True when the per-blob allocator is configured AND the two-level (root+key) gate
  // passes for this blob (shouldUsePerBlobEc). True even in random_group_id mode (the
  // group ID is unpredictable but the blob should still be in per-blob mode).
  bool hasExpected = false;
  // True when the expected group ID was computed deterministically (non-random mode with
  // cr_group_size > 0). False in random mode or on selection error; expectedGroupId is then undefined.
  bool hasDeterministicGroup = false;
  uint32_t expectedGroupId = 0;
  std::string placementError;

  // Agreement with the current NEW-write policy, never data validity. Historical
  // groups, modes and ratios can differ legitimately. Errors are NotApplicable.
  Match match = Match::NotApplicable;

  /// Compact actual-group label: "-" (CR), "impl" (implicit EC), "g{id}({k}+{m})" (per-blob,
  /// with a trailing "+" when the blob carries more than one group).
  std::string actualLabel() const;
  /// "Y" / "N" / "-" / "ERR" matching the actual-vs-expected verdict.
  std::string matchLabel() const;
};

inline KvBlobEcSummary summarizeBlobEc(const kvcache::ResolvedTableConfig &tc,
                                       const std::string &key,
                                       uint32_t crChainIdx,
                                       const kvcache::KvCacheBlobMeta &meta) {
  KvBlobEcSummary s;

  if (meta.storageType == kvcache::StorageType::CR) {
    s.mode = KvBlobEcSummary::Mode::CR;
    return s;
  } else if (meta.ec_groups.empty()) {
    s.mode = KvBlobEcSummary::Mode::Implicit;
  } else {
    s.mode = KvBlobEcSummary::Mode::PerBlob;
    s.numGroups = meta.ec_groups.size();
    const auto &g = meta.ec_groups.front();
    s.actualGroupId = g.ecGroupId.value;
    s.ecChainTable = g.ecChainTable.value;
    s.ecChainTableVer = g.ecChainTableVer.value;
    s.k = g.ecDataFragments;
    s.m = g.ecParityFragments;
    s.encoding = g.ecEncoding;
  }

  // A mode-level expectation exists when the per-blob allocator is configured AND the full
  // two-level gate (root + key) passes. The tree root is read from meta.root, which the write
  // path stores; all blobs sharing a root make the same root-level decision. Skipped under
  // random_mode_select (testing): the per-blob choice is random, so no mode can be predicted.
  if (tc.per_blob_ec_group && !tc.per_blob_ec_group->random_mode_select) {
    const auto &pb = *tc.per_blob_ec_group;
    bool eligible = kvcache::shouldUsePerBlobEc(key, meta.root, pb.root_ratio, pb.key_ratio);
    if (eligible) {
      s.hasExpected = true;
      if (!pb.random_group_id) {
        auto group = kvcache::selectPerBlobEcGroup(tc.table_name,
                                                   key,
                                                   crChainIdx,
                                                   tc.chains_per_tree,
                                                   pb.cr_group_size,
                                                   pb.ec_spread_factor);
        if (group) {
          s.hasDeterministicGroup = true;
          s.expectedGroupId = *group;
        } else {
          s.placementError = group.error().describe();
          return s;
        }
      }
    }
  }

  // Match verdict: compare actual vs expected, for every EC blob when the allocator is
  // configured. CR blobs are never relevant to per-blob EC and stay NotApplicable. Under
  // random_mode_select the expected mode is unpredictable, so the verdict stays NotApplicable.
  if (s.mode != KvBlobEcSummary::Mode::CR && tc.per_blob_ec_group && !tc.per_blob_ec_group->random_mode_select) {
    const auto &pb = *tc.per_blob_ec_group;
    if (s.hasExpected) {
      // Key in ratio → expected mode is per-blob.
      if (s.mode == KvBlobEcSummary::Mode::PerBlob) {
        bool ok = s.ecChainTable == pb.chain_table_id.toUnderType() &&
                  s.ecChainTableVer == pb.chain_table_version.toUnderType() && s.k == pb.data_fragments &&
                  s.m == pb.parity_fragments && s.encoding == pb.encoding_type;
        if (s.hasDeterministicGroup) {
          ok = ok && s.actualGroupId == s.expectedGroupId;
        }
        s.match = ok ? KvBlobEcSummary::Match::Yes : KvBlobEcSummary::Match::No;
      } else {
        // Implicit blob whose key falls in the ratio — should be per-blob but isn't.
        s.match = KvBlobEcSummary::Match::No;
      }
    } else {
      // Key NOT in ratio — expected to stay implicit, not become per-blob.
      s.match = s.mode == KvBlobEcSummary::Mode::Implicit ? KvBlobEcSummary::Match::Yes : KvBlobEcSummary::Match::No;
    }
  }

  return s;
}

inline std::string KvBlobEcSummary::actualLabel() const {
  switch (mode) {
    case Mode::CR:
      return "-";
    case Mode::Implicit:
      return "impl";
    case Mode::PerBlob:
      return fmt::format("g{}({}+{}){}", actualGroupId, k, m, numGroups > 1 ? "+" : "");
  }
  return "-";
}

inline std::string KvBlobEcSummary::matchLabel() const {
  if (!placementError.empty()) return "ERR";
  switch (match) {
    case Match::Yes:
      return "Y";
    case Match::No:
      return "N";
    case Match::NotApplicable:
      return "-";
  }
  return "-";
}

}  // namespace hf3fs::client::cli
