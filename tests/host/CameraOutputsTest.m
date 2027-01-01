// SPDX-License-Identifier: GPL-3.0-or-later
// On macOS: clang tests/host/CameraOutputsTest.m -framework Foundation -framework CoreMedia
//   -framework CoreVideo -framework Accelerate -o /tmp/camera-outputs && /tmp/camera-outputs
#import "../../guest/camera/provider.m"
#include <assert.h>

// Stand in for the private object factory. The pump and pixel pools are real.
static struct StreamState state;
void *CMBaseObjectGetDerivedStorage(CFTypeRef stream) { return &state; }
const void *FigCaptureDeviceGetClassID(void) { abort(); }
const void *FigCaptureStreamGetClassID(void) { abort(); }
int CMDerivedObjectCreate(CFAllocatorRef a, const void *b, const void *c, CFTypeRef *d) { abort(); }
void registerVideoEncoder(OSType codec, NSString *identifier) {}
bool cameraEncoderStarting(void) { return false; }

static NSDictionary *pool_config(int width, int height, OSType format) {
  NSDictionary *attrs = @{(id)kCVPixelBufferWidthKey: @(width),
                          (id)kCVPixelBufferHeightKey: @(height),
                          (id)kCVPixelBufferPixelFormatTypeKey: @(format)};
  CVPixelBufferPoolRef pool = NULL;
  assert(!CVPixelBufferPoolCreate(NULL, NULL, (CFDictionaryRef)attrs, &pool));
  NSDictionary *config = @{@"BufferPool": (id)pool};
  CVPixelBufferPoolRelease(pool);
  return config;
}

