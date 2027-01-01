// SPDX-License-Identifier: GPL-3.0-or-later
#import "../../guest/camera/CameraZoom.m"
#include <assert.h>
#include <sys/socket.h>

static double reported;
static double factor(id self, SEL cmd, NSInteger position) {
  (void)self;
  (void)cmd;
  (void)position;
  return reported;
}

static void assertNear(double actual, double expected) {
  assert(fabs(actual - expected) < 1e-6);
}

@interface FakeZoomDevice : NSObject
@property(nonatomic, assign) NSInteger position;
@property(nonatomic, assign) double nativeZoom;
@property(nonatomic, assign) int nativeSetCalls;
@property(nonatomic, copy) void (^onLockForConfig)(FakeZoomDevice *dev);
@end

@implementation FakeZoomDevice
- (void)dealloc {
  [_onLockForConfig release];
  [super dealloc];
}
- (BOOL)lockForConfiguration:(NSError **)error {
  (void)error;
  if (self.onLockForConfig) {
    void (^cb)(FakeZoomDevice *) = [[self.onLockForConfig retain] autorelease];
    self.onLockForConfig = nil;
    cb(self);
  }
  return YES;
}
- (void)unlockForConfiguration {}
- (double)videoZoomFactor { return hookedGetVideoZoomFactor(self, _cmd); }
- (BOOL)isRampingVideoZoom { return hookedIsRampingVideoZoom(self, _cmd); }
- (void)setVideoZoomFactor:(double)z { hookedSetVideoZoomFactor(self, _cmd, z); }
- (void)cancelVideoZoomRamp { hookedCancelVideoZoomRamp(self, _cmd); }
@end

static double fakeOrigGetZoom(id self, SEL cmd) {
  (void)cmd;
  return ((FakeZoomDevice *)self).nativeZoom;
}
static void fakeOrigSetZoom(id self, SEL cmd, double z) {
  (void)cmd;
  FakeZoomDevice *dev = (FakeZoomDevice *)self;
  dev.nativeZoom = z;
  dev.nativeSetCalls++;
}
static BOOL fakeOrigIsRamping(id self, SEL cmd) {
  (void)self;
  (void)cmd;
  return NO;
}
static void (*fakeCancelRampCallback)(void) = NULL;
static void fakeOrigCancelRamp(id self, SEL cmd) {
  (void)self;
  (void)cmd;
  if (fakeCancelRampCallback) {
    void (*cb)(void) = fakeCancelRampCallback;
    fakeCancelRampCallback = NULL;
    cb();
  }
}

@interface RampKvoObserver : NSObject
@property(nonatomic, strong) NSMutableArray *transitions;
@property(nonatomic, copy) void (^onPriorZoomChange)(id object);
@end

@implementation RampKvoObserver
- (instancetype)init {
  if ((self = [super init])) {
    _transitions = [[NSMutableArray alloc] init];
  }
  return self;
}
- (void)dealloc {
  [_transitions release];
  [_onPriorZoomChange release];
  [super dealloc];
}
- (void)observeValueForKeyPath:(NSString *)keyPath
                      ofObject:(id)object
                        change:(NSDictionary *)change
                       context:(void *)context {
  (void)context;
  if ([keyPath isEqualToString:@"rampingVideoZoom"]) {
    [self.transitions addObject:@[change[NSKeyValueChangeOldKey], change[NSKeyValueChangeNewKey]]];
  } else if ([keyPath isEqualToString:@"videoZoomFactor"] &&
             [change[NSKeyValueChangeNotificationIsPriorKey] boolValue]) {
    if (self.onPriorZoomChange) {
      void (^cb)(id) = [[self.onPriorZoomChange retain] autorelease];
      self.onPriorZoomChange = nil;
      cb(object);
    }
  }
}
@end

static int fakePeerFd = -1;
static float fakeHandshakeMax = 20.0f;
static int fakeConnectCount = 0;

static void closeFakePeerOnCancel(void) {
  if (fakePeerFd >= 0) {
    close(fakePeerFd);
    fakePeerFd = -1;
  }
}

