#include "src/transport.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <utility>
#include <vector>

#include "src/plat.h"

// The C++ library reaches the C library's locks directly, past the ones Xenomai
// puts in their place. There, waiting on them would leave the real-time domain.
#ifndef __COBALT__
#define IPCBENCH_STD_WAITS_USABLE 1
#endif

namespace ipcbench {
namespace {

std::chrono::steady_clock::time_point g_deadline;

using Opener = std::unique_ptr<Transport> (*)(const Endpoint&);

// ---- A buffer in memory both sides see, and a Signal to announce messages
// ----

// A Signal has Init(), Send(sequence, copy) and Receive(sequence, copy), where
// copy() moves the message into or out of the buffer.
template <typename Signal>
class BufferedTransport final : public Transport {
 public:
  explicit BufferedTransport(const Endpoint& endpoint)
      : size_(endpoint.size), owner_(endpoint.create) {
    static_assert(sizeof(Channel) <= sizeof(Region::memory),
                  "Region::memory is too small");
    void* memory = endpoint.shared.memory;
    channel_ = owner_ ? new (memory) Channel() : static_cast<Channel*>(memory);
  }
  ~BufferedTransport() override {
    if (owner_) channel_->~Channel();
  }

  bool Init() {
    if (!owner_) return true;
    for (Slot& slot : channel_->slots) {
      if (!slot.signal.Init()) return false;
    }
    return true;
  }

  bool Send(Direction direction, uint32_t sequence,
            const void* message) override {
    Slot& slot = channel_->slots[direction];
    return slot.signal.Send(sequence,
                            [&] { memcpy(slot.data, message, size_); });
  }
  bool Receive(Direction direction, uint32_t sequence, void* message) override {
    Slot& slot = channel_->slots[direction];
    return slot.signal.Receive(sequence,
                               [&] { memcpy(message, slot.data, size_); });
  }

 private:
  // Each member is on its own cache lines.
  struct Slot {
    alignas(128) Signal signal;
    alignas(128) unsigned char data[kMaxMessageSize];
  };
  struct Channel {
    Slot slots[2];
  };

  size_t size_;
  bool owner_;
  Channel* channel_;
};

template <typename T>
std::unique_ptr<Transport> Open(const Endpoint& endpoint) {
  auto transport = std::make_unique<T>(endpoint);
  if (!transport->Init()) return nullptr;
  return transport;
}

// ---- spin: busy-wait, the lower bound ----

inline void RelaxCpu() {
#if defined(__x86_64__) || defined(__i386__)
  __builtin_ia32_pause();
#elif defined(__aarch64__) || (defined(__ARM_ARCH) && __ARM_ARCH >= 7)
  __asm__ __volatile__("yield");
#endif
}

class SpinSignal {
 public:
  bool Init() { return true; }

  template <typename Copy>
  bool Send(uint32_t sequence, Copy copy) {
    copy();
    sequence_.store(sequence, std::memory_order_release);
    return true;
  }
  template <typename Copy>
  bool Receive(uint32_t sequence, Copy copy) {
    uint32_t spins = 0;
    while (sequence_.load(std::memory_order_acquire) != sequence) {
      RelaxCpu();
      if (++spins % (1u << 22) == 0 &&
          std::chrono::steady_clock::now() > g_deadline) {
        return false;
      }
    }
    copy();
    return true;
  }

 private:
  std::atomic<uint32_t> sequence_{0};
};

// ---- sem: named semaphore ----

class SemaphoreTransport final : public Transport {
 public:
  static std::unique_ptr<Transport> Open(const Endpoint& endpoint) {
    auto request =
        plat::Semaphore::Create(endpoint.name + "_req", endpoint.create);
    if (!request) return nullptr;
    auto reply =
        plat::Semaphore::Create(endpoint.name + "_rep", endpoint.create);
    if (!reply) return nullptr;
    return std::make_unique<SemaphoreTransport>(endpoint, *std::move(request),
                                                *std::move(reply));
  }

  SemaphoreTransport(const Endpoint& endpoint, plat::Semaphore request,
                     plat::Semaphore reply)
      : size_(endpoint.size),
        buffers_{endpoint.shared.memory,
                 endpoint.shared.memory + kMaxMessageSize},
        arrived_{std::move(request), std::move(reply)} {}

  bool Send(Direction direction, uint32_t /*sequence*/,
            const void* message) override {
    memcpy(buffers_[direction], message, size_);
    return arrived_[direction].Post();
  }
  bool Receive(Direction direction, uint32_t /*sequence*/,
               void* message) override {
    if (!arrived_[direction].Wait()) return false;
    memcpy(message, buffers_[direction], size_);
    return true;
  }

