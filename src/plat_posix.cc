// Linux, Xenomai 3 (Cobalt POSIX skin, selected at link time) and VxWorks RTPs.

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "src/plat.h"

#include <fcntl.h>
#include <mqueue.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#if defined(__VXWORKS__) || defined(__vxworks)
#define IPCBENCH_ON_VXWORKS 1
#include <cpuset.h>
#include <rtpLib.h>
#include <taskLib.h>
#else
#include <spawn.h>
#include <sys/utsname.h>
#endif
#if defined(__linux__) && !defined(__COBALT__)
#define IPCBENCH_PLAIN_LINUX 1
#include <sys/syscall.h>
#include <sys/timerfd.h>
#endif

extern char** environ;

namespace ipcbench::plat {
namespace {

// A C cast, because mqd_t is an integer on some systems and a pointer on
// others.
const mqd_t kNoQueue = (mqd_t)-1;

timespec g_deadline;  // CLOCK_REALTIME, as the timed waits below require.

void LogError(int error, const std::string& what) {
  fprintf(stderr, "%s: %s\n", what.c_str(), strerror(error));
}

#ifndef IPCBENCH_ON_VXWORKS
// Returns the first line that starts with `prefix`, or "" if there is none.
std::string ReadLine(const std::string& path, const char* prefix = "") {
  FILE* file = fopen(path.c_str(), "r");
  if (!file) return "";
  char text[256];
  std::string line;
  while (line.empty() && fgets(text, sizeof(text), file)) {
    if (strncmp(text, prefix, strlen(prefix)) == 0) line = text;
  }
  fclose(file);
  while (!line.empty() && line.back() == '\n') line.pop_back();
  return line;
}

std::string CpuModel() {
  const std::string line = ReadLine("/proc/cpuinfo", "model name");
  const size_t colon = line.find(": ");
  if (colon != std::string::npos) return line.substr(colon + 2);
  // ARM kernels name the board instead.
  return ReadLine("/proc/device-tree/model");
}
#endif

// ---- Timers ----

// SleepThenSpin() wakes this much early.
constexpr uint64_t kSpinNs = 100000;

timespec ToTimespec(uint64_t time_ns) {
  timespec time;
  time.tv_sec = static_cast<time_t>(time_ns / 1000000000u);
  time.tv_nsec = static_cast<int32_t>(time_ns % 1000000000u);
  return time;
}

bool SleepNanosleep(uint64_t time_ns) {
  const timespec until = ToTimespec(time_ns);
  int error;
  do {
    error = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &until, nullptr);
  } while (error == EINTR);
  return error == 0;
}

#ifdef IPCBENCH_PLAIN_LINUX
bool SleepTimerFd(uint64_t time_ns) {
  struct Descriptor {
    ~Descriptor() {
      if (value >= 0) close(value);
    }
    int value = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC);
  };
  static thread_local Descriptor descriptor;
  itimerspec setting{};
  setting.it_value = ToTimespec(time_ns);
  if (timerfd_settime(descriptor.value, TFD_TIMER_ABSTIME, &setting, nullptr) !=
      0) {
    return false;
  }
  uint64_t expirations;
  ssize_t size;
  do {
    size = read(descriptor.value, &expirations, sizeof(expirations));
  } while (size < 0 && errno == EINTR);
  return size == static_cast<ssize_t>(sizeof(expirations));
}

// Only one thread at a time may use this, because the signal goes to the whole
// process. InitProcess() has blocked it, so that it waits for sigwaitinfo().
bool SleepPosixTimer(uint64_t time_ns) {
  struct SignalTimer {
    SignalTimer() {
      sigevent event{};
      event.sigev_notify = SIGEV_SIGNAL;
      event.sigev_signo = SIGRTMIN;
      ok = timer_create(CLOCK_MONOTONIC, &event, &id) == 0;
    }
    ~SignalTimer() {
      if (ok) timer_delete(id);
    }
    timer_t id;
    bool ok;
  };
  static thread_local SignalTimer timer;
  if (!timer.ok) return false;
  itimerspec setting{};
  setting.it_value = ToTimespec(time_ns);
  if (timer_settime(timer.id, TIMER_ABSTIME, &setting, nullptr) != 0) {
    return false;
  }
  sigset_t signals;
  sigemptyset(&signals);
  sigaddset(&signals, SIGRTMIN);
  int signal;
  do {
    signal = sigwaitinfo(&signals, nullptr);
  } while (signal < 0 && errno == EINTR);
  return signal == SIGRTMIN;
}

