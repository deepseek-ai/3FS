#include "CrEcMapping.h"

#include "AdminEnv.h"
#include "client/cli/common/Dispatcher.h"
#include "client/cli/common/Utils.h"
#include "common/utils/Result.h"
#include "fbs/meta/Common.h"
#include "fbs/mgmtd/MgmtdTypes.h"
#include "scn/tuple_return/tuple_return.h"

namespace hf3fs::client::cli {
namespace {
struct AddCrEcMappingHandler {
  static auto getParser() {
    argparse::ArgumentParser cmd("add-cr-ec-mapping");
    cmd.add_argument("mapping-id").scan<'u', uint32_t>().required();
    cmd.add_argument("--cr-chain-table-id").scan<'u', uint32_t>().required();
    cmd.add_argument("--cr-chain-table-version").scan<'u', uint32_t>().required();
    cmd.add_argument("--ec-chain-table-id").scan<'u', uint32_t>().required();
    cmd.add_argument("--ec-chain-table-version").scan<'u', uint32_t>().required();
    cmd.add_argument("--cr-group-size").scan<'u', uint32_t>().required();
    cmd.add_argument("--data-fragments").scan<'u', uint32_t>().required();
    cmd.add_argument("--parity-fragments").scan<'u', uint32_t>().required();
    return cmd;
  }

  static CoTryTask<Dispatcher::OutputTable> handle(IEnv &ienv,
                                                   const argparse::ArgumentParser &parser,
                                                   const Dispatcher::Args &args) {
    auto &env = dynamic_cast<AdminEnv &>(ienv);
    ENSURE_USAGE(args.empty());
    Dispatcher::OutputTable output;

    auto mid = flat::CrEcMappingId(parser.get<uint32_t>("mapping-id"));
    auto crChainTableId = flat::ChainTableId(parser.get<uint32_t>("--cr-chain-table-id"));
    auto crChainTableVersion = flat::ChainTableVersion(parser.get<uint32_t>("--cr-chain-table-version"));
    auto ecChainTableId = flat::ChainTableId(parser.get<uint32_t>("--ec-chain-table-id"));
    auto ecChainTableVersion = flat::ChainTableVersion(parser.get<uint32_t>("--ec-chain-table-version"));
    auto crGroupSize = parser.get<uint32_t>("--cr-group-size");
    auto dataFragments = parser.get<uint32_t>("--data-fragments");
    auto parityFragments = parser.get<uint32_t>("--parity-fragments");

    ENSURE_USAGE(crGroupSize != 0 && dataFragments != 0 && parityFragments != 0,
                 "EC group size and CR group size must > 0");

    flat::CrEcMappingInfo info;
    info.crEcMappingId = mid;
    info.crChainTableId = crChainTableId;
    info.crChainTableVersion = crChainTableVersion;
    info.ecChainTableId = ecChainTableId;
    info.ecChainTableVersion = ecChainTableVersion;
    info.crGroupSize = crGroupSize;
    info.encodingArgs.encodingType = erasure_coding::EncodingType::ISA_L_RS_CAUCHY;
    info.encodingArgs.wordSize = 8;
    info.encodingArgs.dataFragments = dataFragments;
    info.encodingArgs.parityFragments = parityFragments;

    CO_RETURN_ON_ERROR(co_await env.mgmtdClientGetter()->addCrEcMapping(env.userInfo, info));

    co_return output;
  }
};

}  // namespace

CoTryTask<void> registerAddCrEcMappingHandler(Dispatcher &dispatcher) {
  co_return co_await dispatcher.registerHandler<AddCrEcMappingHandler>();
}
}  // namespace hf3fs::client::cli