static int fakeOpenZoomDevice(void) {
  int sv[2];
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) return -1;
  int flags = fcntl(sv[0], F_GETFL, 0);
  fcntl(sv[0], F_SETFL, flags | O_NONBLOCK);
  int sndbuf = 4096;
  setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
  int rcvbuf = 4096;
  setsockopt(sv[1], SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
  ssize_t wn = write(sv[1], &fakeHandshakeMax, sizeof(fakeHandshakeMax));
  assert(wn == (ssize_t)sizeof(fakeHandshakeMax));
  if (fakePeerFd >= 0) close(fakePeerFd);
  fakePeerFd = sv[1];
  fakeConnectCount++;
  return sv[0];
}

static void resetFakeZoomState(void) {
  stopActiveRamp(nil, 0);
  dispatch_sync(getRampQueue(), ^{});
  pthread_mutex_lock(&zoomLock);
  if (zoomFd >= 0) {
    close(zoomFd);
    zoomFd = -1;
  }
  hostMaxZoom = 1.0;
  pthread_mutex_unlock(&zoomLock);
  if (fakePeerFd >= 0) {
    close(fakePeerFd);
    fakePeerFd = -1;
  }
}

static int drainPeerPackets(int fd, float *lastOut) {
  int count = 0;
  uint8_t pkt[5];
  while (1) {
    ssize_t n = recv(fd, pkt, sizeof(pkt), MSG_DONTWAIT);
    if (n == (ssize_t)sizeof(pkt)) {
      assert(pkt[0] == 1);
      float v = 0.0f;
      memcpy(&v, pkt + 1, sizeof(v));
      if (lastOut) *lastOut = v;
      count++;
    } else {
      break;
    }
  }
  return count;
}