static NSDictionary *configuration(int width, int height) {
  return pool_config(width, height, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
}

static void test_dynamic_outputs(void) {
  @autoreleasepool {
    CFTypeRef stream = CFSTR("test");
    pthread_mutex_init(&state.lock, NULL);
    pthread_cond_init(&state.done, NULL);
    state.lockInit = true;
    int pair[2];
    assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    start_controls(&state, pair[0]);
    preview_crop(&state, 1440, 1080);
    NSDictionary *af = @{@"hStart": @950, @"vStart": @0, @"width": @50, @"height": @50};
    NSDictionary *ae = @{@"hStart": @0, @"vStart": @950, @"width": @50, @"height": @50};
    set(stream, CFSTR("AFWindowParams"), (CFTypeRef)@[af]);
    set(stream, CFSTR("ExposureBias"), (CFTypeRef)@1024);
    set(stream, CFSTR("ExposureBias"), (CFTypeRef)@(NAN));
    set(stream, CFSTR("ExposureBias"), (CFTypeRef)@0);
    set(stream, CFSTR("AEWindowParams"), (CFTypeRef)ae);
    uint8_t commands[12];
    assert(recv(pair[1], commands, sizeof(commands), MSG_DONTWAIT) == 11);
    assert(commands[0] == 248 && commands[5] == 108 && commands[6] == 135);
    close(pair[0]);
    close(pair[1]);
    assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    start_controls(&state, pair[0]);
    preview_crop(&state, 1440, 1080);
    preview_crop(&state, 1440, 1080);
    const uint8_t replay[] = {108, 135, 5, 160, 4, 56};
    assert(recv(pair[1], commands, sizeof(commands), MSG_DONTWAIT) == sizeof(replay));
    assert(!memcmp(commands, replay, sizeof(replay)));
    set(stream, CFSTR("ExposureBias"), NULL);
    set(stream, CFSTR("AEWindowParams"), NULL);
    assert(recv(pair[1], commands, sizeof(commands), MSG_DONTWAIT) == 6);
    assert(commands[0] == 96 && commands[1] == 248);
    close(pair[0]);
    close(pair[1]);
    assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    start_controls(&state, pair[0]);
    preview_crop(&state, 1440, 1080);
    // Only the surviving focus point is replayed, without the old +2 EV.
    assert(recv(pair[1], commands, sizeof(commands), MSG_DONTWAIT) == 5);
    assert(commands[0] == 248);
    set(stream, CFSTR("AutoFocusNow"), (CFTypeRef)@YES);
    assert(recv(pair[1], commands, sizeof(commands), MSG_DONTWAIT) == 5);
    assert(commands[0] == 248);
    set(stream, CFSTR("AFWindowParams"), NULL);
    assert(recv(pair[1], commands, sizeof(commands), MSG_DONTWAIT) == 1);
    assert(commands[0] == 2 && !state.point && !state.bias);
    close(pair[0]);
    close(pair[1]);
    state.control = 0;
    __block int previews = 0, frames = 0, photos = 0;
    __block CMTime previewTime = kCMTimeInvalid;
    NSDictionary *previewOnly = @{@"PrimaryScaler": @YES, @"StillImage": @YES, @"Extra": @NO};
    NSDictionary *both = @{@"PrimaryScaler": @YES, @"StillImage": @YES, @"Extra": @YES};
    FrameHandler preview = ^(CVPixelBufferRef image, CMTime pts) {
      assert(CVPixelBufferGetWidth(image) == 1440);
      previewTime = pts;
      if (++previews == 1)
        set(stream, CFSTR("VideoOutputsEnabled"), (CFTypeRef)both);
    };
    FrameHandler data = ^(CVPixelBufferRef image, CMTime pts) {
      assert(CVPixelBufferGetWidth(image) == 640 && CVPixelBufferGetHeight(image) == 480);
      assert(CMTIME_IS_VALID(pts) && CMTimeCompare(pts, previewTime) == 0);
      assert(!CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly));
      assert(*(uint8_t *)CVPixelBufferGetBaseAddressOfPlane(image, 0) == 42);
      CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
      if (++frames == 2)
        set(stream, CFSTR("VideoOutputsEnabled"), (CFTypeRef)previewOnly);
    };
    FrameHandler photo = ^(CVPixelBufferRef image, CMTime pts) { photos++; };
    NSDictionary *handlers = @{@"PrimaryScaler": @{@"PixelBufferHandler": [[preview copy] autorelease]},
                               @"Extra": @{@"PixelBufferHandler": [[data copy] autorelease]},
                               @"StillImage": @{@"PixelBufferHandler": [[photo copy] autorelease]}};
    NSDictionary *configs = @{@"PrimaryScaler": configuration(1440, 1080),
                              @"Extra": configuration(640, 480), @"StillImage": configuration(16, 16)};
    set(stream, CFSTR("VideoOutputHandlers"), (CFTypeRef)handlers);
    set(stream, CFSTR("VideoOutputConfigurations"), (CFTypeRef)configs);
    set(stream, CFSTR("VideoOutputsEnabled"), (CFTypeRef)previewOnly);

    FILE *input = tmpfile();
    assert(input);
    struct FrameSize sizes[] = {{1440, 1080}, {16, 16}};
    assert(fwrite(sizes, sizeof sizes, 1, input) == 1);
    uint8_t *pixels = malloc(1440 * 1080 * 3 / 2);
    memset(pixels, 42, 1440 * 1080 * 3 / 2);
    for (int i = 0; i < 5; ++i) {
      uint8_t tag = i == 2;
      int64_t ts = 1000000000LL + i * 33333333LL;
      assert(fwrite(&tag, 1, 1, input) == 1);
      assert(fwrite(&ts, sizeof ts, 1, input) == 1);
      assert(fwrite(pixels, sizes[tag].width * sizes[tag].height * 3 / 2, 1, input) == 1);
    }
    free(pixels);
    rewind(input);
    state.control = dup(fileno(input)) + 1;
    state.pumping = true;
    pump(CFRetain(stream), dup(fileno(input)), state.session, CFSTR("PortTypeFront"));
    fclose(input);
    assert(previews == 4 && frames == 2 && photos == 1);
    stream_dispose(stream);
  }
}

static void init_stream(void) {
  assert(!state.lockInit && !state.properties);
  pthread_mutex_init(&state.lock, NULL);
  pthread_cond_init(&state.done, NULL);
  state.lockInit = true;
}

