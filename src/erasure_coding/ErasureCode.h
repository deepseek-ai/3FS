#pragma once

#include "IErasureCode.h"
#include "common/monitor/Recorder.h"

namespace hf3fs::erasure_coding {

class ErasureCodeFactory;
class ErasureCode;

class EncodeFragments : public IEncodeFragments {
 public:
  EncodeFragments(std::shared_ptr<ErasureCode> ec,
                  char **encodedData,
                  char **encodedParity,
                  uint64_t fragmentLen,
                  std::vector<FragmentMeta> &meta)
      : meta_(meta),
        encodedData_(encodedData),
        encodedParity_(encodedParity),
        fragmentLen_(fragmentLen),
        ec_(ec) {}
  ~EncodeFragments() override;

  FragmentRef getRef(uint32_t idx) override;

 private:
  std::vector<FragmentMeta> meta_;
  char **encodedData_;
  char **encodedParity_;
  uint64_t fragmentLen_;
  std::shared_ptr<ErasureCode> ec_;
};

class ReconstructFragment : public IReconstructFragment {
 public:
  ReconstructFragment(std::unique_ptr<uint8_t[]> data, uint64_t dataLen, FragmentMeta &meta)
      : data_(std::move(data)),
        dataLen_(dataLen),
        meta_(meta) {}

  FragmentRef getRef() override;

 private:
  std::unique_ptr<uint8_t[]> data_;
  uint64_t dataLen_;
  FragmentMeta meta_;
};

class ErasureCode : public IErasureCode, public std::enable_shared_from_this<ErasureCode> {
 public:
  ~ErasureCode() override;
  Result<std::unique_ptr<IEncodeFragments>> encode(std::span<uint8_t> data) override;
  Result<std::unique_ptr<IReconstructFragment>> reconstruct(uint32_t index,
                                                            std::span<FragmentRef> availableFragments) override;
  Result<std::vector<uint32_t>> fragmentsNeeded(const std::set<uint32_t> &fragmentsToReconstruct,
                                                const std::set<uint32_t> &fragmentsToInclude,
                                                const std::set<uint32_t> &fragmentsToExclude) override;
  Result<int> getAlignSize() override;

  int desc() { return desc_; }

 private:
  ErasureCode(const EncodingArgs &args);

  int desc_{-1};
  EncodingArgs args_;

  friend class ErasureCodeFactory;

  monitor::TagSet latencyTagSet_;
  monitor::LatencyRecorder encodeLatency_;
  monitor::LatencyRecorder reconstructLatency_;
};

}  // namespace hf3fs::erasure_coding