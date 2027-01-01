// SPDX-License-Identifier: GPL-3.0-or-later
#import <Foundation/Foundation.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define CAMERA_ZOOM_DEVICE "/dev/idroid-camera-zoom"

// fwprep publishes separate Camera2 streams. A physical wide stream already
// starts at 1x, even when a separate ultra wide stream is available.
static BOOL separateWideStream(NSArray *devices) {
  BOOL wide = NO;
  for (NSDictionary *device in devices) {
    if ([device[@"uniqueName"] isEqual:@"Back Dual Wide Camera"]) return NO;
    if ([device[@"uniqueName"] isEqual:@"Back Camera"] && [device[@"iDroidStream"] isEqual:@5])
      wide = YES;
  }
  return wide;
}

// The ISP now handles zoom in cameracaptured for all capture clients. Keep
// CameraUI's D27 conversion fix, but never send both controls for one stream.
static BOOL providerHandlesZoom(NSArray *devices) {
  for (NSDictionary *device in devices) {
    if ([device[@"iDroidStream"] isEqual:@5] && [device[@"iDroidOpticalZoomMax"] doubleValue] >= 1)
      return YES;
  }
  return NO;
}

// D27 Magnifier's photo session also requests full-sensor, rotated BGRA for
// its live video data output. Limit that output before the capture graph
// starts. The photo connection and active sensor format stay full size.
static void (*magnifierCommitConfiguration)(id, SEL);
static void commitMagnifierConfiguration(id session, SEL cmd) {
  SEL outputs = NSSelectorFromString(@"outputs");
  SEL running = NSSelectorFromString(@"isRunning");
  if (!((BOOL (*)(id, SEL))objc_msgSend)(session, running)) {
    Class video = NSClassFromString(@"AVCaptureVideoDataOutput");
    for (id output in ((id (*)(id, SEL))objc_msgSend)(session, outputs)) {
      if (![output isKindOfClass:video]) continue;
      SEL settings = NSSelectorFromString(@"videoSettings");
      SEL setSettings = NSSelectorFromString(@"setVideoSettings:");
      SEL automatic = NSSelectorFromString(@"setAutomaticallyConfiguresOutputBufferDimensions:");
      if (![output respondsToSelector:automatic] || ![output respondsToSelector:setSettings]) continue;
      NSDictionary *config = ((id (*)(id, SEL))objc_msgSend)(output, settings);
      int width = [config[@"Width"] intValue], height = [config[@"Height"] intValue];
      const int longSide = 1920, shortSide = 1440;
      if (width <= 0 || height <= 0 ||
          (MAX(width, height) <= longSide && MIN(width, height) <= shortSide)) continue;
      // Preserve the requested aspect and orientation. Only touch the
      // dimensions. Magnifier keeps its pixel format and late-frame policy.
      double scale = fmin((double)longSide / MAX(width, height),
                          (double)shortSide / MIN(width, height));
      NSMutableDictionary *updated = [NSMutableDictionary dictionaryWithDictionary:config];
      updated[@"Width"] = @(MAX(2, ((int)(width * scale)) & ~1));
      updated[@"Height"] = @(MAX(2, ((int)(height * scale)) & ~1));
      ((void (*)(id, SEL, BOOL))objc_msgSend)(output, automatic, NO);
      ((void (*)(id, SEL, id))objc_msgSend)(output, setSettings, updated);
    }
  }
  magnifierCommitConfiguration(session, cmd);
}

static void installMagnifierPreview(void) {
  Method commit = class_getInstanceMethod(NSClassFromString(@"AVCaptureSession"),
      NSSelectorFromString(@"commitConfiguration"));
  if (!commit || strcmp(method_getTypeEncoding(commit), "v16@0:8")) return;
  magnifierCommitConfiguration = (void *)method_setImplementation(commit, (IMP)commitMagnifierConfiguration);
}

// CameraUI on D27 (24B156), observed in Camera on device. Position 0 is
// the rear camera. At graph rebuild Camera applies this multiplier again
// to the previous zoom, e.g. 1.05687 -> 2.11375, then clamps at 3x.
static double (*originalFactor)(id, SEL, NSInteger);
static double wideFactor(id self, SEL cmd, NSInteger position) {
  double factor = originalFactor(self, cmd, position);
  return position == 0 && factor == 2.0 ? 1.0 : factor;
}