 private:
  size_t size_;
  unsigned char* buffers_[2];
  plat::Semaphore arrived_[2];
};

// ---- mq: POSIX message queue, the kernel copies the data ----

#ifdef IPCBENCH_HAS_MESSAGE_QUEUE
class MessageQueueTransport final : public Transport {
 public:
  static std::unique_ptr<Transport> Open(const Endpoint& endpoint) {
    auto request = plat::MessageQueue::Create(endpoint.name + "_req",
                                              endpoint.size, endpoint.create);
    if (!request) return nullptr;
    auto reply = plat::MessageQueue::Create(endpoint.name + "_rep",
                                            endpoint.size, endpoint.create);
    if (!reply) return nullptr;
    return std::make_unique<MessageQueueTransport>(
        endpoint.size, *std::move(request), *std::move(reply));
  }

  MessageQueueTransport(size_t size, plat::MessageQueue request,
                        plat::MessageQueue reply)
      : size_(size), queues_{std::move(request), std::move(reply)} {}

  bool Send(Direction direction, uint32_t /*sequence*/,
            const void* message) override {
    return queues_[direction].Send(message, size_);
  }
  bool Receive(Direction direction, uint32_t /*sequence*/,
               void* message) override {
    return queues_[direction].Receive(message, size_);
  }

 private:
  size_t size_;
  plat::MessageQueue queues_[2];
};
constexpr Opener kOpenMq = MessageQueueTransport::Open;
#else
constexpr Opener kOpenMq = nullptr;
#endif

// ---- cv, pcv: a condition variable, with the message guarded by its mutex
// ----

// std::mutex and std::condition_variable behind the interface of
// plat::ProcessMutex and plat::ProcessCondition.
class StdMutex : public std::mutex {
 public:
  bool Init() { return true; }
};

class StdCondition {
 public:
  bool Init() { return true; }
  void NotifyOne() { condition_.notify_one(); }

  template <typename Predicate>
  bool Wait(std::unique_lock<StdMutex>& lock, Predicate ready) {
    // Lends the mutex, which stays locked, to the type std requires.
    std::unique_lock<std::mutex> std_lock(*lock.mutex(), std::adopt_lock);
    const bool result = condition_.wait_until(std_lock, g_deadline, ready);
    std_lock.release();
    return result;
  }

 private:
  std::condition_variable condition_;
};

template <typename Mutex, typename Condition>
class ConditionSignal {
 public:
  bool Init() { return mutex_.Init() && changed_.Init(); }

  template <typename Copy>
  bool Send(uint32_t sequence, Copy copy) {
    {
      std::lock_guard<Mutex> lock(mutex_);
      copy();
      sequence_ = sequence;
    }
    // After unlocking, or the receiver could wake up only to wait for the
    // mutex.
    changed_.NotifyOne();
    return true;
  }
  template <typename Copy>
  bool Receive(uint32_t sequence, Copy copy) {
    std::unique_lock<Mutex> lock(mutex_);
    if (!changed_.Wait(lock, [&] { return sequence_ == sequence; })) {
      return false;
    }
    copy();
    return true;
  }

 private:
  Mutex mutex_;
  Condition changed_;
  uint32_t sequence_ = 0;
};

#ifdef IPCBENCH_STD_WAITS_USABLE
constexpr Opener kOpenCv =
    Open<BufferedTransport<ConditionSignal<StdMutex, StdCondition>>>;
#else
constexpr Opener kOpenCv = nullptr;
#endif

#ifdef IPCBENCH_HAS_PROCESS_CONDITION
constexpr Opener kOpenPcv = Open<BufferedTransport<
    ConditionSignal<plat::ProcessMutex, plat::ProcessCondition>>>;
#else
constexpr Opener kOpenPcv = nullptr;
#endif

}  // namespace

const std::vector<Mechanism>& Mechanisms() {
  // Never destroyed, so that it can be used at any time.
  // clang-format off
  static const auto& mechanisms = *new std::vector<Mechanism>{
      // Name    processes  one CPU
      {"spin",   true,      false,  Open<BufferedTransport<SpinSignal>>, ""},
      {"sem",    true,      true,   SemaphoreTransport::Open, ""},
      {"mq",     true,      true,   kOpenMq, "POSIX message queues"},
      {"cv",     false,     true,   kOpenCv, "a system other than Xenomai"},
      {"pcv",    true,      true,   kOpenPcv,
       "POSIX process-shared condition variables"},
  };
  // clang-format on
  return mechanisms;
}

void SetTimeout(unsigned seconds) {
  plat::SetTimeout(seconds);
  g_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
}

}  // namespace ipcbench
