// SPDX-License-Identifier: GPL-3.0-or-later
// Private class layouts, stream properties and callback signatures were
// observed at the provider boundary on the iPhone14,7 guest.
#include <Accelerate/Accelerate.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CMFormatDescription.h>
#include <CoreMedia/CMSync.h>
#include <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "base.h"
#include "encoder.h"
#include "nv12.h"

extern bool cameraEncoderStarting(void);

#define TORCH_DEVICE "/dev/idroid-torch"
#define TORCH_REQUEST_MAGIC 0x52544449u /* 'IDTR' */
#define TORCH_STATUS_MAGIC 0x53544449u  /* 'IDTS' */
#define TORCH_REQUEST_OFF 0u
#define TORCH_REQUEST_ON 1u
#define TORCH_FLAG_AVAILABLE (1u << 0)
#define TORCH_FLAG_ON (1u << 1)
#define TORCH_FLAG_HAS_FLASH (1u << 2)
#define TORCH_FLAG_KNOWN (1u << 3)
#define TORCH_FLAG_BRIDGE_ENABLED (1u << 4)
#define TORCH_FLAG_OWNERSHIP_KNOWN (1u << 5)
#define TORCH_FLAG_REQUEST_OWNED (1u << 6)

#define CAMERA_CMD_STILL_FLASH_OFF 1u
#define CAMERA_CMD_STILL_FLASH_ON 3u
#define CAMERA_CMD_STILL_FLASH_AUTO 4u
#define CAMERA_CMD_ENABLE_SCENE_META 5u
#define CAMERA_CMD_TARGET_FPS 6u
#define CAMERA_CMD_OPTICAL_ZOOM 7u

#define CAMERA_FRAME_TAG_SCENE_META 2u
#define CAMERA_FRAME_TAG_OPTICAL_ZOOM 3u
#define SCENE_META_AE_STABLE (1u << 0)
#define SCENE_META_AE_LIMITS_REACHED (1u << 1)
#define SCENE_META_DARK_SCENE (1u << 2)

struct __attribute__((packed)) SceneMeta {
  uint32_t flags;
  int32_t lux;
  float normalizedSnr;
  float exposureTimeSec;
  int32_t agc;
};

struct __attribute__((packed)) TorchRequest {
  uint32_t magic;
  uint32_t on;
  float level;
};

struct __attribute__((packed)) TorchStatus {
  uint32_t magic;
  uint32_t flags;
  uint32_t max_strength;
  float level;
};

extern const void *FigCaptureDeviceGetClassID(void),
    *FigCaptureStreamGetClassID(void);

struct StreamState {
  pthread_mutex_t lock;
  pthread_cond_t done;
  bool lockInit;
  NSMutableDictionary *properties;
  bool hasStillOutput;
  bool outputsChanged;
  int width, height;
  int maxFrameRate;
  int requestedMinFps;
  int requestedMaxFps;
  float maxOpticalZoom, requestedZoom, sentOpticalZoom, deliveredZoom;
  NSMutableArray<NSNumber *> *stillZooms;  // successful shutter commands in wire order, under lock
  float threeXStop;  // physical factor at the guest's 3x mark, zero for a linear scale
  bool zoomRamp;
  bool front;
  /* The kernel device the stream opens (its byte to the app: 5 back, 6 ultra wide, 7 front),
     the Fig port type and the profile's uniqueName (fwprep's iDroidStream, iDroidPortType). */
  const char *device;
  CFStringRef port;
  CFStringRef unique;
  int control; /* fd + 1 while active, zero-initialized by Core Media */
  uint8_t bias, point, focusPoint, exposurePoint;
  uint16_t cropWidth, cropHeight;
  int torchFd; /* /dev/idroid-torch fd + 1 while active */
  float torchLevel;
  float torchRequestedLevel; /* survives unconfirmed OFF readback during a lens handoff */
  bool torchOwnershipConfirmed; /* kernel acknowledged this fd's current ON request */
  bool torchConfirmedOn;
  uint64_t torchOnDeadlineNs;
  bool torchStatusValid;
  struct TorchStatus torchStatus;
  uint64_t torchGen;
  uint64_t session;
  bool pumping;
  pthread_t pumpThread;
  bool hasPumpThread;
  struct SceneMeta sceneMeta;
};

