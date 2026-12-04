// SPDX-License-Identifier: MIT
// Linux read-mechanism probe; this is not the engine's storage backend.
#include <liburing.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <random>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <tuple>
#include <vector>
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {
void Check(bool ok, const char* message) {
  if (!ok) throw std::runtime_error(message);
}
void SysCheck(int result, const char* operation) {
  if (result < 0) throw std::system_error(-result, std::generic_category(), operation);
}
struct File {
  explicit File(int descriptor) : fd(descriptor) {
    if (fd < 0) throw std::system_error(errno, std::generic_category(), "open/pipe");
  }
  ~File() { ::close(fd); }
  File(const File&) = delete;
  File& operator=(const File&) = delete;
  int fd;
};
struct Buffer {
  explicit Buffer(std::size_t bytes) : data(nullptr, std::free) {
    void* raw = nullptr;
    SysCheck(-::posix_memalign(&raw, 64, std::max<std::size_t>(bytes, 64)), "posix_memalign");
    data.reset(static_cast<std::byte*>(raw));
    std::memset(data.get(), 0, bytes);  // Common first touch is outside measurement.
  }
  std::unique_ptr<std::byte, decltype(&std::free)> data;
};
class Ring {
 public:
  explicit Ring(unsigned depth) { SysCheck(io_uring_queue_init(depth, &ring_, 0), "ring setup"); }
  ~Ring() {
    // Buffers and file owners outlive this object, including exceptional exits.
    while (pending_) {
      io_uring_cqe* cqe = nullptr;
      const int result = io_uring_wait_cqe(&ring_, &cqe);
      if (result == -EINTR) continue;
      if (result < 0) std::terminate();
      io_uring_cqe_seen(&ring_, cqe);
      --pending_;
    }
    io_uring_queue_exit(&ring_);
  }
  Ring(const Ring&) = delete;
  Ring& operator=(const Ring&) = delete;
  void Read(int fd, uint64_t offset, void* data, unsigned bytes, uint64_t id) {
    auto* entry = Entry();
    io_uring_prep_read(entry, fd, data, bytes, offset);
    io_uring_sqe_set_data64(entry, id);
  }
  void Cancel(uint64_t target, uint64_t id) {
    auto* entry = Entry();
    io_uring_prep_cancel64(entry, target, 0);
    io_uring_sqe_set_data64(entry, id);
  }
  void Submit() {
    while (queued_) {
      const int result = io_uring_submit(&ring_);
      if (result == -EINTR) continue;
      SysCheck(result, "ring submit");
      Check(result > 0 && unsigned(result) <= queued_, "incomplete ring submission");
      queued_ -= result;
      pending_ += result;
    }
  }
  std::pair<uint64_t, int> Take() {
    Check(pending_ > 0, "completion without an accepted request");
    io_uring_cqe* cqe = nullptr;
    int result;
    do { result = io_uring_wait_cqe(&ring_, &cqe); } while (result == -EINTR);
    SysCheck(result, "ring completion");
    const auto response = std::pair{io_uring_cqe_get_data64(cqe), cqe->res};
    io_uring_cqe_seen(&ring_, cqe);
    --pending_;
    return response;
  }
 private:
  io_uring_sqe* Entry() {
    auto* entry = io_uring_get_sqe(&ring_);
    Check(entry != nullptr, "ring request bound exceeded");
    ++queued_;
    return entry;
  }
  io_uring ring_{};
  unsigned pending_ = 0, queued_ = 0;
};

std::size_t Read(int fd, uint64_t offset, void* data, std::size_t bytes) {
  std::size_t done = 0;
  while (done < bytes) {
    const auto result = ::pread(fd, static_cast<std::byte*>(data) + done, bytes - done, offset + done);
    if (result < 0) {
      if (errno == EINTR) continue;
      throw std::system_error(errno, std::generic_category(), "pread");
    }
    if (result == 0) break;
    done += result;
  }
  return done;
}

void SelfTest(int fd, const std::vector<std::byte>& oracle) {
  Check(oracle.size() > 176411, "capability fixture is too small");
  constexpr unsigned maximum = 176407;
  std::vector<Buffer> buffers;
  for (int i = 0; i < 6; ++i) buffers.emplace_back(maximum);
  Ring ring(3);
  const std::array<uint64_t, 6> offsets{4, 0, oracle.size() - 7, oracle.size() + 4, 0, 4};
  const std::array<unsigned, 6> sizes{16384, 160023, 64, 8, 8, maximum};
  const std::array<int, 6> expected{16384, 160023, 7, 0, -EBADF, maximum};
  // More than enough requests to wrap both rings repeatedly, without assuming CQ order.
  for (int repeat = 0; repeat < 17; ++repeat) {
    for (unsigned first = 0; first < 6; first += 3) {
      for (unsigned i = first; i < first + 3; ++i)
        ring.Read(i == 4 ? -1 : fd, offsets[i], buffers[i].data.get(), sizes[i], i);
      ring.Submit();
      std::array<bool, 3> seen{};
      for (int count = 0; count < 3; ++count) {
        auto [id, result] = ring.Take();
        Check(id >= first && id < first + 3 && !seen[id - first], "invalid/duplicate completion identity");
        seen[id - first] = true;
        Check(result == expected[id], "read/error completion disagrees");
        if (result > 0)
          Check(std::memcmp(buffers[id].data.get(), oracle.data() + offsets[id], result) == 0,
                "completed read bytes disagree");
      }
    }
  }
  std::array<std::byte, 8> from_pipe{}, from_file{};
  Ring ordered(2);
  int descriptors[2];
  Check(::pipe(descriptors) == 0, "pipe failed");
  // Closing the writer on an exception releases a pending pipe read before Ring drains.
  File reader(descriptors[0]), writer(descriptors[1]);
  ordered.Read(reader.fd, uint64_t(-1), from_pipe.data(), 1, 11);
  ordered.Read(fd, 0, from_file.data(), from_file.size(), 12);
  ordered.Submit();
  Check(ordered.Take() == std::pair<uint64_t, int>{12, 8}, "ready file read waits behind blocked pipe");
  Check(std::memcmp(from_file.data(), oracle.data(), 8) == 0, "out-of-order file bytes disagree");
  const std::byte value{73};
  Check(::write(writer.fd, &value, 1) == 1, "pipe write failed");
  Check(ordered.Take() == std::pair<uint64_t, int>{11, 1} && from_pipe[0] == value,
        "blocked pipe completion disagrees");
  ordered.Read(reader.fd, uint64_t(-1), from_pipe.data(), 1, 21);
  ordered.Submit();
  ordered.Cancel(21, 22);
  ordered.Submit();
  std::array<bool, 2> seen{};
  for (int i = 0; i < 2; ++i) {
    auto [id, result] = ordered.Take();
    Check((id == 21 || id == 22) && !seen[id - 21], "invalid cancellation completion identity");
    seen[id - 21] = true;
    Check(result == (id == 21 ? -ECANCELED : 0), "cancellation/drain disagrees");
  }
  std::cout << "{\"read_completions\":102,\"short_reads\":17,\"eof\":17,"
               "\"bad_fd\":17,\"out_of_order\":true,\"cancelled\":true,\"drained\":true}\n";
}

struct Request { uint64_t offset; unsigned bytes; };
double ProcessCPU() {
  rusage usage{};
  Check(::getrusage(RUSAGE_SELF, &usage) == 0, "getrusage failed");
  return usage.ru_utime.tv_sec + usage.ru_stime.tv_sec +
      (usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) * 1e-6;
}
void Measure(int fd, const std::vector<std::byte>& oracle, const std::vector<Request>& requests,
             unsigned depth, unsigned iterations, bool asynchronous, unsigned block) {
  unsigned maximum = 0;
  uint64_t bytes = 0;
  for (const auto& request : requests) { maximum = std::max(maximum, request.bytes); bytes += request.bytes; }
  std::vector<Buffer> buffers;
  for (unsigned i = 0; i < depth; ++i) buffers.emplace_back(maximum);
  std::optional<Ring> ring;
  if (asynchronous) ring.emplace(depth);
  auto run = [&](bool validate) {
    for (std::size_t first = 0; first < requests.size(); first += depth) {
      const auto count = std::min<std::size_t>(depth, requests.size() - first);
      if (ring) {
        for (std::size_t i = 0; i < count; ++i) {
          const auto& request = requests[first + i];
          ring->Read(fd, request.offset, buffers[i].data.get(), request.bytes, first + i);
        }
        ring->Submit();
      }
      std::array<bool, 8> seen{};
      for (std::size_t i = 0; i < count; ++i) {
        auto id = first + i;
        int completed;
        if (ring) std::tie(id, completed) = ring->Take();
        else completed = Read(fd, requests[id].offset, buffers[i].data.get(), requests[id].bytes);
        Check(id >= first && id < first + count && !seen[id - first], "invalid replay completion identity");
        seen[id - first] = true;
        const auto& request = requests[id];
        Check(completed == int(request.bytes), "incomplete replay read");
        if (validate)
          Check(std::memcmp(buffers[id - first].data.get(), oracle.data() + request.offset, request.bytes) == 0,
                "replay bytes disagree");
      }
    }
  };
  run(true);  // Validate every byte with common warmed input outside timing.
  const auto cpu = ProcessCPU();
  const auto start = std::chrono::steady_clock::now();
  for (unsigned i = 0; i < iterations; ++i) run(false);
  const auto wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  const auto used_cpu = ProcessCPU() - cpu;
  std::cout << "{\"block\":" << block << ",\"mode\":\"" << (asynchronous ? "uring" : "pread")
            << "\",\"depth\":" << depth << ",\"iterations\":" << iterations
            << ",\"requests_per_iteration\":" << requests.size() << ",\"bytes_per_iteration\":" << bytes
            << ",\"buffer_capacity\":" << uint64_t(depth) * std::max(maximum, 64U)
            << ",\"oracle_bytes\":" << oracle.size() << ",\"wall_seconds\":" << wall
            << ",\"process_cpu_seconds\":" << used_cpu << ",\"validated\":true}\n";
}
}  // namespace