// Split a requested iOS zoom factor into the hardware ratio Android Camera2 can
// apply and any residual digital crop left to iOS so total zoom stays exact.
static void splitZoomFactor(double requested, double hostMaxZoom,
                            double *outHardware, double *outDigital) {
  if (isnan(requested) || isinf(requested) || requested <= 1.0) {
    *outHardware = 1.0;
    *outDigital = 1.0;
    return;
  }
  if (isnan(hostMaxZoom) || isinf(hostMaxZoom) || hostMaxZoom <= 1.001) {
    *outHardware = 1.0;
    *outDigital = requested;
    return;
  }
  double hw = requested < hostMaxZoom ? requested : hostMaxZoom;
  if (hw < 1.0) hw = 1.0;
  double digital = requested / hw;
  if (digital < 1.0) digital = 1.0;
  *outHardware = hw;
  *outDigital = digital;
}

// AVFoundation rampToVideoZoomFactor:withRate: defines rate in powers of two per second.
static double rampDurationForRate(double fromFactor, double toFactor, double rate) {
  if (isnan(fromFactor) || isnan(toFactor) || isnan(rate) ||
      isinf(fromFactor) || isinf(toFactor) || isinf(rate) ||
      fromFactor <= 0.0 || toFactor <= 0.0 || rate <= 0.0)
    return 0.0;
  double delta = fabs(log2(toFactor / fromFactor));
  return delta < 1e-4 ? 0.0 : delta / rate;
}

static double rampFactorAt(double fromFactor, double toFactor, double progress) {
  if (progress <= 0.0) return fromFactor;
  if (progress >= 1.0) return toFactor;
  if (fromFactor <= 0.0 || toFactor <= 0.0) return toFactor;
  return fromFactor * pow(toFactor / fromFactor, progress);
}

static uint64_t zoomNowNs(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
  return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

typedef enum {
  ZoomSendUnsupported = 0,
  ZoomSendOk = 1,
  ZoomSendBusy = 2,
  ZoomSendStale = 3,
} ZoomSendResult;

static int defaultOpenZoomDevice(void) {
  return open(CAMERA_ZOOM_DEVICE, O_RDWR | O_CLOEXEC | O_NONBLOCK);
}

static pthread_mutex_t zoomLock = PTHREAD_MUTEX_INITIALIZER;
static int (*zoomOpenDevice)(void) = defaultOpenZoomDevice;
static int zoomFd = -1;
static double hostMaxZoom = 1.0;
static uint64_t zoomConnGen = 0;
static BOOL hooksInstalled = NO;
static char hardwareZoomKey;
static SEL selPosition;
static SEL selGetZoom;
static SEL selSetZoom;
static SEL selCancelRamp;
static SEL selLockForConfig;
static SEL selUnlockForConfig;
static double (*origGetVideoZoomFactor)(id, SEL);
static void (*origSetVideoZoomFactor)(id, SEL, double);
static void (*origRampToVideoZoomFactor)(id, SEL, double, float);
static void (*origRampToVideoZoomFactorRateD)(id, SEL, double, double);
static void (*origRampToVideoZoomFactorTuningF)(id, SEL, float, NSInteger);
static void (*origRampExpToVideoZoomFactorF)(id, SEL, float, double);
static void (*origCancelVideoZoomRamp)(id, SEL);
static BOOL (*origIsRampingVideoZoom)(id, SEL);

static pthread_mutex_t rampLock = PTHREAD_MUTEX_INITIALIZER;
static dispatch_queue_t rampQueue = NULL;
static dispatch_source_t activeRampTimer = NULL;
static id activeRampDevice = nil;
static id rampingKvoDevice = nil;
static uint64_t activeRampGen = 0;
static uint64_t activeRampConnGen = 0;
static uint64_t nextRampGen = 0;
static uint64_t activeOpGen = 0;
static double activeRampFrom = 1.0;
static double activeRampTo = 1.0;
static double activeRampDuration = 0.0;
static uint64_t activeRampStartNs = 0;
static int activeRampTailRetries = 0;

static dispatch_queue_t getRampQueue(void) {
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    rampQueue = dispatch_queue_create("dev.idroid.camera.ramp", DISPATCH_QUEUE_SERIAL);
  });
  return rampQueue;
}

static BOOL readHandshakeFloat(int fd, float *out) {
  uint8_t buf[4];
  size_t got = 0;
  uint64_t deadline = zoomNowNs() + 50000000ULL;
  while (got < sizeof(buf)) {
    uint64_t now = zoomNowNs();
    if (now >= deadline) return NO;
    int waitMs = (int)((deadline - now + 999999ULL) / 1000000ULL);
    struct pollfd pfd = {fd, POLLIN, 0};
    int pr;
    do {
      pr = poll(&pfd, 1, waitMs);
    } while (pr < 0 && errno == EINTR);
    if (pr <= 0 || !(pfd.revents & POLLIN)) return NO;
    ssize_t n;
    do {
      n = recv(fd, buf + got, sizeof(buf) - got, MSG_DONTWAIT);
    } while (n < 0 && errno == EINTR);
    if (n <= 0) {
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) continue;
      return NO;
    }
    got += (size_t)n;
  }
  memcpy(out, buf, sizeof(*out));
  return YES;
}