// Moves the calling thread from SCHED_FIFO to SCHED_DEADLINE, which runs before
// every SCHED_FIFO thread. SleepNanosleep() still decides when to wake, so that
// the result differs from "nanosleep" only by the scheduler. sched_yield()
// would leave that to the scheduler's own clock, which drifts from NowNs().
bool StartDeadline(uint64_t period_ns) {
  // struct sched_attr of the kernel, which not every C library declares.
  struct Attributes {
    uint32_t size = sizeof(Attributes);
    uint32_t policy = 6;  // SCHED_DEADLINE
    uint64_t flags = 0;
    int32_t nice = 0;
    uint32_t priority = 0;
    uint64_t runtime = 0;
    uint64_t deadline = 0;
    uint64_t period = 0;
  };
  static_assert(sizeof(Attributes) == 48, "must match the kernel's layout");

  // The kernel refuses threads that are bound to fewer CPUs than it balances.
  cpu_set_t all;
  memset(&all, 0xFF, sizeof(all));
  if (sched_setaffinity(0, sizeof(all), &all) != 0) {
    LogError(errno, "SCHED_DEADLINE: sched_setaffinity");
    return false;
  }
  Attributes attributes;
  // Far more than a cycle needs. The kernel stops a thread that uses it up.
  attributes.runtime = period_ns / 2;
  attributes.deadline = period_ns;
  attributes.period = period_ns;
  if (syscall(SYS_sched_setattr, 0, &attributes, 0) != 0) {
    LogError(errno, "SCHED_DEADLINE");
    return false;
  }
  return true;
}
#endif

bool SpinUntil(uint64_t time_ns) {
  while (NowNs() < time_ns) {
  }
  return true;
}

bool SleepThenSpin(uint64_t time_ns) {
  return SleepNanosleep(time_ns - kSpinNs) && SpinUntil(time_ns);
}

}  // namespace

const char* Name() {
#if defined(IPCBENCH_ON_VXWORKS)
  return "vxworks";
#elif defined(__COBALT__)
  return "xenomai";
#else
  return "linux";
#endif
}

unsigned Pid() { return static_cast<unsigned>(getpid()); }

#ifdef IPCBENCH_ON_VXWORKS
std::vector<std::string> Describe(const std::vector<int>& /*cpus*/) {
  return {"os: VxWorks, version and board not detected"};
}
#else
std::vector<std::string> Describe(const std::vector<int>& cpus) {
  std::vector<std::string> lines;
  // Files that this kernel does not have are left out.
  const auto add = [&lines](const std::string& key, const std::string& value) {
    if (!value.empty()) lines.push_back(key + ": " + value);
  };
  const std::string cpu_directory = "/sys/devices/system/cpu/";

  utsname system;
  if (uname(&system) == 0) {
    add("os", std::string(system.sysname) + " " + system.release + " " +
                  system.version + " " + system.machine);
  }
  add("xenomai", ReadLine("/proc/xenomai/version"));
  add("cpu", CpuModel());
  add("logical cpus", std::to_string(sysconf(_SC_NPROCESSORS_ONLN)));
  add("preempt_rt", ReadLine("/sys/kernel/realtime") == "1" ? "yes" : "no");
  add("sched_rt_runtime_us", ReadLine("/proc/sys/kernel/sched_rt_runtime_us"));
  add("isolated cpus", ReadLine(cpu_directory + "isolated"));
  add("nohz_full cpus", ReadLine(cpu_directory + "nohz_full"));
  add("clocksource", ReadLine("/sys/devices/system/clocksource/clocksource0/"
                              "current_clocksource"));
  for (const int cpu : cpus) {
    const std::string name = "cpu" + std::to_string(cpu);
    add(name + " governor",
        ReadLine(cpu_directory + name + "/cpufreq/scaling_governor"));
  }
  return lines;
}
#endif

void InitProcess(bool verbose) {
  if (mlockall(MCL_CURRENT | MCL_FUTURE) != 0 && verbose) {
    fprintf(stderr, "WARNING: mlockall: %s - page faults may add latency\n",
            strerror(errno));
  }
#ifdef IPCBENCH_PLAIN_LINUX
  // For SleepPosixTimer(). Threads started later inherit this.
  sigset_t signals;
  sigemptyset(&signals);
  sigaddset(&signals, SIGRTMIN);
  pthread_sigmask(SIG_BLOCK, &signals, nullptr);
#endif
#if defined(__linux__)
  // Forbids deep CPU idle states for as long as the descriptor stays open.
  const int fd = open("/dev/cpu_dma_latency", O_WRONLY | O_CLOEXEC);
  const int32_t zero = 0;
  if ((fd < 0 ||
       write(fd, &zero, sizeof(zero)) != static_cast<ssize_t>(sizeof(zero))) &&
      verbose) {
    fprintf(stderr,
            "WARNING: /dev/cpu_dma_latency: %s - CPU idle states may add "
            "latency\n",
            strerror(errno));
  }
#endif
}