static uint64_t torch_now_ns(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
  return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static bool torch_read_status(int fd, struct TorchStatus *out) {
  bool got = false;
  for (;;) {
    struct TorchStatus st;
    ssize_t n;
    do {
      n = read(fd, &st, sizeof(st));
    } while (n < 0 && errno == EINTR);
    if (n != (ssize_t)sizeof(st)) break;
    if (st.magic == TORCH_STATUS_MAGIC) {
      if (out) *out = st;
      got = true;
    }
  }
  return got;
}

static bool torch_retains_request(const struct StreamState *state) {
  const uint32_t ownership = TORCH_FLAG_OWNERSHIP_KNOWN | TORCH_FLAG_REQUEST_OWNED;
  return state->torchOwnershipConfirmed && state->torchStatusValid &&
         (state->torchStatus.flags & ownership) == ownership;
}

static void torch_reconcile_status_locked(struct StreamState *state,
                                          const struct TorchStatus *st,
                                          uint64_t now) {
  state->torchStatus = *st;
  state->torchStatusValid = true;
  if (state->torchRequestedLevel > 0.0f && (st->flags & TORCH_FLAG_OWNERSHIP_KNOWN)) {
    if (st->flags & TORCH_FLAG_REQUEST_OWNED) {
      state->torchOwnershipConfirmed = true;
    } else if (state->torchOwnershipConfirmed || now >= state->torchOnDeadlineNs) {
      // A newer controller cancelled or replaced us. Before the first acknowledgement,
      // allow snapshots already queued when ON was sent to pass until its normal deadline.
      state->torchRequestedLevel = 0.0f;
      state->torchLevel = 0.0f;
      state->torchConfirmedOn = false;
      state->torchOnDeadlineNs = 0;
    }
  }
  if (!(st->flags & TORCH_FLAG_HAS_FLASH)) {
    state->torchLevel = 0.0f;
    state->torchRequestedLevel = 0.0f;
    state->torchConfirmedOn = false;
    state->torchOnDeadlineNs = 0;
    return;
  }
  if (!(st->flags & TORCH_FLAG_AVAILABLE)) {
    if (state->torchLevel > 0.0f && !state->torchConfirmedOn &&
        now < state->torchOnDeadlineNs) {
      return;
    }
    if (state->torchConfirmedOn || !torch_retains_request(state)) state->torchRequestedLevel = 0.0f;
    state->torchLevel = 0.0f;
    state->torchConfirmedOn = false;
    state->torchOnDeadlineNs = 0;
    return;
  }
  if (st->flags & TORCH_FLAG_ON) {
    if (state->torchRequestedLevel > 0.0f &&
        ((st->flags & TORCH_FLAG_OWNERSHIP_KNOWN) ? torch_retains_request(state)
                                                : state->torchLevel > 0.0f)) {
      state->torchLevel = state->torchRequestedLevel;
      state->torchConfirmedOn = true;
    }
    return;
  }
  if (state->torchLevel > 0.0f &&
      (state->torchConfirmedOn || now >= state->torchOnDeadlineNs)) {
    if (state->torchConfirmedOn || !torch_retains_request(state)) state->torchRequestedLevel = 0.0f;
    state->torchLevel = 0.0f;
    state->torchConfirmedOn = false;
    state->torchOnDeadlineNs = 0;
  }
}

static void torch_drain_locked(struct StreamState *state, int fd) {
  const uint64_t now = torch_now_ns();
  for (;;) {
    struct TorchStatus st;
    ssize_t n;
    do {
      n = read(fd, &st, sizeof(st));
    } while (n < 0 && errno == EINTR);
    if (n == 0) {
      state->torchLevel = 0.0f;
      state->torchRequestedLevel = 0.0f;
      state->torchConfirmedOn = false;
      state->torchOnDeadlineNs = 0;
      break;
    }
    if (n != (ssize_t)sizeof(st)) break;
    if (st.magic == TORCH_STATUS_MAGIC)
      torch_reconcile_status_locked(state, &st, now);
  }
  if (state->torchLevel > 0.0f && !state->torchConfirmedOn &&
      state->torchStatusValid &&
      (!(state->torchStatus.flags & TORCH_FLAG_ON) ||
       ((state->torchStatus.flags & TORCH_FLAG_OWNERSHIP_KNOWN) && !torch_retains_request(state))) &&
      now >= state->torchOnDeadlineNs) {
    // Bound optimistic readback. Only a kernel that still assigns this fd the ON
    // request lets a delayed confirmation restore it; legacy kernels keep the old timeout.
    if (!torch_retains_request(state)) state->torchRequestedLevel = 0.0f;
    state->torchLevel = 0.0f;
    state->torchOnDeadlineNs = 0;
  }
}

static bool torch_status_supports_flash(const struct TorchStatus *st) {
  // Once the host has reported hardware capability, follow TORCH_FLAG_HAS_FLASH.
  // Before the first Android report arrives, advertise TorchLevel only when the
  // host torch listener (--torch-socket) is actually active; suppress it when disabled.
  if (st->flags & TORCH_FLAG_KNOWN)
    return (st->flags & TORCH_FLAG_HAS_FLASH) != 0;
  return (st->flags & TORCH_FLAG_BRIDGE_ENABLED) != 0;
}

static bool torch_host_has_flash(struct StreamState *state) {
  if (state->front || !state->lockInit) return false;
  pthread_mutex_lock(&state->lock);
  if (state->torchFd) {
    torch_drain_locked(state, state->torchFd - 1);
    if (state->torchStatusValid) {
      bool has = torch_status_supports_flash(&state->torchStatus);
      pthread_mutex_unlock(&state->lock);
      return has;
    }
  }
  pthread_mutex_unlock(&state->lock);

  int fd = open(TORCH_DEVICE, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
  if (fd < 0) return false;
  struct pollfd pfd = {fd, POLLIN, 0};
  int pr;
  do {
    pr = poll(&pfd, 1, 20);
  } while (pr < 0 && errno == EINTR);
  struct TorchStatus st;
  bool ok = torch_read_status(fd, &st);
  close(fd);
  return ok && torch_status_supports_flash(&st);
}

static bool torch_send_request(int fd, uint32_t on, float level) {
  struct TorchRequest req = {TORCH_REQUEST_MAGIC, on, level};
  ssize_t n;
  do {
    n = send(fd, &req, sizeof(req), MSG_DONTWAIT);
  } while (n < 0 && errno == EINTR);
  return n == (ssize_t)sizeof(req);
}

static int torch_set_level(struct StreamState *state, CFTypeRef v) {
  if (state->front) return -12784;
  if (!state->lockInit) return -12780;
  if (!v || ![(id)v isKindOfClass:[NSNumber class]]) return -12780;
  float level = [(NSNumber *)v floatValue];
  if (isnan(level) || isinf(level) || level < 0.0f || level > 1.0f) return -12780;

  if (level <= 0.0f) {
    int fd = -1;
    pthread_mutex_lock(&state->lock);
    state->torchGen++;
    if (state->torchFd) {
      fd = state->torchFd - 1;
      torch_drain_locked(state, fd);
      (void)torch_send_request(fd, TORCH_REQUEST_OFF, 0.0f);
      state->torchFd = 0;
    }
    state->torchLevel = 0.0f;
    state->torchRequestedLevel = 0.0f;
    state->torchConfirmedOn = false;
    state->torchOnDeadlineNs = 0;
    state->torchStatusValid = false;
    pthread_mutex_unlock(&state->lock);
    if (fd >= 0) {
      close(fd);
      return 0;
    }
    return torch_host_has_flash(state) ? 0 : -12784;
  }

  pthread_mutex_lock(&state->lock);
  int fd = state->torchFd ? state->torchFd - 1 : -1;
  uint64_t gen = state->torchGen;
  int closeFd = -1;
  if (fd < 0) {
    pthread_mutex_unlock(&state->lock);
    int openedFd = open(TORCH_DEVICE, O_RDWR | O_CLOEXEC | O_NONBLOCK);
    if (openedFd < 0) return -12780;
    struct pollfd pfd = {openedFd, POLLIN, 0};
    int pr;
    do {
      pr = poll(&pfd, 1, 20);
    } while (pr < 0 && errno == EINTR);
    struct TorchStatus openedStatus;
    bool openedStatusValid = torch_read_status(openedFd, &openedStatus);
    if (openedStatusValid && (openedStatus.flags & TORCH_FLAG_HAS_FLASH) &&
        !(openedStatus.flags & TORCH_FLAG_AVAILABLE)) {
      // Wait briefly for a Camera2 open/reopen handoff to restore torch availability.
      const uint64_t waitDeadline = torch_now_ns() + 250000000ULL;
      while (!(openedStatus.flags & TORCH_FLAG_AVAILABLE)) {
        const uint64_t now = torch_now_ns();
        if (now >= waitDeadline) break;
        int timeoutMs = (int)((waitDeadline - now + 999999ULL) / 1000000ULL);
        if (timeoutMs > 25) timeoutMs = 25;
        struct pollfd wpfd = {openedFd, POLLIN, 0};
        int wpr;
        do {
          wpr = poll(&wpfd, 1, timeoutMs);
        } while (wpr < 0 && errno == EINTR);
        if (wpr <= 0) continue;
        struct TorchStatus nextStatus;
        if (torch_read_status(openedFd, &nextStatus)) {
          openedStatus = nextStatus;
          if (!(openedStatus.flags & TORCH_FLAG_HAS_FLASH)) break;
        } else {
          break;
        }
      }
    }

    pthread_mutex_lock(&state->lock);
    if (state->torchGen != gen) {
      // A concurrent OFF or stream stop superseded this ON while opening.
      pthread_mutex_unlock(&state->lock);
      close(openedFd);
      return -12780;
    }
    if (state->torchFd) {
      fd = state->torchFd - 1;
      closeFd = openedFd;
    } else {
      fd = openedFd;
      state->torchFd = fd + 1;
      state->torchStatusValid = openedStatusValid;
      if (openedStatusValid) state->torchStatus = openedStatus;
    }
  }

  torch_drain_locked(state, fd);
  if (state->torchStatusValid &&
      (!(state->torchStatus.flags & TORCH_FLAG_HAS_FLASH) ||
       !(state->torchStatus.flags & TORCH_FLAG_AVAILABLE))) {
    int err = torch_status_supports_flash(&state->torchStatus) ? -12780 : -12784;
    state->torchFd = 0;
    state->torchLevel = 0.0f;
    state->torchRequestedLevel = 0.0f;
    state->torchConfirmedOn = false;
    state->torchOnDeadlineNs = 0;
    state->torchStatusValid = false;
    pthread_mutex_unlock(&state->lock);
    close(fd);
    if (closeFd >= 0) close(closeFd);
    return err;
  }
  bool ok = torch_send_request(fd, TORCH_REQUEST_ON, level);
  if (!ok) {
    state->torchFd = 0;
    state->torchLevel = 0.0f;
    state->torchRequestedLevel = 0.0f;
    state->torchConfirmedOn = false;
    state->torchOnDeadlineNs = 0;
    state->torchStatusValid = false;
    pthread_mutex_unlock(&state->lock);
    close(fd);
    if (closeFd >= 0) close(closeFd);
    return -12780;
  }
  state->torchLevel = level;
  state->torchRequestedLevel = level;
  state->torchOwnershipConfirmed = false;
  state->torchConfirmedOn =
      state->torchStatusValid && !(state->torchStatus.flags & TORCH_FLAG_OWNERSHIP_KNOWN) &&
      (state->torchStatus.flags & TORCH_FLAG_ON) != 0;
  state->torchOnDeadlineNs = torch_now_ns() + 500000000ULL;
  pthread_mutex_unlock(&state->lock);
  if (closeFd >= 0) close(closeFd);
  return 0;
}

static uint8_t flash_command_for_value(id value) {
  if (!value) return CAMERA_CMD_STILL_FLASH_OFF;
  if ([value isKindOfClass:[NSString class]]) {
    NSString *mode = (NSString *)value;
    if ([mode isEqualToString:@"ForceFlashOn"]) return CAMERA_CMD_STILL_FLASH_ON;
    if ([mode isEqualToString:@"Auto"]) return CAMERA_CMD_STILL_FLASH_AUTO;
    return CAMERA_CMD_STILL_FLASH_OFF;
  }
  if ([value isKindOfClass:[NSNumber class]]) {
    int mode = [(NSNumber *)value intValue];
    if (mode == 1) return CAMERA_CMD_STILL_FLASH_ON;
    if (mode == 2) return CAMERA_CMD_STILL_FLASH_AUTO;
  }
  return CAMERA_CMD_STILL_FLASH_OFF;
}

// D27 Magnifier's slider requests 1x..16x even on a single lens. Camera2's
// native stops only limit the optical part. The front stream has no lens
// control channel and can do the entire crop locally.
static bool supports_zoom(const struct StreamState *state) {
  return state->front || state->maxOpticalZoom >= 1;
}

static float max_zoom(const struct StreamState *state) {
  return fmaxf(16, state->maxOpticalZoom);
}

// Only a main rear stream whose longest native stop rounds to 3.2x
// needs this calibration. Use the measured value for lens selection.
static float three_x_stop(int kind, float maximum) {
  return kind == 5 && roundf(maximum * 10) == 32 ? maximum : 0;
}

// Keep AVFoundation's scale for readback and ramps. Interpolate the
// capture scale between the adjacent whole marks so dragging across 3x
// cannot cause a jump or a reversal, even while the wide lens is active.
static float capture_zoom(const struct StreamState *state, float z) {
  float stop = state->threeXStop;
  if (!stop || z <= 2 || z >= 4) return z;
  if (z < 3) return 2 + (z - 2) * (stop - 2);
  return stop + (z - 3) * (4 - stop);
}

static int stream_copy(CFTypeRef o, CFStringRef k, CFAllocatorRef a,
                       CFTypeRef *out) {
  (void)a;
  *out = NULL;
  struct StreamState *state = CMBaseObjectGetDerivedStorage(o);
  const int minFrameRate = 15;
  const int defaultMaxFrameRate = 30;
  const int supportedMaxFrameRate = state->maxFrameRate >= 60 ? 60 : 30;
  if (supports_zoom(state)) {
    if (CFEqual(k, CFSTR("MaxZoomFactor"))) {
      *out = CFRetain((CFTypeRef)@(max_zoom(state)));
      return 0;
    }
    if (CFEqual(k, CFSTR("CMIOVideoZoomFactor")) || CFEqual(k, CFSTR("ZoomFactor"))) {
      pthread_mutex_lock(&state->lock);
      float zoom = state->deliveredZoom;
      pthread_mutex_unlock(&state->lock);
      *out = CFRetain((CFTypeRef)@(fmaxf(1, zoom)));
      return 0;
    }
  }
  NSDictionary *empty = [NSDictionary dictionary];
  NSDictionary *configuration =
      @{@"Width" : @(state->width),
        @"Height" : @(state->height),
        @"PixelFormat" : @0x34323076};
  NSDictionary *values = @{
    @"VideoOutputsColorInfo" :
        @{@"PrimaryScaler" : empty, @"StillImage" : empty},
    @"MultipleOutputSupportEnabled" : @YES,
    @"VideoOutputConfigurations" :
        @{@"PrimaryScaler" : configuration, @"StillImage" : configuration},
    @"VideoOutputHandlers" : [NSDictionary dictionary],
    @"VideoOutputsEnabled" : [NSDictionary dictionary],
    @"MinimumFrameRate" : @(minFrameRate),
    @"MaximumFrameRate" : @(defaultMaxFrameRate),

    @"SupportedColorSpaces" : @[ @0 ],
    @"FormatIndex" : @0,
    @"ExposureBias" : @256,
    @"PortType" : (NSString *)state->port,
    @"UniqueID" : (NSString *)state->unique
  };
  if (CFEqual(k, CFSTR("TorchLevel"))) {
    if (!torch_host_has_flash(state)) return -12784;
    pthread_mutex_lock(&state->lock);
    if (state->torchFd) torch_drain_locked(state, state->torchFd - 1);
    float level = state->torchLevel;
    pthread_mutex_unlock(&state->lock);
    *out = CFRetain((CFTypeRef) @(level));
    return 0;
  }
  if (CFEqual(k, CFSTR("FlashMode"))) {
    if (!torch_host_has_flash(state)) return -12784;
    pthread_mutex_lock(&state->lock);
    id mode = state->properties[@"FlashMode"];
    if (!mode) mode = @"ForceFlashOff";
    *out = CFRetain((CFTypeRef)mode);
    pthread_mutex_unlock(&state->lock);
    return 0;
  }
  pthread_mutex_lock(&state->lock);
  id v = state->properties[(NSString *)k];
  if (v) {
    *out = CFRetain((CFTypeRef)v);
    pthread_mutex_unlock(&state->lock);
    return 0;
  }
  if (CFEqual(k, CFSTR("SupportedPropertiesDictionary"))) {
    NSMutableDictionary *props = [NSMutableDictionary dictionary];
    for (NSString *name in values)
      props[name] = [NSDictionary dictionary];
    for (NSString *name in @[@"PixelSize", @"FocalLength", @"LensFNumber"])
      if (state->properties[name]) props[name] = empty;
    pthread_mutex_unlock(&state->lock);
    if (torch_host_has_flash(state)) {
      props[@"TorchLevel"] = [NSDictionary dictionary];
      props[@"FlashMode"] = [NSDictionary dictionary];
    }
    props[@"StillImageCaptureNow"] = [NSDictionary dictionary];
    if (supports_zoom(state)) {
      props[@"CMIOVideoZoomFactor"] = empty;
      props[@"ZoomFactor"] = empty;
      props[@"MaxZoomFactor"] = empty;
    }
    for (NSString *name in @[@"AEWindowParams", @"AFWindowParams", @"AutoFocusNow"])
      props[name] = empty;
    props[@"SupportedFormatsArray"] = [NSDictionary dictionary];
    *out = CFRetain((CFTypeRef)props);
    return 0;
  }
  pthread_mutex_unlock(&state->lock);
  v = values[(NSString *)k];
  if (v) {
    *out = CFRetain((CFTypeRef)v);
    return 0;
  }
  if (CFEqual(k, CFSTR("SupportedFormatsArray"))) {
    CMFormatDescriptionRef fmt = NULL;
    CMVideoFormatDescriptionCreate(NULL, 0x34323076, state->width, state->height, NULL, &fmt);
    NSDictionary *output = @{
      @"NativeWidth" : @(state->width),
      @"NativeHeight" : @(state->height),
      @"SupportedPixelFormats" : @[ @0x34323076, @0x34323066 ]
    };
    if (fmt) {
      // Keep NV12 first and leave the JPEG/still branch's formats alone.
      NSMutableDictionary *video = [output mutableCopy];
      video[@"SupportedPixelFormats"] = [output[@"SupportedPixelFormats"]
          arrayByAddingObject:@(kCVPixelFormatType_32BGRA)];
      *out = CFRetain((CFTypeRef) @[ @{
        @"SupportedOutputs" :
            @{@"PrimaryScaler" : video, @"StillImage" : output},
        @"SensorWidth" : @(state->width),
        @"SensorHeight" : @(state->height),
        @"FormatDescription" : (id)fmt,
        @"VideoMaxFrameRate" : @(supportedMaxFrameRate),
        @"VideoMinFrameRate" : @(minFrameRate),
        // Without this, AVCaptureDeviceFormat.maxExposureDuration is zero.
        // Round up to whole microseconds; Fig caps it at exactly 1/minFrameRate.
        @"VideoMaxIntegrationTime" : @((1000000 + minFrameRate - 1) / minFrameRate)
      } ]);
      [video release];
      CFRelease(fmt);
    }
  }
  return *out ? 0 : -12784;
}
// Under the stream lock. A point carries the PrimaryScaler's source crop
// in delivered pixels (two big-endian shorts). Wait for it on each open.
static void send_command(struct StreamState *state, uint8_t command) {
  if (!state->control || !command) return;
  if (command >= 128 && !state->cropWidth) return;
  uint8_t bytes[] = {command, state->cropWidth >> 8, state->cropWidth & 255,
                     state->cropHeight >> 8, state->cropHeight & 255};
  size_t length = command >= 128 ? sizeof(bytes) : 1;
  int fd = state->control - 1;
  ssize_t n;
  do {
    n = send(fd, bytes, length, MSG_DONTWAIT);
  } while (n < 0 && errno == EINTR);
  // A later shutter must never be consumed as part of a truncated point.
  if (n > 0 && (size_t)n < length) shutdown(fd, SHUT_WR);
}

static void send_target_fps_locked(struct StreamState *state) {
  if (!state->control) return;
  int cap = state->maxFrameRate >= 60 ? 60 : 30;
  int maxFps = state->requestedMaxFps > 0 ? state->requestedMaxFps : 30;
  if (maxFps > cap) maxFps = cap;
  int minFps = state->requestedMinFps > 0 ? state->requestedMinFps : 15;
  if (minFps > maxFps) minFps = maxFps;
  int fd = state->control - 1;
  // Keep the FPS packet distinct from still flash (1/3/4), scene metadata (5), and metering.
  uint8_t cmd[3] = {CAMERA_CMD_TARGET_FPS, (uint8_t)minFps, (uint8_t)maxFps};
  size_t sent = 0;
  int waits = 0;
  while (sent < sizeof(cmd)) {
    ssize_t n;
    do {
      n = send(fd, cmd + sent, sizeof(cmd) - sent, MSG_DONTWAIT);
    } while (n < 0 && errno == EINTR);
    if (n > 0) {
      sent += (size_t)n;
      continue;
    }
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      if (sent == 0 && waits >= 1) return;
      if (waits >= 3) break;
      waits++;
      struct pollfd pfd = {fd, POLLOUT, 0};
      if (poll(&pfd, 1, sent == 0 ? 20 : 50) <= 0 || !(pfd.revents & POLLOUT)) break;
      continue;
    }
    break;
  }
  // A later command must never be consumed as part of a truncated frame-rate packet.
  if (sent > 0 && sent < sizeof(cmd)) shutdown(fd, SHUT_WR);
}

// One command per change, on the same socket as the frames. A full send
// buffer is retried at the next preview. Never append to a partial packet.
static bool send_zoom_locked(struct StreamState *state) {
  if (state->maxOpticalZoom < 1) return true;
  if (!state->control) return false;
  float optical = fminf(state->maxOpticalZoom, capture_zoom(state, state->requestedZoom));
  if (state->sentOpticalZoom == optical) return true;
  uint8_t cmd[5] = {CAMERA_CMD_OPTICAL_ZOOM};
  memcpy(cmd + 1, &optical, sizeof(optical));
  int fd = state->control - 1;
  ssize_t n;
  do {
    n = send(fd, cmd, sizeof(cmd), MSG_DONTWAIT);
  } while (n < 0 && errno == EINTR);
  if (n == sizeof(cmd)) state->sentOpticalZoom = optical;
  else if (n > 0) shutdown(fd, SHUT_WR);
  return n == sizeof(cmd);
}

static void start_controls(struct StreamState *state, int fd) {
  state->control = fd + 1;
  state->cropWidth = state->cropHeight = 0;
  state->sentOpticalZoom = 0;
  state->deliveredZoom = 1;
  if (state->requestedZoom < 1) state->requestedZoom = 1;
  send_zoom_locked(state);
  send_command(state, state->bias);
}

static void preview_crop(struct StreamState *state, uint16_t width, uint16_t height) {
  if (state->cropWidth == width && state->cropHeight == height) return;
  state->cropWidth = width;
  state->cropHeight = height;
  send_command(state, state->point);
}

static void send_metering(struct StreamState *state, CFStringRef key, id value) {
  uint8_t command;
  // Observed on 24B156. Fig sends a linear gain (256 at 0 EV, 1024
  // at +2 EV) and windows in thousandths of the delivered frame.
  if (CFEqual(key, CFSTR("AutoFocusNow"))) {
    if ([value isKindOfClass:[NSNumber class]] && [value boolValue])
      send_command(state, state->point);
    return;
  }
  if (CFEqual(key, CFSTR("ExposureBias"))) {
    if (!value) {
      if (state->bias) send_command(state, 96);  // zero EV on the live stream
      state->bias = 0;
      return;
    }
    if (![value isKindOfClass:[NSNumber class]]) return;
    double gain = [value doubleValue];
    if (!isfinite(gain) || gain <= 0) return;
    double ev = log2(gain / 256.0);
    command = 96 + lround(fmax(-5, fmin(5, ev)) * 6);
    if (command == state->bias) return;
  } else if (CFEqual(key, CFSTR("AFWindowParams")) ||
             CFEqual(key, CFSTR("AEWindowParams"))) {
    bool focus = CFEqual(key, CFSTR("AFWindowParams"));
    uint8_t *point = focus ? &state->focusPoint : &state->exposurePoint;
    if (focus && [value isKindOfClass:[NSArray class]]) value = [value firstObject];
    if (!value) {
      *point = 0;
      uint8_t remaining = focus ? state->exposurePoint : state->focusPoint;
      if (state->point == remaining) return;
      state->point = remaining;
      // CameraMetering.CLEAR_POINT has no crop payload and triggers no tap.
      send_command(state, remaining ? remaining : 2);
      return;
    }
    if (![value isKindOfClass:[NSDictionary class]]) return;
    for (NSString *field in @[@"hStart", @"vStart", @"width", @"height"])
      if (![value[field] isKindOfClass:[NSNumber class]]) return;
    double x = [value[@"hStart"] doubleValue], y = [value[@"vStart"] doubleValue];
    double w = [value[@"width"] doubleValue], h = [value[@"height"] doubleValue];
    if (!(x >= 0 && y >= 0 && w > 0 && h > 0 && x + w <= 1000 && y + h <= 1000)) return;
    double u = (x + w / 2) / 1000, v = (y + h / 2) / 1000;
    command = 128 + lround(u * 15) * 8 + lround(v * 7);
    *point = command;
  } else {
    return;
  }
  if (command >= 128) state->point = command;
  else state->bias = command;
  send_command(state, command);
}

static int set(CFTypeRef o, CFStringRef k, CFTypeRef v) {
  if (CFEqual(k, CFSTR("FormatIndex")))
    return [(NSNumber *)v intValue] == 0 ? 0 : -12784;
  struct StreamState *state = CMBaseObjectGetDerivedStorage(o);
  if (supports_zoom(state) &&
      (CFEqual(k, CFSTR("CMIOVideoZoomFactor")) || CFEqual(k, CFSTR("ZoomFactor")))) {
    if (v && CFGetTypeID(v) != CFNumberGetTypeID()) return -12784;
    double zoom = v ? [(NSNumber *)v doubleValue] : 1;
    if (!isfinite(zoom) || zoom <= 0) return -12784;
    pthread_mutex_lock(&state->lock);
    // On 24B156 direct settings (including Magnifier) use CMIOVideoZoomFactor.
    // CameraUI ramps use ZoomFactor. The graph also writes ZoomFactor=1
    // when configuring a stream after a direct setting, before the first frame.
    bool ramp = CFEqual(k, CFSTR("ZoomFactor"));
    if (!ramp || zoom > 1 || state->zoomRamp) {
      state->zoomRamp = ramp && zoom > 1;
      state->requestedZoom = fmin(max_zoom(state), fmax(1, zoom));
      send_zoom_locked(state);
    }
    pthread_mutex_unlock(&state->lock);
    return 0;
  }
  if (CFEqual(k, CFSTR("TorchLevel")))
    return torch_set_level(state, v);
  if (CFEqual(k, CFSTR("FlashMode")) && !torch_host_has_flash(state))
    return -12784;
  if (CFEqual(k, CFSTR("StillImageCaptureNow"))) {
    int err = -12780;
    pthread_mutex_lock(&state->lock);
    // A shutter must not overtake a zoom-out command deferred by backpressure.
    if (state->control && state->hasStillOutput && send_zoom_locked(state)) {
      id flashVal = nil;
      if (v && [(id)v isKindOfClass:[NSDictionary class]]) {
        NSDictionary *opts = (NSDictionary *)v;
        flashVal = opts[@"FlashMode"];
        if (!flashVal) flashVal = opts[@"CMIOFlashMode"];
      }
      if (!flashVal) flashVal = state->properties[@"FlashMode"];
      const uint8_t shutter =
          state->front ? CAMERA_CMD_STILL_FLASH_OFF : flash_command_for_value(flashVal);
      ssize_t n;
      do {
        n = send(state->control - 1, &shutter, 1, MSG_DONTWAIT);
      } while (n < 0 && errno == EINTR);
      if (n == 1) {
        if (!state->stillZooms) state->stillZooms = [[NSMutableArray alloc] init];
        [state->stillZooms addObject:@(state->requestedZoom)];
        err = 0;
      }
    }
    pthread_mutex_unlock(&state->lock);
    return err;
  }
  id old = nil;
  pthread_mutex_lock(&state->lock);
  if (!state->properties)
    state->properties = [[NSMutableDictionary alloc] init];
  if (CFEqual(k, CFSTR("VideoOutputsEnabled")) ||
      CFEqual(k, CFSTR("VideoOutputHandlers")) ||
      CFEqual(k, CFSTR("VideoOutputConfigurations")))
    state->outputsChanged = true;
  send_metering(state, k, (id)v);
  old = [state->properties[(NSString *)k] retain];
  if (v)
    state->properties[(NSString *)k] = (id)v;
  else
    [state->properties removeObjectForKey:(NSString *)k];
  if (CFEqual(k, CFSTR("MinimumFrameRate")) || CFEqual(k, CFSTR("MaximumFrameRate"))) {
    int cap = state->maxFrameRate >= 60 ? 60 : 30;
    int val = 0;
    if (v && [(id)v respondsToSelector:@selector(doubleValue)]) {
      double d = [(id)v doubleValue];
      if (!isnan(d) && !isinf(d) && d > 0.0) val = (int)lround(d);
    }
    if (val < 0) val = 0;
    if (val > cap) val = cap;
    if (CFEqual(k, CFSTR("MinimumFrameRate")))
      state->requestedMinFps = val;
    else
      state->requestedMaxFps = val;
    send_target_fps_locked(state);
  }
  pthread_mutex_unlock(&state->lock);
  [old release];
  return 0;
}
typedef void (^FrameHandler)(CVPixelBufferRef, CMTime);
static void clear_stills_locked(struct StreamState *state) {
  [state->stillZooms release];
  state->stillZooms = nil;
}

static int stop_stream_internal(CFTypeRef stream, bool releaseTorch) {
  struct StreamState *state = CMBaseObjectGetDerivedStorage(stream);
  if (!state->lockInit) return 0;
  pthread_mutex_lock(&state->lock);
  state->session++;
  clear_stills_locked(state);
  state->requestedZoom = state->deliveredZoom = 1;
  state->zoomRamp = false;
  // Always advance torchGen so any in-flight torch_set_level() open/wait started before
  // stop_stream() cannot finish and light the standalone LED after the stream stops.
  state->torchGen++;
  int fd = state->control ? state->control - 1 : -1;
  state->control = 0;
  int tfd = -1;
  if (releaseTorch) {
    // Close the torch descriptor without sending an explicit OFF so ikernel emits
    // ownership-aware RELEASE (preserving a flashlight turned back on from Android).
    tfd = state->torchFd ? state->torchFd - 1 : -1;
    state->torchFd = 0;
    state->torchLevel = 0.0f;
    state->torchRequestedLevel = 0.0f;
    state->torchConfirmedOn = false;
    state->torchOnDeadlineNs = 0;
    state->torchStatusValid = false;
  }
  state->hasStillOutput = false;
  pthread_mutex_unlock(&state->lock);
  if (tfd >= 0) close(tfd);
  if (fd >= 0) {
    shutdown(fd, SHUT_RDWR);
    close(fd);
  }
  pthread_mutex_lock(&state->lock);
  while (state->pumping &&
         !(state->hasPumpThread && pthread_equal(pthread_self(), state->pumpThread))) {
    pthread_cond_wait(&state->done, &state->lock);
  }
  pthread_mutex_unlock(&state->lock);
  return 0;
}

static int stop_stream(CFTypeRef stream) {
  return stop_stream_internal(stream, false);
}

static int invalidate_stream(CFTypeRef stream) {
  return stop_stream_internal(stream, true);
}
static bool scale_nv12(vImage_Buffer planes[2], uint8_t *bytes, size_t width, size_t height,
                       float zoom, uint16_t *cropW, uint16_t *cropH) {
  const size_t dstWidth = planes[0].width, dstHeight = planes[0].height;
  size_t cropWidth = width, cropHeight = height;
  if (width * dstHeight > height * dstWidth)
    cropWidth = (height * dstWidth / dstHeight) & ~(size_t)1;
  else if (width * dstHeight < height * dstWidth)
    cropHeight = (width * dstHeight / dstWidth) & ~(size_t)1;
  if (!cropWidth || !cropHeight) return false;
  // Combine aspect fill and the remaining zoom in the same vImage pass.
  // Round to a whole chroma sample, including at the smallest input size.
  if (zoom > 1) {
    cropWidth = 2 * MAX(1L, lround(cropWidth / (2.0 * zoom)));
    cropHeight = 2 * MAX(1L, lround(cropHeight / (2.0 * zoom)));
  }
  // NV12 shares one CbCr pair among four luma samples. Use the same even origin for both planes.
  const size_t left = ((width - cropWidth) / 2) & ~(size_t)1;
  const size_t top = ((height - cropHeight) / 2) & ~(size_t)1;
  *cropW = cropWidth;
  *cropH = cropHeight;
  vImage_Error err = kvImageNoError;
  for (size_t p = 0; p < 2 && !err; ++p) {
    size_t subsample = p ? 2 : 1;
    uint8_t *plane = p ? bytes + width * height : bytes;
    uint8_t *start = plane + (top / subsample) * width + left;
    vImage_Buffer src = {start, cropHeight / subsample, cropWidth / subsample, width};
    vImage_Buffer dst = planes[p];
    if (src.width == dst.width && src.height == dst.height) {
      for (size_t y = 0; y < src.height; ++y)
        memcpy((uint8_t *)dst.data + y * dst.rowBytes, start + y * width, cropWidth);
    } else {
      err = p ? vImageScale_CbCr8(&src, &dst, NULL, kvImageNoFlags)
              : vImageScale_Planar8(&src, &dst, NULL, kvImageNoFlags);
    }
  }
  return err == kvImageNoError;
}

static bool fill_nv12(CVPixelBufferRef pixel, uint8_t *bytes, size_t width, size_t height,
                      float zoom, uint16_t *cropW, uint16_t *cropH) {
  if (CVPixelBufferGetPlaneCount(pixel) != 2 || CVPixelBufferLockBaseAddress(pixel, 0))
    return false;
  vImage_Buffer planes[2];
  for (size_t p = 0; p < 2; ++p)
    planes[p] = (vImage_Buffer){CVPixelBufferGetBaseAddressOfPlane(pixel, p),
                                 CVPixelBufferGetHeightOfPlane(pixel, p),
                                 CVPixelBufferGetWidthOfPlane(pixel, p),
                                 CVPixelBufferGetBytesPerRowOfPlane(pixel, p)};
  bool ok = scale_nv12(planes, bytes, width, height, zoom, cropW, cropH);
  CVPixelBufferUnlockBaseAddress(pixel, 0);
  return ok;
}

static bool read_all(int fd, void *out, size_t length) {
  uint8_t *p = out;
  while (length) {
    ssize_t n = read(fd, p, length);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    p += n;
    length -= n;
  }
  return true;
}

struct FrameSize { uint32_t width, height; };

static bool supported_size(struct FrameSize size) {
  return size.width >= 2 && size.height >= 2 && !((size.width | size.height) & 1) &&
         (uint64_t)size.width * size.height <= 4096 * 3072;
}

// A video-data output may request packed BGRA independently of the viewfinder.
// Convert the wire planes directly at native size. Reuse one pump-local scratch
// buffer for resized outputs so they use the same crop as the NV12 path.
struct NV12Scratch { uint8_t *bytes; size_t capacity; };

static bool fill_bgra(CVPixelBufferRef pixel, uint8_t *bytes, size_t width, size_t height,
                      struct NV12Scratch *scratch, float zoom, uint16_t *cropW, uint16_t *cropH) {
  size_t w = CVPixelBufferGetWidth(pixel), h = CVPixelBufferGetHeight(pixel);
  vImage_Buffer planes[2] = {{bytes, height, width, width},
                             {bytes + width * height, height / 2, width / 2, width}};
  if (w != width || h != height || zoom > 1) {
    if (w > UINT32_MAX || h > UINT32_MAX || !supported_size((struct FrameSize){w, h}))
      return false;
    size_t length = w * h * 3 / 2;
    if (length > scratch->capacity) {
      uint8_t *grown = realloc(scratch->bytes, length);
      if (!grown) return false;
      scratch->bytes = grown;
      scratch->capacity = length;
    }
    uint8_t *data = scratch->bytes;
    planes[0] = (vImage_Buffer){data, h, w, w};
    planes[1] = (vImage_Buffer){data + w * h, h / 2, w / 2, w};
    if (!scale_nv12(planes, bytes, width, height, zoom, cropW, cropH)) return false;
  }
  if (CVPixelBufferLockBaseAddress(pixel, 0)) return false;
  bool ok = nv12_to_bgra(planes, pixel, kvImage_YpCbCrToARGBMatrix_ITU_R_601_4, false);
  CVPixelBufferUnlockBaseAddress(pixel, 0);
  return ok;
}

// Fig supplies a handler and pool per enabled output. A video-data consumer
// can have a different pool from the preview. Only StillImage takes tag 1.
// Called with the stream lock held. The pump owns the snapshot during callbacks.
static NSArray *stream_outputs(NSDictionary *props, bool *hasStill, bool starting) {
  NSDictionary *enabled = props[@"VideoOutputsEnabled"];
  NSMutableArray *outputs = [NSMutableArray array];
  *hasStill = false;
  for (NSString *name in enabled) {
    if (![name isKindOfClass:[NSString class]] ||
        ![enabled[name] respondsToSelector:@selector(boolValue)] || ![enabled[name] boolValue])
      continue;
    BOOL still = [name isEqualToString:@"StillImage"];
    BOOL preview = [name isEqualToString:@"PrimaryScaler"];
    id handler = props[@"VideoOutputHandlers"][name];
    id config = props[@"VideoOutputConfigurations"][name];
    id block = [handler isKindOfClass:[NSDictionary class]] ? handler[@"PixelBufferHandler"] : nil;
    id pool = [config isKindOfClass:[NSDictionary class]] ? config[@"BufferPool"] : nil;
    if (!block || block == [NSNull null] || !pool || pool == [NSNull null]) {
      // Preserve the startup contract for the two advertised outputs. Fig may
      // set the three dictionaries separately while preview is running.
      if (starting && (preview || still)) return nil;
      continue;
    }
    *hasStill |= still;
    NSDictionary *output = @{@"BufferPool" : pool, @"PixelBufferHandler" : block,
                             @"StillImage" : @(still), @"Preview" : @(preview)};
    if (preview)
      [outputs insertObject:output atIndex:0];
    else
      [outputs addObject:output];
  }
  return outputs;
}

static void pump(CFTypeRef stream, int fd, uint64_t session, CFStringRef port) {
  NSArray *outputs = nil;
  struct NV12Scratch scratch = {0};
  struct StreamState *state = CMBaseObjectGetDerivedStorage(stream);
  uint8_t *buf = NULL;
  int count = 0;
  bool active;
  pthread_mutex_lock(&state->lock);
  state->pumpThread = pthread_self();
  state->hasPumpThread = true;
  active = (state->session == session && state->control != 0);
  if (active) {
    const uint8_t enableMeta = CAMERA_CMD_ENABLE_SCENE_META;
    ssize_t en;
    do {
      en = send(fd, &enableMeta, 1, MSG_DONTWAIT);
    } while (en < 0 && errno == EINTR);
  }
  pthread_mutex_unlock(&state->lock);
  struct FrameSize sizes[2];
  if (active && read_all(fd, sizes, sizeof(sizes)) &&
      supported_size(sizes[0]) && supported_size(sizes[1])) {
    pthread_mutex_lock(&state->lock);
    struct SceneMeta sceneMeta = state->sceneMeta;
    pthread_mutex_unlock(&state->lock);
    size_t capacity = MAX((size_t)sizes[0].width * sizes[0].height,
                          (size_t)sizes[1].width * sizes[1].height);
    buf = malloc(8 + capacity * 3 / 2);
    int64_t first = 0;
    CMTime base = kCMTimeInvalid;
    // The viewfinder and recorder both retain buffers from this continuous output.
    // Bound the backlog without limiting individual still requests.
    NSDictionary *captureLimits = @{(id)kCVPixelBufferPoolAllocationThresholdKey : @6};
    // VT holds source buffers while MediaCodec starts and returns its parameter sets.
    // Keep 18 buffers for 30 fps (~400 ms headroom) and allow 32 only for 60 fps (~500 ms).
    NSDictionary *startupLimits30 = @{(id)kCVPixelBufferPoolAllocationThresholdKey : @18};
    NSDictionary *startupLimits60 = @{(id)kCVPixelBufferPoolAllocationThresholdKey : @32};
    int drainFrames = 0;
    float opticalZoom = 1;
    while (buf && active) {
      uint8_t tag = 0;
      if (!read_all(fd, &tag, 1)) break;
      if (tag == CAMERA_FRAME_TAG_OPTICAL_ZOOM && state->maxOpticalZoom >= 1) {
        if (!read_all(fd, &opticalZoom, sizeof(opticalZoom)) || !isfinite(opticalZoom) ||
            opticalZoom < 1 || opticalZoom > 128) break;
        continue;
      }
      if (tag == CAMERA_FRAME_TAG_SCENE_META) {
        struct SceneMeta nextMeta;
        if (!read_all(fd, &nextMeta, sizeof(nextMeta))) break;
        if (isfinite(nextMeta.normalizedSnr) && isfinite(nextMeta.exposureTimeSec)) {
          sceneMeta = nextMeta;
          pthread_mutex_lock(&state->lock);
          state->sceneMeta = nextMeta;
          pthread_mutex_unlock(&state->lock);
        }
        continue;
      }
      if (tag > 1) break;
      int frameWidth = sizes[tag].width, frameHeight = sizes[tag].height;
      if (!read_all(fd, buf, 8 + (size_t)frameWidth * frameHeight * 3 / 2)) break;
      @autoreleasepool {
        NSArray *previous = nil;
        bool highFps = false;
        pthread_mutex_lock(&state->lock);
        active = (state->session == session && state->control != 0);
        if (active) send_zoom_locked(state);
        // Tag 1 replies are FIFO. A JPEG can finish after the slider has
        // moved again, even if its physical lens never changed.
        float requested = state->requestedZoom;
        if (active && tag == 1 && state->stillZooms.count) {
          requested = state->stillZooms.firstObject.floatValue;
          [state->stillZooms removeObjectAtIndex:0];
        }
        // A lens switch can take effect several frames after the request.
        // Only crop the part this frame's physical lens hasn't supplied.
        float digitalZoom = fmaxf(1, capture_zoom(state, requested) / opticalZoom);
        // When zooming out, a queued telephoto frame still covers the
        // guest's 3x field. Feeding 3.2x back would reapply calibration.
        float guestStop = opticalZoom == state->threeXStop ? 3 : opticalZoom;
        float zoom = fmaxf(guestStop, requested);
        highFps = (state->maxFrameRate >= 60 && state->requestedMaxFps == 60);
        if (active && (!outputs || state->outputsChanged)) {
          previous = outputs;
          outputs = [stream_outputs(state->properties, &state->hasStillOutput, false) retain];
          state->outputsChanged = false;
        }
        pthread_mutex_unlock(&state->lock);
        [previous release];
        if (!active) break;
        int64_t ts;
        memcpy(&ts, buf, sizeof(ts));
        if (!first) {
          first = ts;
          base = CMClockGetTime(CMClockGetHostTimeClock());
        }
        CMTime pts = CMTimeAdd(base, CMTimeMake(ts - first, 1000000000));
        NSDictionary *limits = captureLimits;
        if (tag == 0) {
          NSDictionary *startupLimits = highFps ? startupLimits60 : startupLimits30;
          if (cameraEncoderStarting()) {
            drainFrames = 3;
            limits = startupLimits;
          } else if (drainFrames) {
            --drainFrames;
            limits = startupLimits;
          }
        }
        for (NSDictionary *output in outputs) {
          BOOL still = [output[@"StillImage"] boolValue];
          if (still != (tag == 1))
            continue;
          CVPixelBufferPoolRef pool = (CVPixelBufferPoolRef)output[@"BufferPool"];
          FrameHandler emit = output[@"PixelBufferHandler"];
          CVPixelBufferRef pixel = NULL;
          if (CVPixelBufferPoolCreatePixelBufferWithAuxAttributes(
                  NULL, pool, still ? NULL : (CFDictionaryRef)limits, &pixel))
            continue;  // a busy pool must not starve the other consumers
          OSType format = CVPixelBufferGetPixelFormatType(pixel);
          uint16_t cropW = frameWidth, cropH = frameHeight;
          bool nv12 = format == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
                      format == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
          bool filled = nv12 ? fill_nv12(pixel, buf + 8, frameWidth, frameHeight, digitalZoom, &cropW, &cropH)
                             : !still && format == kCVPixelFormatType_32BGRA &&
                                   fill_bgra(pixel, buf + 8, frameWidth, frameHeight, &scratch,
                                             digitalZoom, &cropW, &cropH);
          if (!filled) {
            CVPixelBufferRelease(pixel);
            continue;
          }
          bool preview = [output[@"Preview"] boolValue];
          if (!still && (preview || supports_zoom(state))) {
            pthread_mutex_lock(&state->lock);
            if (state->session == session) {
              state->deliveredZoom = zoom;
              if (preview) preview_crop(state, cropW, cropH);
            }
            pthread_mutex_unlock(&state->lock);
          }
          if (nv12)
            CVBufferSetAttachment(pixel, kCVImageBufferYCbCrMatrixKey,
                                  kCVImageBufferYCbCrMatrix_ITU_R_601_4,
                                  kCVAttachmentMode_ShouldPropagate);
          bool aeStable = (sceneMeta.flags & SCENE_META_AE_STABLE) != 0;
          bool aeLimits = (sceneMeta.flags & SCENE_META_AE_LIMITS_REACHED) != 0;
          bool darkScene = (sceneMeta.flags & SCENE_META_DARK_SCENE) != 0;
          CFDictionaryRef ptsDict = CMTimeCopyAsDictionary(pts, kCFAllocatorDefault);
          NSMutableDictionary *metadata = [NSMutableDictionary dictionaryWithDictionary:@{
            @"PortType" : (NSString *)port,
            @"LuxLevel" : @(sceneMeta.lux),
            @"NormalizedSNR" : @(sceneMeta.normalizedSnr),
            @"NormalizedSNRQsum" : @(sceneMeta.normalizedSnr),
            @"SNR" : @(sceneMeta.normalizedSnr),
            @"ExposureTime" : @((double)sceneMeta.exposureTimeSec),
            @"AGC" : @(sceneMeta.agc),
            @"AEStable" : @(aeStable),
            @"AELimitsReached" : @(aeLimits),
            @"AEAverage" : @(darkScene ? 40 : 128),
            @"AETarget" : @128
          }];
          if (supports_zoom(state)) {
            metadata[@"ZoomFactor"] = @(zoom);
            metadata[@"DigitalZoomRatio"] = @(digitalZoom);
          }
          if (ptsDict) {
            metadata[@"OriginalPresentationTimeStamp"] = (id)ptsDict;
            CFRelease(ptsDict);
          }
          CVBufferSetAttachment(pixel, CFSTR("MetadataDictionary"),
                                (CFTypeRef)metadata,
                                kCVAttachmentMode_ShouldPropagate);
          emit(pixel, pts);
          if (output == outputs.firstObject)
            count++;
          CVPixelBufferRelease(pixel);
          // A handler can stop its own stream without waiting for the pump.
          if (output != outputs.lastObject) {
            pthread_mutex_lock(&state->lock);
            active = state->session == session && state->control != 0;
            pthread_mutex_unlock(&state->lock);
            if (!active) break;
          }
        }
      }
    }
  }
  [outputs release];
  free(scratch.bytes);
  free(buf);
  close(fd);
  int staleControl = -1;
  pthread_mutex_lock(&state->lock);
  if (state->session == session) {
    if (state->control) {
      staleControl = state->control - 1;
      state->control = 0;
    }
    clear_stills_locked(state);
    state->hasStillOutput = false;
  }
  state->hasPumpThread = false;
  state->pumping = false;
  pthread_cond_broadcast(&state->done);
  pthread_mutex_unlock(&state->lock);
  if (staleControl >= 0) close(staleControl);
  fprintf(stderr, "camera-provider stopped after %d frames\n", count);
  CFRelease(stream);
}
static int start_stream(CFTypeRef stream) {
  struct StreamState *state = CMBaseObjectGetDerivedStorage(stream);
  pthread_mutex_lock(&state->lock);
  if (state->control) {
    pthread_mutex_unlock(&state->lock);
    return 0;
  }
  if (state->pumping && state->hasPumpThread &&
      pthread_equal(pthread_self(), state->pumpThread)) {
    pthread_mutex_unlock(&state->lock);
    return -12780;
  }
  while (state->pumping)
    pthread_cond_wait(&state->done, &state->lock);
  if (state->control) {
    pthread_mutex_unlock(&state->lock);
    return 0;
  }
  bool hasStillOutput;
  if (!stream_outputs(state->properties, &hasStillOutput, true).count) {
    pthread_mutex_unlock(&state->lock);
    return -12780;
  }
  CFStringRef port = state->port;
  const char *device = state->device;
  uint64_t expectedSession = state->session;
  pthread_mutex_unlock(&state->lock);

  int fd = open(device, O_RDWR | O_CLOEXEC);
  if (fd < 0) {
    perror("camera-provider open");
    return -12780;
  }
  int control = fcntl(fd, F_DUPFD_CLOEXEC, 0);
  if (control < 0) {
    close(fd);
    return -12780;
  }

  pthread_mutex_lock(&state->lock);
  if (state->control || state->session != expectedSession) {
    int alreadyRunning = state->control != 0;
    pthread_mutex_unlock(&state->lock);
    close(control);
    close(fd);
    return alreadyRunning ? 0 : -12780;
  }
  while (state->pumping)
    pthread_cond_wait(&state->done, &state->lock);
  if (state->control || state->session != expectedSession) {
    int alreadyRunning = state->control != 0;
    pthread_mutex_unlock(&state->lock);
    close(control);
    close(fd);
    return alreadyRunning ? 0 : -12780;
  }
  uint64_t session = ++state->session;
  state->hasStillOutput = hasStillOutput;
  start_controls(state, control);
  state->pumping = true;
  state->hasPumpThread = false;
  if (state->torchFd) torch_drain_locked(state, state->torchFd - 1);
  if (state->torchFd && state->torchRequestedLevel > 0.0f &&
      (state->torchLevel > 0.0f || torch_retains_request(state))) {
    (void)torch_send_request(state->torchFd - 1, TORCH_REQUEST_ON, state->torchRequestedLevel);
    state->torchOwnershipConfirmed = false;
    state->torchConfirmedOn = false;
    state->torchOnDeadlineNs = torch_now_ns() + 500000000ULL;
  }
  if (state->requestedMaxFps > 0 || state->requestedMinFps > 0)
    send_target_fps_locked(state);
  CFRetain(stream);
  pthread_mutex_unlock(&state->lock);
  dispatch_async(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0),
                 ^{
                   pump(stream, fd, session, port);
                 });
  return 0;
}