int main(int argc, char** argv) {
  try {
    Check((argc == 3 && std::string_view(argv[1]) == "--self-test") ||
          (argc == 5 && std::string_view(argv[1]) == "--bench"),
          "usage: read_probe --self-test FILE | --bench FILE REQUESTS ITERATIONS");
    File file(::open(argv[2], O_RDONLY | O_CLOEXEC));
    struct stat stat{};
    Check(::fstat(file.fd, &stat) == 0 && stat.st_size > 0, "invalid fixture file");
    std::vector<std::byte> oracle(stat.st_size);
    Check(Read(file.fd, 0, oracle.data(), oracle.size()) == oracle.size(), "fixture changed during read");
    if (argc == 3) { SelfTest(file.fd, oracle); return 0; }
    std::ifstream input(argv[3]);
    std::vector<Request> requests;
    int64_t offset, bytes;
    while (input >> offset) {
      Check(bool(input >> bytes) && offset >= 0 && bytes > 0 && bytes <= std::numeric_limits<int>::max(),
            "invalid replay request");
      Check(uint64_t(offset) <= oracle.size() && uint64_t(bytes) <= oracle.size() - offset,
            "request exceeds fixture");
      requests.push_back({uint64_t(offset), unsigned(bytes)});
    }
    Check(input.eof() && !requests.empty(), "invalid/empty replay requests");
    std::size_t parsed = 0;
    const auto iterations = std::stoul(argv[4], &parsed);
    Check(parsed == std::strlen(argv[4]) && iterations > 0 && iterations <= 10000, "invalid iteration count");
    std::array<std::pair<unsigned, bool>, 6> cases{{{1, false}, {1, true}, {3, false},
                                                 {3, true}, {8, false}, {8, true}}};
    std::mt19937 random(2026110203);
    for (unsigned block = 0; block < 3; ++block) {
      std::shuffle(cases.begin(), cases.end(), random);
      for (auto [depth, asynchronous] : cases)
        Measure(file.fd, oracle, requests, depth, iterations, asynchronous, block);
    }
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
