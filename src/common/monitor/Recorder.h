#pragma once

#include <atomic>
#include <folly/Memory.h>
#include <folly/SpinLock.h>
#include <folly/ThreadLocal.h>
#include <folly/concurrency/ConcurrentHashMap.h>
#include <folly/container/F14Map.h>
#include <folly/container/HeterogeneousAccess.h>
#include <folly/stats/DigestBuilder.h>
#include <folly/stats/TDigest.h>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "DigestBuilder.h"
#include "common/monitor/Sample.h"
#include "common/utils/Address.h"
#include "common/utils/Duration.h"
#include "common/utils/RobinHood.h"
#include "common/utils/Size.h"
#include "common/utils/UtcTime.h"

namespace hf3fs::monitor {

class MonitorInstance;
class Collector;

class Recorder {
 public:
  Recorder(std::string_view name, std::optional<TagSet> tag, MonitorInstance &monitor)
      : register_(false),
        monitor_(monitor) {
    if (tag.has_value()) {
      name_ = name;
      tag_ = tag.value();
    } else {
      name_ = name;
    }
  }
  virtual ~Recorder();

  const std::string &name() { return name_; }

  virtual void collectAndClean(std::vector<Sample> &samples, bool cleanInactive);

  virtual void collect(std::vector<Sample> &samples) = 0;

  static void setHostname(std::string hostname, std::string podname);

 public:
  using ConcurrentMap = folly::ConcurrentHashMap<TagSet,
                                                 std::unique_ptr<Recorder>,
                                                 folly::HeterogeneousAccessHash<TagSet>,
                                                 folly::HeterogeneousAccessEqualTo<TagSet>>;

  template <typename T>
  class TagRef : public ConcurrentMap::ConstIterator {
   public:
    TagRef(ConcurrentMap::ConstIterator &&iter)
        : ConcurrentMap::ConstIterator(std::move(iter)) {}

    T *operator->() const {
      auto ptr = ConcurrentMap::ConstIterator::operator->()->second.get();
      return static_cast<T *>(ptr);
    }
  };

  // Expose recorder associated with a tag set
  template <typename T>
  TagRef<T> getRecoderWithTag(const TagSet &tag);

 protected:
  friend class Collector;
  friend bool checkRecorderHasTag(const Recorder &rec, const TagSet &tag);

 protected:
  void registerRecorder();
  void unregisterRecorder();

 protected:
  std::string name_;
  TagSet tag_;
  bool register_;
  bool logPer30s_ = true;
  UtcTime lastLogTime_;
  bool active_ = true;

  ConcurrentMap map_;
  MonitorInstance &monitor_;
};

template <typename T>
concept RecorderType = std::is_base_of<Recorder, T>::value;

template <class ThreadLocalTag>
class CountRecorderWithTLSTag final : public Recorder {
 public:
  CountRecorderWithTLSTag(std::string_view name, bool resetWhenCollect)
      : CountRecorderWithTLSTag(name, std::nullopt, resetWhenCollect) {}

  CountRecorderWithTLSTag(std::string_view name,
                          std::optional<TagSet> tag = std::nullopt,
                          bool resetWhenCollect = true);
  CountRecorderWithTLSTag(MonitorInstance &monitor,
                          std::string_view name,
                          std::optional<TagSet> tag = std::nullopt,
                          bool resetWhenCollect = true)
      : CountRecorderWithTLSTag(monitor, name, tag, resetWhenCollect, true) {}
  CountRecorderWithTLSTag(CountRecorderWithTLSTag &parent, const TagSet &tag)
      : CountRecorderWithTLSTag(parent.monitor_, parent.name(), tag, parent.resetWhenCollect_, false) {}
  ~CountRecorderWithTLSTag() final { unregisterRecorder(); }

  void collectAndClean(std::vector<Sample> &samples, bool cleanInactive) final;
  void collect(std::vector<Sample> &samples) final;
  void addSample(int64_t val) { tls_->addSample(val); }
  void addSample(int64_t val, const TagSet &tag);

  TagRef<CountRecorderWithTLSTag> getRecoderWithTag(const TagSet &tag) {
    return Recorder::getRecoderWithTag<CountRecorderWithTLSTag>(tag);
  }