static void stream_dispose(CFTypeRef o) {
  invalidate_stream(o);
  struct StreamState *state = CMBaseObjectGetDerivedStorage(o);
  [state->properties release];
  state->properties = nil;
  if (state->port) CFRelease(state->port);
  if (state->unique) CFRelease(state->unique);
  state->port = state->unique = NULL;
  if (state->lockInit) {
    pthread_cond_destroy(&state->done);
    pthread_mutex_destroy(&state->lock);
    state->lockInit = false;
  }
}
static int stop(CFTypeRef o) {
  (void)o;
  return 0;
}
struct StreamMethods {
  uintptr_t version;
  int (*start)(CFTypeRef);
  int (*stop)(CFTypeRef);
  void *reserved[21];
};
static const struct StreamMethods stream_methods = {
    1, start_stream, stop_stream, {0}};
static const uintptr_t device_methods[24] = {1};
static const struct Base stream_base = {.version = 1,
                                        .storage = sizeof(struct StreamState),
                                        .copy = stream_copy,
                                        .finalize = stream_dispose,
                                        .set = set,
                                        .invalidate = invalidate_stream};
static const struct Table stream_table = {NULL, &stream_base, &stream_methods};
static int device_copy(CFTypeRef o, CFStringRef k, CFAllocatorRef a,
                       CFTypeRef *out) {
  (void)a;
  *out = NULL;
  if (CFEqual(k, CFSTR("SupportedPropertiesDictionary")))
    *out = CFRetain((CFTypeRef) @{
      @"StreamArray" : [NSDictionary dictionary],
      @"Clock" : [NSDictionary dictionary]
    });
  else if (CFEqual(k, CFSTR("Clock")))
    *out = CFRetain(CMClockGetHostTimeClock());
  else if (CFEqual(k, CFSTR("StreamArray")))
    *out = CFRetain(*(CFArrayRef *)CMBaseObjectGetDerivedStorage(o));
  return *out ? 0 : -12784;
}
static void dispose(CFTypeRef dev) {
  CFArrayRef arr = *(CFArrayRef *)CMBaseObjectGetDerivedStorage(dev);
  if (arr)
    CFRelease(arr);
}
static const struct Base dev_base = {.version = 1,
                                     .storage = sizeof(CFArrayRef),
                                     .copy = device_copy,
                                     .invalidate = stop,
                                     .finalize = dispose};
