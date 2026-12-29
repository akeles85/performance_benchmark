// Development backend: exercises the harness on a PC. Windows is not a target.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif

#include "src/plat.h"

#include <windows.h>
// After windows.h, which it needs.
#include <mmsystem.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 2
#endif

namespace ipcbench::plat {
namespace {

uint64_t g_deadline;

void LogLastError(const char* what) {
  const DWORD error = GetLastError();
  fprintf(stderr, "%s: Windows error %u\n", what, static_cast<unsigned>(error));
}

uint64_t CounterFrequency() {
  LARGE_INTEGER frequency;
  QueryPerformanceFrequency(&frequency);
  return static_cast<uint64_t>(frequency.QuadPart);
}

// "/x" -> "Local\x"; the name lasts for as long as a handle is open.
std::string LocalName(const std::string& name) {
  return "Local\\" + name.substr(1);
}

// Returns "" if there is no such string.
std::string ReadRegistry(const std::string& key, const char* value) {
  char text[256];
  DWORD size = sizeof(text);
  if (RegGetValueA(HKEY_LOCAL_MACHINE, key.c_str(), value, RRF_RT_REG_SZ,
                   nullptr, text, &size) != ERROR_SUCCESS) {
    return "";
  }
  return text;
}

// ---- Timers ----

// SleepThenSpin() wakes this much early. The high-resolution timer is usually
// up to 0.5 ms late.
constexpr uint64_t kSpinNs = 600000;

class WaitableTimer {
 public:
  explicit WaitableTimer(DWORD flags)
      : handle_(CreateWaitableTimerExW(nullptr, nullptr, flags,
                                       TIMER_ALL_ACCESS)) {}
  WaitableTimer(const WaitableTimer&) = delete;
  WaitableTimer& operator=(const WaitableTimer&) = delete;
  ~WaitableTimer() {
    if (handle_) CloseHandle(handle_);
  }

  bool SleepUntil(uint64_t time_ns) {
    if (!handle_) return false;
    uint64_t now;
    while ((now = NowNs()) < time_ns) {
      LARGE_INTEGER due;  // Negative means from now, in units of 100 ns.
      due.QuadPart = -static_cast<LONGLONG>((time_ns - now + 99) / 100);
      if (!SetWaitableTimer(handle_, &due, 0, nullptr, nullptr, FALSE)) {
        return false;
      }
      WaitForSingleObject(handle_, INFINITE);
    }
    return true;
  }

 private:
  HANDLE handle_;
};

// Asks for a 1 ms system tick instead of the usual 15.6 ms.
struct FastTick {
  FastTick() { timeBeginPeriod(1); }
  FastTick(const FastTick&) = delete;
  FastTick& operator=(const FastTick&) = delete;
  ~FastTick() { timeEndPeriod(1); }
};

bool SleepHighResolution(uint64_t time_ns) {
  static thread_local WaitableTimer timer(
      CREATE_WAITABLE_TIMER_HIGH_RESOLUTION);
  return timer.SleepUntil(time_ns);
}

bool SleepWaitable(uint64_t time_ns) {
  static thread_local FastTick tick;
  static thread_local WaitableTimer timer(0);
  return timer.SleepUntil(time_ns);
}

bool SleepMilliseconds(uint64_t time_ns) {
  static thread_local FastTick tick;
  uint64_t now;
  while ((now = NowNs()) < time_ns) {
    const uint64_t whole_ms = (time_ns - now) / 1000000u;
    Sleep(whole_ms ? static_cast<DWORD>(whole_ms) : 1);
  }
  return true;
}

bool SpinUntil(uint64_t time_ns) {
  while (NowNs() < time_ns) {
  }
  return true;
}

bool SleepThenSpin(uint64_t time_ns) {
  return SleepHighResolution(time_ns - kSpinNs) && SpinUntil(time_ns);
}

}  // namespace

const char* Name() { return "windows-dev"; }
unsigned Pid() { return static_cast<unsigned>(GetCurrentProcessId()); }

std::vector<std::string> Describe(const std::vector<int>& /*cpus*/) {
  const std::string version = "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
  const std::string schemes =
      "SYSTEM\\CurrentControlSet\\Control\\Power\\User\\PowerSchemes";
  const std::string scheme = ReadRegistry(schemes, "ActivePowerScheme");
  return {
      "os: " + ReadRegistry(version, "ProductName") + ", build " +
          ReadRegistry(version, "CurrentBuild"),
      "cpu: " +
          ReadRegistry("HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0",
                       "ProcessorNameString"),
      "logical cpus: " +
          std::to_string(GetActiveProcessorCount(ALL_PROCESSOR_GROUPS)),
      "power plan: " + ReadRegistry(schemes + "\\" + scheme, "FriendlyName"),
  };
}

void InitProcess(bool verbose) {
  if (!SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS) && verbose) {
    LogLastError("WARNING: priority class");
  }
}

// There is no equivalent of a SCHED_FIFO level.
bool SetThreadRealTime(int /*priority*/, int cpu, bool verbose) {
  bool ok = true;
  if (!SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR{1} << cpu)) {
    if (verbose) LogLastError("WARNING: affinity");
    ok = false;
  }
  if (!SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL)) {
    if (verbose) LogLastError("WARNING: priority");
    ok = false;
  }
  return ok;
}

void SetThreadBackground() {
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_IDLE);
}