int main(void) {
  @autoreleasepool {
    NSDictionary *wide = @{@"uniqueName": @"Back Camera", @"iDroidStream": @5};
    NSDictionary *dual = @{@"uniqueName": @"Back Dual Wide Camera"};
    NSDictionary *ultra = @{@"uniqueName": @"Back Ultra Wide Camera"};
    assert(!separateWideStream(nil));
    assert(!separateWideStream(@[ultra]));
    assert(!separateWideStream(@[@{@"uniqueName": @"Back Camera"}]));
    assert(!separateWideStream(@[wide, dual]));
    assert(separateWideStream(@[wide, ultra]));
    assert(!providerHandlesZoom(@[wide, ultra]));
    assert(!providerHandlesZoom(@[@{@"iDroidStream": @7, @"iDroidOpticalZoomMax": @5}]));
    assert(providerHandlesZoom(@[@{@"iDroidStream": @5, @"iDroidOpticalZoomMax": @1}]));
    assert(providerHandlesZoom(@[@{@"iDroidStream": @5, @"iDroidOpticalZoomMax": @3.2}]));

    originalFactor = factor;
    reported = 2;
    double zoom = 1.3;
    for (int i = 0; i < 2; ++i) zoom *= wideFactor(nil, NULL, 0);
    assert(zoom == 1.3);
    assert(wideFactor(nil, NULL, 1) == 2);
    reported = 1.5;
    assert(wideFactor(nil, NULL, 0) == 1.5);

    // Hardware zoom splitting and residual digital crop.
    double hw = 0.0, digital = 0.0;
    splitZoomFactor(3.0, 20.0, &hw, &digital);
    assertNear(hw, 3.0);
    assertNear(digital, 1.0);

    splitZoomFactor(3.0, 2.0, &hw, &digital);
    assertNear(hw, 2.0);
    assertNear(digital, 1.5);

    splitZoomFactor(3.0, 1.0, &hw, &digital);
    assertNear(hw, 1.0);
    assertNear(digital, 3.0);

    splitZoomFactor(1.0, 20.0, &hw, &digital);
    assertNear(hw, 1.0);
    assertNear(digital, 1.0);

    splitZoomFactor(NAN, 20.0, &hw, &digital);
    assertNear(hw, 1.0);
    assertNear(digital, 1.0);

    // Exponential ramp duration and interpolation.
    assertNear(rampDurationForRate(1.0, 4.0, 2.0), 1.0);
    assertNear(rampDurationForRate(4.0, 1.0, 2.0), 1.0);
    assertNear(rampDurationForRate(2.0, 2.0, 2.0), 0.0);
    assertNear(rampFactorAt(1.0, 4.0, 0.0), 1.0);
    assertNear(rampFactorAt(1.0, 4.0, 0.5), 2.0);
    assertNear(rampFactorAt(1.0, 4.0, 1.0), 4.0);

    // Stateful tests: KVO transitions, stream switch during ramp, cross-device cancellation, EAGAIN.
    selPosition = @selector(position);
    selGetZoom = @selector(videoZoomFactor);
    selSetZoom = @selector(setVideoZoomFactor:);
    selCancelRamp = @selector(cancelVideoZoomRamp);
    selLockForConfig = @selector(lockForConfiguration:);
    selUnlockForConfig = @selector(unlockForConfiguration);
    origGetVideoZoomFactor = fakeOrigGetZoom;
    origSetVideoZoomFactor = fakeOrigSetZoom;
    origIsRampingVideoZoom = fakeOrigIsRamping;
    origCancelVideoZoomRamp = fakeOrigCancelRamp;
    zoomOpenDevice = fakeOpenZoomDevice;

    // 1. KVO old/new transitions for rampingVideoZoom on start and cancel.
    resetFakeZoomState();
    fakeConnectCount = 0;
    FakeZoomDevice *wideDev = [[[FakeZoomDevice alloc] init] autorelease];
    wideDev.position = 1;
    wideDev.nativeZoom = 1.0;
    RampKvoObserver *obs = [[[RampKvoObserver alloc] init] autorelease];
    [wideDev addObserver:obs
              forKeyPath:@"rampingVideoZoom"
                 options:NSKeyValueObservingOptionOld | NSKeyValueObservingOptionNew
                 context:NULL];
    assert(startHardwareRamp(wideDev, 4.0, 0.5) == ZoomSendOk);
    assert([wideDev isRampingVideoZoom] == YES);
    assert(obs.transitions.count == 1);
    assert([obs.transitions[0][0] boolValue] == NO && [obs.transitions[0][1] boolValue] == YES);

    [wideDev cancelVideoZoomRamp];
    assert([wideDev isRampingVideoZoom] == NO);
    assert(obs.transitions.count == 2);
    assert([obs.transitions[1][0] boolValue] == YES && [obs.transitions[1][1] boolValue] == NO);

    // 2. Host disconnects zoom peer mid-ramp (e.g. rear stream replaced): ramp must stop
    // without reconnecting to the replacement stream.
    int connectsBefore = fakeConnectCount;
    assert(startHardwareRamp(wideDev, 5.0, 0.5) == ZoomSendOk);
    assert(fakeConnectCount == connectsBefore);
    close(fakePeerFd);
    fakePeerFd = -1;
    for (int i = 0; i < 40 && [wideDev isRampingVideoZoom]; ++i) usleep(10000);
    dispatch_sync(getRampQueue(), ^{});
    assert([wideDev isRampingVideoZoom] == NO);
    assert(fakeConnectCount == connectsBefore);
    assert(obs.transitions.count == 4);
    assert([obs.transitions[2][0] boolValue] == NO && [obs.transitions[2][1] boolValue] == YES);
    assert([obs.transitions[3][0] boolValue] == YES && [obs.transitions[3][1] boolValue] == NO);

    // 3. Direct setter on another rear device cancels the previous device's ramp.
    FakeZoomDevice *ultraDev = [[[FakeZoomDevice alloc] init] autorelease];
    ultraDev.position = 1;
    ultraDev.nativeZoom = 1.0;
    assert(startHardwareRamp(wideDev, 4.0, 0.5) == ZoomSendOk);
    assert([wideDev isRampingVideoZoom] == YES);
    [ultraDev setVideoZoomFactor:2.0];
    assert([wideDev isRampingVideoZoom] == NO);
    assertNear([ultraDev videoZoomFactor], 2.0);

    // 4. Temporary EAGAIN must not clear hardwareZoomKey or multiply full digital zoom.
    resetFakeZoomState();
    wideDev.nativeZoom = 1.0;
    wideDev.nativeSetCalls = 0;
    [wideDev setVideoZoomFactor:3.0];
    assertNear([wideDev videoZoomFactor], 3.0);
    assertNear(wideDev.nativeZoom, 1.0);
    float lastSent = 0.0f;
    assert(drainPeerPackets(fakePeerFd, &lastSent) == 1);
    assertNear(lastSent, 3.0);

    // Saturate the nonblocking socket send buffer to force EAGAIN on the next zoom command.
    uint8_t filler[1024];
    memset(filler, 0, sizeof(filler));
    pthread_mutex_lock(&zoomLock);
    while (send(zoomFd, filler, sizeof(filler), MSG_DONTWAIT) > 0) {}
    pthread_mutex_unlock(&zoomLock);
    int setCallsBefore = wideDev.nativeSetCalls;
    [wideDev setVideoZoomFactor:4.0];
    assertNear([wideDev videoZoomFactor], 3.0);
    assertNear(wideDev.nativeZoom, 1.0);
    assert(wideDev.nativeSetCalls == setCallsBefore);

    // Drain the peer so the scheduled retry delivers 4.0x.
    uint8_t discard[4096];
    while (recv(fakePeerFd, discard, sizeof(discard), MSG_DONTWAIT) > 0) {}
    for (int i = 0; i < 40 && [wideDev videoZoomFactor] < 3.5; ++i) usleep(10000);
    dispatch_sync(getRampQueue(), ^{});
    assertNear([wideDev videoZoomFactor], 4.0);
    assertNear(wideDev.nativeZoom, 1.0);
    assert(drainPeerPackets(fakePeerFd, &lastSent) >= 1);
    assertNear(lastSent, 4.0);

    // 5. Disconnecting between initial negotiation and the first send during ramp startup
    // must abandon the stale ramp without reconnecting to a replacement stream.
    resetFakeZoomState();
    fakeHandshakeMax = 20.0f;
    fakeConnectCount = 0;
    [wideDev setVideoZoomFactor:1.0];
    assert(fakeConnectCount == 1);
    fakeCancelRampCallback = closeFakePeerOnCancel;
    assert(startHardwareRamp(wideDev, 4.0, 0.5) == ZoomSendUnsupported);
    assert(fakeConnectCount == 1);
    assert([wideDev isRampingVideoZoom] == NO);

    // Same check on the immediate ramp path (duration <= 16 ms).
    resetFakeZoomState();
    fakeConnectCount = 0;
    [wideDev setVideoZoomFactor:1.0];
    assert(fakeConnectCount == 1);
    fakeCancelRampCallback = closeFakePeerOnCancel;
    assert(startHardwareRamp(wideDev, 3.0, 0.0) == ZoomSendUnsupported);
    assert(fakeConnectCount == 1);
    assert([wideDev isRampingVideoZoom] == NO);

    // 6a. A newer setter arriving after a direct EAGAIN retry's initial check (during KVO)
    // must prevent the stale retry from sending or overwriting the newer displayed zoom.
    resetFakeZoomState();
    fakeHandshakeMax = 20.0f;
    wideDev.nativeZoom = 1.0;
    [wideDev setVideoZoomFactor:3.0];
    assert(drainPeerPackets(fakePeerFd, &lastSent) == 1);
    pthread_mutex_lock(&zoomLock);
    while (send(zoomFd, filler, sizeof(filler), MSG_DONTWAIT) > 0) {}
    pthread_mutex_unlock(&zoomLock);
    [wideDev setVideoZoomFactor:4.0];  // EAGAIN -> schedules delayed retry for 4.0
    assertNear([wideDev videoZoomFactor], 3.0);

    __block BOOL supersededInKvo = NO;
    [wideDev addObserver:obs
              forKeyPath:@"videoZoomFactor"
                 options:NSKeyValueObservingOptionPrior
                 context:NULL];
    obs.onPriorZoomChange = ^(id obj) {
      supersededInKvo = YES;
      [(FakeZoomDevice *)obj setVideoZoomFactor:5.0];
    };
    while (recv(fakePeerFd, discard, sizeof(discard), MSG_DONTWAIT) > 0) {}
    for (int i = 0; i < 40 && !supersededInKvo; ++i) usleep(10000);
    dispatch_sync(getRampQueue(), ^{});
    assert(supersededInKvo);
    assertNear([wideDev videoZoomFactor], 5.0);
    assertNear(wideDev.nativeZoom, 1.0);
    assert(drainPeerPackets(fakePeerFd, &lastSent) >= 1);
    assertNear(lastSent, 5.0);
    [wideDev removeObserver:obs forKeyPath:@"videoZoomFactor"];

    // 6b. A newer setter arriving while the retry is acquiring lockForConfiguration: must
    // prevent the stale retry from overwriting the newer residual digital crop.
    resetFakeZoomState();
    fakeHandshakeMax = 2.0f;
    wideDev.nativeZoom = 1.0;
    [wideDev setVideoZoomFactor:2.0];
    assertNear(wideDev.nativeZoom, 1.0);
    assert(drainPeerPackets(fakePeerFd, &lastSent) == 1);
    pthread_mutex_lock(&zoomLock);
    while (send(zoomFd, filler, sizeof(filler), MSG_DONTWAIT) > 0) {}
    pthread_mutex_unlock(&zoomLock);
    [wideDev setVideoZoomFactor:4.0];  // EAGAIN -> schedules retry (hw=2.0, digital=2.0)
    __block BOOL supersededInLock = NO;
    wideDev.onLockForConfig = ^(FakeZoomDevice *dev) {
      supersededInLock = YES;
      [dev setVideoZoomFactor:2.0];  // supersedes retry with hw=2.0, digital=1.0
    };
    while (recv(fakePeerFd, discard, sizeof(discard), MSG_DONTWAIT) > 0) {}
    for (int i = 0; i < 40 && !supersededInLock; ++i) usleep(10000);
    dispatch_sync(getRampQueue(), ^{});
    assert(supersededInLock);
    assertNear([wideDev videoZoomFactor], 2.0);
    assertNear(wideDev.nativeZoom, 1.0);
    fakeHandshakeMax = 20.0f;

    // 7. The zoom dial asks for a tuned ramp on every move, sooner than a ramp's first step: the
    // zoom follows each of them. One on its own (a zoom button) is eased, before and after a drag.
    resetFakeZoomState();
    wideDev.nativeZoom = 1.0;
    [wideDev setVideoZoomFactor:1.0];
    hookedRampToVideoZoomFactorTuningF(wideDev, NULL, 2.0f, 0);
    assert([wideDev isRampingVideoZoom] == YES);
    for (int i = 1; i <= 20; ++i) {
      usleep(5000);
      float want = 2.0f + 0.1f * i;
      hookedRampToVideoZoomFactorTuningF(wideDev, NULL, want, 0);
      assertNear([wideDev videoZoomFactor], want);
      assert([wideDev isRampingVideoZoom] == NO);
    }
    drainPeerPackets(fakePeerFd, &lastSent);
    assertNear(lastSent, 4.0);
    usleep(150000);
    hookedRampToVideoZoomFactorTuningF(wideDev, NULL, 1.0f, 0);
    assert([wideDev isRampingVideoZoom] == YES);
    for (int i = 0; i < 100 && [wideDev isRampingVideoZoom]; ++i) usleep(10000);
    dispatch_sync(getRampQueue(), ^{});
    assertNear([wideDev videoZoomFactor], 1.0);

    [wideDev removeObserver:obs forKeyPath:@"rampingVideoZoom"];
    resetFakeZoomState();
  }
}
