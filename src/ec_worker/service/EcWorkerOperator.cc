#include "EcWorkerOperator.h"

#include "EcWorkerOperatorImpl.h"

namespace hf3fs::ec_worker::server {
EcWorkerOperator::EcWorkerOperator(EcWorkerServer &server, const EcWorkerConfig &config)
    : impl_(std::make_unique<EcWorkerOperatorImpl>(server, config)) {}

EcWorkerOperator::~EcWorkerOperator() = default;

auto EcWorkerOperator::stop() -> CoTask<void> { co_await impl_->stop(); }

}  // namespace hf3fs::ec_worker::server