uint64_t NowNs() {
  static const uint64_t frequency = CounterFrequency();
  LARGE_INTEGER counter;
  QueryPerformanceCounter(&counter);
  const uint64_t ticks = static_cast<uint64_t>(counter.QuadPart);
  return ticks / frequency * 1000000000u +
         ticks % frequency * 1000000000u / frequency;
}

void SleepUntilNs(uint64_t time_ns) {
  if (SleepHighResolution(time_ns)) return;
  while (NowNs() < time_ns) Sleep(1);
}

const std::vector<Timer>& Timers() {
  // Never destroyed, so that it can be used at any time.
  static const auto& timers = *new std::vector<Timer>{
      {"hires", SleepHighResolution},
      {"waitable", SleepWaitable},
      {"sleep", SleepMilliseconds},
      {"hybrid", SleepThenSpin},
      {"spin", SpinUntil},
  };
  return timers;
}

void SetTimeout(unsigned seconds) {
  g_deadline = NowNs() + uint64_t{seconds} * 1000000000u;
}

// ---- Shared memory ----

struct SharedMemory::Impl {
  ~Impl() {
    if (data) UnmapViewOfFile(data);
    if (section) CloseHandle(section);
  }

  HANDLE section = nullptr;
  void* data = nullptr;
};

std::optional<SharedMemory> SharedMemory::Create(const std::string& name,
                                                 size_t size, bool create) {
  auto impl = std::make_unique<Impl>();
  const std::string local_name = LocalName(name);
  impl->section =
      create
          ? CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                               static_cast<DWORD>(size), local_name.c_str())
          : OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, local_name.c_str());
  if (impl->section) {
    impl->data = MapViewOfFile(impl->section, FILE_MAP_ALL_ACCESS, 0, 0, size);
  }
  if (!impl->data) {
    LogLastError("shared memory");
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
    if (handle) CloseHandle(handle);
  }

  HANDLE handle = nullptr;
};

std::optional<Semaphore> Semaphore::Create(const std::string& name,
                                           bool create) {
  auto impl = std::make_unique<Impl>();
  const std::string local_name = LocalName(name);
  impl->handle =
      create ? CreateSemaphoreA(nullptr, 0, 1000, local_name.c_str())
             : OpenSemaphoreA(SEMAPHORE_ALL_ACCESS, FALSE, local_name.c_str());
  if (!impl->handle) {
    LogLastError("semaphore");
    return std::nullopt;
  }
  return Semaphore(std::move(impl));
}

Semaphore::Semaphore(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
Semaphore::Semaphore(Semaphore&&) noexcept = default;
Semaphore& Semaphore::operator=(Semaphore&&) noexcept = default;
Semaphore::~Semaphore() = default;

bool Semaphore::Post() { return ReleaseSemaphore(impl_->handle, 1, nullptr); }

bool Semaphore::Wait() {
  const uint64_t now = NowNs();
  const DWORD timeout_ms =
      now < g_deadline ? static_cast<DWORD>((g_deadline - now) / 1000000u) : 0;
  return WaitForSingleObject(impl_->handle, timeout_ms) == WAIT_OBJECT_0;
}

// ---- Threads and processes ----

struct Thread::Impl {
  ~Impl() {
    if (!handle) return;
    WaitForSingleObject(handle, INFINITE);
    CloseHandle(handle);
  }

  std::function<void()> function;
  HANDLE handle = nullptr;
};

namespace {

DWORD WINAPI RunFunction(LPVOID function) {
  (*static_cast<std::function<void()>*>(function))();
  return 0;
}

}  // namespace

std::optional<Thread> Thread::Create(std::function<void()> function) {
  std::unique_ptr<Impl> impl(new Impl{std::move(function)});
  impl->handle =
      CreateThread(nullptr, 0, RunFunction, &impl->function, 0, nullptr);
  if (!impl->handle) {
    LogLastError("CreateThread");
    return std::nullopt;
  }
  return Thread(std::move(impl));
}

Thread::Thread(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
Thread::Thread(Thread&&) noexcept = default;
Thread& Thread::operator=(Thread&&) noexcept = default;
Thread::~Thread() = default;

struct Process::Impl {
  ~Impl() {
    WaitForSingleObject(handle, INFINITE);
    CloseHandle(handle);
  }

  HANDLE handle;
};

std::optional<Process> Process::Create(const std::vector<std::string>& args) {
  char path[MAX_PATH];
  GetModuleFileNameA(nullptr, path, sizeof(path));
  std::string command = "ipcbench";
  for (size_t i = 1; i < args.size(); i++) command += " " + args[i];
  STARTUPINFOA startup{};
  startup.cb = sizeof(startup);
  PROCESS_INFORMATION info;
  if (!CreateProcessA(path, command.data(), nullptr, nullptr, FALSE, 0, nullptr,
                      nullptr, &startup, &info)) {
    LogLastError("CreateProcess");
    return std::nullopt;
  }
  CloseHandle(info.hThread);
  return Process(std::unique_ptr<Impl>(new Impl{info.hProcess}));
}

Process::Process(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
Process::Process(Process&&) noexcept = default;
Process& Process::operator=(Process&&) noexcept = default;
Process::~Process() = default;

bool Process::HasExited() {
  return WaitForSingleObject(impl_->handle, 0) == WAIT_OBJECT_0;
}

int Process::Wait() {
  DWORD exit_code = 1;
  WaitForSingleObject(impl_->handle, INFINITE);
  GetExitCodeProcess(impl_->handle, &exit_code);
  return static_cast<int>(exit_code);
}

}  // namespace ipcbench::plat
