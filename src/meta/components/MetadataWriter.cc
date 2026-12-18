#include "MetadataWriter.h"

#include "common/net/Client.h"
#include "meta/components/MetaCache.h"

namespace hf3fs::meta::server {
namespace {

// BYPASS permits need only FDB. Delay network setup (including RDMA device
// discovery and read-buffer allocation) until registration or cleanup needs it.
class LazyDirectory final : public meta_cache_directory::client::Directory {
 public:
  explicit LazyDirectory(MetadataWriter::ClientGetter clientGetter)
      : clientGetter_(std::move(clientGetter)) {}

  CoTryTask<std::vector<meta_cache_directory::client::BeginResult>> beginBatch(
      std::vector<meta_cache_directory::client::Registration> requests) override {
    if (requests.empty()) co_return std::vector<meta_cache_directory::client::BeginResult>{};
    auto directory = get();
    CO_RETURN_ON_ERROR(directory);
    co_return co_await (*directory)->beginBatch(std::move(requests));
  }
  CoTryTask<std::vector<Result<Void>>> finishBatch(
      std::vector<meta_cache_directory::client::Completion> requests) override {
    if (requests.empty()) co_return std::vector<Result<Void>>{};
    auto directory = get();
    CO_RETURN_ON_ERROR(directory);
    co_return co_await (*directory)->finishBatch(std::move(requests));
  }
  CoTask<void> readWords(std::span<const meta_cache_directory::client::WordRead> reads,
                         std::span<Result<uint64_t>> words) override {
    if (reads.empty()) co_return;
    auto directory = get();
    if (!directory) {
      for (auto &word : words) word = makeError(directory.error());
      co_return;
    }
    co_await (*directory)->readWords(reads, words);
  }
  CoTryTask<std::vector<Result<Void>>> probeBatch(
      std::vector<meta_cache_directory::ShardDescriptor> descriptors) override {
    if (descriptors.empty()) co_return std::vector<Result<Void>>{};
    auto directory = get();
    CO_RETURN_ON_ERROR(directory);
    co_return co_await (*directory)->probeBatch(std::move(descriptors));
  }

 private:
  Result<meta_cache_directory::client::RpcDirectory *> get() {
    if (!directory_) {
      if (!clientGetter_) {
        return makeError(StatusCode::kInvalidConfig, "Metadata writes require a cache directory RPC client getter");
      }
      rpc_ = clientGetter_();
      if (!rpc_) {
        return makeError(StatusCode::kInvalidConfig, "Metadata writes require a cache directory RPC client");
      }
      directory_ = std::make_unique<meta_cache_directory::client::RpcDirectory>(*rpc_);
    }
    return directory_.get();
  }

  MetadataWriter::ClientGetter clientGetter_;
  std::shared_ptr<net::Client> rpc_;
  std::unique_ptr<meta_cache_directory::client::RpcDirectory> directory_;
};

class MetadataKeyPolicy final : public meta_cache_directory::client::KeyPolicy {
 public:
  void dependencies(std::string_view key, std::vector<meta_cache_directory::Dependency> &out) const override {
    MetaKeyPolicy::dependenciesOf(key, out);
  }
  void committed(std::span<const String>) const override {}
};

}  // namespace

struct MetadataWriter::Impl {
  Impl(std::shared_ptr<kv::IKVEngine> engine, std::shared_ptr<kv::IKVEngine> controlEngine, ClientGetter clientGetter)
      : engine(std::move(engine)),
        controlEngine(std::move(controlEngine)),
        control(*this->controlEngine),
        view(control),
        directory(std::move(clientGetter)),
        writer(directory, view) {}

  std::shared_ptr<kv::IKVEngine> engine;
  std::shared_ptr<kv::IKVEngine> controlEngine;
  meta_cache_directory::ControlStore control;
  meta_cache_directory::client::ControlView view;
  LazyDirectory directory;
  MetadataKeyPolicy policy;
  meta_cache_directory::client::Writer writer;
};

MetadataWriter::MetadataWriter(std::shared_ptr<kv::IKVEngine> engine,
                               std::shared_ptr<kv::IKVEngine> controlEngine,
                               ClientGetter clientGetter)
    : impl_(std::make_unique<Impl>(std::move(engine), std::move(controlEngine), std::move(clientGetter))) {}

MetadataWriter::~MetadataWriter() = default;

CoTryTask<void> MetadataWriter::refresh() { co_return co_await impl_->view.refresh(); }

std::unique_ptr<kv::IReadWriteTransaction> MetadataWriter::createTransaction() {
  return meta_cache_directory::client::trackTransaction(impl_->engine->createReadWriteTransaction(),
                                                        impl_->writer,
                                                        impl_->policy);
}

CoTask<void> MetadataWriter::stop() { return impl_->writer.stop(); }

}  // namespace hf3fs::meta::server
