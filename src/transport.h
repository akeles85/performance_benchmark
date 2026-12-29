// The mechanisms under test. To add one, write a class with Send() and
// Receive() in transport.cc and give it a row in the table there.

#ifndef IPCBENCH_SRC_TRANSPORT_H_
#define IPCBENCH_SRC_TRANSPORT_H_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace ipcbench {

inline constexpr size_t kMaxMessageSize = 65536;

// What both sides see: ordinary memory between threads, shared memory between
// processes.
struct Region {
  std::atomic<uint32_t> ready{0};
  std::atomic<uint32_t> responder_real_time{0};
  // Laid out by the transport in use.
  alignas(128) unsigned char memory[2 * (kMaxMessageSize + 512)];
};
static_assert(std::atomic<uint32_t>::is_always_lock_free,
              "atomics must work between processes");

struct Endpoint {
  Region& shared;
  std::string name;  // Prefix for the names of system objects.
  size_t size;       // Bytes per message.
  bool create;       // Make the objects, and remove them at the end.
};

enum Direction : int { kRequest, kReply };

// Carries one request and one reply at a time. Send() and Receive() are the
// measured code, and the same whether the peer is a thread or a process.
class Transport {
 public:
  Transport() = default;
  Transport(const Transport&) = delete;
  Transport& operator=(const Transport&) = delete;
  virtual ~Transport() = default;

  // Both return false on timeout or error.
  virtual bool Send(Direction direction, uint32_t sequence,
                    const void* message) = 0;
  virtual bool Receive(Direction direction, uint32_t sequence,
                       void* message) = 0;
};

struct Mechanism {
  const char* name;
  bool inter_process;  // Works between processes, not only between threads.
  bool one_cpu;        // Works with both sides on one CPU.
  // Returns nullptr on failure. Is nullptr if this build does not have it.
  std::unique_ptr<Transport> (*open)(const Endpoint&);
  const char* needs;  // What it takes to have it.
};

const std::vector<Mechanism>& Mechanisms();

// Receive() gives up after this many seconds from now.
void SetTimeout(unsigned seconds);

}  // namespace ipcbench

#endif  // IPCBENCH_SRC_TRANSPORT_H_
