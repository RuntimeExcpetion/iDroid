// SPDX-License-Identifier: GPL-3.0-or-later
#import <Foundation/Foundation.h>
#include "clock_socket_io.h"
// Guest adapter for the built-in stopwatch apps. Selector names and signatures
// observed via Objective-C runtime introspection on 24B156 and 24S118.
// Both models use NSDate reference seconds for a running start. Normalize
// their opposite running/paused enums and preserve the destination identity.
#include <stdio.h>
#include <sys/stat.h>
#include <time.h>
@interface NSObject (AppClock)
+ (id)sharedApplication;
+ (id)sharedStopwatchModel;
- (id)connectedScenes;
- (id)windows;
- (id)rootViewController;
- (id)childViewControllers;
- (id)viewModel;
- (id)getStopwatch;
- (NSInteger)state;
- (double)offset;
- (NSArray<NSNumber *> *)laps;
- (void)setLaps:(NSArray<NSNumber *> *)laps;
- (void)setPreviousLapsTotalInterval:(double)t;
- (void)lapAtTime:(double)t;
- (void)lapLapTimer;
- (id)lapTableController;
- (void)updateStopwatch:(id)model;
- (double)currentTime;
- (double)startTotalTime;
- (double)elapsedTotalTime;
- (NSDate *)startDate;
- (void)startAtTime:(double)t;
- (void)stopAtTime:(double)t;
- (void)reset;
- (void)startLapTimer;
- (void)pauseLapTimer;
- (void)resumeLapTimer;
- (void)resetLapTimer;
- (void)setState:(NSInteger)x;
- (void)setStartDate:(NSDate *)x;
- (void)setOffset:(double)x;
- (void)setCurrentInterval:(double)x;

- (void)renderViewModel;
@end
static id findTimer(id node) {
  if ([node isKindOfClass:NSClassFromString(@"MTAStopwatchViewController")])
    return node;
  for (id child in [node childViewControllers]) {
    id found = findTimer(child);
    if (found)
      return found;
  }
  return nil;
}
static id timer(void) {
  for (id scene in [[NSClassFromString(@"UIApplication") sharedApplication]
           connectedScenes])
    if ([scene respondsToSelector:@selector(windows)])
      for (id win in [scene windows]) {
        id found = findTimer([win rootViewController]);
        if (found)
          return found;
      }
  return nil;
}
#include <errno.h>
#include <math.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#define SOCK_PATH "/private/var/tmp/idroid-native-clock.sock"
enum { Idle = 0, Paused, Running, ReadOnly = 3, Unavailable = 4, Conflict = 5 };
typedef struct {
  uint64_t magic, epoch, expected, state;
  double value, before, deadline;
  uint64_t previousCount, count;
  double laps[128];
} Packet;
_Static_assert(sizeof(Packet) == 72 + 128 * 8, "stopwatch packet");
static uint64_t epoch;
static Packet operate(Packet q) {
  Packet r = {.magic = q.magic, .epoch = epoch, .state = Unavailable};
  @try {
    id w = IDROID_WATCH
               ? [NSClassFromString(@"NTSStopwatchModel") sharedStopwatchModel]
               : nil;
    id c = w ? nil : timer(), vm = [c viewModel], p = [vm getStopwatch];
    if (!w && !p)
      return r;
    NSArray *laps = [(w ?: p) laps];
    if (laps.count > 128)
      return r;
    double completed = 0;
    for (NSNumber *lap in laps) {
      if (![lap isKindOfClass:[NSNumber class]])
        return r;
      r.laps[r.count++] = lap.doubleValue;
      completed += lap.doubleValue;
    }
    NSInteger s = w ? [w state] : [p state];
    if (s < 0 || s > 2)
      return r;
    r.state = w && s ? 3 - s : s;
    if (w)
      r.value =
          s == 1 ? [w startTotalTime] - [w elapsedTotalTime] : [w currentTime];
    else
      r.value = s == 2 ? [[p startDate] timeIntervalSinceReferenceDate] -
                             [p offset] - completed
                       : [p offset] + completed;
    if (q.state == ReadOnly)
      return r;
    double now = [NSDate timeIntervalSinceReferenceDate];
    double elapsed = q.state == Running ? now - q.value : q.value;
    // Require the exact observation, a live deadline and one legal edge.
    // A delayed main queue must never apply an expired command.
    if (q.epoch != epoch || q.expected != r.state || q.before != r.value ||
        q.previousCount != r.count || q.count > 128 ||
        (q.state == Idle && q.count) || !isfinite(q.deadline) ||
        q.deadline < now || q.deadline > now + 1 || q.state > Running ||
        !isfinite(elapsed) || elapsed < 0 || elapsed > 86400 ||
        (q.state == Idle && elapsed != 0)) {
      r.state = Conflict;
      return r;
    }
    NSMutableArray *times = [NSMutableArray arrayWithCapacity:q.count];
    double total = 0;
    for (size_t i = 0; i < q.count; i++) {
      if (!isfinite(q.laps[i]) || q.laps[i] < 0 ||
          (i < r.count && fabs(r.laps[i] - q.laps[i]) > 0.001)) {
        r.state = Conflict;
        return r;
      }
      total += q.laps[i];
      [times addObject:@(q.laps[i])];
    }
    if (total > elapsed + 0.001 || (q.state != Idle && q.count < r.count)) {
      r.state = Conflict;
      return r;
    }
    // Native watch lap times are absolute. The phone's interval and offset
    // are for the current lap only. Preserve previous laps on resume.
    if (w) {
      if (q.state == Idle) {
        if (r.state == Running)
          [w stopAtTime:now];
        [w reset];
      } else {
        double anchor = q.state == Running
                            ? q.value
                            : (r.state == Running ? r.value : now - elapsed);
        // A pause and resume can happen entirely between samples. Rebase
        // the open lap without discarding any completed splits.
        bool rebase = r.state == Running && q.state == Running &&
                      fabs(r.value - anchor) > 0.001;
        if (rebase)
          [w stopAtTime:r.value + completed];
        if (r.state != Running || rebase)
          [w startAtTime:anchor + [w elapsedTotalTime]];
        for (size_t i = r.count; i < q.count; i++) {
          completed += q.laps[i];
          [w lapAtTime:anchor + completed];
        }
        if (q.state == Paused)
          [w stopAtTime:anchor + elapsed];
      }
    } else {
      if (q.state == Idle) {
        if (r.state == Running)
          [c pauseLapTimer];
        [c resetLapTimer];
      } else {
        if (r.state == Idle)
          [c startLapTimer];
        else if (r.state == Paused && q.state == Running)
          [c resumeLapTimer];
        for (size_t i = r.count; i < q.count; i++)
          [c lapLapTimer];
        if (q.state == Paused && r.state != Paused)
          [c pauseLapTimer];
        id next = [[vm getStopwatch] mutableCopy];
        [next setState:(NSInteger)q.state];
        [next setLaps:times];
        [next setPreviousLapsTotalInterval:total];
        double current = fmax(0, elapsed - total);
        [next setOffset:q.state == Running ? 0 : current];
        [next setCurrentInterval:current];
        [next setStartDate:q.state == Running
                               ? [NSDate dateWithTimeIntervalSinceReferenceDate:
                                             q.value + total]
                               : nil];
        [vm updateStopwatch:next];
        // The local action records the delivery time. Replace that provisional
        // split in the table as well as in the underlying stopwatch model.
        if (q.count != r.count) {
          [[c lapTableController] setLaps:times];
          [[c lapTableController] setCurrentInterval:current];
        }
        [c renderViewModel];
      }
    }
    q.state = ReadOnly;
    return operate(q);
  } @catch (NSException *e) {
    r.state = Unavailable;
    return r;
  }
}
enum { kStopwatchTimeoutMs = 120000 };