bool SetThreadRealTime(int priority, int cpu, bool verbose) {
  bool ok = true;
#if defined(IPCBENCH_ON_VXWORKS)
  cpuset_t set;
  CPUSET_ZERO(set);
  CPUSET_SET(set, cpu);
  int error = taskCpuAffinitySet(taskIdSelf(), set) == OK ? 0 : errno;
#else
  cpu_set_t set;
  CPU_ZERO(&set);
  CPU_SET(cpu, &set);
  int error = pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
#endif
  if (error != 0) {
    if (verbose) {
      fprintf(stderr, "WARNING: cannot pin to CPU %d: %s\n", cpu,
              strerror(error));
    }
    ok = false;
  }

  sched_param param{};
  param.sched_priority = priority;
  error = pthread_setschedparam(pthread_self(), SCHED_FIFO, &param);
  if (error != 0) {
    if (verbose) {
      fprintf(stderr, "WARNING: SCHED_FIFO %d refused: %s\n", priority,
              strerror(error));
    }
    ok = false;
  }
  return ok;
}

void SetThreadBackground() {
#if defined(IPCBENCH_ON_VXWORKS)
  sched_param param{};
  param.sched_priority = sched_get_priority_min(SCHED_FIFO);
  pthread_setschedparam(pthread_self(), SCHED_FIFO, &param);
#endif
  // Elsewhere threads start as SCHED_OTHER, already below SCHED_FIFO.
}

uint64_t NowNs() {
  timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  return static_cast<uint64_t>(now.tv_sec) * 1000000000u +
         static_cast<uint64_t>(now.tv_nsec);
}

void SleepUntilNs(uint64_t time_ns) { SleepNanosleep(time_ns); }

const std::vector<Timer>& Timers() {
  // Never destroyed, so that it can be used at any time.
  static const auto& timers = *new std::vector<Timer>{
      {"nanosleep", SleepNanosleep},
#ifdef IPCBENCH_PLAIN_LINUX
      {"timerfd", SleepTimerFd},
      {"posix", SleepPosixTimer},
      {"deadline", SleepNanosleep, StartDeadline, false},
#endif
      {"hybrid", SleepThenSpin},
      {"spin", SpinUntil},
  };
  return timers;
}

void SetTimeout(unsigned seconds) {
  clock_gettime(CLOCK_REALTIME, &g_deadline);
  g_deadline.tv_sec += static_cast<time_t>(seconds);
}

// ---- Shared memory ----

struct SharedMemory::Impl {
  ~Impl() {
    if (data != MAP_FAILED) munmap(data, size);
    if (owner) shm_unlink(name.c_str());
  }

  std::string name;
  size_t size;
  bool owner;
  void* data = MAP_FAILED;
};

std::optional<SharedMemory> SharedMemory::Create(const std::string& name,
                                                 size_t size, bool create) {
  std::unique_ptr<Impl> impl(new Impl{name, size, create});
  if (create) shm_unlink(name.c_str());
  const int fd =
      shm_open(name.c_str(), create ? O_CREAT | O_EXCL | O_RDWR : O_RDWR, 0600);
  if (fd < 0) {
    LogError(errno, "shm_open");
    return std::nullopt;
  }
  if (!create || ftruncate(fd, static_cast<off_t>(size)) == 0) {
    impl->data = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  }
  const int error = errno;
  close(fd);
  if (impl->data == MAP_FAILED) {
    LogError(error, "shm map");
    return std::nullopt;
  }
  return SharedMemory(std::move(impl));
}

SharedMemory::SharedMemory(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}
SharedMemory::SharedMemory(SharedMemory&&) noexcept = default;
SharedMemory& SharedMemory::operator=(SharedMemory&&) noexcept = default;
SharedMemory::~SharedMemory() = default;

void* SharedMemory::data() const { return impl_->data; }

// ---- Named semaphore ----

struct Semaphore::Impl {
  ~Impl() {
    if (semaphore != SEM_FAILED) sem_close(semaphore);
    if (owner) sem_unlink(name.c_str());
  }

