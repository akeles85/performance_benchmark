// ipcbench - timer wake-up and intra-/inter-process message latency.
//
// Each case runs a requester and a responder, pinned to two CPUs or to the same
// one. Every period the requester wakes, sends a message and waits for the
// reply:
//
//   planned wake     actual wake   responder has it      reply received
//        |---- wake ----|---- oneway ----|                     |
//                       |---------------- rtt -----------------|
//        |------------------------ cycle ----------------------|
//
// A deadline miss is a cycle not finished within its period, whether it ran
// late or never started because an earlier one overran.

#include <atomic>
#include <cinttypes>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <iterator>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "src/hist.h"
#include "src/plat.h"
#include "src/transport.h"

namespace ipcbench {
namespace {

constexpr int kMaxLoad = 64;
constexpr int kRounds = 5;

// Bit masks, in the order of kScopeNames.
constexpr unsigned kScopeTimer = 1;
constexpr unsigned kScopeIntra = 2;
constexpr unsigned kScopeInter = 4;
constexpr unsigned kScopeBoth = kScopeIntra | kScopeInter;
constexpr const char* kScopeNames[] = {"timer", "intra", "inter"};

// With a CPU each, a message never causes an address space switch. On a shared
// CPU every message to another process does.
enum Placement : int { kSplit, kSame, kPlacementCount };
constexpr const char* kPlacementNames[] = {"split", "same"};

enum Metric : int { kWake, kOneWay, kRoundTrip, kCycle, kMetricCount };
constexpr const char* kMetricNames[] = {"wake", "oneway", "rtt", "cycle"};

struct alignas(128) Message {
  uint64_t receive_time;
  uint32_t sequence;
  uint32_t stop;
  unsigned char payload[kMaxMessageSize - 16];
};
static_assert(sizeof(Message) == kMaxMessageSize,
              "the header must be 16 bytes");
constexpr int64_t kMinMessageSize = offsetof(Message, payload);

// What one scope measured, over all rounds of a case.
struct Result {
  void Reset() {
    for (Histogram& histogram : histograms) histogram.Reset();
    misses = 0;
    skipped = 0;
    real_time = true;
  }

  Histogram histograms[kMetricCount];
  uint64_t misses = 0;
  uint64_t skipped = 0;
  bool real_time = true;
};

struct Bench {
  const char* self = nullptr;          // Path of this executable.
  const Mechanism* via = nullptr;      // nullptr = timer only.
  const plat::Timer* timer = nullptr;  // What wakes the requester.
  bool inter = false;
  int priority = 80;
  int requester_cpu = 1;
  int responder_cpu = 2;
  bool verbose = true;  // First round only, or every warning would repeat.
  size_t size = 0;
  unsigned duration = 10;  // Seconds per scope, over all rounds.
  uint64_t period_ns = 0;
  uint64_t warmup_ns = 0;
  uint64_t round_ns = 0;
  bool failed = false;

