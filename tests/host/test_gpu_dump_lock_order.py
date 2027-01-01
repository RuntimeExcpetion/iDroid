# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify Host::dump() holds each diagnostic lock independently without nesting."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
SOURCE = (ROOT / 'gpu/host/gpu-host.cpp').read_text()


def method(source):
    start = source.index('  void dump() {')
    opening = source.index('{', start)
    depth, end = 1, opening + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


PREAMBLE = r"""
#include <atomic>
#include <cassert>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct TrackedMutex {
  std::mutex mutex;
  const char* name;
  explicit TrackedMutex(const char* n) : name(n) {}
  static inline thread_local std::vector<const char*> held;
  static inline std::atomic<int> nested_locks{0};
  void lock() {
    if (!held.empty()) nested_locks.fetch_add(1, std::memory_order_relaxed);
    mutex.lock();
    held.push_back(name);
  }
  void unlock() {
    assert(!held.empty() && held.back() == name);
    held.pop_back();
    mutex.unlock();
  }
};

struct EventPort { bool exported = true; uint64_t display_obj = 1, value = 2; };
struct Waiter { uint32_t sent_type = 1, type = 2; };
struct Surface {
  uint64_t offset = 0x1000, length = 4096, ram_offset = 0x2000, cpu_gen = 3;
  std::map<uint64_t, int> holds{{1, 1}};
  bool making = false, releasing = false, idle = false, deferred = false, written = false;
  std::vector<int> writes;
};
struct Queue {
  struct { uint64_t obj_id = 1, submit_offset = 0, complete_offset = 0; uint32_t submit_data_size = 0, complete_data_size = 0; } create;
  uint64_t last_producer = 0;
};
struct Client {
  std::string name = "test";
  uint32_t context = 1;
  std::vector<Queue> queues;
  int calls = 0;
  uint64_t wakes = 0;
  std::atomic<bool> closed{false};
};

static constexpr uint64_t kProducer = 0, kConsumer = 0, kConsumerIdle = 0, kArmed = 0;
static uint64_t load64(volatile uint8_t*) { return 0; }
static uint32_t load32(volatile uint8_t*) { return 0; }
static void say(const char*, ...) {}

struct Host {
  struct PoolPiece { uint64_t length = 4096; };
  TrackedMutex irq_lock_{"irq_lock_"}, lock_{"lock_"}, present_lock_{"present_lock_"},
      surface_lock_{"surface_lock_"}, pool_lock_{"pool_lock_"};
  uint64_t raised_ = 7;
  uint32_t display_context_ = 1;
  uint64_t display_queue_ = 2;
  std::map<uint64_t, EventPort> events_{{1, {}}};
  std::map<uint64_t, Waiter> waiters_{{1, {}}};
  std::map<uint64_t, uint32_t> presents_{{1, 9}};
  std::map<uint32_t, Surface> surfaces_{{9, {}}};
  std::map<uint64_t, Client*> clients_;
  Client client_;
  uint8_t ring_[64]{};
  volatile uint8_t* region_ = ring_;
  uint64_t surface_serials_ = 1, surface_locks_ = 2, surface_downloads_ = 3;
  uint64_t surface_polls_ = 4, surface_checks_ = 5, surface_deferred_ = 6;
  uint64_t surface_deferred_made_ = 1, surface_deferred_attached_ = 2,
      surface_idle_hits_ = 3, surface_unheld_releases_ = 4;
  std::map<uint64_t, PoolPiece> pool_pieces_{{1, {}}};
  uint64_t pool_len_ = 8192;
  Host() {
    client_.queues.push_back(Queue{});
    clients_[1] = &client_;
  }
  volatile uint8_t* ring0_submit() { return ring_; }
  volatile uint8_t* ring0_complete() { return ring_; }
  std::string records(volatile uint8_t*, uint64_t) { return {}; }
"""

TESTS = r"""
};

int main() {
  Host h;
  h.dump();
  assert(TrackedMutex::held.empty());
  if (TrackedMutex::nested_locks.load() != 0) {
    fprintf(stderr, "nested_locks=%d\n", TrackedMutex::nested_locks.load());
    return 1;
  }
  // Concurrent exercise matching post_present() lock order: present_lock_ -> surface_lock_ -> lock_.
  std::atomic<bool> stop{false};
  std::thread presenter([&] {
    for (int i = 0; i < 2000 && !stop.load(std::memory_order_relaxed); ++i) {
      std::lock_guard<TrackedMutex> p(h.present_lock_);
      std::lock_guard<TrackedMutex> s(h.surface_lock_);
      std::lock_guard<TrackedMutex> l(h.lock_);
    }
  });
  for (int i = 0; i < 2000; ++i) h.dump();
  stop.store(true, std::memory_order_relaxed);
  presenter.join();
  assert(TrackedMutex::held.empty());
  return 0;
}
"""


class DumpLockOrder(unittest.TestCase):
    def run_harness(self, source, negative=False):
        # Observe lock ownership, keeping the extracted method's locking structure intact.
        tests = TESTS
        if negative:
            tests = tests.replace('for (int i = 0; i < 2000 && !stop', 'for (int i = 0; i < 0 && !stop', 1)
            tests = tests.replace('for (int i = 0; i < 2000; ++i) h.dump();', 'h.dump();', 1)
        code = PREAMBLE + method(source).replace('std::mutex', 'TrackedMutex') + tests
        with tempfile.TemporaryDirectory() as temporary:
            binary = str(Path(temporary) / 'dump-lock-order')
            subprocess.run([os.environ.get('CXX', 'c++'), '-x', 'c++', '-std=c++17',
                            '-O1', '-UNDEBUG', '-pthread', '-Wall', '-Wextra', '-Werror',
                            '-', '-o', binary], input=code, text=True,
                           check=True, timeout=60)
            result = subprocess.run([binary], stdout=subprocess.PIPE,
                                    stderr=subprocess.STDOUT, text=True, timeout=10)
            if negative:
                self.assertNotEqual(result.returncode, 0, result.stdout)
                self.assertIn('nested_locks=', result.stdout)
            else:
                self.assertEqual(result.returncode, 0, result.stdout)

    def test_dump_never_nests_locks(self):
        self.run_harness(SOURCE)

    def test_nested_present_and_surface_locks_are_detected(self):
        buggy = SOURCE.replace(
            '      for (const auto& [seqno, w] : waiters_)\n'
            '        say("  control message %llu (type %u) waits for its answer (type %u)", (unsigned long long)seqno,\n'
            '            w.sent_type, w.type);\n'
            '    }\n'
            '    {\n'
            '      std::lock_guard<std::mutex> presents(present_lock_);',
            '      for (const auto& [seqno, w] : waiters_)\n'
            '        say("  control message %llu (type %u) waits for its answer (type %u)", (unsigned long long)seqno,\n'
            '            w.sent_type, w.type);\n'
            '      std::lock_guard<std::mutex> presents(present_lock_);',
            1,
        )
        self.assertNotEqual(buggy, SOURCE)
        self.run_harness(buggy, negative=True)


if __name__ == '__main__':
    unittest.main()