  std::string name;
  bool owner;
  sem_t* semaphore = SEM_FAILED;
};

std::optional<Semaphore> Semaphore::Create(const std::string& name,
                                           bool create) {
  std::unique_ptr<Impl> impl(new Impl{name, create});
  if (create) sem_unlink(name.c_str());
  impl->semaphore = create ? sem_open(name.c_str(), O_CREAT | O_EXCL, 0600, 0)
                           : sem_open(name.c_str(), 0);
  if (impl->semaphore == SEM_FAILED) {
    LogError(errno, "sem_open");
    return std::nullopt;
  }
  return Semaphore(std::move(impl));
}

Semaphore::Semaphore(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
Semaphore::Semaphore(Semaphore&&) noexcept = default;
Semaphore& Semaphore::operator=(Semaphore&&) noexcept = default;
Semaphore::~Semaphore() = default;

bool Semaphore::Post() { return sem_post(impl_->semaphore) == 0; }

bool Semaphore::Wait() {
  int result;
  while ((result = sem_timedwait(impl_->semaphore, &g_deadline)) != 0 &&
         errno == EINTR) {
  }
  return result == 0;
}

// ---- Message queue ----

struct MessageQueue::Impl {
  ~Impl() {
    if (queue != kNoQueue) mq_close(queue);
    if (owner) mq_unlink(name.c_str());
  }

  std::string name;
  bool owner;
  mqd_t queue = kNoQueue;
};

std::optional<MessageQueue> MessageQueue::Create(const std::string& name,
                                                 size_t message_size,
                                                 bool create) {
  std::unique_ptr<Impl> impl(new Impl{name, create});
  struct mq_attr attributes{};
  attributes.mq_maxmsg = 2;
  attributes.mq_msgsize = static_cast<int32_t>(message_size);
  if (create) mq_unlink(name.c_str());
  impl->queue = create ? mq_open(name.c_str(), O_CREAT | O_EXCL | O_RDWR, 0600,
                                 &attributes)
                       : mq_open(name.c_str(), O_RDWR);
  if (impl->queue == kNoQueue) {
    LogError(errno,
             "mq_open (message size " + std::to_string(message_size) + ")");
    return std::nullopt;
  }
  return MessageQueue(std::move(impl));
}

MessageQueue::MessageQueue(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}
MessageQueue::MessageQueue(MessageQueue&&) noexcept = default;
MessageQueue& MessageQueue::operator=(MessageQueue&&) noexcept = default;
MessageQueue::~MessageQueue() = default;

bool MessageQueue::Send(const void* message, size_t size) {
  int result;
  while ((result = mq_timedsend(impl_->queue, static_cast<const char*>(message),
                                size, 0, &g_deadline)) != 0 &&
         errno == EINTR) {
  }
  return result == 0;
}

bool MessageQueue::Receive(void* message, size_t size) {
  ssize_t result;
  while ((result = mq_timedreceive(impl_->queue, static_cast<char*>(message),
                                   size, nullptr, &g_deadline)) < 0 &&
         errno == EINTR) {
  }
  return result == static_cast<ssize_t>(size);
}

// ---- Mutex and condition variable for shared memory ----

#ifdef IPCBENCH_HAS_PROCESS_CONDITION
namespace {

// After a peer died, carry on: its missing answer then ends in a timeout like
// any other.
int TakeOver([[maybe_unused]] pthread_mutex_t* mutex, int error) {
#ifdef IPCBENCH_PLAIN_LINUX
  if (error == EOWNERDEAD) return pthread_mutex_consistent(mutex);
#endif
  return error;
}

}  // namespace

bool ProcessMutex::Init() {
  pthread_mutexattr_t attributes;
  pthread_mutexattr_init(&attributes);
  int error = pthread_mutexattr_setpshared(&attributes, PTHREAD_PROCESS_SHARED);
#ifdef IPCBENCH_PLAIN_LINUX
  // Otherwise a peer that is killed while it holds the mutex would block us
  // for ever.
  if (error == 0) {
    error = pthread_mutexattr_setrobust(&attributes, PTHREAD_MUTEX_ROBUST);
  }
#endif
  if (error == 0) error = pthread_mutex_init(&mutex_, &attributes);
  pthread_mutexattr_destroy(&attributes);
  if (error != 0) LogError(error, "process-shared mutex");
  initialized_ = error == 0;
  return initialized_;
}

ProcessMutex::~ProcessMutex() {
  if (initialized_) pthread_mutex_destroy(&mutex_);
}

void ProcessMutex::lock() { TakeOver(&mutex_, pthread_mutex_lock(&mutex_)); }
void ProcessMutex::unlock() { pthread_mutex_unlock(&mutex_); }

bool ProcessCondition::Init() {
  pthread_condattr_t attributes;
  pthread_condattr_init(&attributes);
  int error = pthread_condattr_setpshared(&attributes, PTHREAD_PROCESS_SHARED);
  if (error == 0) error = pthread_cond_init(&condition_, &attributes);
  pthread_condattr_destroy(&attributes);
  if (error != 0) LogError(error, "process-shared condition variable");
  initialized_ = error == 0;
  return initialized_;
}

ProcessCondition::~ProcessCondition() {
  // On Linux it holds no resources, but glibc would wait for ever for a waiter
  // that was killed.
#ifndef IPCBENCH_PLAIN_LINUX
  if (initialized_) pthread_cond_destroy(&condition_);
#endif
}

void ProcessCondition::NotifyOne() { pthread_cond_signal(&condition_); }

bool ProcessCondition::WaitOnce(ProcessMutex& mutex) {
  return TakeOver(&mutex.mutex_,
                  pthread_cond_timedwait(&condition_, &mutex.mutex_,
                                         &g_deadline)) == 0;
}
#endif  // IPCBENCH_HAS_PROCESS_CONDITION

// ---- Threads and processes ----

struct Thread::Impl {
  ~Impl() {
    if (started) pthread_join(thread, nullptr);
  }

  std::function<void()> function;
  pthread_t thread{};
  bool started = false;
};

namespace {

void* RunFunction(void* function) {
  (*static_cast<std::function<void()>*>(function))();
  return nullptr;
}

}  // namespace

std::optional<Thread> Thread::Create(std::function<void()> function) {
  std::unique_ptr<Impl> impl(new Impl{std::move(function)});
  pthread_attr_t attributes;
  pthread_attr_init(&attributes);
  // Locked in RAM, so keep it small.
  pthread_attr_setstacksize(&attributes, 256 * 1024);
  const int error =
      pthread_create(&impl->thread, &attributes, RunFunction, &impl->function);
  pthread_attr_destroy(&attributes);
  if (error != 0) {
    LogError(error, "pthread_create");
    return std::nullopt;
  }
  impl->started = true;
  return Thread(std::move(impl));
}

Thread::Thread(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
Thread::Thread(Thread&&) noexcept = default;
Thread& Thread::operator=(Thread&&) noexcept = default;
Thread::~Thread() = default;

struct Process::Impl {
  ~Impl() { Reap(0); }

  void Reap(int flags) {
    if (done) return;
    int wait_status = 0;
    pid_t result;
    while ((result = waitpid(pid, &wait_status, flags)) < 0 && errno == EINTR) {
    }
    if (result == 0) return;  // Still running.
    done = true;
    if (result > 0 && WIFEXITED(wait_status)) {
      exit_code = WEXITSTATUS(wait_status);
    }
  }

  pid_t pid;
  bool done = false;
  int exit_code = -1;
};

std::optional<Process> Process::Create(const std::vector<std::string>& args) {
  std::vector<char*> argv;
  for (const std::string& arg : args) {
    argv.push_back(const_cast<char*>(arg.c_str()));
  }
  argv.push_back(nullptr);
  pid_t child;
#if defined(IPCBENCH_ON_VXWORKS)
  const RTP_ID id =
      rtpSpawn(argv[0], const_cast<const char**>(argv.data()),
               const_cast<const char**>(environ), 100, 0x10000, 0, VX_FP_TASK);
  if (id == RTP_ID_ERROR) {
    LogError(errno, "rtpSpawn");
    return std::nullopt;
  }
  // C casts, because RTP_ID is an integer or a pointer, depending on the
  // version.
  child = (pid_t)(intptr_t)id;
#else
  const int error = posix_spawn(&child, "/proc/self/exe", nullptr, nullptr,
                                argv.data(), environ);
  if (error != 0) {
    LogError(error, "posix_spawn");
    return std::nullopt;
  }
#endif
  return Process(std::unique_ptr<Impl>(new Impl{child}));
}

Process::Process(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
Process::Process(Process&&) noexcept = default;
Process& Process::operator=(Process&&) noexcept = default;
Process::~Process() = default;

bool Process::HasExited() {
  impl_->Reap(WNOHANG);
  return impl_->done;
}

int Process::Wait() {
  impl_->Reap(0);
  return impl_->exit_code;
}

}  // namespace ipcbench::plat