 private:
  CountRecorderWithTLSTag(MonitorInstance &monitor,
                          std::string_view name,
                          std::optional<TagSet> tag,
                          bool resetWhenCollect,
                          bool needRegister)
      : Recorder(name, tag, monitor),
        resetWhenCollect_(resetWhenCollect) {
    if (needRegister) {
      registerRecorder();
    }
  }

  struct TLS {
    TLS(CountRecorderWithTLSTag *parent)
        : parent_(parent) {}
    ~TLS() { parent_->sum_ += exchange(); }
    void addSample(int64_t val) { val_ += val; }
    int64_t exchange() { return val_.exchange(0); }
    int64_t load() { return val_.load(std::memory_order_acquire); }

   private:
    CountRecorderWithTLSTag *parent_ = nullptr;
    std::atomic<int64_t> val_{0};
  };

  std::atomic<int64_t> sum_{0};
  folly::ThreadLocal<TLS, ThreadLocalTag> tls_{[this] { return new TLS(this); }};

  bool resetWhenCollect_;
  int64_t cumulativeVal_ = 0;
};

struct SharedThreadLocalTag {};
struct AllocatedMemoryCounterTag {};

using CountRecorder = CountRecorderWithTLSTag<SharedThreadLocalTag>;

// Counters for an open-ended set of tag sets (for example per user). A sample
// names its series by an integer key, whose tag set `tagsOf` builds only when
// collecting; every collection takes the counts, so memory follows the keys
// recorded in one collection period.
//
// With `perThread`, each thread counts into its own map (taken by collection;
// an exiting thread hands its counts over), which avoids contention at the
// cost of a map per active thread. Otherwise all threads count into one map
// under a mutex and no per-thread state exists.
class KeyedCountRecorder final : public Recorder {
 public:
  using Key = uint64_t;
  // Called when collecting, once per key with a nonzero count.
  using TagsOf = TagSet (*)(Key);

  KeyedCountRecorder(std::string_view name, TagsOf tagsOf, bool perThread);
  ~KeyedCountRecorder() final { unregisterRecorder(); }

  void addSample(Key key, int64_t val = 1) {
    if (perThread_) {
      tls_->add(key, val);
    } else {
      auto lock = std::unique_lock(sharedMutex_);
      shared_[key] += val;
    }
  }
  void collect(std::vector<Sample> &samples) final;

 private:
  using Counts = folly::F14FastMap<Key, int64_t>;

  struct Tls {
    explicit Tls(KeyedCountRecorder *parent)
        : parent_(parent) {}
    ~Tls() { parent_->addShared(take()); }

    void add(Key key, int64_t val) {
      std::lock_guard guard(lock_);
      counts_[key] += val;
    }
    // O(1); the owner continues with an unallocated map.
    Counts take() {
      std::lock_guard guard(lock_);
      return std::exchange(counts_, Counts{});
    }

   private:
    KeyedCountRecorder *parent_;
    // Contended only while a collection takes the map.
    folly::SpinLock lock_;
    Counts counts_;
  };
  struct TlsTag {};

  static void merge(Counts &into, Counts &&from);
  void addShared(Counts &&counts);

  TagsOf tagsOf_;
  bool perThread_;
  std::mutex sharedMutex_;
  Counts shared_;  // without perThread: all counts; with: those of exited threads
  // Declared last: destroying it runs the remaining Tls destructors, which
  // still use the members above.
  folly::ThreadLocal<Tls, TlsTag> tls_{[this] { return new Tls(this); }};
};

class DistributionRecorder : public Recorder {
 public:
  DistributionRecorder(std::string_view name, std::optional<TagSet> tag = std::nullopt);
  DistributionRecorder(MonitorInstance &monitor, std::string_view name, std::optional<TagSet> tag = std::nullopt)
      : DistributionRecorder(monitor, name, tag, true) {}
  DistributionRecorder(DistributionRecorder &parent, const TagSet &tag)
      : DistributionRecorder(parent.monitor_, parent.name(), tag, false) {}
  ~DistributionRecorder() override { unregisterRecorder(); }

  void collect(std::vector<Sample> &samples) override;
  void addSample(double value) { tdigest_.append(value); }
  void addSample(double val, const TagSet &tag);
  virtual void logPer30s(const folly::TDigest &digest);