static void test_fps_and_flash_commands(void) {
  init_stream();
  CFTypeRef stream = CFSTR("fps-and-flash");
  state.front = false;
  state.maxFrameRate = 60;
  state.hasStillOutput = true;
  int pair[2];
  assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
  start_controls(&state, pair[0]);
  assert(!set(stream, CFSTR("MinimumFrameRate"), (CFTypeRef)@15));
  assert(!set(stream, CFSTR("MaximumFrameRate"), (CFTypeRef)@60));
  assert(!set(stream, CFSTR("StillImageCaptureNow"),
              (CFTypeRef)@{@"FlashMode": @"ForceFlashOn"}));
  assert(!set(stream, CFSTR("StillImageCaptureNow"),
              (CFTypeRef)@{@"FlashMode": @"ForceFlashOff"}));
  uint8_t commands[8];
  const uint8_t expected[] = {6, 15, 30, 6, 15, 60, 3, 1};
  assert(recv(pair[1], commands, sizeof(commands), MSG_DONTWAIT) == sizeof(expected));
  assert(!memcmp(commands, expected, sizeof(expected)));
  assert(state.stillZooms.count == 2);
  state.control = 0;
  close(pair[0]);
  close(pair[1]);
  stream_dispose(stream);
  assert(!state.stillZooms);
}

static FILE *small_frames(bool zeroTimestamps) {
  FILE *input = tmpfile();
  assert(input);
  struct FrameSize sizes[] = {{16, 16}, {16, 16}};
  assert(fwrite(sizes, sizeof sizes, 1, input) == 1);
  uint8_t pixels[16 * 16 * 3 / 2];
  memset(pixels, 42, sizeof pixels);
  for (int i = 0; i < 3; ++i) {
    uint8_t tag = 0;
    int64_t ts = zeroTimestamps ? (i < 2 ? 0 : 1000000000000LL)
                                : 1000000000LL + i * 33333333LL;
    assert(fwrite(&tag, 1, 1, input) == 1);
    assert(fwrite(&ts, sizeof ts, 1, input) == 1);
    assert(fwrite(pixels, sizeof pixels, 1, input) == 1);
  }
  return input;
}

static void run_small_frames(CFTypeRef stream, bool zeroTimestamps) {
  FILE *input = small_frames(zeroTimestamps);
  rewind(input);
  state.control = dup(fileno(input)) + 1;
  state.pumping = true;
  pump(CFRetain(stream), dup(fileno(input)), state.session, CFSTR("PortTypeFront"));
  fclose(input);
}

static void test_three_x_scale(void) {
  // A nominal 3.2x stop need not be represented by exactly 3.2 on the wire.
  const float native = 3.1996703f;
  assert(!three_x_stop(5, 1) && !three_x_stop(5, 3) && !three_x_stop(5, 5));
  assert(!three_x_stop(6, native) && !three_x_stop(7, native));
  struct StreamState s = {.threeXStop = three_x_stop(5, native)};
  float previous = 0;
  for (int n = 1000; n <= 16000; n++) {
    s.requestedZoom = n / 1000.0f;
    float z = capture_zoom(&s, s.requestedZoom);
    assert(z > previous);
    if (n <= 2000 || n >= 4000) assert(z == s.requestedZoom);
    if (n < 3000) assert(z < native);
    if (n == 3000) assert(z == native);
    if (n > 3000) assert(z > native);
    previous = z;
  }
  s.threeXStop = 0;
  s.requestedZoom = 3;
  assert(capture_zoom(&s, s.requestedZoom) == 3);
}