static BOOL ensureZoomConnectionLocked(BOOL allowReconnect, uint64_t expectedConnGen,
                                       double *outMaxZoom, uint64_t *outConnGen) {
  if (zoomFd >= 0) {
    // Detect host-initiated disconnect (e.g. rear source/baseline switch or link reset)
    // before reusing the cached zoom limit.
    struct pollfd pfd = {zoomFd, POLLIN, 0};
    if (poll(&pfd, 1, 0) > 0 && (pfd.revents & (POLLHUP | POLLERR | POLLNVAL | POLLIN))) {
      char probe;
      ssize_t pn = recv(zoomFd, &probe, 1, MSG_PEEK | MSG_DONTWAIT);
      if (pn == 0 || (pn < 0 && errno != EAGAIN && errno != EWOULDBLOCK) ||
          (pfd.revents & (POLLHUP | POLLERR | POLLNVAL))) {
        close(zoomFd);
        zoomFd = -1;
        hostMaxZoom = 1.0;
      }
    }
  }
  if (expectedConnGen != 0 && (zoomFd < 0 || zoomConnGen != expectedConnGen)) {
    return NO;
  }
  if (zoomFd < 0) {
    if (!allowReconnect) return NO;
    int fd = zoomOpenDevice();
    if (fd < 0) return NO;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    float maxZoom = 1.0f;
    if (!readHandshakeFloat(fd, &maxZoom) || isnan(maxZoom) || isinf(maxZoom)) {
      close(fd);
      return NO;
    }
    zoomFd = fd;
    hostMaxZoom = maxZoom > 1.0f ? (double)maxZoom : 1.0;
    zoomConnGen++;
  }
  if (outMaxZoom) *outMaxZoom = hostMaxZoom;
  if (outConnGen) *outConnGen = zoomConnGen;
  return hostMaxZoom > 1.001;
}

static BOOL hostSupportsHardwareZoom(BOOL allowReconnect, uint64_t expectedConnGen,
                                     uint64_t *outConnGen) {
  pthread_mutex_lock(&zoomLock);
  BOOL ok = ensureZoomConnectionLocked(allowReconnect, expectedConnGen, NULL, outConnGen);
  pthread_mutex_unlock(&zoomLock);
  return ok;
}

static void clearHardwareZoom(id self) {
  pthread_mutex_lock(&rampLock);
  objc_setAssociatedObject(self, &hardwareZoomKey, nil, OBJC_ASSOCIATION_COPY);
  pthread_mutex_unlock(&rampLock);
}

static BOOL readHardwareZoom(id self, double *outZoom) {
  pthread_mutex_lock(&rampLock);
  NSNumber *n = objc_getAssociatedObject(self, &hardwareZoomKey);
  BOOL has = (n != nil);
  double value = has ? [n doubleValue] : 1.0;
  pthread_mutex_unlock(&rampLock);
  if (has && outZoom) *outZoom = value;
  return has;
}

static BOOL isZoomOpValidLocked(uint64_t expectedRampGen, uint64_t expectedOpGen) {
  if (expectedRampGen != 0 && activeRampGen != expectedRampGen) return NO;
  if (expectedOpGen != 0 && activeOpGen != expectedOpGen) return NO;
  return YES;
}

