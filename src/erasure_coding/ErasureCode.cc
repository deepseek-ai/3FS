#include "ErasureCode.h"

#include <folly/Random.h>
#include <liberasurecode/erasurecode.h>
#include <liberasurecode/erasurecode_custom.h>

#include "common/monitor/ScopedMetricsWriter.h"

namespace hf3fs::erasure_coding {

std::optional<ec_backend_id_t> getBackend(EncodingType type) {
  switch (type) {
    case EncodingType::JERASURE_RS_CAUCHY:
      return EC_BACKEND_JERASURE_RS_CAUCHY;
    case EncodingType::JERASURE_RS_VAND:
      return EC_BACKEND_JERASURE_RS_VAND;
    case EncodingType::ISA_L_RS_CAUCHY:
      return EC_BACKEND_ISA_L_RS_CAUCHY;
    case EncodingType::ISA_L_RS_VAND:
      return EC_BACKEND_ISA_L_RS_VAND;
    case EncodingType::LIBERASURECODE_RS_VAND:
      return EC_BACKEND_LIBERASURECODE_RS_VAND;
    default:
      return std::nullopt;
  }
}

EncodeFragments::~EncodeFragments() {
  auto err = liberasurecode_encode_cleanup(ec_->desc(), encodedData_, encodedParity_);
  if (err != 0) {
    XLOGF(ERR, "liberasurecode_encode_cleanup error {}", err);
  }
}

FragmentRef EncodeFragments::getRef(uint32_t idx) {
  FragmentRef ref;
  ref.meta = meta_[idx];
  if (idx < ref.meta.encodingArgs.dataFragments) {
    ref.data = std::span<uint8_t>((uint8_t *)encodedData_[idx] + sizeof(fragment_header_t),
                                  (uint8_t *)encodedData_[idx] + fragmentLen_);
  } else {
    idx -= ref.meta.encodingArgs.dataFragments;
    ref.data = std::span<uint8_t>((uint8_t *)encodedParity_[idx] + sizeof(fragment_header_t),
                                  (uint8_t *)encodedParity_[idx] + fragmentLen_);
  }
  return ref;
}

FragmentRef ReconstructFragment::getRef() {
  FragmentRef ref;
  ref.data = std::span<uint8_t>(data_.get(), dataLen_);
  ref.meta = meta_;
  return ref;
}

ErasureCode::ErasureCode(const EncodingArgs &args)
    : args_(args),
      latencyTagSet_({{monitor::TagKey::kInstance, fmt::to_string(fmt::ptr(this))}}),
      encodeLatency_("erasure_code.encode_latency", latencyTagSet_),
      reconstructLatency_("erausre_code.reconstruct_latency", latencyTagSet_) {
  auto backend = getBackend(args.encodingType);
  if (backend) {
    ec_args internalArgs;
    internalArgs.k = args.dataFragments;
    internalArgs.m = args.parityFragments;
    internalArgs.w = args.wordSize;
    internalArgs.hd = args.parityFragments;
    internalArgs.ct = CHKSUM_NONE;
    XLOGF_IF(FATAL, internalArgs.w % 8 != 0, "ec word size should be multiple of 8, {}", internalArgs.w);
    desc_ = liberasurecode_instance_create(*backend, &internalArgs);
    if (desc_ < 0) {
      XLOGF(ERR, "liberasurecode_instance_create error {}, args {}", desc_, args);
    }
  } else {
    XLOGF(ERR, "Not implemented backend {}", int(args.encodingType));
  }
}

ErasureCode::~ErasureCode() {
  if (desc_ <= 0) {
    return;
  }
  auto err = liberasurecode_instance_destroy(desc_);
  if (err != 0) {
    XLOGF(ERR, "liberasurecode_instance_destroy error {}", err);
  }
}

Result<std::unique_ptr<IEncodeFragments>> ErasureCode::encode(std::span<uint8_t> data) {
  monitor::ScopedLatencyWriter encodeLatency(encodeLatency_);
  char **encodedData = nullptr;
  char **encodedParity = nullptr;
  uint64_t fragmentLen = 0;
  auto ret = liberasurecode_encode(desc_, (char *)data.data(), data.size(), &encodedData, &encodedParity, &fragmentLen);
  if (ret == 0) {
    std::vector<FragmentMeta> meta;
    for (uint32_t i = 0; i < args_.dataFragments; i++) {
      FragmentMeta m;
      fragment_metadata_t metaInternal;
      // TODO: error handling
      liberasurecode_get_fragment_metadata(encodedData[i], &metaInternal);
      m.idx = metaInternal.idx;
      m.size = metaInternal.size;
      m.encodingArgs = args_;
      meta.push_back(m);
    }
    for (uint32_t i = 0; i < args_.parityFragments; i++) {
      FragmentMeta m;
      fragment_metadata_t metaInternal;
      // TODO: error handling
      liberasurecode_get_fragment_metadata(encodedParity[i], &metaInternal);
      m.idx = metaInternal.idx;
      m.size = metaInternal.size;
      m.encodingArgs = args_;
      meta.push_back(m);
    }
    return std::make_unique<EncodeFragments>(shared_from_this(), encodedData, encodedParity, fragmentLen, meta);
  } else {
    return makeError(StorageClientCode::kErasureCodeError, fmt::format("liberasurecode_encode error {}", ret));
  }
}

Result<std::unique_ptr<IReconstructFragment>> ErasureCode::reconstruct(uint32_t index,
                                                                       std::span<FragmentRef> availableFragments) {
  if (availableFragments.empty()) {
    return makeError(StorageClientCode::kErasureCodeError, "no available fragments");
  }
  monitor::ScopedLatencyWriter reconstructLatency(reconstructLatency_);
  std::vector<fragment_external_metadata_t> metas(availableFragments.size());
  std::vector<char *> dataPtrs(availableFragments.size());
  for (uint32_t i = 0; i < availableFragments.size(); i++) {
    metas[i].size = availableFragments[i].data.size();
    metas[i].idx = availableFragments[i].meta.idx;
    dataPtrs[i] = (char *)availableFragments[i].data.data();
  }

  std::unique_ptr<uint8_t[]> outData(new uint8_t[availableFragments[0].data.size()]);
  fragment_external_metadata_t outMeta;
  auto ret = liberasurecode_reconstruct_fragment_external(desc_,
                                                          dataPtrs.data(),
                                                          metas.data(),
                                                          availableFragments.size(),
                                                          availableFragments[0].data.size(),
                                                          index,
                                                          (char *)outData.get(),
                                                          &outMeta);
  if (ret == 0) {
    FragmentMeta m;
    m.idx = outMeta.idx;
    m.size = outMeta.size;
    m.encodingArgs = args_;
    return std::make_unique<ReconstructFragment>(std::move(outData), availableFragments[0].data.size(), m);
  } else {
    return makeError(StorageClientCode::kErasureCodeError,
                     fmt::format("liberasurecode_reconstruct_fragment_external error {}", ret));
  }
}

Result<std::vector<uint32_t>> ErasureCode::fragmentsNeeded(const std::set<uint32_t> &fragmentsToReconstruct,
                                                           const std::set<uint32_t> &fragmentsToInclude,
                                                           const std::set<uint32_t> &fragmentsToExclude) {
  int n = args_.dataFragments + args_.parityFragments;

  std::vector<uint32_t> remainFragments;
  remainFragments.reserve(n);
  for (int i = 0; i < n; i++) {
    if (!fragmentsToReconstruct.contains(i) && !fragmentsToInclude.contains(i) && !fragmentsToExclude.contains(i)) {
      remainFragments.push_back(i);
    }
  }

  if (remainFragments.size() + fragmentsToInclude.size() < args_.dataFragments) {
    return makeError(StorageClientCode::kErasureCodeError, "No enough fragments");
  }

  std::vector<uint32_t> fragmentsNeeded;
  fragmentsNeeded.reserve(args_.dataFragments);
  for (auto fragment : fragmentsToInclude) {
    fragmentsNeeded.push_back(fragment);
    if (args_.dataFragments == fragmentsNeeded.size()) {
      return fragmentsNeeded;
    }
  }

  std::sample(remainFragments.begin(),
              remainFragments.end(),
              std::back_inserter(fragmentsNeeded),
              args_.dataFragments - fragmentsNeeded.size(),
              folly::ThreadLocalPRNG());
  return fragmentsNeeded;
}

Result<int> ErasureCode::getAlignSize() {
  auto ret = liberasurecode_get_aligned_data_size(desc_, 1);
  if (ret < 0) {
    return makeError(StorageClientCode::kErasureCodeError,
                     fmt::format("liberasurecode_get_aligned_data_size error {}", ret));
  }
  return ret / args_.dataFragments;
}

}  // namespace hf3fs::erasure_coding