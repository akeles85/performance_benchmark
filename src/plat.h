// Everything OS-specific lives behind this header.

#ifndef IPCBENCH_SRC_PLAT_H_
#define IPCBENCH_SRC_PLAT_H_

#ifndef _WIN32
#include <pthread.h>
#include <unistd.h>
#endif

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

// What this platform offers beyond the basics.
#ifndef _WIN32
#define IPCBENCH_HAS_MESSAGE_QUEUE 1
#if defined(_POSIX_THREAD_PROCESS_SHARED) && _POSIX_THREAD_PROCESS_SHARED > 0
#define IPCBENCH_HAS_PROCESS_CONDITION 1
#endif
#endif

namespace ipcbench::plat {

const char* Name();
unsigned Pid();

// Describes this machine and the settings that affect latency, one
// "key: value" per entry. `cpus` are those the measured threads will use.
std::vector<std::string> Describe(const std::vector<int>& cpus);

// Locks memory and prevents deep CPU idle. With `verbose`, this and
// SetThreadRealTime() say on stderr what the system refused.
void InitProcess(bool verbose);

// Gives the calling thread a real-time priority and a CPU. Returns false if it
// is NOT real-time.
bool SetThreadRealTime(int priority, int cpu, bool verbose);

// Puts the calling thread below everything measured.
void SetThreadBackground();

// Monotonic and comparable between processes on the same machine.
uint64_t NowNs();
void SleepUntilNs(uint64_t time_ns);

// One way to wait for a point in time.
struct Timer {
  const char* name;
  // Never returns before `time_ns`. Returns false if the system refuses.
  bool (*sleep_until)(uint64_t time_ns);
  // Prepares the calling thread, after SetThreadRealTime(), for one cycle every
  // `period_ns`. Says on stderr why it returns false. Is nullptr if there is
  // nothing to prepare.
  bool (*start)(uint64_t period_ns) = nullptr;
  // False if start() lets the thread run on any CPU.
  bool keeps_cpu = true;
};

// Those this platform has. The first is the one SleepUntilNs() uses.
const std::vector<Timer>& Timers();

// Every wait for a message below gives up after this many seconds from now.
void SetTimeout(unsigned seconds);

// The Create() functions below say on stderr what went wrong and return
// std::nullopt if the system refuses. Names of system objects start with '/'.
// `create` replaces any stale object and removes the name at the end; without
// it, the object must exist.

class SharedMemory {
 public:
  static std::optional<SharedMemory> Create(const std::string& name,
                                            size_t size, bool create);
  SharedMemory(SharedMemory&&) noexcept;
  SharedMemory& operator=(SharedMemory&&) noexcept;
  ~SharedMemory();

  void* data() const;

 private:
  struct Impl;
  explicit SharedMemory(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

class Semaphore {
 public:
  static std::optional<Semaphore> Create(const std::string& name, bool create);
  Semaphore(Semaphore&&) noexcept;
  Semaphore& operator=(Semaphore&&) noexcept;
  ~Semaphore();

  bool Post();
  // Returns false on timeout or error.
  bool Wait();

 private:
  struct Impl;
  explicit Semaphore(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

#ifdef IPCBENCH_HAS_MESSAGE_QUEUE
class MessageQueue {
 public:
  static std::optional<MessageQueue> Create(const std::string& name,
                                            size_t message_size, bool create);
  MessageQueue(MessageQueue&&) noexcept;
  MessageQueue& operator=(MessageQueue&&) noexcept;
  ~MessageQueue();

  // Both return false on timeout or error.
  bool Send(const void* message, size_t size);
  bool Receive(void* message, size_t size);

 private:
  struct Impl;
  explicit MessageQueue(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};
#endif  // IPCBENCH_HAS_MESSAGE_QUEUE

#ifdef IPCBENCH_HAS_PROCESS_CONDITION
// std::mutex and std::condition_variable work only between threads of one
// process. Placed in shared memory, these two work between processes as well.
// Init() must succeed before any other use; it says on stderr why it did not.
class ProcessMutex {
 public:
  ProcessMutex() = default;
  ProcessMutex(const ProcessMutex&) = delete;
  ProcessMutex& operator=(const ProcessMutex&) = delete;
  ~ProcessMutex();

  bool Init();

  // Named as std::lock_guard and std::unique_lock require.
  void lock();
  void unlock();

 private:
  friend class ProcessCondition;

  pthread_mutex_t mutex_;
  bool initialized_ = false;
};

class ProcessCondition {
 public:
  ProcessCondition() = default;
  ProcessCondition(const ProcessCondition&) = delete;
  ProcessCondition& operator=(const ProcessCondition&) = delete;
  ~ProcessCondition();

  bool Init();
  void NotifyOne();

  // Returns false if `ready` was still false at the timeout.
  template <typename Predicate>
  bool Wait(std::unique_lock<ProcessMutex>& lock, Predicate ready) {
    while (!ready()) {
      if (!WaitOnce(*lock.mutex())) return ready();
    }
    return true;
  }

 private:
  // Returns false on timeout or error.
  bool WaitOnce(ProcessMutex& mutex);

  pthread_cond_t condition_;
  bool initialized_ = false;
};
#endif  // IPCBENCH_HAS_PROCESS_CONDITION

class Thread {
 public:
  static std::optional<Thread> Create(std::function<void()> function);
  Thread(Thread&&) noexcept;
  Thread& operator=(Thread&&) noexcept;
  // Waits for the function to return.
  ~Thread();

 private:
  struct Impl;
  explicit Thread(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

// Another run of this same executable.
class Process {
 public:
  // args[0] is the path of the executable.
  static std::optional<Process> Create(const std::vector<std::string>& args);
  Process(Process&&) noexcept;
  Process& operator=(Process&&) noexcept;
  // Waits for the process to end.
  ~Process();

  // Does not block.
  bool HasExited();
  // Returns the exit code.
  int Wait();

 private:
  struct Impl;
  explicit Process(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

}  // namespace ipcbench::plat

#endif  // IPCBENCH_SRC_PLAT_H_