static void test_optical_zoom(void) {
  init_stream();
  CFTypeRef stream = CFSTR("physical-lens");
  state.port = CFRetain(CFSTR("PortTypeBack"));
  state.unique = CFRetain(CFSTR("Back Camera"));
  state.front = false;
  state.width = state.height = 16;
  CFTypeRef value = NULL;
  assert(stream_copy(stream, CFSTR("CMIOVideoZoomFactor"), NULL, &value) != 0);
  state.maxOpticalZoom = 3.2f;
  state.threeXStop = three_x_stop(5, state.maxOpticalZoom);
  assert(!stream_copy(stream, CFSTR("MaxZoomFactor"), NULL, &value));
  assert([(NSNumber *)value doubleValue] == 16);
  CFRelease(value);
  const CFStringRef key = CFSTR("CMIOVideoZoomFactor");
  assert(set(stream, key, (CFTypeRef)@"wrong") != 0);
  assert(set(stream, key, (CFTypeRef)@(NAN)) != 0);
  assert(set(stream, key, (CFTypeRef)@(-1)) != 0);
  assert(!set(stream, key, (CFTypeRef)@1000) && state.requestedZoom == 16);
  assert(!set(stream, key, (CFTypeRef)@16));
  // Magnifier opens with its previous slider position, followed by the
  // capture graph's default ZoomFactor. Only the optical request is capped.
  assert(!set(stream, CFSTR("ZoomFactor"), (CFTypeRef)@1) && state.requestedZoom == 16);
  int pair[2];
  assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
  start_controls(&state, pair[0]);
  assert(!set(stream, key, (CFTypeRef)@12));
  assert(!set(stream, CFSTR("ZoomFactor"), (CFTypeRef)@1));
  assert(state.requestedZoom == 12);
  assert(!stream_copy(stream, key, NULL, &value));
  assert([(NSNumber *)value floatValue] == 1);
  CFRelease(value);
  uint8_t cmd[16];
  assert(recv(pair[1], cmd, sizeof(cmd), MSG_DONTWAIT) == 5 && cmd[0] == 7);
  float factor;
  memcpy(&factor, cmd + 1, 4);
  assert(factor == 3.2f);
  assert(!set(stream, key, NULL));
  assert(recv(pair[1], cmd, sizeof(cmd), MSG_DONTWAIT) == 5 && cmd[0] == 7);
  memcpy(&factor, cmd + 1, 4);
  assert(factor == 1);
  for (NSString *property in @[@"CMIOVideoZoomFactor", @"ZoomFactor"]) {
    assert(!set(stream, (CFStringRef)property, (CFTypeRef)@2.99));
    assert(recv(pair[1], cmd, sizeof(cmd), MSG_DONTWAIT) == 5 && cmd[0] == 7);
    memcpy(&factor, cmd + 1, 4);
    assert(factor > 3 && factor < 3.2f);
    assert(!set(stream, (CFStringRef)property, (CFTypeRef)@3));
    assert(recv(pair[1], cmd, sizeof(cmd), MSG_DONTWAIT) == 5 && cmd[0] == 7);
    memcpy(&factor, cmd + 1, 4);
    assert(factor == 3.2f && state.requestedZoom == 3);
  }
  // Three successful shutters. Only two replies arrive before EOF. A
  // failed send before them must not shift the FIFO.
  state.hasStillOutput = true;
  int savedControl = state.control;
  state.control = -1;
  // Simulate a deferred zoom-out. Retry it before accepting a shutter.
  assert(!set(stream, key, (CFTypeRef)@2) && state.sentOpticalZoom == 3.2f);
  assert(set(stream, CFSTR("StillImageCaptureNow"), NULL) != 0);
  assert(!state.stillZooms.count);
  state.control = savedControl;
  assert(!set(stream, CFSTR("StillImageCaptureNow"), NULL));
  assert(recv(pair[1], cmd, sizeof(cmd), MSG_DONTWAIT) == 6 && cmd[0] == 7 && cmd[5] == 1);
  memcpy(&factor, cmd + 1, 4);
  assert(factor == 2);
  assert(!set(stream, key, (CFTypeRef)@6.4));
  assert(!set(stream, CFSTR("StillImageCaptureNow"), NULL));
  assert(!set(stream, CFSTR("StillImageCaptureNow"), NULL));
  assert(state.stillZooms.count == 3);
  close(pair[0]);
  close(pair[1]);
  state.control = 0;
  assert(!set(stream, CFSTR("ZoomFactor"), (CFTypeRef)@2) && state.requestedZoom == 2);
  assert(!set(stream, CFSTR("ZoomFactor"), (CFTypeRef)@1) && state.requestedZoom == 1);
  assert(!set(stream, key, (CFTypeRef)@3));
  __block int frames = 0;
  FrameHandler preview = ^(CVPixelBufferRef pixel, CMTime pts) {
    CFTypeRef metadata = CVBufferCopyAttachment(pixel, CFSTR("MetadataDictionary"), NULL);
    assert(metadata);
    // The 3x mark covers the same field before and after the switch.
    // Repeat at 6.4x, then allow a queued tele frame on the way back.
    assert(frames < 6);
    float expected = (float[]){3, 3, 6.4f, 6.4f, 3, 1}[frames];
    float digital = (float[]){3.2f, 1, 6.4f, 2, 1, 1}[frames];
    int crop = (int[]){40, 128, 20, 64, 128, 128}[frames];
    assert(state.cropWidth == crop && state.cropHeight == crop);
    assert([((NSDictionary *)metadata)[@"ZoomFactor"] floatValue] == expected);
    assert([((NSDictionary *)metadata)[@"DigitalZoomRatio"] floatValue] == digital);
    CFRelease(metadata);
    CFTypeRef applied = NULL;
    assert(!stream_copy(stream, key, NULL, &applied));
    assert([(NSNumber *)applied floatValue] == expected);
    CFRelease(applied);
    if (++frames == 2) assert(!set(stream, key, (CFTypeRef)@6.4));
    if (frames == 4) assert(!set(stream, key, (CFTypeRef)@1));
  };
  __block int photos = 0;
  FrameHandler photo = ^(CVPixelBufferRef pixel, CMTime pts) {
    CFTypeRef meta = CVBufferCopyAttachment(pixel, CFSTR("MetadataDictionary"), NULL);
    assert(frames == 6 && photos < 2 && meta);
    assert([((NSDictionary *)meta)[@"ZoomFactor"] floatValue] == (photos ? 6.4f : 2));
    assert([((NSDictionary *)meta)[@"DigitalZoomRatio"] floatValue] == 2);
    assert(state.deliveredZoom == 1 && state.cropWidth == 128);
    assert(!CVPixelBufferLockBaseAddress(pixel, kCVPixelBufferLock_ReadOnly));
    assert(*(uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pixel, 0) == 81);
    CVPixelBufferUnlockBaseAddress(pixel, kCVPixelBufferLock_ReadOnly);
    CFRelease(meta);
    photos++;
  };
  set(stream, CFSTR("VideoOutputsEnabled"), (CFTypeRef)@{@"PrimaryScaler": @YES, @"StillImage": @YES});
  set(stream, CFSTR("VideoOutputHandlers"), (CFTypeRef)@{
      @"StillImage": @{@"PixelBufferHandler": [[photo copy] autorelease]},
      @"PrimaryScaler": @{@"PixelBufferHandler": [[preview copy] autorelease]}});
  set(stream, CFSTR("VideoOutputConfigurations"), (CFTypeRef)@{
      @"PrimaryScaler": configuration(128,128), @"StillImage": configuration(128,128)});
  FILE *input = tmpfile();
  assert(input);
  struct FrameSize sizes[] = {{128,128}, {128,128}};
  assert(fwrite(sizes, sizeof(sizes), 1, input) == 1);
  uint8_t frame[1 + 8 + 128*128*3/2] = {0};
  for (int i = 0; i < 6; ++i) {
    if (i != 4) {
      factor = i == 1 || i == 3 ? 3.2f : 1;
      assert(fputc(3, input) == 3);
      assert(fwrite(&factor, 4, 1, input) == 1);
    }
    assert(fwrite(frame, sizeof(frame), 1, input) == 1);
  }
  // Live zoom is now 1x. Both stills need the middle half of the frame:
  // 2x on the main camera, then 6.4x on the native 3.2x lens.
  frame[0] = 1;
  for (int y = 32; y < 96; y++) memset(frame + 9 + 128 * y + 32, 81, 64);
  assert(fwrite(frame, sizeof(frame), 1, input) == 1);
  factor = 3.2f;
  assert(fputc(3, input) == 3 && fwrite(&factor, 4, 1, input) == 1);
  assert(fwrite(frame, sizeof(frame), 1, input) == 1);
  rewind(input);
  state.control = dup(fileno(input)) + 1;
  state.pumping = true;
  pump(CFRetain(stream), dup(fileno(input)), state.session, CFSTR("PortTypeBack"));
  fclose(input);
  assert(frames == 6 && photos == 2 && !state.stillZooms);
  stream_dispose(stream);
  assert(state.deliveredZoom == 1 && state.requestedZoom == 1);
  state.maxOpticalZoom = 0;
  state.threeXStop = 0;
}