  Result results[2];  // Intra or timer, inter.
  Histogram round;    // Round trips of the current round.
  // One line per case, held back so that the comparison comes last.
  std::vector<std::string> comparison;
};

// ---- Measured code ----

// Answers until it is told to stop. Returns false if it gave up.
bool Respond(Transport& link, Region& region, int priority, int cpu,
             bool verbose) {
  static Message message;
  region.responder_real_time = plat::SetThreadRealTime(priority, cpu, verbose);
  region.ready.store(1, std::memory_order_release);
  for (uint32_t sequence = 1;; sequence++) {
    if (!link.Receive(kRequest, sequence, &message)) return false;
    const uint64_t now = plat::NowNs();
    if (message.sequence != sequence) return false;
    if (message.stop) return true;
    message.receive_time = now;
    if (!link.Send(kReply, sequence, &message)) return false;
  }
}

// `link` is nullptr if only the timer is measured.
void Request(Bench& bench, Transport* link) {
  static Message message;
  Result& result = bench.results[bench.inter];
  const uint64_t period = bench.period_ns;
  uint32_t sequence = 0;

  memset(&message, 0xA5, sizeof(message));
  if (!plat::SetThreadRealTime(bench.priority, bench.requester_cpu,
                               bench.verbose)) {
    result.real_time = false;
  }
  if (period && bench.timer->start && !bench.timer->start(period)) {
    bench.failed = true;
    return;
  }

  uint64_t next = plat::NowNs() + 10000000u;
  if (!bench.timer->sleep_until(next)) {
    bench.failed = true;
    return;
  }
  const uint64_t begin = next + bench.warmup_ns;
  const uint64_t end = begin + bench.round_ns;

  while (next < end) {
    if (period && !bench.timer->sleep_until(next)) {
      bench.failed = true;
      return;
    }
    const uint64_t start = plat::NowNs();
    uint64_t done = start;
    if (!period) next = start;
    sequence++;
    if (link) {
      message.sequence = sequence;
      message.stop = 0;
      if (!link->Send(kRequest, sequence, &message) ||
          !link->Receive(kReply, sequence, &message) ||
          message.sequence != sequence) {
        bench.failed = true;
        return;
      }
      done = plat::NowNs();
    }
    if (next >= begin) {
      if (period) {
        result.histograms[kWake].Add(start > next ? start - next : 0);
      }
      if (link) {
        result.histograms[kOneWay].Add(
            message.receive_time > start ? message.receive_time - start : 0);
        result.histograms[kRoundTrip].Add(done - start);
        bench.round.Add(done - start);
        if (period) {
          result.histograms[kCycle].Add(done > next ? done - next : 0);
        }
      }
      if (period && done > next + period) result.misses++;
    }
    if (period) {
      // Cycles whose whole period has already gone by never start.
      for (next += period; next + period <= done; next += period) {
        if (next >= begin && next < end) {
          result.skipped++;
          result.misses++;
        }
      }
    }
  }
  if (link) {
    message.sequence = ++sequence;
    message.stop = 1;
    if (!link->Send(kRequest, sequence, &message)) bench.failed = true;
  }
}

// Threads that keep copying memory, below everything measured.
class BackgroundLoad {
 public:
  BackgroundLoad() = default;
  BackgroundLoad(const BackgroundLoad&) = delete;
  BackgroundLoad& operator=(const BackgroundLoad&) = delete;
  // Destroying threads_ then waits for them.
  ~BackgroundLoad() { stop_ = true; }

  // Returns false if the system refuses a thread.
  bool Start(int thread_count) {
    for (int i = 0; i < thread_count; i++) {
      auto thread = plat::Thread::Create([this] { CopyMemory(); });
      if (!thread) return false;
      threads_.push_back(*std::move(thread));
    }
    return true;
  }

 private:
  void CopyMemory() {
    constexpr size_t kBytes = 4 << 20;
    plat::SetThreadBackground();
    std::vector<char> buffer(2 * kBytes, 1);
    while (!stop_.load(std::memory_order_relaxed)) {
      memcpy(buffer.data(), buffer.data() + kBytes, kBytes);
      // The copy counts as used.
      __asm__ __volatile__("" : : "r"(buffer.data()) : "memory");
    }
  }

