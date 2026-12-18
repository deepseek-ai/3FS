#include <gtest/gtest.h>
#include <limits>

#include "common/net/Waiter.h"
#include "common/net/WriteItem.h"

namespace hf3fs::net::test {
namespace {

// Expose protected members of WriteList for inspection.
struct InspectableWriteList : WriteList {
  InspectableWriteList() = default;
  InspectableWriteList(WriteList &&o)
      : WriteList(std::move(o)) {}

  size_t size() const {
    size_t n = 0;
    for (auto *p = head_; p != nullptr; p = p->next.load(std::memory_order_acquire)) {
      ++n;
    }
    return n;
  }
  const WriteItem *head() const { return head_; }
};

WriteItemPtr makeItem(size_t uuid = std::numeric_limits<size_t>::max()) {
  auto item = WriteItem::createRaw("payload");
  item->uuid = uuid;
  return item;
}

TEST(TestWriteList, RejectOversizedMessageBeforePreallocation) {
  const std::string chunk(1_MB, 'a');
  const std::vector<std::string_view> chunks(2 * kMessageMaxSize / chunk.size(), chunk);
  serde::MessagePacket packet(chunks);
  CoreRequestOptions options;
  options.largeObjectSerialization = true;

  auto item = WriteItem::createMessage(packet, options);
  ASSERT_TRUE(item.hasError());
  EXPECT_EQ(item.error().code(), StatusCode::kInvalidArg);
}

TEST(TestWriteList, ExtractAliveRequestsKeepsLiveRequests) {
  // A request whose caller is still waiting.
  Waiter::Item aliveItem;
  auto aliveUuid = Waiter::instance().bind(aliveItem);

  // A request that has already failed: its waiter entry is removed.
  Waiter::Item deadItem;
  auto deadUuid = Waiter::instance().bind(deadItem);
  Waiter::instance().sendFail(deadUuid);
  ASSERT_TRUE(deadItem.baton.ready());
  ASSERT_FALSE(Waiter::instance().contains(deadUuid));

  InspectableWriteList list;
  list.concat(WriteList(makeItem(aliveUuid)));
  list.concat(WriteList(makeItem(deadUuid)));
  list.concat(WriteList(makeItem()));  // non-request raw item

  InspectableWriteList alive{list.extractAliveRequests()};
  ASSERT_TRUE(list.empty());
  ASSERT_EQ(alive.size(), 1u);
  ASSERT_EQ(alive.head()->uuid, aliveUuid);

  // Dropping the survived item fails the pending waiter (same as WriteList::clear on shutdown).
  alive.clear();
  ASSERT_TRUE(alive.empty());
  ASSERT_TRUE(aliveItem.baton.ready());
  ASSERT_FALSE(Waiter::instance().contains(aliveUuid));
}

TEST(TestWriteList, ExtractAliveRequestsAllDead) {
  InspectableWriteList list;
  list.concat(WriteList(makeItem()));
  list.concat(WriteList(makeItem()));
  ASSERT_EQ(list.size(), 2u);

  auto alive = list.extractAliveRequests();
  ASSERT_TRUE(alive.empty());
  ASSERT_TRUE(list.empty());
}

TEST(TestWriteList, ExtractAliveRequestsEmptyList) {
  WriteList list;
  auto alive = list.extractAliveRequests();
  ASSERT_TRUE(alive.empty());
  ASSERT_TRUE(list.empty());
}

}  // namespace
}  // namespace hf3fs::net::test