  TagRef<DistributionRecorder> getRecoderWithTag(const TagSet &tag) {
    return Recorder::getRecoderWithTag<DistributionRecorder>(tag);
  }

 protected:
  DistributionRecorder(MonitorInstance &monitor, std::string_view name, std::optional<TagSet> tag, bool needRegister)
      : Recorder(name, tag, monitor) {
    if (needRegister) {
      registerRecorder();
    }
  }

  static constexpr size_t kDigestMaxSize = 512;
  static constexpr size_t kDigestBufferSize = 128_KB;
  folly::DigestBuilder<folly::TDigest> tdigest_{kDigestBufferSize, kDigestMaxSize};
  std::vector<folly::TDigest> cumulativeDigests_;
};

class LatencyRecorder : public DistributionRecorder {
 public:
  LatencyRecorder(std::string_view name, std::optional<TagSet> tag = std::nullopt);
  LatencyRecorder(LatencyRecorder &parent, const TagSet &tag);
  ~LatencyRecorder() override { unregisterRecorder(); }

  void addSample(double value) = delete;
  void addSample(uint64_t val, const TagSet &tag) = delete;

  void addSample(std::chrono::nanoseconds duration) { tdigest_.append(duration.count()); }
  void addSample(std::chrono::nanoseconds duration, const TagSet &tag);
  void logPer30s(const folly::TDigest &digest) override;

  TagRef<LatencyRecorder> getRecoderWithTag(const TagSet &tag) {
    return Recorder::getRecoderWithTag<LatencyRecorder>(tag);
  }
};

class SimpleDistributionRecorder : public Recorder {
 public:
  SimpleDistributionRecorder(std::string_view name, std::optional<TagSet> tag = std::nullopt);
  SimpleDistributionRecorder(MonitorInstance &monitor, std::string_view name, std::optional<TagSet> tag = std::nullopt)
      : SimpleDistributionRecorder(monitor, name, tag, true) {}
  SimpleDistributionRecorder(SimpleDistributionRecorder &parent, const TagSet &tag)
      : SimpleDistributionRecorder(parent.monitor_, parent.name(), tag, false) {}
  ~SimpleDistributionRecorder() override { unregisterRecorder(); }

  void collect(std::vector<Sample> &samples) override;
  void addSample(int64_t val) { tls_->addSample(val); }
  void addSample(int64_t val, const TagSet &tag);

  void addSample(std::chrono::nanoseconds duration) { addSample(duration.count()); }
  void addSample(std::chrono::nanoseconds duration, const TagSet &tag) { addSample(duration.count(), tag); }

  TagRef<SimpleDistributionRecorder> getRecoderWithTag(const TagSet &tag) {
    return Recorder::getRecoderWithTag<SimpleDistributionRecorder>(tag);
  }

 protected:
  SimpleDistributionRecorder(MonitorInstance &monitor,
                             std::string_view name,
                             std::optional<TagSet> tag,
                             bool needRegister)
      : Recorder(name, tag, monitor) {
    if (needRegister) {
      registerRecorder();
    }
  }

  struct Tls {
    Tls(SimpleDistributionRecorder *parent)
        : parent_(parent) {}

    ~Tls() {
      parent_->sum_.fetch_add(exchangeSum(), std::memory_order_relaxed);
      parent_->count_.fetch_add(exchangeCount(), std::memory_order_relaxed);
      parent_->min_.store(std::min(parent_->min_.load(std::memory_order_relaxed), exchangeMin()),
                          std::memory_order_relaxed);
      parent_->max_.store(std::max(parent_->max_.load(std::memory_order_relaxed), exchangeMax()),
                          std::memory_order_relaxed);
    }

    void addSample(int64_t val) {
      sum_.fetch_add(val, std::memory_order_relaxed);
      count_.fetch_add(1, std::memory_order_relaxed);
      min_.store(std::min(min_.load(std::memory_order_relaxed), val), std::memory_order_relaxed);
      max_.store(std::max(max_.load(std::memory_order_relaxed), val), std::memory_order_relaxed);
    }

    int64_t exchangeSum() { return sum_.exchange(0); }
    int64_t exchangeCount() { return count_.exchange(0); }
    int64_t exchangeMin() { return min_.exchange(std::numeric_limits<int64_t>::max()); }
    int64_t exchangeMax() { return max_.exchange(0); }

