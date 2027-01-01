// SPDX-License-Identifier: GPL-3.0-or-later

// The backlight's level kept across a restart (kernel/backlight.h).
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>

#include <sys/stat.h>

#include "../../kernel/backlight.h"

using namespace idroid::backlight;

namespace {

int g_fails;

void check(bool ok, const char* what) {
  printf("  %-60s %s\n", what, ok ? "ok" : "FAIL");
  if (!ok) ++g_fails;
}

}  // namespace

int main() {
  Level l{};
  check(level_of(35.25, 0.5, &l) && l == Level{35250, 32768}, "a level in the driver's units");
  check(level_of(500, 1, &l) && l == Level{500000, 65536}, "full brightness");
  check(level_of(2, 0, &l) && l == Level{2000, 0}, "the slider at its end, the panel still lit");
  check(!level_of(0, 0.5, &l), "a dark panel is no level");
  check(!level_of(NAN, 0.5, &l) && !level_of(35, NAN, &l), "NaN rejected");
  check(!level_of(-1, 0.5, &l) && !level_of(35, -0.1, &l), "negative rejected");
  check(!level_of(1e9, 0.5, &l) && !level_of(35, 1.5, &l), "out of range rejected");

  const char* tmp = getenv("TMPDIR");
  if (!tmp || !*tmp) tmp = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
  std::string dir = std::string(tmp) + "/backlighttestXXXXXX";
  const char* d = mkdtemp(dir.data());
  if (!d) return perror("mkdtemp"), 1;
  const std::string file = std::string(d) + "/backlight";
  check(!kept(file.c_str(), &l), "nothing kept yet");
  check(keep(file.c_str(), {35250, 9000}) && kept(file.c_str(), &l) && l == Level{35250, 9000}, "kept");
  check(keep(file.c_str(), {79000, 12000}) && kept(file.c_str(), &l) && l == Level{79000, 12000}, "replaced");
  check(keep(file.c_str(), {0, 12000}) && !kept(file.c_str(), &l), "a dark level is not used");
  check(keep(file.c_str(), {79000, 70000}) && !kept(file.c_str(), &l), "a brightness over 1.0 is not used");
  check(!truncate(file.c_str(), 5) && !kept(file.c_str(), &l), "a short file is not used");
  check(!keep((std::string(d) + "/none/backlight").c_str(), {1, 1}), "a file that cannot be made");
  unlink(file.c_str());

  const std::string later = std::string(d) + "/later";
  const std::string there = later + "/backlight";
  Keeper keeper;
  check(!keeper.keep(there.c_str(), {35250, 9000}), "a level that cannot be kept yet");
  check(!mkdir(later.c_str(), 0700) && keeper.keep(there.c_str(), {35250, 9000}) && kept(there.c_str(), &l) &&
            l == Level{35250, 9000},
        "the same level is tried again");
  check(!unlink(there.c_str()) && keeper.keep(there.c_str(), {35250, 9000}) && !kept(there.c_str(), &l),
        "a level already kept is not written again");
  rmdir(later.c_str());
  rmdir(d);

  printf("backlighttest: %s\n", g_fails ? "FAIL" : "PASS");
  return g_fails != 0;
}