static const struct Table dev_table = {NULL, &dev_base, device_methods};
int ISPCaptureDeviceCreate(CFAllocatorRef alloc, CFTypeRef deviceID,
                           CFTypeRef *out) {
  (void)deviceID;
  NSDictionary *profile = [NSDictionary dictionaryWithContentsOfFile:
      @"/System/Library/PrivateFrameworks/CMCapture.framework/D27/AVCaptureSession.plist"];
  NSMutableArray *streams = [NSMutableArray array];
  NSArray *devices = profile[@"AVCaptureDevices"];
  for (NSDictionary *device in devices) {
    NSString *name = device[@"uniqueName"];
    if (![name isKindOfClass:[NSString class]]) continue;
    // fwprep names each prepared device's stream; a profile prepared before it did, by name.
    int kind = [device[@"iDroidStream"] intValue];
    if (!kind && [name isEqualToString:@"Front Camera"]) kind = 7;
    if (!kind && [name isEqualToString:@"Back Camera"]) kind = 5;
    const char *path = kind == 5 ? "/dev/idroid-camera-stream"
                     : kind == 6 ? "/dev/idroid-camera-ultrawide-stream"
                     : kind == 7 ? "/dev/idroid-camera-front-stream" : NULL;
    if (!path) continue;
    BOOL front = kind == 7;
    NSString *port = device[@"iDroidPortType"];
    if (![port isKindOfClass:[NSString class]])
      port = front ? @"PortTypeFront" : kind == 6 ? @"PortTypeBackSuperWide" : @"PortTypeBack";
    NSDictionary *formats = device[@"MultiStream"][@"FigCaptureStreamFormats"];
    // Prepared profiles have one physical stream format per wide-angle lens.
    NSDictionary *format = formats.count == 1 ? [formats allValues].firstObject : nil;
    if (!format) continue;
    CFTypeRef stream = NULL;
    int err = CMDerivedObjectCreate(alloc, &stream_table, FigCaptureStreamGetClassID(), &stream);
    if (err) return err;
    struct StreamState *state = CMBaseObjectGetDerivedStorage(stream);
    pthread_mutex_init(&state->lock, NULL);
    pthread_cond_init(&state->done, NULL);
    state->lockInit = true;
    state->width = [format[@"SensorWidth"] intValue];
    state->height = [format[@"SensorHeight"] intValue];
    int maxFps = [format[@"MaxFrameRate"] intValue];
    state->maxFrameRate = maxFps >= 60 ? 60 : 30;
    state->front = front;
    NSNumber *maximum = device[@"iDroidOpticalZoomMax"];
    if (!front && [maximum isKindOfClass:[NSNumber class]] &&
        maximum.doubleValue >= 1 && maximum.doubleValue <= 128) {
      state->maxOpticalZoom = maximum.floatValue;
      state->threeXStop = three_x_stop(kind, state->maxOpticalZoom);
    }
    state->device = path;
    state->port = CFRetain((CFStringRef)port);
    state->unique = CFRetain((CFStringRef)name);
    state->properties = [device[@"iDroidLensProperties"] mutableCopy];
    state->sceneMeta = (struct SceneMeta){
        SCENE_META_AE_STABLE, 400, 32.0f, 1.0f / 100.0f, 256};
    [streams addObject:(id)stream];
    CFRelease(stream);
  }
  if (!streams.count) return -12780;
  int err = CMDerivedObjectCreate(alloc, &dev_table, FigCaptureDeviceGetClassID(), out);
  if (!err)
    *(CFArrayRef *)CMBaseObjectGetDerivedStorage(*out) = CFArrayCreateCopy(alloc, (CFArrayRef)streams);
  fprintf(stderr, "camera-provider create %d\n", err);
  return err;
}

__attribute__((constructor)) static void registerCameraEncoder(void) {
  registerVideoEncoder(kCMVideoCodecType_H264, nil);
}
