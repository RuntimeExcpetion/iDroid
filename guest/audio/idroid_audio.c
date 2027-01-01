// SPDX-License-Identifier: GPL-3.0-or-later

// The phone's audio devices, as the iOS audio server sees it: a CoreAudio server plug-in (the
// public AudioServerPlugIn interface) that audiomxd's HAL loads from
// /Library/Audio/Plug-Ins/HAL beside the firmware's own drivers. On a phone the built-in
// devices come from BuiltinAudioPlugin, over the kernel's IOAudio2 family; here there is no
// such hardware, and this driver stands for it. The optional iPhone input is a separate
// DigitalMic with a Bottom data source. The host duplicates its mono capture to stereo PCM16.
//
// What the HAL mixes for the device is written, as it comes, to /dev/idroid-audio, which
// ikernel has in devfs and passes on to the host (kernel/hostlink.h): first what the
// samples are, then one write per IO cycle. The clock is the host's time; nothing paces
// the device but that.
//
// A second device stands for the phone's linear actuator. iOS synthesizes its haptics as
// audio and plays them on the device with the UID "Actuator": one channel, the waveform the
// motor is to follow. That goes to /dev/idroid-haptic, which ikernel connects to the app.
#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CFPlugInCOM.h>
#include <CoreFoundation/CoreFoundation.h>
#include <TargetConditionals.h>
#if defined(TARGET_OS_OSX) && TARGET_OS_OSX
#define IDROID_AUDIO_MAC 1
#include <CoreAudio/AudioHardware.h>
#else
#define IDROID_AUDIO_MAC 0
#include <CoreFoundation/CFPreferences.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>
#endif
#include <errno.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <os/log.h>
#include <poll.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <signal.h>
#include <stdatomic.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <string.h>
#include <unistd.h>

#if IDROID_AUDIO_MAC
enum { kObjPlugIn = kAudioObjectPlugInObject, kObjDevice = 2, kObjStream = 3, kObjVolume = 4, kObjMute = 5 };
enum { kSpeaker, kDeviceCount };
#else
enum {
  kObjPlugIn = kAudioObjectPlugInObject, kObjDevice = 2, kObjStream = 3, kObjActuator, kObjActuatorStream,
  kObjMic, kObjInput, kObjSource, kObjJack
};
enum { kSpeaker, kActuator, kInput, kDeviceCount };  // the devices, as the arrays below have them
#endif

#define kDeviceUID CFSTR("Speaker")
#if !IDROID_AUDIO_MAC
#define kHDMIUID CFSTR("HDMI")
#define kActuatorUID CFSTR("Actuator")
#define kMicUID CFSTR("DigitalMic")
#endif
#define kSampleRate 48000.0
#define kChannels 2
#define kMaxSpeakerChannels 4
#define kBytesPerFrame (kChannels * 2)
// The device's clock: a time stamp every kPeriodFrames, counted from when IO started.
#define kPeriodFrames 4800
#if IDROID_AUDIO_MAC
#define kMinBufferFrames 64
#define kMaxBufferFrames 4096
#define kDefaultBufferFrames 512
#define kMinVolumeDB (-96.0f)
#define kMaxVolumeDB (0.0f)
#endif

static os_log_t gLog;
static AudioServerPlugInHostRef gHost;
static pthread_mutex_t gLock = PTHREAD_MUTEX_INITIALIZER;
static UInt32 gRefCount;
static UInt32 gIOClients[kDeviceCount];       // guarded by gLock
static UInt64 gAnchorHostTime[kDeviceCount];  // guarded by gLock: host time of sample 0
static UInt64 gPeriods[kDeviceCount];         // guarded by gLock: time stamps given so far
static Float64 gHostTicksPerFrame;
static int gSpeaker = -1;          // /dev/idroid-audio
#if !IDROID_AUDIO_MAC
static int gMic = -1, gDemand = -1;  // mutated only by Initialize/volume_reader when !gMicPublished && gMicReaders == 0
static atomic_bool gMicPublished = false;  // true while DigitalMic is exposed to CoreAudio
static atomic_int gMicReaders = 0;         // in-flight StartIO/DoIOOperation readers of gMic and gDemand
static atomic_int gHaptic = -1;    // /dev/idroid-haptic: published, read by the IO thread unlocked
static atomic_bool gHapticGone = true;  // nobody is at its other end: the IO thread leaves it alone
// Writers that may still be inside a write on a descriptor this file withdrew from publication.
// Counted before the descriptor is loaded and dropped after the write, as the mic path counts
// gMicReaders: a withdrawn descriptor is closed only once this is zero, so its number cannot be
// reused under a write.
static atomic_int gHapticWriters = 0;
// Withdrawn descriptors waiting for their writers to leave. Only the volume reader closes them.
static int gHapticRetired[4];
static int gHapticRetiredCount;
#endif
static int gVolumeDev = -1;        // /dev/idroid-volume: guest volume, one record a change
#if IDROID_AUDIO_MAC
static float gVolume = 0.75f;      // guarded by gLock: macOS HAL volume scalar (0..1)
static atomic_bool gMuted = false;
static UInt32 gBufferFrames = kDefaultBufferFrames;  // guarded by gLock
#else
static float gVolume = -1;         // what iOS has; -1 until the first reading
#endif

// Interleaved Float32 for the iPhone speaker and macOS coreaudiod.
static const AudioStreamBasicDescription kFormat = {
    .mSampleRate = kSampleRate,
    .mFormatID = kAudioFormatLinearPCM,
    .mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked,
    .mBytesPerPacket = kChannels * 4,
    .mFramesPerPacket = 1,
    .mBytesPerFrame = kChannels * 4,
    .mChannelsPerFrame = kChannels,
    .mBitsPerChannel = 32,
};
#if !IDROID_AUDIO_MAC
// iPad speaker DSP graphs (speaker_general) output 4 channels (two stereo pairs); iPhone uses 2.
// The host audio link always carries 2-channel stereo PCM, so 4-channel output is downmixed
// to stereo in DoIOOperation.
static UInt32 gSpeakerChannels = kChannels;
// Only the speaker copy expands to four channels on iPad. The input stays stereo PCM16.
static const AudioStreamBasicDescription kStereoFormat = {
    .mSampleRate = kSampleRate,
    .mFormatID = kAudioFormatLinearPCM,
    .mFormatFlags = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked,
    .mBytesPerPacket = kBytesPerFrame,
    .mFramesPerPacket = 1,
    .mBytesPerFrame = kBytesPerFrame,
    .mChannelsPerFrame = kChannels,
    .mBitsPerChannel = 16,
};

static AudioStreamBasicDescription gSpeakerFormat;
static bool gIsIPad;
static bool gIsAppleTV;
static pthread_once_t gSpeakerFormatOnce = PTHREAD_ONCE_INIT;

static void init_speaker_format(void) {
  gSpeakerFormat = kFormat;
  char machine[64] = {0};
  size_t len = sizeof machine - 1;
  if (sysctlbyname("hw.machine", machine, &len, NULL, 0) == 0) {
    if (strncmp(machine, "iPad", 4) == 0) {
      gIsIPad = true;
      // When fwprep rewrote the iPad speaker DSP graphs to 2-channel passthrough,
      // stay on kFormat (48 kHz stereo Float32) like iPhone and tvOS. Keep the
      // legacy 4-channel PCM16 fallback only for older roots without the stamp.
      if (access("/Library/Audio/Tunings/.idroid-stereo-speaker", F_OK) != 0) {
        gSpeakerChannels = 4;
        gSpeakerFormat = kStereoFormat;
        gSpeakerFormat.mChannelsPerFrame = 4;
        gSpeakerFormat.mBytesPerFrame = 4 * 2;
        gSpeakerFormat.mBytesPerPacket = 4 * 2;
      }
    } else if (strncmp(machine, "AppleTV", 7) == 0) {
      gIsAppleTV = true;
    }
  }
}