   private:
    SimpleDistributionRecorder *parent_ = nullptr;
    std::atomic<int64_t> sum_{0};
    std::atomic<int64_t> count_{0};
    std::atomic<int64_t> min_{std::numeric_limits<int64_t>::max()};
    std::atomic<int64_t> max_{0};
  };

  struct TlsTag {};

  std::atomic<int64_t> sum_{0};
  std::atomic<int64_t> count_{0};
  std::atomic<int64_t> min_{std::numeric_limits<int64_t>::max()};
  std::atomic<int64_t> max_{0};
  folly::ThreadLocal<Tls, TlsTag> tls_{[this] { return new Tls(this); }};
};

template <typename LatencyRecorderT>
class OperationRecorderT {
 public:
  OperationRecorderT(std::string_view name, std::optional<TagSet> tag = std::nullopt, bool recordErrorCode = false);

  struct Guard {
    explicit Guard(OperationRecorderT &recorder)
        : recorder_(recorder) {}
    Guard(OperationRecorderT &recorder, const TagSet &tags, Recorder::TagRef<CountRecorder> &&currentRef)
        : recorder_(recorder),
          tags_(tags),
          currentRef_(std::move(currentRef)) {}
    // Movable but non-copyable: a copied guard would report twice (-2 on current)
    // for a single record() (+1), corrupting the current gauge. The moved-from
    // guard is marked as reported so that only the destination reports once.
    Guard(Guard &&o) noexcept
        : recorder_(o.recorder_),
          startTime_(o.startTime_),
          tags_(std::move(o.tags_)),
          currentRef_(std::move(o.currentRef_)),
          reported_(std::exchange(o.reported_, true)),
          latency_(o.latency_) {}
    Guard(const Guard &) = delete;
    Guard &operator=(const Guard &) = delete;
    Guard &operator=(Guard &&) = delete;
    ~Guard() { report(false); }

    void reportWithCode(status_code_t code);
    // Complete an operation whose measured intervals omit time between stages.
    void reportWithLatency(status_code_t code, Duration latency);
    void report(bool success) {
      if (success) {
        reportWithCode(StatusCode::kOK);
      } else {
        reportWithCode(StatusCode::kUnknown);
      }
    }
    // Complete immediately; the guard may outlive the operation it measures.
    void succ() { report(true); }
    std::optional<Duration> latency() const { return latency_; }
    Duration ellipse() const { return RelativeTime::now() - startTime_; }
    void dismiss() {
      if (!std::exchange(reported_, true)) {
        subtractCurrent();
      }
    }
    RelativeTime startTime() const { return startTime_; }

   private:
    // The -1 must go to the exact sub-recorder object that received the +1 in record(tag).
    // The held iterator (hazard pointer) keeps that object alive even if collectAndClean
    // erased it from the tag map, so the +1/-1 pair always cancels out on the same object
    // and the current gauge can never drift permanently negative.
    void subtractCurrent() {
      if (currentRef_.has_value()) {
        (*currentRef_)->addSample(-1);
        currentRef_.reset();  // release the hazard pointer early
      } else {
        recorder_.current_.addSample(-1);
      }
    }

    OperationRecorderT &recorder_;
    RelativeTime startTime_ = RelativeTime::now();
    std::optional<TagSet> tags_;
    std::optional<Recorder::TagRef<CountRecorder>> currentRef_;
    bool reported_ = false;
    std::optional<Duration> latency_;
  };

  [[nodiscard]] Guard record() {
    current_.addSample(1);
    return Guard(*this);
  }
  [[nodiscard]] Guard record(const TagSet &tag) {
    auto currentRef = current_.getRecoderWithTag(tag);
    currentRef->addSample(1);
    return Guard(*this, tag, std::move(currentRef));
  }

  void recordLatency(std::chrono::nanoseconds duration, const TagSet &tag) {
    total_.addSample(1, tag);
    succ_latencies_.addSample(duration, tag);
  }

