#include <cerrno>
#include <gtest/gtest.h>
#include <infiniband/verbs.h>
#include <pthread.h>
#include <vector>

#include "common/net/ib/IBDevice.h"

namespace hf3fs::net {

static_assert(noexcept(IBDevice::dumpAllDevices("test")));

class TestIBAsyncEvent : public ::testing::Test {
 protected:
  template <typename T>
  struct AsyncResource {
    AsyncResource() {
      EXPECT_EQ(pthread_mutex_init(&value.mutex, nullptr), 0);
      EXPECT_EQ(pthread_cond_init(&value.cond, nullptr), 0);
    }
    ~AsyncResource() {
      EXPECT_EQ(pthread_cond_destroy(&value.cond), 0);
      EXPECT_EQ(pthread_mutex_destroy(&value.mutex), 0);
    }

    T value{};
  };

  void SetUp() override {
    inventoryDumps_ = 0;
    inventoryEvents_ = 0;
    context_.sz = sizeof(context_);
    context_.context.abi_compat = __VERBS_ABI_IS_EXTENDED;
    context_.context.device = reinterpret_cast<ibv_device *>(this);
    context_.query_port = [](ibv_context *context, uint8_t portNum, ibv_port_attr *attr, size_t attrSize) {
      auto &self = *reinterpret_cast<TestIBAsyncEvent *>(context->device);
      ++self.queryCalls_;
      EXPECT_EQ(attrSize, sizeof(*attr));
      EXPECT_TRUE(self.device_->ports_.contains(portNum));
      if (self.queryError_ != 0) {
        return self.queryError_;
      }
      *attr = self.queriedPortAttr_;
      return 0;
    };

    queriedPortAttr_.state = IBV_PORT_ACTIVE;
    queriedPortAttr_.link_layer = IBV_LINK_LAYER_INFINIBAND;
    device_ = std::make_shared<IBDevice>();
    device_->name_ = "fake-async-device";
    device_->attr_ = {};
    device_->context_.reset(&context_.context);
    for (uint8_t portNum : {1, 2}) {
      *device_->ports_[portNum].attr.wlock() = queriedPortAttr_;
    }

    qp_.value.context = &context_.context;
    qp_.value.qp_num = 123;
    srq_.value.context = &context_.context;
    srq_.value.handle = 456;
    wq_.value.context = &context_.context;
    wq_.value.wq_num = 789;
  }

  void TearDown() override {
    // The context belongs to this fixture, so it must not reach ibv_close_device.
    device_->context_.release();
    device_.reset();
    IBDevice::fatalEvent.fetch_sub(injectedFatalEvents_);
  }

  void enqueueError(int error) { reads_.push_back({error, {}}); }

  void enqueueEvent(ibv_event_type type) {
    ibv_async_event event{};
    event.event_type = type;
    switch (type) {
      case IBV_EVENT_SRQ_ERR:
      case IBV_EVENT_SRQ_LIMIT_REACHED:
        event.element.srq = &srq_.value;
        break;
      case IBV_EVENT_WQ_FATAL:
        event.element.wq = &wq_.value;
        break;
      default:
        event.element.qp = &qp_.value;
        break;
    }
    reads_.push_back({0, event});
  }

  size_t acknowledgedEvents() const {
    return qp_.value.events_completed + srq_.value.events_completed + wq_.value.events_completed;
  }

  void drain() {
    device_->checkAsyncEvent([](ibv_context *context, ibv_async_event *event) {
      auto &self = *reinterpret_cast<TestIBAsyncEvent *>(context->device);
      // Use the real libibverbs ack counters to check each event is acknowledged before the next read.
      EXPECT_EQ(self.acknowledgedEvents(), self.successfulReads_);
      if (self.nextRead_ >= self.reads_.size()) {
        ADD_FAILURE() << "unexpected read after the scripted terminal error";
        errno = EAGAIN;
        return -1;
      }
      auto &read = self.reads_[self.nextRead_++];
      if (read.error != 0) {
        errno = read.error;
        return -1;
      }
      *event = read.event;
      ++self.successfulReads_;
      return 0;
    });
  }

  void handleEvent(ibv_event_type type, uint8_t portNum = 0) {
    ibv_async_event event{};
    event.event_type = type;
    event.element.port_num = portNum;
    if (type == IBV_EVENT_DEVICE_FATAL) {
      ++injectedFatalEvents_;
    }
    device_->handleAsyncEvent(event, [](std::string_view reason) noexcept {
      ++inventoryDumps_;
      if (reason == "IBV_EVENT_PORT_ACTIVE") {
        inventoryEvents_ |= 1;
      }
      if (reason == "IBV_EVENT_PORT_ERR") {
        inventoryEvents_ |= 2;
      }
      if (reason == "IBV_EVENT_GID_CHANGE") {
        inventoryEvents_ |= 4;
      }
    });
  }

  ibv_port_state portState(uint8_t portNum) const { return device_->ports_.at(portNum).attr.rlock()->state; }

  Result<Void> updatePort(uint8_t portNum) { return device_->updatePort(portNum); }

  struct Read {
    int error;
    ibv_async_event event;
  };