  std::atomic<bool> stop_{false};
  std::vector<plat::Thread> threads_;
};

// ---- One case ----

// Runs the requester against a peer that is starting up. Returns when it is
// done. `peer` is nullptr if the peer is a thread.
void RunRequester(Bench& bench, Region& region, Transport& link,
                  plat::Process* peer) {
  const uint64_t limit = plat::NowNs() + 5000000000u;
  while (!region.ready.load(std::memory_order_acquire)) {
    const bool gone = peer && peer->HasExited();
    if (gone || plat::NowNs() > limit) {
      fprintf(stderr, "responder %s\n",
              gone ? "exited during start-up" : "not ready after 5 s");
      bench.failed = true;
      return;
    }
    plat::SleepUntilNs(plat::NowNs() + 1000000u);
  }
  const auto requester = plat::Thread::Create([&] { Request(bench, &link); });
  if (!requester) bench.failed = true;
}

// Runs one scope for one round and adds to its result. Returns false on
// failure.
bool RunRound(Bench& bench) {
  static unsigned next_id;
  alignas(Region) static unsigned char local[sizeof(Region)];

  bench.round.Reset();
  bench.failed = false;
  bench.warmup_ns =
      bench.period_ns > 10000000u ? 10 * bench.period_ns : 100000000u;
  const unsigned timeout =
      static_cast<unsigned>((bench.warmup_ns + bench.round_ns) / 1000000000u) +
      15;
  SetTimeout(timeout);

  if (!bench.via) {
    auto thread = plat::Thread::Create([&] { Request(bench, nullptr); });
    if (!thread) return false;
    thread.reset();  // Waits for it.
    return !bench.failed;
  }

  const std::string name =
      "/ipcbench_" + std::to_string(plat::Pid() * 100u + next_id++ % 100u);
  std::optional<plat::SharedMemory> shared_memory;
  if (bench.inter) {
    shared_memory =
        plat::SharedMemory::Create(name + "_shm", sizeof(Region), true);
    if (!shared_memory) return false;
  }
  Region& region =
      *new (shared_memory ? shared_memory->data() : local) Region();
  const std::unique_ptr<Transport> link =
      bench.via->open({region, name, bench.size, true});
  if (!link) return false;

  std::optional<plat::Process> peer_process;
  std::optional<plat::Thread> peer_thread;
  if (bench.inter) {
    peer_process = plat::Process::Create(
        {bench.self, "--responder", name, bench.via->name,
         std::to_string(bench.size), std::to_string(bench.priority),
         std::to_string(bench.responder_cpu), std::to_string(timeout),
         std::to_string(bench.verbose)});
    if (!peer_process) return false;
  } else {
    peer_thread = plat::Thread::Create([&] {
      if (Respond(*link, region, bench.priority, bench.responder_cpu,
                  bench.verbose)) {
        return;
      }
      fprintf(stderr, "responder thread stopped early\n");
    });
    if (!peer_thread) return false;
  }

  RunRequester(bench, region, *link, peer_process ? &*peer_process : nullptr);
  peer_thread.reset();  // Waits for it.
  if (peer_process && peer_process->Wait() != 0) bench.failed = true;
  if (!bench.failed && !region.responder_real_time) {
    bench.results[bench.inter].real_time = false;
  }
  return !bench.failed;
}

// The responder process. RunRound() puts its arguments together.
int RunResponder(char** args) {
  const std::string name = args[0];
  const Mechanism* via = nullptr;
  for (const Mechanism& mechanism : Mechanisms()) {
    if (strcmp(mechanism.name, args[1]) == 0) via = &mechanism;
  }
  if (!via || !via->open) return 1;

  plat::InitProcess(false);  // The parent has already reported these.
  SetTimeout(static_cast<unsigned>(atoi(args[5])));
  const auto shared_memory =
      plat::SharedMemory::Create(name + "_shm", sizeof(Region), false);
  if (!shared_memory) return 1;
  Region& region = *static_cast<Region*>(shared_memory->data());
  const std::unique_ptr<Transport> link =
      via->open({region, name, static_cast<size_t>(atoi(args[2])), false});
  if (!link) return 1;
  const bool ok =
      Respond(*link, region, atoi(args[3]), atoi(args[4]), atoi(args[6]) != 0);
  return ok ? 0 : 1;
}

// ---- Reporting ----

double ToUs(uint64_t ns) { return static_cast<double>(ns) / 1000.0; }

const char* ViaText(const Bench& bench) {
  return bench.via ? bench.via->name : bench.timer->name;
}

const char* ScopeText(const Bench& bench) {
  if (!bench.via) return "timer";
  return bench.inter ? "inter" : "intra";
}

// Empty if it does not stay on one CPU.
std::string RequesterCpuText(const Bench& bench) {
  const bool fixed = bench.via || bench.timer->keeps_cpu;
  return fixed ? std::to_string(bench.requester_cpu) : "";
}

// Empty for the timer, which has no responder.
std::string ResponderCpuText(const Bench& bench) {
  return bench.via ? std::to_string(bench.responder_cpu) : "";
}

// "1,2", or "1" for the timer. "any" if it does not stay on one CPU.
std::string CpuText(const Bench& bench) {
  if (!bench.via && !bench.timer->keeps_cpu) return "any";
  return std::to_string(bench.requester_cpu) + (bench.via ? "," : "") +
         ResponderCpuText(bench);
}

// `csv` may be nullptr.
void Report(const Bench& bench, int load, FILE* csv) {
  const Result& result = bench.results[bench.inter];
  for (int metric = 0; metric < kMetricCount; metric++) {
    const Histogram& histogram = result.histograms[metric];
    if (!histogram.count()) continue;
    // Wake is the timer's result; for messages it is in the CSV only.
    if (metric != kWake || !bench.via) {
      printf("%7.0f %-6s %-5s %-9s %6u %-7s %9.2f %9.2f %9.2f %9.2f %7" PRIu64
             "%s\n",
             ToUs(bench.period_ns), ScopeText(bench), CpuText(bench).c_str(),
             ViaText(bench), static_cast<unsigned>(bench.size),
             kMetricNames[metric], ToUs(histogram.Percentile(50)),
             ToUs(histogram.Percentile(99)), ToUs(histogram.Percentile(99.9)),
             ToUs(histogram.max()), result.misses,
             result.real_time ? "" : "  NOT-RT");
    }
    if (csv) {
      fprintf(csv,
              "%s,%.0f,%s,%s,%u,%s,%s,%s,%d,%d,%" PRIu64 ",%" PRIu64
              ",%.0f,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64
              ",%" PRIu64 ",%" PRIu64 "\n",
              plat::Name(), ToUs(bench.period_ns), ScopeText(bench),
              ViaText(bench), static_cast<unsigned>(bench.size),
              RequesterCpuText(bench).c_str(), ResponderCpuText(bench).c_str(),
              kMetricNames[metric], load, result.real_time, histogram.count(),
              histogram.min(), histogram.Mean(), histogram.Percentile(50),
              histogram.Percentile(99), histogram.Percentile(99.9),
              histogram.Percentile(99.99), histogram.max(), result.misses,
              result.skipped);
    }
  }
  fflush(stdout);
  if (csv) fflush(csv);
}

// `low` and `high` are the range of inter minus intra, in microseconds. Without
// inter, the columns that need it show a dash.
std::string ComparisonText(const Bench& bench, bool has_inter, double low,
                           double high) {
  const Result& intra = bench.results[0];
  const Result& inter = bench.results[1];
  const Histogram& intra_rtt = intra.histograms[kRoundTrip];
  const Histogram& inter_rtt = inter.histograms[kRoundTrip];
  char line[192];
  char p50[16] = "-";
  char difference[32] = "-";
  char max[16] = "-";
  if (has_inter) {
    snprintf(p50, sizeof(p50), "%.2f", ToUs(inter_rtt.Percentile(50)));
    snprintf(difference, sizeof(difference), "%+.2f .. %+7.2f", low, high);
    snprintf(max, sizeof(max), "%.2f", ToUs(inter_rtt.max()));
  }
  snprintf(line, sizeof(line),
           "%7.0f %-5s %-9s %6u %10.2f %10s %20s %10.2f %10s%s",
           ToUs(bench.period_ns), CpuText(bench).c_str(), ViaText(bench),
           static_cast<unsigned>(bench.size), ToUs(intra_rtt.Percentile(50)),
           p50, difference, ToUs(intra_rtt.max()), max,
           intra.real_time && inter.real_time ? "" : "  NOT-RT");
  return line;
}

// Runs one case in each selected scope that it supports and returns how many
// failed. Intra and inter take turns in rounds, so that drift hits both alike
// and the spread of the difference between them shows how far it can be
// trusted.
int RunCase(Bench& bench, unsigned scopes, int load, FILE* csv) {
  const bool compare = (scopes & kScopeBoth) == kScopeBoth;
  if (bench.via && !bench.via->inter_process) scopes &= ~kScopeInter;
  const bool both = (scopes & kScopeBoth) == kScopeBoth;
  const int rounds = both ? kRounds : 1;
  bool failed[2] = {false, false};
  double low = 0;
  double high = 0;

  bench.round_ns =
      uint64_t{bench.duration} * 1000000000u / static_cast<unsigned>(rounds);
  for (Result& result : bench.results) result.Reset();
  for (int round = 0; round < rounds; round++) {
    double p50[2] = {0, 0};
    for (int turn = 0; turn < 2; turn++) {
      const int i = turn ^ (round & 1);  // Swap who goes first.
      if (!(scopes & (kScopeIntra << i)) || failed[i]) continue;
      bench.inter = i != 0;
      bench.verbose = round == 0;
      failed[i] = !RunRound(bench);
      p50[i] = ToUs(bench.round.Percentile(50));
    }
    const double difference = p50[1] - p50[0];
    if (round == 0 || difference < low) low = difference;
    if (round == 0 || difference > high) high = difference;
  }
  for (int i = 0; i < 2; i++) {
    if (!(scopes & (kScopeIntra << i))) continue;
    bench.inter = i != 0;
    if (failed[i]) {
      printf("%7.0f %-6s %-5s %-9s %6u FAILED\n", ToUs(bench.period_ns),
             ScopeText(bench), CpuText(bench).c_str(), ViaText(bench),
             static_cast<unsigned>(bench.size));
    } else {
      Report(bench, load, csv);
    }
  }
  if (compare && !failed[0] && !failed[1]) {
    bench.comparison.push_back(ComparisonText(bench, both, low, high));
  }
  return failed[0] + failed[1];
}

// ---- Command line ----

std::vector<std::string> MechanismNames() {
  std::vector<std::string> names;
  for (const Mechanism& mechanism : Mechanisms()) {
    names.push_back(mechanism.name);
  }
  return names;
}

std::vector<std::string> TimerNames() {
  std::vector<std::string> names;
  for (const plat::Timer& timer : plat::Timers()) names.push_back(timer.name);
  return names;
}

std::string Join(const std::vector<std::string>& names) {
  std::string text;
  for (const std::string& name : names) {
    if (!text.empty()) text += ",";
    text += name;
  }
  return text;
}

void PrintUsage() {
  printf(
      "usage: ipcbench [options]\n"
      "  --periods US,..     cycle times in microseconds; 0 = back to back "
      "(1000,5000)\n"
      "  --sizes BYTES,..    message sizes, 16..65536 (64,1024)\n"
      "  --transports T,..   %s (all)\n"
      "  --timers T,..       %s for scope timer (all);\n"
      "                      intra and inter always use the first\n"
      "  --scopes S,..       timer,intra,inter (all)\n"
      "  --duration S        seconds per case (10)\n"
      "  --prio N            SCHED_FIFO priority (80)\n"
      "  --cpus A,B          requester and responder CPU (1,2)\n"
      "  --placements P,..   split: responder on B; same: both on A, not for "
      "spin (all)\n"
      "  --load N            background memory-copy threads (0)\n"
      "  --csv FILE          write full results in nanoseconds\n",
      Join(MechanismNames()).c_str(), Join(TimerNames()).c_str());
}

// Returns an empty vector if any number is malformed or out of range.
std::vector<int64_t> ParseNumbers(const char* text, int64_t min, int64_t max) {
  std::vector<int64_t> numbers;
  while (true) {
    char* end;
    const int64_t number = strtoll(text, &end, 10);
    if (end == text || number < min || number > max || (*end && *end != ',')) {
      return {};
    }
    numbers.push_back(number);
    if (!*end) return numbers;
    text = end + 1;
  }
}

// Returns std::nullopt unless `text` is a single number in range.
std::optional<int> ParseNumber(const char* text, int min, int max) {
  const std::vector<int64_t> numbers = ParseNumbers(text, min, max);
  if (numbers.size() != 1) return std::nullopt;
  return static_cast<int>(numbers[0]);
}

// Returns a bit mask of the names present, 0 if any is unknown.
unsigned ParseNames(const char* text, const std::vector<std::string>& names) {
  unsigned mask = 0;
  while (*text) {
    const size_t length = strcspn(text, ",");
    const std::string name(text, length);
    size_t i = 0;
    while (i < names.size() && names[i] != name) i++;
    if (i == names.size()) return 0;
    mask |= 1u << i;
    text += length;
    if (*text == ',') text++;
  }
  return mask;
}

struct Options {
  std::vector<int64_t> periods = {1000, 5000};
  std::vector<int64_t> sizes = {64, 1024};
  std::vector<int64_t> cpus = {1, 2};
  unsigned transports = ~0u;
  unsigned timers = ~0u;
  unsigned scopes = kScopeTimer | kScopeBoth;
  unsigned placements = (1u << kPlacementCount) - 1;
  int duration = 10;
  int priority = 80;
  int load = 0;
  const char* csv_path = nullptr;
};

// Returns false if the option is unknown or its value is bad.
bool ParseOption(const std::string& option, const char* value,
                 Options& options) {
  const auto parse_number = [value](int min, int max, int& out) {
    const std::optional<int> number = ParseNumber(value, min, max);
    if (number) out = *number;
    return number.has_value();
  };
  if (option == "--periods") {
    options.periods = ParseNumbers(value, 0, 10000000);
    return !options.periods.empty();
  }
  if (option == "--sizes") {
    options.sizes = ParseNumbers(value, kMinMessageSize, kMaxMessageSize);
    return !options.sizes.empty();
  }
  if (option == "--cpus") {
    options.cpus = ParseNumbers(value, 0, 63);
    return options.cpus.size() == 2;
  }
  if (option == "--transports") {
    options.transports = ParseNames(value, MechanismNames());
    return options.transports != 0;
  }
  if (option == "--timers") {
    options.timers = ParseNames(value, TimerNames());
    return options.timers != 0;
  }
  if (option == "--scopes") {
    options.scopes =
        ParseNames(value, {std::begin(kScopeNames), std::end(kScopeNames)});
    return options.scopes != 0;
  }
  if (option == "--placements") {
    options.placements = ParseNames(
        value, {std::begin(kPlacementNames), std::end(kPlacementNames)});
    return options.placements != 0;
  }
  if (option == "--duration") return parse_number(1, 1000000, options.duration);
  if (option == "--prio") return parse_number(1, 255, options.priority);
  if (option == "--load") return parse_number(0, kMaxLoad, options.load);
  if (option == "--csv") {
    options.csv_path = value;
    return true;
  }
  return false;
}

// Local time with its distance from UTC.
std::string DateText() {
  const time_t now = time(nullptr);
  const tm local = *localtime(&now);
  tm utc = *gmtime(&now);
  utc.tm_isdst = local.tm_isdst;
  const int offset = static_cast<int>(difftime(now, mktime(&utc))) / 60;
  char date[32];
  char text[64];
  strftime(date, sizeof(date), "%Y-%m-%d %H:%M:%S", &local);
  snprintf(text, sizeof(text), "%s UTC%c%02d:%02d", date,
           offset < 0 ? '-' : '+', abs(offset) / 60, abs(offset) % 60);
  return text;
}

uint64_t ClockStepNs() {
  uint64_t previous = plat::NowNs();
  uint64_t step = UINT64_MAX;
  for (int i = 0; i < 50; i++) {
    uint64_t now;
    while ((now = plat::NowNs()) == previous) {
    }
    if (now - previous < step) step = now - previous;
    previous = now;
  }
  return step;
}

// What a reader of the results needs to know about how they were made, one
// "key: value" per entry.
std::vector<std::string> DescribeRun(const Bench& bench, const Options& options,
                                     uint64_t clock_step_ns, int argc,
                                     char** argv) {
  std::string arguments;
  for (int i = 1; i < argc; i++) {
    if (i > 1) arguments += " ";
    arguments += argv[i];
  }
  std::vector<std::string> lines = {
      "date: " + DateText(),
      std::string("platform: ") + plat::Name(),
  };
  std::vector<int> cpus = {bench.requester_cpu};
  if (options.cpus[1] != options.cpus[0]) {
    cpus.push_back(static_cast<int>(options.cpus[1]));
  }
  for (std::string& line : plat::Describe(cpus)) {
    lines.push_back(std::move(line));
  }
  lines.push_back("clock step: " + std::to_string(clock_step_ns) + " ns");
  lines.push_back("compiler: " __VERSION__ ", C++ " +
                  std::to_string(__cplusplus));
  lines.push_back("options: " +
                  (arguments.empty() ? std::string("defaults") : arguments));
  return lines;
}

void WarnAboutPlatform(uint64_t clock_step_ns) {
  if (clock_step_ns > 1000) {
    printf("WARNING: clock too coarse for message latency; see README\n");
  }
#if defined(__linux__) && !defined(__COBALT__)
  int runtime_us = -1;
  FILE* file = fopen("/proc/sys/kernel/sched_rt_runtime_us", "r");
  if (file) {
    if (fscanf(file, "%d", &runtime_us) != 1) runtime_us = -1;
    fclose(file);
  }
  if (runtime_us != -1) {
    printf(
        "WARNING: RT throttling is on; cases that keep a CPU busy ('spin', or "
        "period 0 on one CPU) may show ~50 ms stalls. Fix: sysctl "
        "kernel.sched_rt_runtime_us=-1\n");
  }
  file = fopen("/sys/kernel/realtime", "r");
  if (file) {
    fclose(file);
  } else {
    printf("NOTE: this kernel is not PREEMPT_RT\n");
  }
#endif
}

// Returns those that can run here with these options and says why it leaves one
// out.
std::vector<const Mechanism*> UsableMechanisms(const Options& options) {
  std::vector<const Mechanism*> usable;
  if (!(options.scopes & kScopeBoth)) return usable;
  const std::vector<Mechanism>& mechanisms = Mechanisms();
  for (size_t i = 0; i < mechanisms.size(); i++) {
    const Mechanism& mechanism = mechanisms[i];
    if (!(options.transports & (1u << i))) continue;
    if (!mechanism.open) {
      printf("NOTE: skipping %s, which needs %s\n", mechanism.name,
             mechanism.needs);
    } else if (!mechanism.one_cpu && !(options.placements & (1u << kSplit))) {
      printf("NOTE: skipping %s, which needs two CPUs\n", mechanism.name);
    } else if (!mechanism.inter_process && !(options.scopes & kScopeIntra)) {
      printf("NOTE: skipping %s, which works only between threads\n",
             mechanism.name);
    } else {
      usable.push_back(&mechanism);
    }
  }
  return usable;
}

// Tries the timer's start() on a thread of its own.
bool CanStart(const Bench& bench) {
  if (!bench.timer->start) return true;
  bool ok = false;
  auto thread = plat::Thread::Create([&] {
    plat::SetThreadRealTime(bench.priority, bench.requester_cpu, false);
    ok = bench.timer->start(bench.period_ns);
  });
  thread.reset();  // Waits for it.
  return ok;
}

// Runs all cases and returns how many failed.
int RunCases(Bench& bench, const Options& options,
             const std::vector<const Mechanism*>& mechanisms, FILE* csv) {
  int failures = 0;
  for (const int64_t period_us : options.periods) {
    bench.period_ns = static_cast<uint64_t>(period_us) * 1000u;
    if ((options.scopes & kScopeTimer) && period_us) {
      bench.via = nullptr;
      bench.size = 0;
      const std::vector<plat::Timer>& timers = plat::Timers();
      for (size_t i = 0; i < timers.size(); i++) {
        if (!(options.timers & (1u << i))) continue;
        bench.timer = &timers[i];
        if (!CanStart(bench)) {
          printf("NOTE: skipping timer %s, which the system refuses\n",
                 bench.timer->name);
          // Not a failure unless it was asked for.
          if (options.timers != ~0u) failures++;
          continue;
        }
        // Like intra: a thread of this process.
        failures += RunCase(bench, kScopeIntra, options.load, csv);
      }
    }
    bench.timer = &plat::Timers().front();
    for (const int64_t size : options.sizes) {
      for (const Mechanism* mechanism : mechanisms) {
        for (int placement = 0; placement < kPlacementCount; placement++) {
          if (!(options.placements & (1u << placement))) continue;
          if (placement == kSame && !mechanism->one_cpu) continue;
          bench.via = mechanism;
          bench.size = static_cast<size_t>(size);
          bench.responder_cpu =
              static_cast<int>(options.cpus[placement == kSame ? 0 : 1]);
          failures +=
              RunCase(bench, options.scopes & kScopeBoth, options.load, csv);
        }
      }
    }
  }
  return failures;
}

void PrintComparison(const Bench& bench) {
  if (bench.comparison.empty()) return;
  printf(
      "\nround trips compared; difference = inter - intra, lowest .. highest "
      "of %d rounds; - = works only between threads\n\n",
      kRounds);
  printf("%7s %-5s %-9s %6s %10s %10s %20s %10s %10s\n", "period", "cpus",
         "via", "bytes", "p50 intra", "p50 inter", "difference", "max intra",
         "max inter");
  for (const std::string& line : bench.comparison) puts(line.c_str());
}

int Run(int argc, char** argv) {
  if (argc == 9 && strcmp(argv[1], "--responder") == 0) {
    return RunResponder(argv + 2);
  }

  Options options;
  for (int i = 1; i < argc; i += 2) {
    const std::string option = argv[i];
    const char* value = i + 1 < argc ? argv[i + 1] : nullptr;
    if (option == "--help" || option == "-h") {
      PrintUsage();
      return 0;
    }
    if (!value || !ParseOption(option, value, options)) {
      fprintf(stderr, "bad option or value: %s %s\n", option.c_str(),
              value ? value : "");
      PrintUsage();
      return 2;
    }
  }
  if (options.cpus[0] == options.cpus[1]) options.placements &= ~(1u << kSplit);
  if (!options.placements) {
    fprintf(stderr, "--placements split needs two different --cpus\n");
    return 2;
  }

  // On the heap, because its histograms are too large for some stacks.
  const auto bench = std::make_unique<Bench>();
  bench->self = argv[0];
  bench->priority = options.priority;
  bench->duration = static_cast<unsigned>(options.duration);
  bench->requester_cpu = static_cast<int>(options.cpus[0]);

  FILE* csv = nullptr;
  if (options.csv_path) {
    csv = fopen(options.csv_path, "w");
    if (!csv) {
      perror(options.csv_path);
      return 2;
    }
  }

  plat::InitProcess(true);
  const uint64_t clock_step_ns = ClockStepNs();
  const std::vector<std::string> description =
      DescribeRun(*bench, options, clock_step_ns, argc, argv);
  for (const std::string& line : description) puts(line.c_str());
  WarnAboutPlatform(clock_step_ns);
  if (csv) {
    for (const std::string& line : description) {
      fprintf(csv, "# %s\n", line.c_str());
    }
    fprintf(csv,
            "platform,period_us,scope,transport,size,requester_cpu,"
            "responder_cpu,metric,load,rt_ok,count,min_ns,mean_ns,p50_ns,"
            "p99_ns,p99_9_ns,p99_99_ns,max_ns,deadline_misses,"
            "skipped_cycles\n");
  }

  const std::vector<const Mechanism*> mechanisms = UsableMechanisms(options);
  if (mechanisms.empty() && !(options.scopes & kScopeTimer)) {
    fprintf(stderr, "nothing left to measure\n");
    return 2;
  }
  BackgroundLoad background_load;
  if (!background_load.Start(options.load)) return 1;

  printf("%u s per case, %d load threads; times in microseconds\n\n",
         bench->duration, options.load);
  printf("%7s %-6s %-5s %-9s %6s %-7s %9s %9s %9s %9s %7s\n", "period", "scope",
         "cpus", "via", "bytes", "metric", "p50", "p99", "p99.9", "max",
         "misses");
  const int failures = RunCases(*bench, options, mechanisms, csv);
  PrintComparison(*bench);
  if (csv) fclose(csv);
  return failures ? 1 : 0;
}

}  // namespace
}  // namespace ipcbench

int main(int argc, char** argv) { return ipcbench::Run(argc, argv); }