static void test_zero_timestamps(void) {
  init_stream();
  CFTypeRef stream = CFSTR("zero-timestamps");
  __block CMTime frameTime = kCMTimeInvalid;
  __block int previews = 0, extra = 0;
  CMTime before = CMClockGetTime(CMClockGetHostTimeClock());
  FrameHandler preview = ^(CVPixelBufferRef pixel, CMTime pts) {
    assert(CMTIME_IS_VALID(pts));
    frameTime = pts;
    previews++;
  };
  FrameHandler data = ^(CVPixelBufferRef pixel, CMTime pts) {
    assert(CMTimeCompare(pts, frameTime) == 0);
    extra++;
  };
  set(stream, CFSTR("VideoOutputsEnabled"), (CFTypeRef)@{@"PrimaryScaler": @YES, @"Extra": @YES});
  set(stream, CFSTR("VideoOutputHandlers"), (CFTypeRef)@{
      @"PrimaryScaler": @{@"PixelBufferHandler": [[preview copy] autorelease]},
      @"Extra": @{@"PixelBufferHandler": [[data copy] autorelease]}});
  set(stream, CFSTR("VideoOutputConfigurations"), (CFTypeRef)@{
      @"PrimaryScaler": configuration(16, 16), @"Extra": configuration(16, 16)});
  run_small_frames(stream, true);
  CMTime after = CMClockGetTime(CMClockGetHostTimeClock());
  assert(previews == 3 && extra == 3);
  // The first nonzero camera timestamp reanchors; it is not an absolute offset from zero.
  assert(CMTimeCompare(frameTime, before) >= 0 && CMTimeCompare(frameTime, after) <= 0);
  stream_dispose(stream);
}