// Ensure connection under zoomLock (without holding rampLock across poll), then
// atomically verify ramp/operation generation, execute the nonblocking send, and commit
// the associated zoom factor under zoomLock -> rampLock so cancellation and newer setters
// stay strictly ordered.
static ZoomSendResult commitHardwareZoom(id self, double requested, double *outDigital,
                                         uint64_t expectedRampGen, uint64_t expectedOpGen,
                                         uint64_t expectedConnGen, uint64_t *outConnGen) {
  if (isnan(requested) || isinf(requested) || requested <= 0.0) return ZoomSendUnsupported;
  pthread_mutex_lock(&zoomLock);
  ZoomSendResult result = ZoomSendUnsupported;
  double digital = requested;
  uint64_t connGen = 0;
  BOOL allowReconnect = (expectedConnGen == 0);
  int maxAttempts = allowReconnect ? 2 : 1;
  for (int attempt = 0; attempt < maxAttempts && result == ZoomSendUnsupported; ++attempt) {
    double maxZoom = 1.0;
    if (!ensureZoomConnectionLocked(allowReconnect, expectedConnGen, &maxZoom, &connGen)) break;
    double hwZoom = 1.0;
    splitZoomFactor(requested, maxZoom, &hwZoom, &digital);
    float value = (float)hwZoom;
    uint8_t pkt[5];
    pkt[0] = 1;
    memcpy(pkt + 1, &value, sizeof(value));

    pthread_mutex_lock(&rampLock);
    if (!isZoomOpValidLocked(expectedRampGen, expectedOpGen)) {
      result = ZoomSendStale;
      pthread_mutex_unlock(&rampLock);
      break;
    }
    ssize_t n;
    do {
      n = send(zoomFd, pkt, sizeof(pkt), MSG_DONTWAIT);
    } while (n < 0 && errno == EINTR);
    if (n == (ssize_t)sizeof(pkt)) {
      objc_setAssociatedObject(self, &hardwareZoomKey, @(requested), OBJC_ASSOCIATION_COPY);
      result = ZoomSendOk;
      pthread_mutex_unlock(&rampLock);
    } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      // Do not treat a full socket buffer as successful delivery.
      result = ZoomSendBusy;
      pthread_mutex_unlock(&rampLock);
      break;
    } else {
      pthread_mutex_unlock(&rampLock);
      close(zoomFd);
      zoomFd = -1;
      hostMaxZoom = 1.0;
      if (!allowReconnect) break;
    }
  }
  pthread_mutex_unlock(&zoomLock);
  if (result == ZoomSendOk) {
    if (outDigital) *outDigital = digital;
    if (outConnGen) *outConnGen = connGen;
  }
  return result;
}

static BOOL isRearDevice(id self) {
  if (!self || !selPosition) return NO;
  NSInteger pos = ((NSInteger (*)(id, SEL))objc_msgSend)(self, selPosition);
  return pos == 1;  // AVCaptureDevicePositionBack
}

static void setDigitalCrop(id self, double digital, BOOL alreadyLocked,
                           uint64_t expectedRampGen, uint64_t expectedOpGen) {
  if (!origSetVideoZoomFactor || !selSetZoom) return;
  if (!alreadyLocked && origGetVideoZoomFactor && selGetZoom) {
    double cur = origGetVideoZoomFactor(self, selGetZoom);
    if (fabs(cur - digital) < 1e-4) return;
  }
  if (alreadyLocked) {
    if (expectedRampGen != 0 || expectedOpGen != 0) {
      pthread_mutex_lock(&rampLock);
      BOOL stillValid = isZoomOpValidLocked(expectedRampGen, expectedOpGen);
      pthread_mutex_unlock(&rampLock);
      if (!stillValid) return;
    }
    origSetVideoZoomFactor(self, selSetZoom, digital);
    return;
  }
  if (!selLockForConfig || !selUnlockForConfig) return;
  NSError *err = nil;
  BOOL locked = ((BOOL (*)(id, SEL, NSError **))objc_msgSend)(self, selLockForConfig, &err);
  if (!locked) return;
  BOOL stillValid = YES;
  if (expectedRampGen != 0 || expectedOpGen != 0) {
    pthread_mutex_lock(&rampLock);
    stillValid = isZoomOpValidLocked(expectedRampGen, expectedOpGen);
    pthread_mutex_unlock(&rampLock);
  }
  if (stillValid) origSetVideoZoomFactor(self, selSetZoom, digital);
  ((void (*)(id, SEL))objc_msgSend)(self, selUnlockForConfig);
}

static void publishRampingKvoStart(id device, uint64_t expectedGen) {
  pthread_mutex_lock(&rampLock);
  BOOL alreadyOn = (rampingKvoDevice == device);
  BOOL stillActive = (activeRampGen == expectedGen && activeRampDevice == device);
  pthread_mutex_unlock(&rampLock);
  if (!alreadyOn && stillActive) {
    [device willChangeValueForKey:@"rampingVideoZoom"];
    id oldKvo = nil;
    pthread_mutex_lock(&rampLock);
    if (activeRampGen == expectedGen && activeRampDevice == device && rampingKvoDevice != device) {
      oldKvo = rampingKvoDevice;
      rampingKvoDevice = [device retain];
    }
    pthread_mutex_unlock(&rampLock);
    [device didChangeValueForKey:@"rampingVideoZoom"];
    [oldKvo release];
  }
}

