// SPDX-License-Identifier: GPL-3.0-or-later

// Who runs first while the system starts.
//
// launchd starts its daemons along with SpringBoard, and for the first minute they keep every
// CPU of a phone busy. SpringBoard's main thread then waits for its turn, and for the
// answers of a few servers that wait for theirs, for seconds at a time: the Home Screen is there
// and does not react. For that minute the daemons that only sync, index or analyze, whose work
// nothing on the screen waits for, share two efficiency CPUs, and the servers go first.
//
// Given every CPU then, those daemons fill them all for another minute or more, together, and a
// phone gets so hot that its fast CPUs run at half speed. So after the first minute each gets the
// efficiency CPUs only, after everybody else, until it is quiet by itself.
//
// It goes by name: what a daemon will do, and who will wait for it, is not known at its start.
// One that is missing from the lists runs as before.
#pragma once

#include <dirent.h>
#include <pthread.h>
#include <sched.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string_view>

#include "cpu_topo.h"

namespace idroid::start_order {

constexpr int64_t kStartMs = 60000;
constexpr int64_t kLateMs = 180000;    // a daemon that starts after the first minute, but before this, comes last as well
constexpr int64_t kLookMs = 5000;      // how often one looks whether it is quiet
constexpr int64_t kLongestMs = 600000;  // the end for those that never are

inline bool quiet(int64_t cpu_ms, int64_t wall_ms) { return cpu_ms * 50 < wall_ms; }  // under 2% of a CPU

inline std::atomic<int64_t>* began;  // coarse_ms() at the system's start, in the shared arena

inline int64_t coarse_ms() {
  struct timespec ts {};
  clock_gettime(CLOCK_MONOTONIC_COARSE, &ts);
  return int64_t{ts.tv_sec} * 1000 + ts.tv_nsec / 1000000;
}

inline int64_t left_ms(int64_t start, int64_t now, int64_t length = kStartMs) {
  const int64_t left = start + length - now;
  return left > 0 && left <= length ? left : 0;
}
inline int64_t left_ms(int64_t length = kStartMs) {
  return began ? left_ms(began->load(std::memory_order_relaxed), coarse_ms(), length) : 0;
}

enum class Part : uint8_t { kUsual = 0, kFirst, kLater, kLast };  // kLast: a kLater one after the first minute

inline Part part_of(std::string_view path) {
  // SpringBoard's main thread asks these, or needs them to start what it asks.
  static constexpr std::string_view kFirst[] = {
      "notifyd", "runningboardd", "cfprefsd", "backboardd", "lsd", "launchd",
      "biomed", "localizationswitcherd",  // backboardd waits for these
      "chronod",
  };
  // Not here: apsd, whose pushes and calls should come through at once, and geod: audiomxd asks
  // it before it answers anybody, and SpringBoard waits for that through liveactivitiesd.
  static constexpr std::string_view kLater[] = {
      "CallHistorySyncHelper", "IMDPersistenceAgent", "SafariBookmarksSyncAgent",
      "ScreenTimeAgent", "TrustedPeersHelper", "accountsd", "akd", "amsaccountsd",
      "appleaccountd", "appstored", "asd", "assistantd", "calaccessd", "cdpd", "cloudd",
      "cloudphotod", "contactsd", "contextstored", "coreduetd", "coreidvd", "corespeechd",
      "dataaccessd", "dmd", "duetexpertd", "eligibilityd", "facetimemessagestored",
      "fileproviderd", "financed", "findmydeviced", "findmylocated", "generativeexperiencesd",
      "healthd", "homed", "identityservicesd", "imagent", "itunesstored",
      "jetpackassetd", "linkd", "localspeechrecognition", "locationd", "mapssyncd",
      "mediaanalysisd", "mobileassetd", "mstreamd", "nsurlsessiond", "passd", "photoanalysisd",
      "rapportd", "remindd", "searchd", "searchpartyd", "sharingd", "siriactionsd", "sirittsd",
      "spaceattributiond", "storekitd", "syncdefaultsd",
  };
  if (path.empty() || path[0] != '/') return Part::kUsual;
  const std::string_view name = path.substr(path.rfind('/') + 1);
  for (std::string_view n : kFirst)
    if (name == n) return Part::kFirst;
  for (std::string_view n : kLater)
    if (name == n) return Part::kLater;
  return Part::kUsual;
}

// Two of the efficiency CPUs a thread may use, or none where there are no two or no others.
inline bool few_cpus(const cpu_topo::Info& topo, const cpu_set_t& allowed, cpu_set_t* few) {
  CPU_ZERO(few);
  if (!topo.heterogeneous) return false;
  for (int c = 0; c < topo.total && CPU_COUNT(few) < 2; ++c)
    if (CPU_ISSET(c, &topo.e_mask) && CPU_ISSET(c, &allowed)) CPU_SET(c, few);
  return CPU_COUNT(few) == 2;
}

struct Affinity {
  int (*get)(pid_t, size_t, cpu_set_t*) = sched_getaffinity;
  int (*set)(pid_t, size_t, const cpu_set_t*) = sched_setaffinity;
};

// Confines the calling thread, which the process's others inherit it from. Not where somebody
// chose CPUs for it (--p-cores, --e-cores): asking for every CPU tells that from the CPUs that
// Android withholds by itself (a cpuset, a CPU that is off), which it goes on withholding.
// `few` is what it was confined to, for release_thread().
inline bool confine(const cpu_topo::Info& topo, cpu_set_t* few, const Affinity& sys = {}) {
  cpu_set_t was, all, now;
  if (sys.get(0, sizeof was, &was) || !few_cpus(topo, was, few) ||
      sys.set(0, sizeof topo.all_mask, &topo.all_mask))
    return false;
  if (sys.get(0, sizeof all, &all) || !CPU_EQUAL(&all, &was)) {
    sys.set(0, sizeof was, &was);
    return false;
  }
  if (sys.set(0, sizeof *few, few)) return false;
  // One of the two may have been taken away meanwhile: a single CPU for them all is too few.
  if (!sys.get(0, sizeof now, &now) && CPU_EQUAL(&now, few)) return true;
  sys.set(0, sizeof topo.all_mask, &topo.all_mask);
  return false;
}

// Gives a thread the CPUs `to` if it is still confined to `few`; whether it was.
inline bool move_thread(const cpu_set_t& few, const cpu_set_t& to, pid_t tid, const Affinity& sys = {}) {
  cpu_set_t now, both;
  if (sys.get(tid, sizeof now, &now)) return false;
  CPU_AND(&both, &now, &few);  // (one of the two may be off)
  if (!CPU_EQUAL(&both, &now)) return false;
  return sys.set(tid, sizeof to, &to) == 0;
}
inline bool release_thread(const cpu_topo::Info& topo, const cpu_set_t& few, pid_t tid, const Affinity& sys = {}) {
  return move_thread(few, topo.all_mask, tid, sys);
}

// Every thread of the process. A confined one may start another meanwhile: again until none is.
inline void move_all(const cpu_set_t& few, const cpu_set_t& to) {
  if (CPU_EQUAL(&few, &to)) return;
  for (int pass = 0, found = 1; found && pass < 16; ++pass) {
    found = 0;
    DIR* tasks = opendir("/proc/self/task");
    if (!tasks) return;
    while (dirent* e = readdir(tasks)) {
      const int tid = atoi(e->d_name);
      if (tid > 0 && move_thread(few, to, tid)) ++found;
    }
    closedir(tasks);
  }
}

// The program starting in this process, on its first thread, before any other of its own.
void begin(const char* path);
// Before another program replaces this one in the same process, and before CPUs are chosen for it.
void end();
// In a fork's child: it is no daemon of these until it starts one.
void after_fork();
// Whether this process is one that goes first, and it is still the start.
bool goes_first();
// Whether it is one that goes after all others: it came later, and has not been quiet since.
bool goes_last();

}  // namespace idroid::start_order