static bool transfer(int fd, Packet *packet, bool sending) {
  return clock_socket_transfer_all(fd, packet, sizeof(*packet), sending,
                                   kStopwatchTimeoutMs);
}
static void serve(void) {
  int server = socket(AF_UNIX, SOCK_STREAM, 0);
  if (server < 0)
    return;
  struct sockaddr_un addr = {.sun_family = AF_UNIX, .sun_path = SOCK_PATH};
  unlink(SOCK_PATH);
  if (bind(server, (void *)&addr, sizeof(addr)) || chmod(SOCK_PATH, 0600) ||
      listen(server, 1)) {
    close(server);
    return;
  }
  for (;;) {
    int fd = accept(server, NULL, NULL);
    if (fd < 0) {
      if (errno == EINTR)
        continue;
      break;
    }
    int one = 1;
    struct timeval tv = {.tv_sec = kStopwatchTimeoutMs / 1000};
    if (!setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one)) &&
        !setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) &&
        !setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv))) {
      Packet q;
      while (transfer(fd, &q, false) && q.magic == 0x324e5453) {
        __block Packet result;
        dispatch_sync(dispatch_get_main_queue(), ^{
          @autoreleasepool {
            result = operate(q);
          }
        });
        if (!transfer(fd, &result, true))
          break;
      }
    }
    close(fd);
  }
  close(server);
}
__attribute__((constructor)) static void begin(void) {
  dispatch_async(dispatch_get_main_queue(), ^{
    NSString *expected =
        IDROID_WATCH ? @"com.apple.NanoStopwatch" : @"com.apple.mobiletimer";
    if (![[NSBundle mainBundle].bundleIdentifier isEqualToString:expected])
      return;
    do {
      arc4random_buf(&epoch, sizeof(epoch));
    } while (!epoch);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
      serve();
    });
  });
}