  inline static size_t inventoryDumps_ = 0;
  inline static unsigned inventoryEvents_ = 0;
  verbs_context context_{};
  IBDevice::Ptr device_;
  ibv_port_attr queriedPortAttr_{};
  int queryError_ = 0;
  size_t queryCalls_ = 0;
  std::vector<Read> reads_;
  size_t nextRead_ = 0;
  size_t successfulReads_ = 0;
  size_t injectedFatalEvents_ = 0;
  AsyncResource<ibv_qp> qp_;
  AsyncResource<ibv_srq> srq_;
  AsyncResource<ibv_wq> wq_;
};

TEST_F(TestIBAsyncEvent, InterruptedReadsContinueDrainingAndAcknowledgeEveryEvent) {
  enqueueError(EINTR);
  enqueueEvent(IBV_EVENT_QP_FATAL);
  enqueueEvent(IBV_EVENT_QP_REQ_ERR);
  enqueueEvent(IBV_EVENT_QP_ACCESS_ERR);
  enqueueError(EINTR);
  enqueueEvent(IBV_EVENT_PATH_MIG_ERR);
  enqueueEvent(IBV_EVENT_SRQ_ERR);
  enqueueEvent(IBV_EVENT_WQ_FATAL);
  enqueueError(EAGAIN);

  drain();

  EXPECT_EQ(nextRead_, reads_.size());
  EXPECT_EQ(qp_.value.events_completed, 4);
  EXPECT_EQ(srq_.value.events_completed, 1);
  EXPECT_EQ(wq_.value.events_completed, 1);
}

TEST_F(TestIBAsyncEvent, ReadFailureStopsWithoutAcknowledgingAnUninitializedEvent) {
  enqueueError(EIO);
  enqueueEvent(IBV_EVENT_QP_REQ_ERR);
  enqueueError(EWOULDBLOCK);

  drain();
  EXPECT_EQ(nextRead_, 1);
  EXPECT_EQ(acknowledgedEvents(), 0);

  drain();
  EXPECT_EQ(nextRead_, reads_.size());
  EXPECT_EQ(qp_.value.events_completed, 1);
}

TEST_F(TestIBAsyncEvent, DeviceFatalCannotBeRevivedByPortRefreshOrOpen) {
  ASSERT_TRUE(device_->openPort(1));
  auto fatalEvents = IBDevice::fatalEvent.load();
  handleEvent(IBV_EVENT_DEVICE_FATAL);
  EXPECT_EQ(IBDevice::fatalEvent.load(), fatalEvents + 1);
  EXPECT_EQ(portState(1), IBV_PORT_DOWN);
  EXPECT_EQ(portState(2), IBV_PORT_DOWN);

  // The provider still reports ACTIVE, as it can after device failure; the failure latch must win.
  auto queriesBefore = queryCalls_;
  EXPECT_FALSE(updatePort(1));
  EXPECT_FALSE(updatePort(2));
  handleEvent(IBV_EVENT_PORT_ACTIVE, 1);
  EXPECT_FALSE(device_->openPort(1));
  EXPECT_FALSE(device_->openPort(2));
  EXPECT_EQ(queryCalls_, queriesBefore);
  EXPECT_EQ(portState(1), IBV_PORT_DOWN);
  EXPECT_EQ(portState(2), IBV_PORT_DOWN);
}

TEST_F(TestIBAsyncEvent, PortAndGidEventsRequestOneFullInventoryEach) {
  handleEvent(IBV_EVENT_PORT_ACTIVE, 1);
  EXPECT_EQ(inventoryDumps_, 1);
  handleEvent(IBV_EVENT_PORT_ERR, 1);
  EXPECT_EQ(inventoryDumps_, 2);
  handleEvent(IBV_EVENT_GID_CHANGE, 2);
  EXPECT_EQ(inventoryDumps_, 3);
  EXPECT_EQ(inventoryEvents_, 7);
  EXPECT_EQ(queryCalls_, 3);

  handleEvent(IBV_EVENT_LID_CHANGE, 1);
  handleEvent(IBV_EVENT_PKEY_CHANGE, 1);
  EXPECT_EQ(inventoryDumps_, 3);
}

TEST_F(TestIBAsyncEvent, FailedPortRefreshStillRequestsFullInventory) {
  queryError_ = EIO;
  handleEvent(IBV_EVENT_PORT_ERR, 1);
  handleEvent(IBV_EVENT_PORT_ACTIVE, 1);
  handleEvent(IBV_EVENT_GID_CHANGE, 1);
  EXPECT_EQ(inventoryDumps_, 3);
  EXPECT_EQ(inventoryEvents_, 7);
  EXPECT_EQ(queryCalls_, 3);
}

TEST_F(TestIBAsyncEvent, PortErrorPreservesDownStateWhenQueryFails) {
  queryError_ = EIO;
  handleEvent(IBV_EVENT_PORT_ERR, 1);
  EXPECT_EQ(queryCalls_, 1);
  EXPECT_EQ(portState(1), IBV_PORT_DOWN);
  EXPECT_EQ(portState(2), IBV_PORT_ACTIVE);

  // An ordinary port failure can recover after a successful refresh, unlike DEVICE_FATAL.
  queryError_ = 0;
  ASSERT_TRUE(updatePort(1));
  EXPECT_EQ(portState(1), IBV_PORT_ACTIVE);
  EXPECT_TRUE(device_->openPort(1));
}

}  // namespace hf3fs::net