// An unzoomed sensor frame with a red rectangle surrounded by black. Check
// both planes so a crop that moves only the luma plane cannot pass.
static void check_red_nv12(CVPixelBufferRef pixel) {
  assert(!CVPixelBufferLockBaseAddress(pixel, kCVPixelBufferLock_ReadOnly));
  for (int p = 0; p < 2; ++p) {
    for (size_t y = 0; y < CVPixelBufferGetHeightOfPlane(pixel, p); ++y) {
      const uint8_t *row = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pixel, p)
                           + y * CVPixelBufferGetBytesPerRowOfPlane(pixel, p);
      for (size_t x = 0; x < CVPixelBufferGetWidth(pixel); ++x)
        assert(row[x] == (p == 0 ? 81 : x % 2 ? 240 : 90));
    }
  }
  CVPixelBufferUnlockBaseAddress(pixel, kCVPixelBufferLock_ReadOnly);
}

static void test_bgra_output(bool native, bool zoom) {
  init_stream();
  CFTypeRef stream = CFSTR("bgra");
  state.front = true;
  state.width = 32;
  state.height = 16;
  state.port = CFRetain(CFSTR("PortTypeFront"));
  state.unique = CFRetain(CFSTR("test"));
  CFTypeRef formats = NULL;
  assert(!stream_copy(stream, CFSTR("SupportedFormatsArray"), NULL, &formats));
  NSDictionary *outputs = ((NSArray *)formats)[0][@"SupportedOutputs"];
  NSNumber *bgra = @(kCVPixelFormatType_32BGRA);
  assert([outputs[@"PrimaryScaler"][@"SupportedPixelFormats"] containsObject:bgra]);
  assert(![outputs[@"StillImage"][@"SupportedPixelFormats"] containsObject:bgra]);
  CFRelease(formats);
  if (zoom) {
    int pair[2];
    assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    start_controls(&state, pair[0]);
    assert(!set(stream, CFSTR("CMIOVideoZoomFactor"), (CFTypeRef)@2));
    uint8_t byte;
    assert(recv(pair[1], &byte, 1, MSG_DONTWAIT) == -1 && errno == EAGAIN);
    close(pair[0]);
    close(pair[1]);
    state.control = 0;
  }
  __block int previews = 0, frames = 0, photos = 0;
  __block CMTime previewTime = kCMTimeInvalid;
  FrameHandler preview = ^(CVPixelBufferRef pixel, CMTime pts) {
    if (zoom) {
      assert(state.cropWidth == 16 && state.cropHeight == 8);
      check_red_nv12(pixel);
    }
    previewTime = pts;
    previews++;
  };
  FrameHandler photo = ^(CVPixelBufferRef pixel, CMTime pts) {
    if (zoom) check_red_nv12(pixel);
    photos++;
  };
  FrameHandler data = ^(CVPixelBufferRef pixel, CMTime pts) {
    assert(CMTimeCompare(pts, previewTime) == 0);
    assert(CVPixelBufferGetPixelFormatType(pixel) == kCVPixelFormatType_32BGRA);
    assert(CVPixelBufferGetWidth(pixel) == (native ? 32 : 8));
    assert(CVPixelBufferGetHeight(pixel) == (native ? 16 : 8));
    assert(!CVBufferCopyAttachment(pixel, kCVImageBufferYCbCrMatrixKey, NULL));
    assert(!CVPixelBufferLockBaseAddress(pixel, kCVPixelBufferLock_ReadOnly));
    for (size_t y = 0; y < CVPixelBufferGetHeight(pixel); ++y) {
      const uint8_t *row = (const uint8_t *)CVPixelBufferGetBaseAddress(pixel)
                           + y * CVPixelBufferGetBytesPerRow(pixel);
      for (size_t x = 0; x < CVPixelBufferGetWidth(pixel); ++x) {
        const uint8_t *c = row + 4 * x;
        assert(c[0] <= 2 && c[1] <= 2 && c[2] >= 253 && c[3] == 255);
      }
    }
    CVPixelBufferUnlockBaseAddress(pixel, kCVPixelBufferLock_ReadOnly);
    frames++;
  };
  set(stream, CFSTR("VideoOutputsEnabled"), (CFTypeRef)@{
      @"PrimaryScaler": @YES, @"Extra": @YES, @"StillImage": @YES});
  set(stream, CFSTR("VideoOutputHandlers"), (CFTypeRef)@{
      @"PrimaryScaler": @{@"PixelBufferHandler": [[preview copy] autorelease]},
      @"StillImage": @{@"PixelBufferHandler": [[photo copy] autorelease]},
      @"Extra": @{@"PixelBufferHandler": [[data copy] autorelease]}});
  set(stream, CFSTR("VideoOutputConfigurations"), (CFTypeRef)@{
      @"PrimaryScaler": configuration(32, 16), @"StillImage": configuration(64, 32),
      @"Extra": pool_config(native ? 32 : 8, native ? 16 : 8, kCVPixelFormatType_32BGRA)});
  FILE *input = tmpfile();
  assert(input);
  struct FrameSize sizes[] = {{32, 16}, {32, 16}};
  assert(fwrite(sizes, sizeof sizes, 1, input) == 1);
  // BT.601 video-range red. In the resized case, the dark sides must be cropped.
  uint8_t pixels[32 * 16 * 3 / 2];
  for (int i = 0; i < 32 * 16; i += 2) {
    int x = i % 32, y = i / 32;
    bool red = (native && !zoom) || (x >= 8 && x < 24 && (!zoom || (y >= 4 && y < 12)));
    pixels[i] = pixels[i + 1] = red ? 81 : 16;
    if (y % 2 == 0) {
      int uv = 32 * 16 + y / 2 * 32 + x;
      pixels[uv] = red ? 90 : 128;
      pixels[uv + 1] = red ? 240 : 128;
    }
  }
  for (int i = 1; i <= 4; ++i) {
    int64_t ts = i * 33333333LL;
    fputc(i == 3, input);
    assert(fwrite(&ts, sizeof ts, 1, input) == 1);
    assert(fwrite(pixels, sizeof pixels, 1, input) == 1);
  }
  rewind(input);
  state.control = dup(fileno(input)) + 1;
  state.pumping = true;
  pump(CFRetain(stream), dup(fileno(input)), state.session, CFSTR("PortTypeFront"));
  fclose(input);
  assert(previews == 3 && frames == 3 && photos == 1);
  stream_dispose(stream);
  state.front = false;
}

int main(void) {
  @autoreleasepool {
    test_dynamic_outputs();
    test_fps_and_flash_commands();
    test_three_x_scale();
    test_optical_zoom();
    test_bgra_output(true, false);
    test_bgra_output(false, false);
    test_bgra_output(true, true);
    test_bgra_output(false, true);
    test_zero_timestamps();
    test_zero_timestamps();  // A fresh stream starts its own source-frame clock.
    puts("camera: zoom, 3x to 3.2x, NV12 and BGRA outputs, zero and nonzero source times, reopen: OK");
  }
}