static void publishRampingKvoStop(id device) {
  pthread_mutex_lock(&rampLock);
  BOOL needKvo = (rampingKvoDevice == device);
  pthread_mutex_unlock(&rampLock);
  if (needKvo) {
    [device willChangeValueForKey:@"rampingVideoZoom"];
    id oldKvo = nil;
    pthread_mutex_lock(&rampLock);
    if (rampingKvoDevice == device && activeRampDevice != device) {
      oldKvo = rampingKvoDevice;
      rampingKvoDevice = nil;
    }
    pthread_mutex_unlock(&rampLock);
    [device didChangeValueForKey:@"rampingVideoZoom"];
    [oldKvo release];
  }
}

static void stopActiveRamp(id notifyDevice, uint64_t expectedGen) {
  dispatch_source_t timer = NULL;
  id device = nil;
  pthread_mutex_lock(&rampLock);
  BOOL match = activeRampTimer != NULL &&
               (!notifyDevice || activeRampDevice == notifyDevice) &&
               (expectedGen == 0 || activeRampGen == expectedGen);
  if (match) {
    timer = activeRampTimer;
    device = activeRampDevice;
    activeRampTimer = NULL;
    activeRampDevice = nil;
    activeRampGen = 0;
    activeRampConnGen = 0;
    activeRampTailRetries = 0;
  }
  pthread_mutex_unlock(&rampLock);
  if (timer) {
    dispatch_source_cancel(timer);
    dispatch_release(timer);
  }
  if (device) {
    publishRampingKvoStop(device);
    [device release];
  }
}

static double currentDisplayedZoom(id self) {
  double value = 1.0;
  if (readHardwareZoom(self, &value)) return value;
  return origGetVideoZoomFactor && selGetZoom ? origGetVideoZoomFactor(self, selGetZoom) : 1.0;
}

static ZoomSendResult applyHardwareZoomStep(id self, double factor, BOOL alreadyLocked,
                                            uint64_t expectedRampGen, uint64_t expectedOpGen,
                                            uint64_t expectedConnGen, uint64_t *outConnGen) {
  if (!isRearDevice(self)) return ZoomSendUnsupported;
  double digital = 1.0;
  if (expectedRampGen != 0 || expectedOpGen != 0) {
    pthread_mutex_lock(&rampLock);
    BOOL valid = isZoomOpValidLocked(expectedRampGen, expectedOpGen);
    pthread_mutex_unlock(&rampLock);
    if (!valid) return ZoomSendStale;
  }
  uint64_t connGen = 0;
  if (!hostSupportsHardwareZoom(expectedConnGen == 0, expectedConnGen, &connGen))
    return ZoomSendUnsupported;
  if (outConnGen) *outConnGen = connGen;
  // Notify KVO before changing hardwareZoomKey so observers reading the old value see the
  // previous zoom factor, while keeping locks unheld across reentrant observer callbacks.
  [self willChangeValueForKey:@"videoZoomFactor"];
  ZoomSendResult res = commitHardwareZoom(
      self, factor, &digital, expectedRampGen, expectedOpGen, expectedConnGen, outConnGen);
  if (res == ZoomSendOk) {
    setDigitalCrop(self, digital, alreadyLocked, expectedRampGen, expectedOpGen);
  }
  [self didChangeValueForKey:@"videoZoomFactor"];
  return res;
}

static void scheduleDirectZoomRetry(id self, double factor, uint64_t opGen, uint64_t connGen,
                                    int remaining) {
  if (remaining <= 0 || connGen == 0) return;
  id retained = [self retain];
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 16 * NSEC_PER_MSEC), getRampQueue(), ^{
    pthread_mutex_lock(&rampLock);
    BOOL stillLatest = (activeOpGen == opGen && activeRampTimer == NULL);
    pthread_mutex_unlock(&rampLock);
    if (stillLatest) {
      ZoomSendResult res = applyHardwareZoomStep(retained, factor, NO, 0, opGen, connGen, NULL);
      if (res == ZoomSendBusy && remaining > 1) {
        scheduleDirectZoomRetry(retained, factor, opGen, connGen, remaining - 1);
      }
    }
    [retained release];
  });
}