static const AudioStreamBasicDescription* speaker_format(void) {
  pthread_once(&gSpeakerFormatOnce, init_speaker_format);
  return &gSpeakerFormat;
}

static bool is_ipad(void) {
  pthread_once(&gSpeakerFormatOnce, init_speaker_format);
  return gIsIPad;
}

static bool is_apple_tv(void) {
  pthread_once(&gSpeakerFormatOnce, init_speaker_format);
  return gIsAppleTV;
}

// Publish the input while both endpoints are open and linked (at boot or hot-plugged while running).
static bool mic_available(void) { return atomic_load(&gMicPublished); }

static bool mic_fd_linked(int fd) {
  struct stat st;
  return fd >= 0 && fstat(fd, &st) == 0 && st.st_nlink > 0;
}

static void notify_plugin_devices(void) {
  if (!gHost) return;
  static const AudioObjectPropertyAddress addrs[2] = {
      {kAudioObjectPropertyOwnedObjects, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
      {kAudioPlugInPropertyDeviceList, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
  };
  gHost->PropertiesChanged(gHost, kObjPlugIn, 2, addrs);
}

static void mic_sync(bool notify) {
  if (is_apple_tv() || is_ipad()) return;
  if (atomic_load(&gMicPublished)) {
    if (mic_fd_linked(gMic) && mic_fd_linked(gDemand)) return;
    pthread_mutex_lock(&gLock);
    atomic_store(&gMicPublished, false);
    pthread_mutex_unlock(&gLock);
    os_log(gLog, "DigitalMic unplugged (pcm=%d, demand=%d)", gMic, gDemand);
    if (notify) notify_plugin_devices();
  }
  if (gMic >= 0 || gDemand >= 0) {
    pthread_mutex_lock(&gLock);
    UInt32 clients = gIOClients[kInput];
    pthread_mutex_unlock(&gLock);
    if (clients != 0 || atomic_load(&gMicReaders) != 0) return;
    if (gMic >= 0) {
      close(gMic);
      gMic = -1;
    }
    if (gDemand >= 0) {
      close(gDemand);
      gDemand = -1;
    }
    // Wait one poll interval after all retired StopIO callbacks drain before re-probing.
    return;
  }
  int mic = open("/dev/idroid-mic-pcm", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
  if (mic < 0) return;
  int dem = open("/dev/idroid-mic-demand", O_RDWR | O_NONBLOCK | O_CLOEXEC);
  if (dem < 0 || !mic_fd_linked(mic)) {
    if (dem >= 0) close(dem);
    close(mic);
    return;
  }
  pthread_mutex_lock(&gLock);
  if (gIOClients[kInput] != 0) {
    pthread_mutex_unlock(&gLock);
    close(dem);
    close(mic);
    return;
  }
  gMic = mic;
  gDemand = dem;
  atomic_store(&gMicPublished, true);
  pthread_mutex_unlock(&gLock);
  os_log(gLog, "DigitalMic %s (pcm=%d, demand=%d)", notify ? "hot-plugged" : "ready", mic, dem);
  if (notify) notify_plugin_devices();
}

// The actuator's: the same but for its one channel.
static const AudioStreamBasicDescription kActuatorFormat = {
    .mSampleRate = kSampleRate,
    .mFormatID = kAudioFormatLinearPCM,
    .mFormatFlags = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked,
    .mBytesPerPacket = 2,
    .mFramesPerPacket = 1,
    .mBytesPerFrame = 2,
    .mChannelsPerFrame = 1,
    .mBitsPerChannel = 16,
};
#endif

static const char* fourcc(UInt32 v, char out[5]) {
  for (int i = 0; i < 4; ++i) {
    char c = (char)(v >> (24 - 8 * i));
    out[i] = (c >= 32 && c < 127) ? c : '.';
  }
  out[4] = 0;
  return out;
}

// ---- the system volume ----

// The volume the HUD shows is MediaExperience's, not the HAL's: measured with a probe, the
// audio server reads a control's class and never its level, and the scalar lives in
// com.apple.mediaexperience's 'volumes' -> 'Speaker~Speaker' -> 'Audio/Video'. A record goes
// to /dev/idroid-volume when it changes, and the app sets the phone's media volume to it.
#define kVolumeMagic 0x4C564449  // 'IDVL'

static void volume_report(float v) {
  if (gVolumeDev < 0) return;
  uint8_t r[8];
  uint32_t magic = kVolumeMagic;
  memcpy(r, &magic, sizeof magic);
  memcpy(r + 4, &v, sizeof v);
  write(gVolumeDev, r, sizeof r);  // SIGPIPE is ignored below: a host that went is EPIPE
}

#if IDROID_AUDIO_MAC
static float clamp_scalar(float s) {
  if (s < 0.0f) return 0.0f;
  if (s > 1.0f) return 1.0f;
  return s;
}

static float scalar_to_db(float s) {
  return kMinVolumeDB + clamp_scalar(s) * (kMaxVolumeDB - kMinVolumeDB);
}

static float db_to_scalar(float db) {
  if (db <= kMinVolumeDB) return 0.0f;
  if (db >= kMaxVolumeDB) return 1.0f;
  return (db - kMinVolumeDB) / (kMaxVolumeDB - kMinVolumeDB);
}

static void notify_volume_changed(void) {
  if (!gHost) return;
  static const AudioObjectPropertyAddress addrs[2] = {
      {kAudioLevelControlPropertyScalarValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
      {kAudioLevelControlPropertyDecibelValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
  };
  gHost->PropertiesChanged(gHost, kObjVolume, 2, addrs);
}

static void notify_mute_changed(void) {
  if (!gHost) return;
  static const AudioObjectPropertyAddress addr = {
      kAudioBooleanControlPropertyValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
  gHost->PropertiesChanged(gHost, kObjMute, 1, &addr);
}

// Event-driven: waits on /dev/idroid-volume for host (Android) volume changes and reflects
// them to coreaudiod via PropertiesChanged without polling.
static void* volume_reader(void* arg) {
  (void)arg;
  while (gVolumeDev >= 0) {
    struct pollfd p = {gVolumeDev, POLLIN, 0};
    int ready = poll(&p, 1, -1);
    if (ready < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (p.revents & (POLLHUP | POLLERR | POLLNVAL)) break;
    if (ready > 0 && (p.revents & POLLIN)) {
      uint8_t r[8];
      ssize_t n = read(gVolumeDev, r, sizeof r);
      if (n == (ssize_t)sizeof r) {
        uint32_t magic;
        float v;
        memcpy(&magic, r, 4);
        memcpy(&v, r + 4, 4);
        if (magic == kVolumeMagic && v >= 0.0f && v <= 1.0f) {
          bool changed = false;
          pthread_mutex_lock(&gLock);
          float d = v > gVolume ? v - gVolume : gVolume - v;
          if (d > 0.002f) {
            gVolume = v;
            changed = true;
          }
          pthread_mutex_unlock(&gLock);
          if (changed) notify_volume_changed();
        }
      }
    }
  }
  return NULL;
}
#else
#define kVolumeDomain CFSTR("com.apple.mediaexperience")
#define kVolumeDeviceKey CFSTR("Speaker~Speaker")
#define kVolumeValueKey CFSTR("Audio/Video")

static float system_volume(void) {
  CFPropertyListRef volumes = CFPreferencesCopyAppValue(CFSTR("volumes"), kVolumeDomain);
  float out = -1;
  if (volumes && CFGetTypeID(volumes) == CFDictionaryGetTypeID()) {
    CFTypeRef device = CFDictionaryGetValue(volumes, kVolumeDeviceKey);
    if (device && CFGetTypeID(device) == CFDictionaryGetTypeID()) {
      CFTypeRef value = CFDictionaryGetValue(device, kVolumeValueKey);
      if (value && CFGetTypeID(value) == CFNumberGetTypeID()) {
        double d = -1;
        if (CFNumberGetValue(value, kCFNumberFloat64Type, &d)) out = (float)d;  // the plist's precision
      }
    }
  }
  if (volumes) CFRelease(volumes);
  return out;
}

// Setting it is MediaExperience's too: the preference file alone is mediaserverd's to write.
static id gAVController;
static bool gAVTried;

static bool av_ready(void) {
  if (gAVTried) return gAVController != NULL;
  gAVTried = true;
  if (!dlopen("/System/Library/PrivateFrameworks/MediaExperience.framework/MediaExperience", RTLD_LAZY)) return false;
  Class cls = objc_getClass("AVSystemController");
  if (!cls) return false;
  gAVController = ((id(*)(id, SEL))objc_msgSend)((id)cls, sel_registerName("sharedAVSystemController"));
  return gAVController != NULL;
}

static void system_volume_set(float v) {
  if (!av_ready()) return;
  ((void(*)(id, SEL, float, id))objc_msgSend)(gAVController, sel_registerName("setVolumeTo:forCategory:"), v,
                                              (id)CFSTR("Audio/Video"));
}

// Closes what earlier ticks withdrew, once no writer can still be inside a write on it.
static void haptic_retire(void) {  // holds gLock
  if (gHapticRetiredCount == 0 || atomic_load(&gHapticWriters) != 0) return;
  for (int i = 0; i < gHapticRetiredCount; ++i) close(gHapticRetired[i]);
  gHapticRetiredCount = 0;
}

// The app that plays the haptics comes and goes with the screen: the device is opened as iOS
// starts the actuator, and tried again while it runs, which can be for as long as a game does.
static void haptic_open(void) {  // holds gLock
  const int slots = (int)(sizeof gHapticRetired / sizeof gHapticRetired[0]);
  // A withdrawn descriptor is only closed once its writers have left. If none has, the published
  // one stays where it is and the next tick tries again: replacing it now would either close a
  // descriptor still being written or grow the list without bound.
  if (gHapticRetiredCount >= slots) {
    haptic_retire();
    if (gHapticRetiredCount >= slots) return;
  }
  // Open before publishing: the IO thread keeps whatever descriptor it loaded, so the old one
  // must stay open until the writers counted on it have left.
  int fd = open("/dev/idroid-haptic", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
  int old = atomic_exchange(&gHaptic, fd);
  if (old >= 0) gHapticRetired[gHapticRetiredCount++] = old;
  atomic_store(&gHapticGone, fd < 0);
  // A restart with no writer is the ordinary case, and the base closed the old descriptor at once:
  // only an outstanding writer holds one open until it leaves.
  haptic_retire();
}

static void haptic_retry(void) {
  pthread_mutex_lock(&gLock);
  haptic_retire();
  if (gIOClients[kActuator] && atomic_load(&gHapticGone)) haptic_open();
  pthread_mutex_unlock(&gLock);
}

// Half a second's pace: the HUD and the players change it, no notification comes to a HAL
// plug-in.
static void* volume_reader(void* arg) {
  (void)arg;
  while (true) {
    haptic_retry();
    mic_sync(true);
    if (gVolumeDev >= 0) {
      struct pollfd p = {gVolumeDev, POLLIN, 0};
      int ready = poll(&p, 1, 500);  // half a second's pace for the preference too
      if (ready < 0) {
        if (errno == EINTR) continue;
        break;
      }
      if (ready > 0 && (p.revents & POLLIN)) {
        uint8_t r[8];
        ssize_t n = read(gVolumeDev, r, sizeof r);
        if (n == (ssize_t)sizeof r) {
          uint32_t magic;
          float v;
          memcpy(&magic, r, 4);
          memcpy(&v, r + 4, 4);
          if (magic == kVolumeMagic && v >= 0 && v <= 1) {
            float d = v > gVolume ? v - gVolume : gVolume - v;
            if (gVolume < 0 || d > 0.002f) {
              gVolume = v;
              system_volume_set(v);  // iOS's own volume, the HUD's included
            }
          }
        }
      }
    } else {
      struct timespec ts = {0, 500 * 1000 * 1000};
      nanosleep(&ts, NULL);
      continue;
    }
    float v = system_volume();
    if (v < 0) continue;
    float d = v > gVolume ? v - gVolume : gVolume - v;
    if (gVolume < 0 || d > 0.002f) {
      gVolume = v;
      volume_report(v);  // the phone follows
    }
  }
  return NULL;
}
#endif

// ---- properties ----

// One value of a fixed size.
#define PUT(type, value)                                                \
  do {                                                                  \
    *outSize = sizeof(type);                                            \
    if (out) {                                                          \
      if (inSize < sizeof(type)) return kAudioHardwareBadPropertySizeError; \
      *(type*)out = (value);                                            \
    }                                                                   \
    return kAudioHardwareNoError;                                       \
  } while (0)

// An array: all of it is the size; as many items as fit are given.
static OSStatus put_array(const void* items, UInt32 count, UInt32 item_size, UInt32 inSize, UInt32* outSize, void* out) {
  if (!out) {
    *outSize = count * item_size;
    return kAudioHardwareNoError;
  }
  UInt32 n = inSize / item_size;
  if (n > count) n = count;
  memcpy(out, items, (size_t)n * item_size);
  *outSize = n * item_size;
  return kAudioHardwareNoError;
}

// The value of a property, or with out == NULL its size; kAudioHardwareUnknownPropertyError
// for what the object does not have.
static OSStatus property(AudioObjectID object, const AudioObjectPropertyAddress* a, UInt32 qualifierSize,
                         const void* qualifier, UInt32 inSize, UInt32* outSize, void* out) {
  const bool output_side = a->mScope == kAudioObjectPropertyScopeGlobal || a->mScope == kAudioObjectPropertyScopeOutput;
#if IDROID_AUDIO_MAC
  static const AudioObjectID kDevices[kDeviceCount] = {kObjDevice};
  const UInt32 count = kDeviceCount;
  const bool input = false;
  static const AudioObjectID kOwned[3] = {kObjStream, kObjVolume, kObjMute};
  static const AudioObjectID kControls[2] = {kObjVolume, kObjMute};
  const int index = kSpeaker;
  const CFStringRef uid = kDeviceUID;
  const AudioStreamBasicDescription* format = &kFormat;
  const UInt32 channels = format->mChannelsPerFrame;
  const AudioObjectID device[1] = {kObjDevice};
  const AudioObjectID stream[1] = {kObjStream};
#else
  const bool tv = is_apple_tv();
  const CFStringRef output_uid = tv ? kHDMIUID : kDeviceUID;
  static const AudioObjectID kAllDevices[kDeviceCount] = {kObjDevice, kObjActuator, kObjInput};
  AudioObjectID devices[kDeviceCount];
  UInt32 count = 0;
  devices[count++] = kObjDevice;
  if (!tv) devices[count++] = kObjActuator;
  if (mic_available()) devices[count++] = kObjInput;
  const bool input = object == kObjInput || object == kObjMic || object == kObjSource;
  if (input && !mic_available()) return kAudioHardwareBadObjectError;
  if (tv && (object == kObjActuator || object == kObjActuatorStream)) return kAudioHardwareBadObjectError;
  const int index = input ? kInput : object == kObjActuator || object == kObjActuatorStream ? kActuator : kSpeaker;
  const CFStringRef uid = input ? kMicUID : index == kActuator ? kActuatorUID : output_uid;
  const AudioStreamBasicDescription* format =
      input ? &kStereoFormat : index == kActuator ? &kActuatorFormat : speaker_format();
  const UInt32 channels = format->mChannelsPerFrame;
  const AudioObjectID device[1] = {kAllDevices[index]};
  const AudioObjectID stream[1] = {input ? kObjMic : index == kActuator ? kObjActuatorStream : kObjStream};
#endif
  const bool present = input ? a->mScope == kAudioObjectPropertyScopeInput || a->mScope == kAudioObjectPropertyScopeGlobal
                             : output_side;
  switch (object) {
    case kObjPlugIn:
      switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: PUT(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass: PUT(AudioClassID, kAudioPlugInClassID);
        case kAudioObjectPropertyOwner: PUT(AudioObjectID, kAudioObjectUnknown);
        case kAudioObjectPropertyManufacturer: PUT(CFStringRef, CFSTR("iDroid"));
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyDeviceList:
#if IDROID_AUDIO_MAC
          return put_array(kDevices, count, sizeof(AudioObjectID), inSize, outSize, out);
#else
          return put_array(devices, count, sizeof(AudioObjectID), inSize, outSize, out);
#endif
        case kAudioPlugInPropertyBoxList: return put_array(device, 0, sizeof(AudioObjectID), inSize, outSize, out);
        case kAudioPlugInPropertyTranslateUIDToBox: PUT(AudioObjectID, kAudioObjectUnknown);
        case kAudioPlugInPropertyTranslateUIDToDevice: {
          CFStringRef wanted = qualifierSize == sizeof(CFStringRef) && qualifier ? *(CFStringRef*)qualifier : NULL;
          AudioObjectID found = kAudioObjectUnknown;
#if IDROID_AUDIO_MAC
          if (wanted && CFEqual(wanted, kDeviceUID)) found = kObjDevice;
#else
          if (wanted && CFEqual(wanted, output_uid)) found = kObjDevice;
          if (!tv && wanted && CFEqual(wanted, kActuatorUID)) found = kObjActuator;
          if (wanted && mic_available() && CFEqual(wanted, kMicUID)) found = kObjInput;
#endif
          PUT(AudioObjectID, found);
        }
        case kAudioPlugInPropertyResourceBundle: PUT(CFStringRef, CFSTR(""));
      }
      break;
#if !IDROID_AUDIO_MAC
    case kObjJack:
      if (!tv) return kAudioHardwareBadObjectError;
      switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: PUT(AudioClassID, kAudioBooleanControlClassID);
        case kAudioObjectPropertyClass: PUT(AudioClassID, kAudioJackControlClassID);
        case kAudioObjectPropertyOwner: PUT(AudioObjectID, kObjDevice);
        case kAudioObjectPropertyOwnedObjects: return put_array(stream, 0, sizeof(AudioObjectID), inSize, outSize, out);
        case kAudioControlPropertyScope: PUT(AudioObjectPropertyScope, kAudioObjectPropertyScopeOutput);
        case kAudioControlPropertyElement: PUT(AudioObjectPropertyElement, kAudioObjectPropertyElementMain);
        case kAudioBooleanControlPropertyValue: PUT(UInt32, 1);
      }
      break;
    case kObjSource:
      switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: PUT(AudioClassID, kAudioSelectorControlClassID);
        case kAudioObjectPropertyClass: PUT(AudioClassID, kAudioDataSourceControlClassID);
        case kAudioObjectPropertyOwner: PUT(AudioObjectID, kObjInput);
        case kAudioObjectPropertyOwnedObjects: return put_array(stream, 0, sizeof(AudioObjectID), inSize, outSize, out);
        case kAudioControlPropertyScope: PUT(UInt32, kAudioObjectPropertyScopeInput);
        case kAudioControlPropertyElement: PUT(UInt32, 0);
        case kAudioSelectorControlPropertyCurrentItem:
        case kAudioSelectorControlPropertyAvailableItems: PUT(UInt32, 1);
        case kAudioSelectorControlPropertyItemName: PUT(CFStringRef, CFSTR("Bottom"));
        case kAudioSelectorControlPropertyItemKind: PUT(UInt32, 0);
      }
      break;
    case kObjInput:
    case kObjActuator:
#endif
    case kObjDevice:
      switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: PUT(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass: PUT(AudioClassID, kAudioDeviceClassID);
        case kAudioObjectPropertyOwner: PUT(AudioObjectID, kObjPlugIn);
#if IDROID_AUDIO_MAC
        case kAudioObjectPropertyName: PUT(CFStringRef, CFSTR("iDroid Speakers"));
#else
        case kAudioObjectPropertyName: PUT(CFStringRef, uid);
#endif
        case kAudioObjectPropertyManufacturer: PUT(CFStringRef, CFSTR("iDroid"));
        case kAudioDevicePropertyDeviceUID: PUT(CFStringRef, uid);
        case kAudioDevicePropertyModelUID: PUT(CFStringRef, CFSTR("iDroidAudio"));
#if IDROID_AUDIO_MAC
        case kAudioDevicePropertyTransportType: PUT(UInt32, kAudioDeviceTransportTypeBuiltIn);
#else
        case kAudioDevicePropertyTransportType:
          PUT(UInt32, tv && index == kSpeaker ? kAudioDeviceTransportTypeHDMI : kAudioDeviceTransportTypeBuiltIn);
#endif
        case kAudioDevicePropertyRelatedDevices: return put_array(device, 1, sizeof(AudioObjectID), inSize, outSize, out);
        case kAudioDevicePropertyClockDomain: PUT(UInt32, 0);
        case kAudioDevicePropertyDeviceIsAlive: PUT(UInt32, 1);
        case kAudioDevicePropertyDeviceIsRunning: {
          pthread_mutex_lock(&gLock);
          UInt32 running = gIOClients[index] > 0;
          pthread_mutex_unlock(&gLock);
          PUT(UInt32, running);
        }
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
          PUT(UInt32, present && (input || index == kSpeaker));  // no sound on the motor
        case kAudioDevicePropertyLatency:
        case kAudioDevicePropertySafetyOffset: PUT(UInt32, 0);
#if IDROID_AUDIO_MAC
        case kAudioObjectPropertyOwnedObjects:
          return put_array(kOwned, output_side ? 3 : 0, sizeof(AudioObjectID), inSize, outSize, out);
        case kAudioDevicePropertyStreams:
          return put_array(stream, output_side ? 1 : 0, sizeof(AudioObjectID), inSize, outSize, out);
        case kAudioObjectPropertyControlList:
          return put_array(kControls, output_side ? 2 : 0, sizeof(AudioObjectID), inSize, outSize, out);
        case kAudioDevicePropertyBufferFrameSize: {
          pthread_mutex_lock(&gLock);
          UInt32 frames = gBufferFrames;
          pthread_mutex_unlock(&gLock);
          PUT(UInt32, frames);
        }
        case kAudioDevicePropertyBufferFrameSizeRange: {
          static const AudioValueRange kRange = {(Float64)kMinBufferFrames, (Float64)kMaxBufferFrames};
          PUT(AudioValueRange, kRange);
        }
        case kAudioDevicePropertyClockIsStable: PUT(UInt32, 1);
#else
        case kAudioObjectPropertyOwnedObjects:
          if (input) {
            static const AudioObjectID children[] = {kObjMic, kObjSource};
            return put_array(children, present ? 2 : 0, sizeof(AudioObjectID), inSize, outSize, out);
          }
          if (tv && index == kSpeaker) {
            static const AudioObjectID children[] = {kObjStream, kObjJack};
            return put_array(children, present ? 2 : 0, sizeof(AudioObjectID), inSize, outSize, out);
          }
          // fall through
        case kAudioDevicePropertyStreams: return put_array(stream, present, sizeof(AudioObjectID), inSize, outSize, out);
        case kAudioObjectPropertyControlList: {
          if (tv && index == kSpeaker) {
            static const AudioObjectID jack = kObjJack;
            return put_array(&jack, present, sizeof(AudioObjectID), inSize, outSize, out);
          }
          static const AudioObjectID source = kObjSource;
          return put_array(&source, input && present, sizeof(AudioObjectID), inSize, outSize, out);
        }
#endif
        case kAudioDevicePropertyNominalSampleRate: PUT(Float64, kSampleRate);
        case kAudioDevicePropertyAvailableNominalSampleRates: {
          static const AudioValueRange kRates[1] = {{kSampleRate, kSampleRate}};
          return put_array(kRates, 1, sizeof(AudioValueRange), inSize, outSize, out);
        }
        case kAudioDevicePropertyIsHidden: PUT(UInt32, 0);
        case kAudioDevicePropertyZeroTimeStampPeriod: PUT(UInt32, kPeriodFrames);
        case kAudioDevicePropertyPreferredChannelsForStereo: {
          const UInt32 kLeftRight[2] = {1, channels >= 2 ? 2 : 1};
          *outSize = sizeof kLeftRight;
          if (out) {
            if (inSize < sizeof kLeftRight) return kAudioHardwareBadPropertySizeError;
            memcpy(out, kLeftRight, sizeof kLeftRight);
          }
          return kAudioHardwareNoError;
        }
        case kAudioDevicePropertyPreferredChannelLayout: {
          const UInt32 size = offsetof(AudioChannelLayout, mChannelDescriptions) + channels * sizeof(AudioChannelDescription);
          *outSize = size;
          if (out) {
            if (inSize < size) return kAudioHardwareBadPropertySizeError;
            AudioChannelLayout* layout = out;
            memset(layout, 0, size);
            layout->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
            layout->mNumberChannelDescriptions = channels;
            if (channels == 1) {
              layout->mChannelDescriptions[0].mChannelLabel = kAudioChannelLabel_Mono;
            } else {
              static const AudioChannelLabel kLabels[kMaxSpeakerChannels] = {
                  kAudioChannelLabel_Left,
                  kAudioChannelLabel_Right,
                  kAudioChannelLabel_LeftSurround,
                  kAudioChannelLabel_RightSurround,
              };
              for (UInt32 i = 0; i < channels && i < kMaxSpeakerChannels; ++i)
                layout->mChannelDescriptions[i].mChannelLabel = kLabels[i];
            }
          }
          return kAudioHardwareNoError;
        }
      }
      break;
    case kObjStream:
#if !IDROID_AUDIO_MAC
    case kObjActuatorStream:
    case kObjMic:
#endif
      switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: PUT(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass: PUT(AudioClassID, kAudioStreamClassID);
        case kAudioObjectPropertyOwner: PUT(AudioObjectID, device[0]);
        case kAudioObjectPropertyOwnedObjects: return put_array(stream, 0, sizeof(AudioObjectID), inSize, outSize, out);
        case kAudioStreamPropertyIsActive: PUT(UInt32, 1);
        case kAudioStreamPropertyDirection: PUT(UInt32, input);
        case kAudioStreamPropertyTerminalType:
#if IDROID_AUDIO_MAC
          PUT(UInt32, kAudioStreamTerminalTypeSpeaker);
#else
          PUT(UInt32, input ? kAudioStreamTerminalTypeMicrophone :
                      index == kActuator ? kAudioStreamTerminalTypeUnknown :
                      tv ? kAudioStreamTerminalTypeHDMI : kAudioStreamTerminalTypeSpeaker);
#endif
        case kAudioStreamPropertyStartingChannel: PUT(UInt32, 1);
        case kAudioStreamPropertyLatency: PUT(UInt32, 0);
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat: PUT(AudioStreamBasicDescription, *format);
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats: {
          const AudioStreamRangedDescription kFormats[1] = {{*format, {kSampleRate, kSampleRate}}};
          return put_array(kFormats, 1, sizeof(AudioStreamRangedDescription), inSize, outSize, out);
        }
      }
      break;
#if IDROID_AUDIO_MAC
    case kObjVolume:
      switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: PUT(AudioClassID, kAudioLevelControlClassID);
        case kAudioObjectPropertyClass: PUT(AudioClassID, kAudioVolumeControlClassID);
        case kAudioObjectPropertyOwner: PUT(AudioObjectID, kObjDevice);
        case kAudioObjectPropertyOwnedObjects: return put_array(stream, 0, sizeof(AudioObjectID), inSize, outSize, out);
        case kAudioControlPropertyScope: PUT(AudioObjectPropertyScope, kAudioObjectPropertyScopeOutput);
        case kAudioControlPropertyElement: PUT(AudioObjectPropertyElement, kAudioObjectPropertyElementMain);
        case kAudioLevelControlPropertyScalarValue: {
          pthread_mutex_lock(&gLock);
          Float32 v = gVolume;
          pthread_mutex_unlock(&gLock);
          PUT(Float32, v);
        }
        case kAudioLevelControlPropertyDecibelValue: {
          pthread_mutex_lock(&gLock);
          Float32 db = scalar_to_db(gVolume);
          pthread_mutex_unlock(&gLock);
          PUT(Float32, db);
        }
        case kAudioLevelControlPropertyDecibelRange: {
          static const AudioValueRange kRange = {(Float64)kMinVolumeDB, (Float64)kMaxVolumeDB};
          PUT(AudioValueRange, kRange);
        }
        case kAudioLevelControlPropertyConvertScalarToDecibels: {
          *outSize = sizeof(Float32);
          if (out) {
            if (inSize < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
            *(Float32*)out = scalar_to_db(*(const Float32*)out);
          }
          return kAudioHardwareNoError;
        }
        case kAudioLevelControlPropertyConvertDecibelsToScalar: {
          *outSize = sizeof(Float32);
          if (out) {
            if (inSize < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
            *(Float32*)out = db_to_scalar(*(const Float32*)out);
          }
          return kAudioHardwareNoError;
        }
      }
      break;
    case kObjMute:
      switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: PUT(AudioClassID, kAudioBooleanControlClassID);
        case kAudioObjectPropertyClass: PUT(AudioClassID, kAudioMuteControlClassID);
        case kAudioObjectPropertyOwner: PUT(AudioObjectID, kObjDevice);
        case kAudioObjectPropertyOwnedObjects: return put_array(stream, 0, sizeof(AudioObjectID), inSize, outSize, out);
        case kAudioControlPropertyScope: PUT(AudioObjectPropertyScope, kAudioObjectPropertyScopeOutput);
        case kAudioControlPropertyElement: PUT(AudioObjectPropertyElement, kAudioObjectPropertyElementMain);
        case kAudioBooleanControlPropertyValue: PUT(UInt32, atomic_load(&gMuted) ? 1 : 0);
      }
      break;
#endif
    default:
      return kAudioHardwareBadObjectError;
  }
  return kAudioHardwareUnknownPropertyError;
}

static bool settable(AudioObjectID object, AudioObjectPropertySelector selector) {
#if IDROID_AUDIO_MAC
  if (object == kObjDevice)
    return selector == kAudioDevicePropertyNominalSampleRate || selector == kAudioDevicePropertyBufferFrameSize;
  if (object == kObjStream)
    return selector == kAudioStreamPropertyIsActive || selector == kAudioStreamPropertyVirtualFormat ||
           selector == kAudioStreamPropertyPhysicalFormat;
  if (object == kObjVolume)
    return selector == kAudioLevelControlPropertyScalarValue || selector == kAudioLevelControlPropertyDecibelValue;
  if (object == kObjMute) return selector == kAudioBooleanControlPropertyValue;
#else
  if ((object == kObjInput || object == kObjMic) && !mic_available()) return false;
  if (is_apple_tv() && (object == kObjActuator || object == kObjActuatorStream)) return false;
  if (object == kObjDevice || object == kObjActuator || object == kObjInput)
    return selector == kAudioDevicePropertyNominalSampleRate;
  if (object == kObjStream || object == kObjActuatorStream || object == kObjMic)
    return selector == kAudioStreamPropertyIsActive || selector == kAudioStreamPropertyVirtualFormat ||
           selector == kAudioStreamPropertyPhysicalFormat;
#endif
  return false;
}

// What the server asks for and the device does not have, once each: how to learn what the
// layers above (Virtual Audio) expect of a built-in device.
static void note_unknown(AudioObjectID object, const AudioObjectPropertyAddress* a) {
  static UInt32 seen[64][2];
  static int count;
  pthread_mutex_lock(&gLock);
  bool is_new = count < 64;
  for (int i = 0; i < count && is_new; ++i) is_new = !(seen[i][0] == object && seen[i][1] == a->mSelector);
  if (is_new) {
    seen[count][0] = object;
    seen[count++][1] = a->mSelector;
  }
  pthread_mutex_unlock(&gLock);
  char sel[5], scope[5];
  if (is_new)
    os_log_debug(gLog, "object %u has no property '%{public}s' (scope '%{public}s', element %u)", object,
           fourcc(a->mSelector, sel), fourcc(a->mScope, scope), a->mElement);
}

static Boolean HasProperty(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client,
                           const AudioObjectPropertyAddress* address) {
  UInt32 size = 0;
  bool has = property(object, address, 0, NULL, 0, &size, NULL) == kAudioHardwareNoError;
  if (!has) note_unknown(object, address);
  return has;
}

static OSStatus IsPropertySettable(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client,
                                   const AudioObjectPropertyAddress* address, Boolean* outIsSettable) {
  UInt32 size = 0;
  OSStatus err = property(object, address, 0, NULL, 0, &size, NULL);
  if (err == kAudioHardwareNoError) *outIsSettable = settable(object, address->mSelector);
  return err;
}

static OSStatus GetPropertyDataSize(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client,
                                    const AudioObjectPropertyAddress* address, UInt32 qualifierSize,
                                    const void* qualifier, UInt32* outDataSize) {
  return property(object, address, qualifierSize, qualifier, 0, outDataSize, NULL);
}

static OSStatus GetPropertyData(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client,
                                const AudioObjectPropertyAddress* address, UInt32 qualifierSize, const void* qualifier,
                                UInt32 inDataSize, UInt32* outDataSize, void* outData) {
  if (!outData) return kAudioHardwareIllegalOperationError;
  return property(object, address, qualifierSize, qualifier, inDataSize, outDataSize, outData);
}

static OSStatus SetPropertyData(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client,
                                const AudioObjectPropertyAddress* address, UInt32 qualifierSize, const void* qualifier,
                                UInt32 inDataSize, const void* inData) {
  char sel[5];
  os_log_debug(gLog, "set '%{public}s' of object %u (%u bytes)", fourcc(address->mSelector, sel), object, inDataSize);
  if (!settable(object, address->mSelector)) return kAudioHardwareUnsupportedOperationError;
  switch (address->mSelector) {
    case kAudioDevicePropertyNominalSampleRate:
      if (inDataSize != sizeof(Float64)) return kAudioHardwareBadPropertySizeError;
      return *(const Float64*)inData == kSampleRate ? kAudioHardwareNoError : kAudioHardwareIllegalOperationError;
    case kAudioStreamPropertyIsActive:
      return kAudioHardwareNoError;
#if IDROID_AUDIO_MAC
    case kAudioDevicePropertyBufferFrameSize: {
      if (inDataSize != sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
      UInt32 frames = *(const UInt32*)inData;
      if (frames < kMinBufferFrames) frames = kMinBufferFrames;
      if (frames > kMaxBufferFrames) frames = kMaxBufferFrames;
      bool changed = false;
      pthread_mutex_lock(&gLock);
      if (gBufferFrames != frames) {
        gBufferFrames = frames;
        changed = true;
      }
      pthread_mutex_unlock(&gLock);
      if (changed && gHost) {
        static const AudioObjectPropertyAddress addr = {
            kAudioDevicePropertyBufferFrameSize, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
        gHost->PropertiesChanged(gHost, kObjDevice, 1, &addr);
      }
      return kAudioHardwareNoError;
    }
    case kAudioLevelControlPropertyScalarValue:
    case kAudioLevelControlPropertyDecibelValue: {
      if (inDataSize != sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
      Float32 raw = *(const Float32*)inData;
      float v = address->mSelector == kAudioLevelControlPropertyScalarValue ? clamp_scalar(raw) : db_to_scalar(raw);
      pthread_mutex_lock(&gLock);
      gVolume = v;
      pthread_mutex_unlock(&gLock);
      volume_report(v);
      notify_volume_changed();
      return kAudioHardwareNoError;
    }
    case kAudioBooleanControlPropertyValue: {
      if (inDataSize != sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
      bool muted = *(const UInt32*)inData != 0;
      bool prev = atomic_exchange(&gMuted, muted);
      if (prev != muted) notify_mute_changed();
      return kAudioHardwareNoError;
    }
#endif
    default: {  // the stream's format: there is one
      if (inDataSize != sizeof(AudioStreamBasicDescription)) return kAudioHardwareBadPropertySizeError;
      const AudioStreamBasicDescription* f = inData;
#if IDROID_AUDIO_MAC
      const AudioStreamBasicDescription* own = &kFormat;
#else
      const AudioStreamBasicDescription* own =
          object == kObjMic ? &kStereoFormat : object == kObjActuatorStream ? &kActuatorFormat : speaker_format();
#endif
      bool same = f->mSampleRate == own->mSampleRate && f->mFormatID == own->mFormatID &&
                  f->mFormatFlags == own->mFormatFlags && f->mChannelsPerFrame == own->mChannelsPerFrame &&
                  f->mBitsPerChannel == own->mBitsPerChannel;
      if (!same)
        os_log(gLog, "format refused: %.0f Hz, flags %#x, %u channels, %u bits", f->mSampleRate, f->mFormatFlags,
               f->mChannelsPerFrame, f->mBitsPerChannel);
      return same ? kAudioHardwareNoError : kAudioDeviceUnsupportedFormatError;
    }
  }
}

// ---- the driver ----

static HRESULT QueryInterface(void* driver, REFIID iid, LPVOID* outInterface);
static ULONG AddRef(void* driver) {
  pthread_mutex_lock(&gLock);
  ULONG n = ++gRefCount;
  pthread_mutex_unlock(&gLock);
  return n;
}
static ULONG Release(void* driver) {
  pthread_mutex_lock(&gLock);
  ULONG n = gRefCount ? --gRefCount : 0;
  pthread_mutex_unlock(&gLock);
  return n;
}

static OSStatus Initialize(AudioServerPlugInDriverRef driver, AudioServerPlugInHostRef host) {
  gHost = host;
#if !IDROID_AUDIO_MAC
  (void)speaker_format();
  mic_sync(false);
#endif
  mach_timebase_info_data_t tb;
  mach_timebase_info(&tb);
  gHostTicksPerFrame = (1e9 / kSampleRate) * tb.denom / tb.numer;
  signal(SIGPIPE, SIG_IGN);
  gSpeaker = open("/dev/idroid-audio", O_WRONLY | O_CLOEXEC);
  // IDAU sample width identifies the wire encoding: 16 = signed PCM, 32 = IEEE float.
#if IDROID_AUDIO_MAC
  const UInt32 bits = 16;
#else
  const UInt32 bits = gSpeakerFormat.mBitsPerChannel;
#endif
  const UInt32 format[4] = {0x55414449 /* 'IDAU' */, (UInt32)kSampleRate, kChannels, bits};
  if (gSpeaker >= 0) write(gSpeaker, format, sizeof format);
#if IDROID_AUDIO_MAC
  const bool use_volume_link = true;
#else
  const bool use_volume_link = !is_apple_tv();
#endif
  if (use_volume_link) {
    gVolumeDev = open("/dev/idroid-volume", O_RDWR | O_CLOEXEC);
    if (gVolumeDev >= 0) {
      int one = 1;
      setsockopt(gVolumeDev, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);  // a host that went: EPIPE
    }
#if IDROID_AUDIO_MAC
    if (gVolumeDev >= 0) {
      pthread_t t;
      if (pthread_create(&t, NULL, volume_reader, NULL) == 0) pthread_detach(t);
    }
#else
    if (gVolumeDev >= 0) {
      gVolume = system_volume();
      if (gVolume >= 0) volume_report(gVolume);  // what iOS has now, before the first change
    }
    pthread_t t;
    if (pthread_create(&t, NULL, volume_reader, NULL) == 0) pthread_detach(t);
#endif
  }
#if IDROID_AUDIO_MAC
  os_log(gLog, "device '%{public}@', %.0f Hz, %d channels, 16-bit: %{public}s", kDeviceUID, kSampleRate, kChannels,
         gSpeaker >= 0 ? "ready" : "no /dev/idroid-audio, the sound goes nowhere");
#else
  os_log(gLog, "device '%{public}@', %.0f Hz, %u channels (-> %d ch out), %u-bit: %{public}s",
         is_apple_tv() ? kHDMIUID : kDeviceUID, kSampleRate,
         gSpeakerChannels, kChannels, bits, gSpeaker >= 0 ? "ready" : "no /dev/idroid-audio, the sound goes nowhere");
#endif
  return kAudioHardwareNoError;
}

static OSStatus CreateDevice(AudioServerPlugInDriverRef driver, CFDictionaryRef description,
                             const AudioServerPlugInClientInfo* client, AudioObjectID* outDevice) {
  return kAudioHardwareUnsupportedOperationError;
}
static OSStatus DestroyDevice(AudioServerPlugInDriverRef driver, AudioObjectID device) {
  return kAudioHardwareUnsupportedOperationError;
}
static OSStatus AddDeviceClient(AudioServerPlugInDriverRef driver, AudioObjectID device,
                                const AudioServerPlugInClientInfo* client) {
  return kAudioHardwareNoError;
}
static OSStatus RemoveDeviceClient(AudioServerPlugInDriverRef driver, AudioObjectID device,
                                   const AudioServerPlugInClientInfo* client) {
  return kAudioHardwareNoError;
}
static OSStatus PerformDeviceConfigurationChange(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt64 action,
                                                 void* info) {
  return kAudioHardwareNoError;
}
static OSStatus AbortDeviceConfigurationChange(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt64 action,
                                               void* info) {
  return kAudioHardwareNoError;
}

static int device_index(AudioObjectID device) {
#if IDROID_AUDIO_MAC
  return device == kObjDevice ? kSpeaker : -1;
#else
  if (device == kObjInput) return mic_available() ? kInput : -1;
  if (device == kObjActuator) return is_apple_tv() ? -1 : kActuator;
  return device == kObjDevice ? kSpeaker : -1;
#endif
}

static OSStatus StartIO(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client) {
  const int i = device_index(device);
  if (i < 0) return kAudioHardwareBadObjectError;
  pthread_mutex_lock(&gLock);
#if !IDROID_AUDIO_MAC
  if (i == kInput && !mic_available()) {
    pthread_mutex_unlock(&gLock);
    return kAudioHardwareBadObjectError;
  }
#endif
  if (gIOClients[i]++ == 0) {
    gPeriods[i] = 0;
    gAnchorHostTime[i] = mach_absolute_time();
#if !IDROID_AUDIO_MAC
    if (i == kInput) {
      // Bound the work spent draining stale audio from the previous recording.
      atomic_fetch_add(&gMicReaders, 1);
      if (atomic_load(&gMicPublished)) {
        char stale[4096];
        for (int j = 0; j < 16 && read(gMic, stale, sizeof stale) > 0; ++j) {}
      }
      atomic_fetch_sub(&gMicReaders, 1);
    }
    if (i == kActuator) haptic_open();  // anew: the app that was there may be gone, or back
#endif
  }
  UInt32 n = gIOClients[i];
  pthread_mutex_unlock(&gLock);
  os_log(gLog, "device %u: IO started (client %u, %u running)", device, client, n);
  return kAudioHardwareNoError;
}

static OSStatus StopIO(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client) {
  const int i = device_index(device);
#if !IDROID_AUDIO_MAC
  if (i < 0 && device == kObjInput) {
    pthread_mutex_lock(&gLock);
    if (gIOClients[kInput] > 0) {
      UInt32 n = --gIOClients[kInput];
      pthread_mutex_unlock(&gLock);
      os_log(gLog, "device %u: IO stopped after unplug (client %u, %u running)", device, client, n);
      return kAudioHardwareNoError;
    }
    pthread_mutex_unlock(&gLock);
  }
#endif
  if (i < 0) return kAudioHardwareBadObjectError;
  pthread_mutex_lock(&gLock);
  if (gIOClients[i]) --gIOClients[i];
  UInt32 n = gIOClients[i];
  pthread_mutex_unlock(&gLock);
  os_log(gLog, "device %u: IO stopped (client %u, %u running)", device, client, n);
  return kAudioHardwareNoError;
}

// The clock: sample kPeriodFrames * n was at the anchor plus n periods of host time.
static OSStatus GetZeroTimeStamp(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client,
                                 Float64* outSampleTime, UInt64* outHostTime, UInt64* outSeed) {
  const int i = device_index(device);
  if (i < 0) return kAudioHardwareBadObjectError;
  const Float64 ticks_per_period = gHostTicksPerFrame * kPeriodFrames;
  pthread_mutex_lock(&gLock);
  UInt64 now = mach_absolute_time();
  // The most recent period is the one now falls in: after a stall (a descheduled
  // IO thread, a busy machine) whole periods are gone, and the HAL's clock needs
  // the mapping at once, not one period per call.
  if (gAnchorHostTime[i] && ticks_per_period > 0 && now > gAnchorHostTime[i]) {
    UInt64 periods = (UInt64)((now - gAnchorHostTime[i]) / ticks_per_period);
    if (periods > gPeriods[i]) gPeriods[i] = periods;
  }
  *outSampleTime = (Float64)(gPeriods[i] * kPeriodFrames);
  *outHostTime = gAnchorHostTime[i] + (UInt64)(gPeriods[i] * ticks_per_period);
  *outSeed = 1;
  pthread_mutex_unlock(&gLock);
  return kAudioHardwareNoError;
}

static OSStatus WillDoIOOperation(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client,
                                  UInt32 operation, Boolean* outWillDo, Boolean* outWillDoInPlace) {
  *outWillDo = operation == kAudioServerPlugInIOOperationWriteMix;
#if !IDROID_AUDIO_MAC
  if (device == kObjInput) *outWillDo = mic_available() && operation == kAudioServerPlugInIOOperationReadInput;
#endif
  *outWillDoInPlace = true;
  return kAudioHardwareNoError;
}

static OSStatus BeginIOOperation(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client,
                                 UInt32 operation, UInt32 frames, const AudioServerPlugInIOCycleInfo* cycle) {
  return kAudioHardwareNoError;
}

#if !IDROID_AUDIO_MAC
static int16_t clamp_s16(int32_t v) {
  if (v > 32767) return 32767;
  if (v < -32768) return -32768;
  return (int16_t)v;
}
#endif

static OSStatus DoIOOperation(AudioServerPlugInDriverRef driver, AudioObjectID device, AudioObjectID stream,
                              UInt32 client, UInt32 operation, UInt32 frames, const AudioServerPlugInIOCycleInfo* cycle,
                              void* mainBuffer, void* secondaryBuffer) {
#if !IDROID_AUDIO_MAC
  if (operation == kAudioServerPlugInIOOperationReadInput && device == kObjInput && stream == kObjMic) {
    if (!mainBuffer || frames == 0) return kAudioHardwareNoError;
    // Never wait for the host on the real-time thread. Missing frames stay silent.
    size_t size = (size_t)frames * kStereoFormat.mBytesPerFrame;
    memset(mainBuffer, 0, size);
    atomic_fetch_add(&gMicReaders, 1);
    if (atomic_load(&gMicPublished)) {
      write(gDemand, "R", 1);
      read(gMic, mainBuffer, size);
    }
    atomic_fetch_sub(&gMicReaders, 1);
    return kAudioHardwareNoError;
  }
#endif
  if (operation != kAudioServerPlugInIOOperationWriteMix) return kAudioHardwareNoError;
#if !IDROID_AUDIO_MAC
  if (stream == kObjActuatorStream) {
    // A cycle the app has no room for is lost; where there is no app, volume_reader looks for it.
    // Counted before the descriptor is loaded: the volume reader withdraws one and waits for this
    // count to reach zero before closing it, so the number cannot be reused under a write. One
    // load for both the check and the write, for the same reason.
    atomic_fetch_add(&gHapticWriters, 1);
    int fd = atomic_load(&gHaptic);
    if (fd >= 0 &&
        write(fd, mainBuffer, (size_t)frames * kActuatorFormat.mBytesPerFrame) < 0 && errno != EAGAIN)
      atomic_store(&gHapticGone, true);
    atomic_fetch_sub(&gHapticWriters, 1);
    return kAudioHardwareNoError;
  }
#endif
  if (stream != kObjStream) return kAudioHardwareNoError;
  if (gSpeaker < 0) return kAudioHardwareNoError;
#if IDROID_AUDIO_MAC
  if (atomic_load(&gMuted) || !mainBuffer || frames == 0) return kAudioHardwareNoError;
  const Float32* src = (const Float32*)mainBuffer;
  int16_t pcm[kMaxBufferFrames * kChannels];
  UInt32 done = 0;
  while (done < frames) {
    UInt32 chunk = frames - done;
    if (chunk > kMaxBufferFrames) chunk = kMaxBufferFrames;
    size_t samples = (size_t)chunk * kChannels;
    const Float32* in = src + (size_t)done * kChannels;
    for (size_t i = 0; i < samples; ++i) {
      float s = in[i];
      if (s > 1.0f) s = 1.0f;
      else if (s < -1.0f) s = -1.0f;
      pcm[i] = (int16_t)(s * 32767.0f);
    }
    write(gSpeaker, pcm, (size_t)chunk * kBytesPerFrame);
    done += chunk;
  }
#else
  if (!mainBuffer || frames == 0) return kAudioHardwareNoError;
  if (gSpeakerChannels == kChannels) {
    // The mix, in the stream's format. A write that is not taken (nobody reads fast enough)
    // is a cycle lost: this thread does not wait.
    write(gSpeaker, mainBuffer, (size_t)frames * gSpeakerFormat.mBytesPerFrame);
  } else {
    // Downmix 4-channel speaker DSP output to 2-channel stereo for /dev/idroid-audio.
    // On 2-speaker iPads (e.g. iPad mini 6) the DSP graph writes stereo to channels 0/1
    // and zeros to 2/3; summing pairs with saturation preserves full amplitude there and
    // combines woofer/tweeter pairs on 4-speaker iPads without attenuation.
    const int16_t* src = (const int16_t*)mainBuffer;
    int16_t stereo[512 * kChannels];
    UInt32 done = 0;
    while (done < frames) {
      UInt32 chunk = frames - done;
      if (chunk > 512) chunk = 512;
      const int16_t* in = src + (size_t)done * gSpeakerChannels;
      for (UInt32 i = 0; i < chunk; ++i) {
        stereo[i * 2 + 0] = clamp_s16((int32_t)in[i * 4 + 0] + (int32_t)in[i * 4 + 2]);
        stereo[i * 2 + 1] = clamp_s16((int32_t)in[i * 4 + 1] + (int32_t)in[i * 4 + 3]);
      }
      if (write(gSpeaker, stereo, (size_t)chunk * kBytesPerFrame) < 0) break;
      done += chunk;
    }
  }
#endif
  return kAudioHardwareNoError;
}

static OSStatus EndIOOperation(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client, UInt32 operation,
                               UInt32 frames, const AudioServerPlugInIOCycleInfo* cycle) {
  return kAudioHardwareNoError;
}

static AudioServerPlugInDriverInterface gInterface = {
    NULL,
    QueryInterface,
    AddRef,
    Release,
    Initialize,
    CreateDevice,
    DestroyDevice,
    AddDeviceClient,
    RemoveDeviceClient,
    PerformDeviceConfigurationChange,
    AbortDeviceConfigurationChange,
    HasProperty,
    IsPropertySettable,
    GetPropertyDataSize,
    GetPropertyData,
    SetPropertyData,
    StartIO,
    StopIO,
    GetZeroTimeStamp,
    WillDoIOOperation,
    BeginIOOperation,
    DoIOOperation,
    EndIOOperation,
};
static AudioServerPlugInDriverInterface* gInterfacePtr = &gInterface;
static AudioServerPlugInDriverRef gDriver = &gInterfacePtr;

static HRESULT QueryInterface(void* driver, REFIID iid, LPVOID* outInterface) {
  CFUUIDRef wanted = CFUUIDCreateFromUUIDBytes(NULL, iid);
  bool ours = CFEqual(wanted, IUnknownUUID) || CFEqual(wanted, kAudioServerPlugInDriverInterfaceUUID);
  CFRelease(wanted);
  if (!ours) {
    *outInterface = NULL;
    return E_NOINTERFACE;
  }
  AddRef(driver);
  *outInterface = gDriver;
  return S_OK;
}

// The factory named in Info.plist (CFPlugInFactories).
void* IDroidAudio_Create(CFAllocatorRef allocator, CFUUIDRef requestedType) {
  if (!CFEqual(requestedType, kAudioServerPlugInTypeUUID)) return NULL;
  if (!gLog) gLog = os_log_create("dev.idroid.audio", "driver");
  return gDriver;
}
