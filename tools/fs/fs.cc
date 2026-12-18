#include <folly/experimental/coro/BlockingWait.h>

#include "client/fs/Client.h"
#include "common/utils/Result.h"

using namespace hf3fs;
using namespace hf3fs::client::fs;

int main(int argc, char *argv[]) {
  Client::Config config;
  auto initResult = config.init(&argc, &argv);
  XLOGF_IF(FATAL, !initResult, "Load config from flags failed with {}", initResult.error().describe());

  Client client{config};
  auto startResult = client.start();
  XLOGF_IF(FATAL, !startResult, "Start fs client failed with {}", startResult.error().describe());

  Path path{"/hf3fs-example/test/output.txt"};
  auto openResult = folly::coro::blockingWait(client.open(path, O_RDWR));
  XLOGF_IF(FATAL, !openResult, "{}", openResult.error().describe());
  auto &file = *openResult;
  XLOGF(ERR, "file is {}", file);

  std::string data(4_KB, 'C');
  auto writeResult = folly::coro::blockingWait(file.write(data, 0));
  XLOGF_IF(FATAL, !writeResult, "{}", writeResult.error().describe());

  auto readResult = folly::coro::blockingWait(file.read(data, 0));
  XLOGF_IF(FATAL, !readResult, "{}", readResult.error().describe());

  XLOGF(ERR, "read content is {} {}", data, readResult);

  return 0;
}