static ZoomSendResult startHardwareRamp(id self, double targetFactor, double durationSec) {
  if (!isRearDevice(self) || isnan(targetFactor) || isinf(targetFactor) || targetFactor < 1.0)
    return ZoomSendUnsupported;
  pthread_mutex_lock(&rampLock);
  uint64_t opGen = ++activeOpGen;
  pthread_mutex_unlock(&rampLock);
  stopActiveRamp(nil, 0);
  uint64_t connGen = 0;
  if (!hostSupportsHardwareZoom(YES, 0, &connGen)) return ZoomSendUnsupported;
  if (origCancelVideoZoomRamp && selCancelRamp)
    origCancelVideoZoomRamp(self, selCancelRamp);

  double startFactor = currentDisplayedZoom(self);
  if (startFactor < 1.0) startFactor = 1.0;
  if (durationSec <= 0.016 || fabs(targetFactor - startFactor) < 0.01) {
    ZoomSendResult res = applyHardwareZoomStep(self, targetFactor, YES, 0, opGen, connGen, NULL);
    if (res == ZoomSendBusy) scheduleDirectZoomRetry(self, targetFactor, opGen, connGen, 5);
    return res;
  }

  // Apply the starting step while holding the caller's configuration lock so
  // underlying digital zoom is aligned immediately before the timer ticks, keeping
  // the negotiated connection generation so a replaced stream is never overtaken.
  ZoomSendResult startRes = applyHardwareZoomStep(self, startFactor, YES, 0, opGen, connGen, NULL);
  if (startRes == ZoomSendUnsupported || startRes == ZoomSendStale) return startRes;

  // Run timed ramp steps on a dedicated serial background queue so timer ticks never block
  // the Camera.app main thread or deadlock against CAMCaptureEngine's configuration lock.
  dispatch_source_t timer = dispatch_source_create(
      DISPATCH_SOURCE_TYPE_TIMER, 0, 0, getRampQueue());
  if (!timer) {
    ZoomSendResult res = applyHardwareZoomStep(self, targetFactor, YES, 0, opGen, connGen, NULL);
    if (res == ZoomSendBusy) scheduleDirectZoomRetry(self, targetFactor, opGen, connGen, 5);
    return res;
  }

  uint64_t myGen = 0;
  pthread_mutex_lock(&rampLock);
  myGen = ++nextRampGen;
  pthread_mutex_unlock(&rampLock);

  dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, 16 * NSEC_PER_MSEC),
                            16 * NSEC_PER_MSEC, 4 * NSEC_PER_MSEC);
  dispatch_source_set_event_handler(timer, ^{
    id dev = nil;
    double from = 1.0, to = 1.0, dur = 0.0;
    uint64_t startNs = 0;
    uint64_t boundConnGen = 0;
    pthread_mutex_lock(&rampLock);
    if (activeRampGen == myGen && activeRampTimer == timer && activeRampDevice) {
      dev = [activeRampDevice retain];
      from = activeRampFrom;
      to = activeRampTo;
      dur = activeRampDuration;
      startNs = activeRampStartNs;
      boundConnGen = activeRampConnGen;
    }
    pthread_mutex_unlock(&rampLock);
    if (!dev) return;

    double elapsed = (double)(zoomNowNs() - startNs) / 1e9;
    double progress = dur > 0.0 ? elapsed / dur : 1.0;
    double step = rampFactorAt(from, to, progress);

    ZoomSendResult res = applyHardwareZoomStep(dev, step, NO, myGen, opGen, boundConnGen, NULL);
    BOOL shouldStop = (res == ZoomSendUnsupported || res == ZoomSendStale);
    if (!shouldStop && progress >= 1.0) {
      if (res == ZoomSendOk) {
        shouldStop = YES;
      } else {
        pthread_mutex_lock(&rampLock);
        if (activeRampGen == myGen) {
          activeRampTailRetries++;
          shouldStop = (activeRampTailRetries >= 5);
        }
        pthread_mutex_unlock(&rampLock);
      }
    }
    if (shouldStop) stopActiveRamp(dev, myGen);
    [dev release];
  });

  // Activate the timer while holding rampLock before publishing it or firing KVO so
  // a reentrant cancellation can never release a suspended dispatch source.
  dispatch_source_t prevTimer = NULL;
  id prevDevice = nil;
  id retained = [self retain];
  pthread_mutex_lock(&rampLock);
  if (activeOpGen != opGen) {
    pthread_mutex_unlock(&rampLock);
    dispatch_source_cancel(timer);
    dispatch_resume(timer);
    dispatch_release(timer);
    [retained release];
    return ZoomSendStale;
  }
  prevTimer = activeRampTimer;
  prevDevice = activeRampDevice;
  activeRampTimer = timer;
  activeRampDevice = retained;
  activeRampGen = myGen;
  activeRampConnGen = connGen;
  activeRampFrom = startFactor;
  activeRampTo = targetFactor;
  activeRampDuration = durationSec;
  activeRampStartNs = zoomNowNs();
  activeRampTailRetries = 0;
  dispatch_resume(timer);
  pthread_mutex_unlock(&rampLock);

  if (prevTimer) {
    dispatch_source_cancel(prevTimer);
    dispatch_release(prevTimer);
  }
  if (prevDevice) {
    publishRampingKvoStop(prevDevice);
    [prevDevice release];
  }

  publishRampingKvoStart(self, myGen);
  return ZoomSendOk;
}