 private:
  CountRecorder total_;
  CountRecorder fails_;
  CountRecorder current_;
  LatencyRecorderT succ_latencies_;
  LatencyRecorderT fail_latencies_;
  bool recordErrorCode_;
};

using OperationRecorder = OperationRecorderT<LatencyRecorder>;
using SimpleOperationRecorder = OperationRecorderT<SimpleDistributionRecorder>;

class ValueRecorder : public Recorder {
 public:
  // Records nonnegative gauges: negative values are never reported, with or without reportZero.
  // reportZero opts into explicit zero samples; -1 then denotes an unavailable/unset value.
  ValueRecorder(std::string_view name,
                std::optional<TagSet> tag = std::nullopt,
                bool resetWhenCollect = true,
                bool reportZero = false);
  ValueRecorder(MonitorInstance &monitor,
                std::string_view name,
                std::optional<TagSet> tag = std::nullopt,
                bool resetWhenCollect = true,
                bool reportZero = false)
      : ValueRecorder(monitor, name, tag, true, resetWhenCollect, reportZero) {}
  ValueRecorder(ValueRecorder &parent, const TagSet &tag)
      : ValueRecorder(parent.monitor_, parent.name(), tag, false, parent.resetWhenCollect_, parent.reportZero_) {}
  ~ValueRecorder() override { unregisterRecorder(); }

  void collectAndClean(std::vector<Sample> &samples, bool cleanInactive) override;
  void collect(std::vector<Sample> &samples) override;
  void set(int64_t val) { val_.store(val, std::memory_order_release); }
  void set(int64_t val, const TagSet &tag);
  auto value() { return val_.load(); }

  TagRef<ValueRecorder> getRecoderWithTag(const TagSet &tag) { return Recorder::getRecoderWithTag<ValueRecorder>(tag); }

 private:
  ValueRecorder(MonitorInstance &monitor,
                std::string_view name,
                std::optional<TagSet> tag,
                bool needRegister,
                bool resetWhenCollect,
                bool reportZero)
      : Recorder(name, tag, monitor),
        val_(reportZero ? -1 : 0),
        resetWhenCollect_(resetWhenCollect),
        reportZero_(reportZero) {
    if (needRegister) {
      registerRecorder();
    }
  }

  std::atomic<int64_t> val_{0};
  bool resetWhenCollect_;
  bool reportZero_;
};

class LambdaRecorder : public Recorder {
 public:
  // Zero samples are dropped unless reportZero is set; metrics that legitimately reach zero
  // need it to stay visible instead of turning into gaps. An unset getter reports nothing.
  LambdaRecorder(std::string_view name, std::optional<TagSet> tag = std::nullopt, bool reportZero = false);
  ~LambdaRecorder() override {
    unregisterRecorder();
    reset();
  }

  void setLambda(auto &&f) {
    auto lock = std::unique_lock(mutex_);
    getter_ = std::forward<decltype(f)>(f);
  }

  void reset() {
    auto lock = std::unique_lock(mutex_);
    getter_ = nullptr;
  }

  void collect(std::vector<Sample> &samples) override;

 private:
  std::mutex mutex_;
  std::function<int64_t()> getter_;
  bool reportZero_ = false;
};

// Reports a count and the total duration it covered from one snapshot as `<name>.count` and
// `<name>.micros`, both under the same timestamp, so their ratio is the average over one
// interval. Splitting the pair into two recorders breaks that: each recorder is read by its own
// collect(), the two reads can land in different collection rounds, and the ratio then divides
// one interval's count by another interval's duration.
class CountAndMicrosRecorder final : public Recorder {
 public:
  struct Values {
    int64_t count = 0;
    int64_t micros = 0;
  };

  CountAndMicrosRecorder(std::string_view name, std::optional<TagSet> tag = std::nullopt);
  ~CountAndMicrosRecorder() override {
    unregisterRecorder();
    reset();
  }

  void setLambda(auto &&f) {
    auto lock = std::unique_lock(mutex_);
    getter_ = std::forward<decltype(f)>(f);
  }

  void reset() {
    auto lock = std::unique_lock(mutex_);
    getter_ = [] { return Values{}; };
  }

  void collect(std::vector<Sample> &samples) override;

 private:
  std::mutex mutex_;
  std::function<Values()> getter_ = [] { return Values{}; };
  std::string countName_;
  std::string microsName_;
};

}  // namespace hf3fs::monitor