static double hookedGetVideoZoomFactor(id self, SEL cmd) {
  if (isRearDevice(self)) {
    double value = 1.0;
    if (readHardwareZoom(self, &value)) return value;
  }
  return origGetVideoZoomFactor(self, cmd);
}

static BOOL hookedIsRampingVideoZoom(id self, SEL cmd) {
  pthread_mutex_lock(&rampLock);
  BOOL ours = (rampingKvoDevice == self);
  pthread_mutex_unlock(&rampLock);
  if (ours) return YES;
  return origIsRampingVideoZoom ? origIsRampingVideoZoom(self, cmd) : NO;
}

static void hookedSetVideoZoomFactor(id self, SEL cmd, double factor) {
  if (isRearDevice(self)) {
    pthread_mutex_lock(&rampLock);
    uint64_t opGen = ++activeOpGen;
    pthread_mutex_unlock(&rampLock);
    stopActiveRamp(nil, 0);
    uint64_t connGen = 0;
    ZoomSendResult res = applyHardwareZoomStep(self, factor, YES, 0, opGen, 0, &connGen);
    if (res == ZoomSendOk || res == ZoomSendStale) return;
    if (res == ZoomSendBusy) {
      scheduleDirectZoomRetry(self, factor, opGen, connGen, 5);
      return;
    }
    clearHardwareZoom(self);
  }
  origSetVideoZoomFactor(self, cmd, factor);
}

static void hookedRampToVideoZoomFactor(id self, SEL cmd, double factor, float rate) {
  double dur = rampDurationForRate(currentDisplayedZoom(self), factor, (double)rate);
  if (startHardwareRamp(self, factor, dur) == ZoomSendUnsupported) {
    clearHardwareZoom(self);
    origRampToVideoZoomFactor(self, cmd, factor, rate);
  }
}

static void hookedRampToVideoZoomFactorRateD(id self, SEL cmd, double factor, double rate) {
  double dur = rampDurationForRate(currentDisplayedZoom(self), factor, rate);
  if (startHardwareRamp(self, factor, dur) == ZoomSendUnsupported) {
    clearHardwareZoom(self);
    origRampToVideoZoomFactorRateD(self, cmd, factor, rate);
  }
}

// Camera asks for a tuned ramp both for a tap on a zoom button and for every move of the zoom
// dial. The dial's come about every 10 ms, sooner than a ramp's first step: each would cancel
// the last ramp before it moved, and the zoom would stand still until the finger slowed. So one
// that soon follows another is applied at once, and only one on its own is eased.
static double tunedRampDuration(void) {
  static uint64_t lastNs = 0;
  uint64_t now = zoomNowNs();
  pthread_mutex_lock(&rampLock);
  BOOL dragging = lastNs != 0 && now - lastNs < 100000000ULL;
  lastNs = now;
  pthread_mutex_unlock(&rampLock);
  return dragging ? 0.0 : 0.18;
}

static void hookedRampToVideoZoomFactorTuningF(id self, SEL cmd, float factor, NSInteger tuning) {
  if (startHardwareRamp(self, (double)factor, tunedRampDuration()) == ZoomSendUnsupported) {
    clearHardwareZoom(self);
    origRampToVideoZoomFactorTuningF(self, cmd, factor, tuning);
  }
}

static void hookedRampExpToVideoZoomFactorF(id self, SEL cmd, float factor, double duration) {
  if (startHardwareRamp(self, (double)factor, duration) == ZoomSendUnsupported) {
    clearHardwareZoom(self);
    origRampExpToVideoZoomFactorF(self, cmd, factor, duration);
  }
}

static void hookedCancelVideoZoomRamp(id self, SEL cmd) {
  if (isRearDevice(self)) {
    pthread_mutex_lock(&rampLock);
    ++activeOpGen;
    pthread_mutex_unlock(&rampLock);
    stopActiveRamp(self, 0);
  }
  if (origCancelVideoZoomRamp) origCancelVideoZoomRamp(self, cmd);
}

// Forward rear camera zoom changes in Camera.app to Android's Camera2 CONTROL_ZOOM_RATIO
// via /dev/idroid-camera-zoom so multi-lens devices switch physical sensors optically
// instead of digitally cropping the 1x wide stream inside iOS.
static void installHardwareZoomForwarding(void) {
  if (hooksInstalled) return;
  Class cls = NSClassFromString(@"AVCaptureFigVideoDevice");
  if (!cls) cls = NSClassFromString(@"AVCaptureDevice");
  if (!cls) return;
  selPosition = NSSelectorFromString(@"position");
  selGetZoom = NSSelectorFromString(@"videoZoomFactor");
  selSetZoom = NSSelectorFromString(@"setVideoZoomFactor:");
  selCancelRamp = NSSelectorFromString(@"cancelVideoZoomRamp");
  selLockForConfig = NSSelectorFromString(@"lockForConfiguration:");
  selUnlockForConfig = NSSelectorFromString(@"unlockForConfiguration");
  Method getM = class_getInstanceMethod(cls, selGetZoom);
  Method setM = class_getInstanceMethod(cls, selSetZoom);
  Method rampM = class_getInstanceMethod(cls, NSSelectorFromString(@"rampToVideoZoomFactor:withRate:"));
  Method rampTuningM = class_getInstanceMethod(cls, NSSelectorFromString(@"rampToVideoZoomFactor:withTuning:"));
  Method rampExpM = class_getInstanceMethod(cls, NSSelectorFromString(@"rampExponentiallyToVideoZoomFactor:withDuration:"));
  Method cancelM = class_getInstanceMethod(cls, selCancelRamp);
  Method rampingM = class_getInstanceMethod(cls, NSSelectorFromString(@"isRampingVideoZoom"));
  if (!getM || !setM) return;
  if (strcmp(method_getTypeEncoding(getM), "d16@0:8") ||
      strcmp(method_getTypeEncoding(setM), "v24@0:8d16")) return;
  hooksInstalled = YES;
  origGetVideoZoomFactor = (void *)method_setImplementation(getM, (IMP)hookedGetVideoZoomFactor);
  origSetVideoZoomFactor = (void *)method_setImplementation(setM, (IMP)hookedSetVideoZoomFactor);
  if (rampM) {
    const char *enc = method_getTypeEncoding(rampM);
    if (enc && !strcmp(enc, "v28@0:8d16f24"))
      origRampToVideoZoomFactor = (void *)method_setImplementation(rampM, (IMP)hookedRampToVideoZoomFactor);
    else if (enc && !strcmp(enc, "v32@0:8d16d24"))
      origRampToVideoZoomFactorRateD = (void *)method_setImplementation(rampM, (IMP)hookedRampToVideoZoomFactorRateD);
  }
  if (rampTuningM) {
    const char *enc = method_getTypeEncoding(rampTuningM);
    if (enc && !strcmp(enc, "v28@0:8f16q20"))
      origRampToVideoZoomFactorTuningF =
          (void *)method_setImplementation(rampTuningM, (IMP)hookedRampToVideoZoomFactorTuningF);
  }
  if (rampExpM) {
    const char *enc = method_getTypeEncoding(rampExpM);
    if (enc && !strcmp(enc, "v28@0:8f16d20"))
      origRampExpToVideoZoomFactorF =
          (void *)method_setImplementation(rampExpM, (IMP)hookedRampExpToVideoZoomFactorF);
  }
  if (cancelM)
    origCancelVideoZoomRamp = (void *)method_setImplementation(cancelM, (IMP)hookedCancelVideoZoomRamp);
  if (rampingM && !strcmp(method_getTypeEncoding(rampingM), "B16@0:8"))
    origIsRampingVideoZoom = (void *)method_setImplementation(rampingM, (IMP)hookedIsRampingVideoZoom);
}

__attribute__((constructor)) static void installCameraZoom(void) {
  @autoreleasepool {
    NSDictionary *profile = [NSDictionary dictionaryWithContentsOfFile:
        @"/System/Library/PrivateFrameworks/CMCapture.framework/D27/AVCaptureSession.plist"];
    if ([[NSBundle mainBundle].bundleIdentifier isEqualToString:@"com.apple.Magnifier"]) {
      if (providerHandlesZoom(profile[@"AVCaptureDevices"])) installMagnifierPreview();
      return;
    }
    if (!providerHandlesZoom(profile[@"AVCaptureDevices"])) {
      installHardwareZoomForwarding();
      if (!hooksInstalled) {
        dispatch_async(dispatch_get_main_queue(), ^{
          installHardwareZoomForwarding();
        });
      }
    }
    Method method = class_getInstanceMethod(NSClassFromString(@"CAMCaptureCapabilities"),
        NSSelectorFromString(@"superWideToWideZoomFactorForDevicePosition:"));
    if (!method || strcmp(method_getTypeEncoding(method), "d24@0:8q16")) return;
    if (!separateWideStream(profile[@"AVCaptureDevices"])) return;
    originalFactor = (void *)method_setImplementation(method, (IMP)wideFactor);
  }
}
