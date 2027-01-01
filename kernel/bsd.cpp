// SPDX-License-Identifier: GPL-3.0-or-later

// BSD system calls.
#include <dirent.h>
#include <fcntl.h>
#include <optional>
#include <linux/futex.h>
#include <linux/magic.h>
#include <netinet/in.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <string>
#include <string_view>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/xattr.h>
#include <termios.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <new>
#include <unordered_map>
#include <utility>
#include <vector>

#include "avc.h"
#include "bluetooth.h"
#include "pthread_cancel.h"
#include "video_surface.h"
#include "bsd_aio.h"
#include "bsd_lock.h"
#include "bsd_fd.h"
#include "codesign_parse.h"
#include "commpage.h"
#include "cpu_topo.h"
#include "diskimage.h"
#include "fsevents.h"
#include "fileport.h"
#include "gpu.h"
#include "iosurface.h"
#include "lock.h"
#include "hostlink.h"
#include "identity.h"
#include "iokit.h"
#include "torch.h"
#include "wifi.h"
#include "darwin.h"
#include "readahead.h"
#include "download.h"
#include "loader.h"
#include "lock.h"
#include "log.h"
#include "lock.h"
#include "memobj.h"
#include "open_guard.h"
#include "path.h"
#include "rlimit.h"
#include "sandbox.h"
#include "shm.h"
#include "signals.h"
#include "sysv_msg.h"
#include "sysv_sem.h"
#include "sysv_shm.h"
#include "threads.h"
#include "ipc.h"
#include "kcdata.h"
#include "isa_compat.h"
#include "kevent.h"
#include "proc.h"
#include "trap.h"
#include "vm.h"
#include "waiting_call.h"
#include "gen/trap_names.inc"

namespace idroid {
extern char g_exe_path[1024];
extern bool g_carplay;
}
namespace idroid::trap {

Sys sysctl(Ctx& c, const uint64_t* a);
Sys sysctlbyname(Ctx& c, const uint64_t* a);
Sys proc_info(Ctx& c, const uint64_t* a);
Sys proc_info_extended_id(Ctx& c, const uint64_t* a);
bool net_call(int n, const uint64_t* a, Sys* out);
bool stale_carplay_socket(int fd);
int net_lo_closing(int fd);
void net_lo_closed(int port);
bool local_dgram(int fd);
bool prepare_datagram(int fd, const iovec* iov, int count, int flags);
Sys net_dgram_write(int fd, iovec* iov, int count);
bool net_tcp_unconnected(int fd);
bool net_route_fd(int fd);
Sys net_route_write(int fd, uint64_t buf, size_t len);
bool net_ctl_fd(int fd);
Sys net_ctl_write(int fd, const void* buf, size_t len);
bool net_ioctl(int fd, uint32_t cmd, uint64_t arg, Sys* out);
bool fs_call(Ctx& c, int n, const uint64_t* a, Sys* out);
bool misc_call(Ctx& c, int n, const uint64_t* a, Sys* out);
Sys csops(Ctx& c, const uint64_t* a, bool with_audit_token);

namespace {

using namespace idroid::gen;
namespace d = idroid::darwin;

template <typename T>
T* gp(uint64_t addr) { return reinterpret_cast<T*>(addr); }

int copy_in_str(uint64_t p, char* out, size_t cap) {
  if (!p || cap == 0) return d::EFAULT_;
  size_t len = 0;
  while (len < cap) {
    size_t n = std::min<size_t>(cap - len, 4096 - ((p + len) & 4095));
    if (!copy_in(out + len, p + len, n)) return d::EFAULT_;
    if (memchr(out + len, 0, n)) return 0;
    len += n;
  }
  return d::ENAMETOOLONG_;
}

Sys host(long r) { return r < 0 ? Sys::fail(d::err(errno)) : Sys::ok(static_cast<uint64_t>(r)); }

}  // namespace

// The real name of a file by volume and inode (fsgetpath, and namei's /.vol/FSID/OBJID).
bool path_of_id(int32_t dev, uint64_t ino, char* out, size_t cap) {
  auto give = [&](const char* p) {
    if (strlen(p) >= cap) return false;
    strcpy(out, p);
    return true;
  };
  auto matches_live = [&](const char* candidate) {
    char hp[path::kMax];
    struct stat st;
    return path::resolve_real(candidate, false, hp) == 0 && lstat(hp, &st) == 0 &&
           identity_matches(dev, hp) && static_cast<uint64_t>(st.st_ino) == ino;
  };
  // APFS object 2 names the mount itself. Don't walk its contents.
  if (const char* root = volume_root_path(dev, ino)) return give(root);
  if (ino == 2) return false;
  // The name an image was loaded by can belong to another file since.
  const char* image = loader::known_path(static_cast<uint32_t>(joined_dev(dev)), ino);
  if (image && matches_live(image)) return give(image);
  char cached[path::kMax], local[path::kMax];
  const bool known = lookup_inode_path(dev, ino, cached, sizeof cached);
  if (known) {
    if (matches_live(cached)) return give(cached);
    if (lookup_local_inode_path(dev, ino, local, sizeof local) && strcmp(local, cached) != 0 &&
        matches_live(local)) {
      return give(local);
    }
  }
  // A file the cache has not seen: the volume's own tree is walked for the inode, once,
  // near the bottom of the volume (the containers an app works in are three levels down).
  // Foundation asks for a path by inode before replacing a file in place, and the answer
  // decides whether the replacement happens at all.
  return find_inode_path(dev, ino, out, cap, known ? cached : nullptr);
}

namespace {

// Guest path of an open directory fd (for *at calls): the host path minus the root.
bool fd_guest_path(int fd, char* out) {
  char proc[64], host[path::kMax];
  path::format_proc_self_fd(proc, sizeof proc, fd);
  ssize_t n = readlink(proc, host, sizeof host - 1);
  if (n <= 0) return false;
  host[n] = 0;
  if (path::strip_root(host, out)) return true;
  // A host device the guest opened through /dev (ptmx, a PTY slave, tty,
  // null, ...): its guest name is the same, except a slave is ttysNNN.
  if (strncmp(host, "/dev/pts/", 9) == 0 && host[9]) {
    unsigned ptn = 0;
    for (const char* p = host + 9; *p; ++p) {
      if (*p < '0' || *p > '9') return false;
      ptn = ptn * 10 + static_cast<unsigned>(*p - '0');
    }
    snprintf(out, path::kMax, "/dev/ttys%03u", ptn);
    return true;
  }
  if (strncmp(host, "/dev/", 5) == 0 || !strcmp(host, "/dev")) {
    strcpy(out, host);
    return true;
  }
  return false;
}

// devfs disk nodes. A disk IOKit publishes has a block node (/dev/disk0s1) and a raw one
// (/dev/rdisk0s1); path::resolve leaves /dev names as they are. What the disk holds is an
// image file beside the guest root (disks/disk0s1), if there is one: a disk without an
// image exists but cannot be opened.
bool disk_node(const char* host_path, bool* raw, uint32_t* rdev, char* image) {
  if (strncmp(host_path, "/dev/", 5) != 0 || !iokit::disk_node(host_path + 5, raw, rdev)) return false;
  if (image) snprintf(image, path::kMax, "%s/../disks/%s", path::root(), host_path + 5 + (*raw ? 1 : 0));
  return true;
}

// Is host_path an open disk image? Gives the disk's device number.
bool host_path_is_disk(const char* host, uint32_t* rdev = nullptr) {
  if (!host) return false;
  // path::root() is absolute and has no trailing slash; its parent holds disks/.
  const char* root = path::root();
  size_t rl = path::root_len();
  while (rl > 0 && root[rl - 1] != '/') --rl;
  if (!rl) return false;
  const size_t plen = rl - 1;
  if (strncmp(host, root, plen) != 0 || strncmp(host + plen, "/disks/", 7) != 0) return false;
  bool raw;
  uint32_t dev = 0;
  iokit::disk_node(host + plen + 7, &raw, &dev);
  if (rdev) *rdev = dev;
  return true;
}

// Is fd an open disk (its image)? Gives the image's stat and the disk's device number.
bool fd_is_disk(int fd, struct stat* st, uint32_t* rdev = nullptr) {
  char proc[64], host[path::kMax];
  path::format_proc_self_fd(proc, sizeof proc, fd);
  ssize_t n = readlink(proc, host, sizeof host - 1);
  if (n <= 0) return false;
  host[n] = 0;
  return host_path_is_disk(host, rdev) && fstat(fd, st) == 0;
}

void disk_stat(struct stat* st, bool raw, uint32_t rdev) {
  *st = {};
  st->st_mode = (raw ? S_IFCHR : S_IFBLK) | 0640;
  st->st_nlink = 1;
  st->st_gid = 5;  // operator
  st->st_ino = 0x300 + (rdev & 0xff) * 2 + raw;
  st->st_blksize = 4096;
}

int at_path_str(int64_t dirfd, const char* gpth, bool follow, char* host_out,
                struct stat* st_out = nullptr, bool* have_st = nullptr,
                bool no_link_anywhere = false) {
  if (have_st) *have_st = false;
  char base[path::kMax];
  const char* b = nullptr;
  if (gpth[0] != '/' && static_cast<int32_t>(dirfd) != d::AT_FDCWD_) {
    if (!fd_guest_path(static_cast<int>(dirfd), base)) return d::EBADF_;
    b = base;
  }
  if (st_out && have_st && !no_link_anywhere)
    return path::resolve_stat(gpth, follow, host_out, st_out, have_st, b);
  return path::resolve(gpth, follow, host_out, nullptr, b, no_link_anywhere);
}

// Resolves (dirfd, path) to a host path. st_out and have_st, when given, take the final
// component's metadata where the resolver had it (path::resolve_stat).
int at_path(int64_t dirfd, uint64_t p, bool follow, char* host_out,
            struct stat* st_out = nullptr, bool* have_st = nullptr, bool no_link_anywhere = false) {
  if (have_st) *have_st = false;
  char gpth[path::kMax];
  if (int e = copy_in_str(p, gpth, sizeof gpth)) return e;
  return at_path_str(dirfd, gpth, follow, host_out, st_out, have_st, no_link_anywhere);
}

// The app container UUID changes on install. A bundle with the same name must
// not suffice: compare the held exec image with the APK copy outside the guest.
bool folder_provider() {
  constexpr char suffix[] = "/Install.app/PlugIns/Folder.appex/Folder";
  if (!std::string_view(g_exe_path).ends_with(suffix)) return false;
  proc::ExecImage image;
  if (!proc::image_of(proc::self_pid(), nullptr, 0, &image) || image.fd < 0) return false;
  std::string path = std::string(path::root()) + "/../folder-provider/Folder";
  int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  struct stat st;
  bool match = !fstat(fd, &st) && st.st_size > 0 && static_cast<uint64_t>(st.st_size) == image.size;
  char a[4096], b[4096];
  for (off_t pos = 0; match && pos < st.st_size; pos += sizeof a) {
    ssize_t n = std::min<off_t>(sizeof a, st.st_size - pos);
    match = pread(fd, a, n, pos) == n && pread(image.fd, b, n, pos) == n && !memcmp(a, b, n);
  }
  close(fd);
  return match;
}

// A decoder can fill a locked IOSurface in place. Only send the device
// RAM to the app's authenticated video socket, never an arbitrary fd.
Sys send_video_surface(int fd, uint64_t arg) {
  if (!avc::active.mac || !avc::registered.load() || !arg) return Sys::fail(d::EINVAL_);
  sockaddr_un peer{};
  socklen_t len = sizeof(peer);
  ucred owner{};
  socklen_t size = sizeof(owner);
  char expected[path::kMax];
  struct stat a{}, b{};
  if (getpeername(fd, reinterpret_cast<sockaddr*>(&peer), &len) || peer.sun_family != AF_UNIX ||
      peer.sun_path[0] != '/' || !memchr(peer.sun_path, 0, sizeof(peer.sun_path)) ||
      getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &owner, &size) || owner.uid != getuid() ||
      (static_cast<unsigned>(snprintf(expected, sizeof(expected), "%s/../avc.sock", path::root())) >= sizeof(expected)) ||
      lstat(expected, &a) || !S_ISSOCK(a.st_mode) || lstat(peer.sun_path, &b) ||
      a.st_dev != b.st_dev || a.st_ino != b.st_ino)
    return Sys::fail(d::EACCES_);
  avc::VideoSurface frame;
  if (!copy_in(&frame, arg, sizeof frame)) return Sys::fail(d::EFAULT_);
  uint64_t at, capacity;
  int ram;
  if (!frame.luma || frame.luma > 4096 * 2304 * 2 || frame.uv <= frame.y ||
      frame.uv - frame.y < frame.luma || frame.uv - frame.y > frame.luma + 65536)
    return Sys::fail(d::EINVAL_);
  uint64_t bytes = frame.uv - frame.y + frame.luma / 2;
  if (!iosurface::ram_pixels(frame.id, frame.y, bytes, &at) ||
      !gpu::surface_ram(&ram, &capacity) || at > capacity || bytes > capacity - at || at > INT32_MAX)
    return Sys::fail(d::EINVAL_);
  // The app writes the pages itself, and does not stop where this process is killed.
  if (!iosurface::keep(frame.id)) return Sys::fail(d::EINVAL_);
  auto result = avc::write_surface(fd, ram, static_cast<uint32_t>(at), static_cast<uint32_t>(frame.uv - frame.y));
  iosurface::let_go(frame.id);
  if (result == avc::Transfer::Fallback) return Sys::fail(d::EIO_);
  return Sys::ok(result == avc::Transfer::Complete ? 0 : 1);
}

Sys open_bridge(int flags, const char* name, uint8_t stream, unsigned decoder = 0) {
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  if (const int plen = snprintf(address.sun_path, sizeof(address.sun_path), "%s/../%s", path::root(), name);
      plen < 0 || static_cast<size_t>(plen) >= sizeof(address.sun_path)) return Sys::fail(d::ENAMETOOLONG_);
  int fd = socket(AF_UNIX, SOCK_STREAM | ((flags & O_CLOEXEC) ? SOCK_CLOEXEC : 0), 0);
  if (fd < 0) return host(fd);
  if (connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
    const int err = errno;
    close(fd);
    return Sys::fail(d::err(err));
  }
  ucred peer{};
  socklen_t peer_len = sizeof(peer);
  if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &peer_len) != 0 || peer.uid != getuid()) {
    close(fd);
    return Sys::fail(d::EACCES_);
  }
  if (stream) {
    const ssize_t sent = send(fd, &stream, sizeof(stream), MSG_NOSIGNAL);
    if (sent != sizeof(stream)) {
      const int err = sent < 0 ? errno : EIO;
      close(fd);
      return Sys::fail(d::err(err));
    }
  } else if (decoder) {
    // A missing decoder reply must not stall the guest's media daemon.
    timeval timeout{4, 0};
    if (setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) ||
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout))) {
      const int err = errno;
      close(fd);
      return Sys::fail(d::err(err));
    }
    int rcvbuf = 4 * 1024 * 1024;
    int sndbuf = 512 * 1024;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
    uint8_t admitted;
    if (recv(fd, &admitted, 1, 0) != 1 || !avc::admitted(admitted, decoder)) {
      close(fd);
      return Sys::fail(d::EBUSY_);
    }
    // Only the wallpaper factory asks the listener to inspect its open movie
    // and reserve a decoder. Decline here while the guest can still fall back.
    if (decoder & avc::kAerial) {
      constexpr char request[] = "IHA0";
      uint8_t ready;
      if (send(fd, request, 4, MSG_NOSIGNAL) != 4 || recv(fd, &ready, 1, 0) != 1 || ready != 1) {
        close(fd);
        return Sys::fail(d::EBUSY_);
      }
    }
  }
  // Bridge sockets stand in for host devices (AVC decoder, camera): a disconnected
  // host must report EPIPE instead of killing the media daemon with SIGPIPE.
  int fl = fcntl(fd, F_GETFL);
  if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NOATIME | ((flags & O_NONBLOCK) ? O_NONBLOCK : 0)) != 0) {
    const int err = errno;
    close(fd);
    return Sys::fail(d::err(err));
  }
  return host(fd);
}

Sys open_camera(int flags, uint8_t stream) {
  if (strcmp(g_exe_path, "/usr/libexec/cameracaptured") || (flags & O_ACCMODE) != O_RDWR)
    return Sys::fail(d::EACCES_);
  return open_bridge(flags, "camera.sock", stream);
}

Sys open_camera_zoom(int flags) {
  // The system Camera itself, not any executable whose path ends the same way: an app can
  // create a directory of that shape inside a bundle it can write and reach the zoom stream
  // from there. An installed app's bundle lives under
  // /private/var/containers/Bundle/Application/<UUID>/, so the system path is the whole check.
  bool allowed = !strcmp(g_exe_path, "/usr/libexec/cameracaptured") ||
                 !strcmp(g_exe_path, "/Applications/Camera.app/Camera");
  if (!allowed || (flags & O_ACCMODE) == O_RDONLY) return Sys::fail(d::EACCES_);
  return open_bridge(flags, "camera.sock", 10);
}

// The screen iOS sends to an AirPlay receiver (guest/airplay): the video conference daemon
// encodes it, and the app's MediaCodec does that for it. An iPhone's alone: the cache patch HEVC
// needs is its cache's (tools/fwprep/cache.go). Refused elsewhere, the plug-in declines the session.
Sys open_screen_encoder(int flags) {
  if (!identity::phone() || strcmp(g_exe_path, "/usr/libexec/avconferenced") || (flags & O_ACCMODE) != O_RDWR)
    return Sys::fail(d::EACCES_);
  return open_bridge(flags, "camera.sock", 9);
}

// The ftvc (H.264) encoder that guest/carplay registers in airplayd: CarPlay's display, and the
// screen mirrored to an AirPlay receiver that airplayd encodes for itself. Not only with --carplay.
bool carplay_encoder_allowed() {
  return identity::ios() && !strcmp(g_exe_path, "/usr/libexec/airplayd");
}

// The actuator (guest/audio): the waveform of iOS's haptics, to the app that has a motor to
// play it on. The app listens while it is on the screen, and the driver opens this each time
// iOS starts the actuator: with no app there the haptics go nowhere. Each write is one IO
// cycle of 16-bit samples, 48000 a second in one channel, taken whole or not at all.
Sys open_haptic(int flags) {
  if (strcmp(g_exe_path, "/usr/libexec/audiomxd") || (flags & O_ACCMODE) != O_WRONLY)
    return Sys::fail(d::EACCES_);
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  if (const int plen = snprintf(address.sun_path, sizeof address.sun_path, "%s/../haptic.sock", path::root());
      plen < 0 || static_cast<size_t>(plen) >= sizeof address.sun_path)
    return Sys::fail(d::ENAMETOOLONG_);
  // Never waits, the connection included: the caller holds up the audio server.
  int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | ((flags & O_CLOEXEC) ? SOCK_CLOEXEC : 0), 0);
  if (fd < 0) return host(fd);
  ucred peer{};
  socklen_t peer_len = sizeof peer;
  int err = 0;
  if (connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof address) != 0)
    err = errno;
  else if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &peer_len) != 0 || peer.uid != getuid())
    err = EACCES;
  if (err) {
    close(fd);
    return Sys::fail(d::err(err));
  }
  // The app leaves with the connection open, and a write to it then is EPIPE: the driver has
  // asked for that (signal(SIGPIPE, SIG_IGN)), but the guest's sigaction records nothing yet.
  signal(SIGPIPE, SIG_IGN);
  return host(fd);
}

// Guest processes share the host UID. Keep both FIFOs outside the guest root and
// restrict the device nodes to the iPhone audio service.
Sys open_microphone(int dflags, bool demand) {
  // Keep a reader on the demand pipe even when the panel loses focus. PCM is read-only.
  const int mode = demand ? d::O_RDWR_ : d::O_RDONLY_;
  if (!identity::phone() || strcmp(g_exe_path, "/usr/libexec/audiomxd") ||
      dflags != (mode | d::O_NONBLOCK_ | d::O_CLOEXEC_))
    return Sys::fail(d::EACCES_);
  char fifo[path::kMax];
  if (const int plen = snprintf(fifo, sizeof fifo, "%s/../%s", path::root(), demand ? "mic-demand.fifo" : "mic-pcm.fifo");
      plen < 0 || static_cast<size_t>(plen) >= sizeof fifo)
    return Sys::fail(d::ENAMETOOLONG_);
  int fd = open(fifo, (demand ? O_RDWR : O_RDONLY) | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0) return host(fd);
  struct stat st;
  if (fstat(fd, &st) != 0 || !S_ISFIFO(st.st_mode) || st.st_uid != getuid() ||
      (st.st_mode & 07777) != 0600 || st.st_nlink != 1) {
    close(fd);
    return Sys::fail(d::EACCES_);
  }
  return host(fd);
}

// Guard private reply sockets and video fences across guest fork, close, dup and exec.
unsigned g_opening;

struct LockedOpen {
  bool active;
  explicit LockedOpen(bool requested) : active(requested) {
    if (!requested) return;
    Hold hold(g_open_lock);
    if (g_execing) active = false;
    else ++g_opening;
  }
  ~LockedOpen() {
    if (!active) return;
    Hold hold(g_open_lock);
    --g_opening;
  }
};

// The caller holds the slot stripe. A live destination cannot be
// allocated by recvmsg until close releases the slot (or dup atomically
// replaces it). Never hold the open guard across its SO_LINGER wait.
// For an empty slot, serialize the replacement with descriptor delivery.
template<class F>
int change_fd(int fd, F change) {
  {
    Hold hold(g_open_lock);
    if (fd >= 0 && (fd == g_collector_fd || fd == g_clock_fd)) {
      errno = EBADF;
      return -1;
    }
    for (int pending : g_pending_opens) {
      if (pending == fd) {
        errno = EBADF;
        return -1;
      }
    }
    if (fcntl(fd, F_GETFD) < 0) return change();
  }
  return change();
}

// pin_volume_path's folder for a destructive open under /Volumes, kept as a pending open
// (g_pending_opens) while the open may wait: a fork meanwhile closes it in the child
// (open_after_fork), a guest dup2 or close onto its number is refused (change_fd), and it is
// taken out and closed under the open guard, never a descriptor that replaced it.
struct VolumePin {
  int fd = -1;  // -1: not under /Volumes (open the path itself); -2: refused, err
  int err = 0;
  char name[path::kMax];
  explicit VolumePin(const char* host_path) {
    Hold hold(g_open_lock);
    fd = trap::pin_volume_path(host_path, name, sizeof name, &err);
    if (fd >= 0) g_pending_opens.push_back(fd);
  }
  ~VolumePin() {
    if (fd < 0) return;
    int saved = errno;
    Hold hold(g_open_lock);
    std::erase(g_pending_opens, fd);
    close(fd);
    errno = saved;
  }
  VolumePin(const VolumePin&) = delete;
  VolumePin& operator=(const VolumePin&) = delete;
};

// The object an id names (OpenById), held for the open of it or of a name under it. A pending
// open as above.
struct ObjectPin {
  int fd = -1;
  struct stat st = {};
  ObjectPin() = default;
  ~ObjectPin() { drop(); }
  ObjectPin(const ObjectPin&) = delete;
  ObjectPin& operator=(const ObjectPin&) = delete;
  void drop() {
    if (fd < 0) return;
    int saved = errno;
    Hold hold(g_open_lock);
    std::erase(g_pending_opens, fd);
    close(std::exchange(fd, -1));
    errno = saved;
  }
  // 0 or a host errno; ESTALE: the name is not object `ino`'s.
  int take(const char* host, uint64_t ino) {
    Hold hold(g_open_lock);
    const int f = open(host, O_PATH | O_NOFOLLOW | O_CLOEXEC);
    if (f < 0) return errno == ENOENT || errno == ENOTDIR || errno == ELOOP ? ESTALE : errno;
    int e = fstat(f, &st) ? errno : static_cast<uint64_t>(st.st_ino) != ino ? ESTALE : 0;
    if (!e && (fd = fcntl(f, F_DUPFD_CLOEXEC, fileport::kPrivate)) < 0) e = errno;
    close(f);
    if (fd >= 0) g_pending_opens.push_back(fd);
    return e;
  }
};

// A read's own descriptor of an FSEvents watcher, a pending open as above. The guest may close or
// replace its own while the read waits, whose number is then another file's.
struct WatcherPin {
  int fd = -1;  // -1: err
  int err = 0;
  WatcherPin(uint64_t watcher, int from) {
    Hold hold(g_open_lock);
    fd = fcntl(from, F_DUPFD_CLOEXEC, fileport::kPrivate);
    if (fd < 0) {
      err = errno;
    } else if (fsevents::watcher(fd) != watcher) {
      close(std::exchange(fd, -1));
      err = EBADF;
    } else {
      g_pending_opens.push_back(fd);
    }
  }
  ~WatcherPin() {
    if (fd < 0) return;
    Hold hold(g_open_lock);
    std::erase(g_pending_opens, fd);
    close(fd);
  }
  WatcherPin(const WatcherPin&) = delete;
  WatcherPin& operator=(const WatcherPin&) = delete;
};

// A successful exclusive creation is the only proof that this caller
// created the inode. Never leave O_CREAT on the existing-file retry.
int open_known(const char* path, int flags, mode_t mode, bool& created) {
  created = false;
  if (!(flags & O_CREAT)) return open(path, flags);
  for (int i = 0; i < 16; ++i) {
    int fd = open(path, flags | O_EXCL, mode);
    if (fd >= 0) {
      created = true;
      return fd;
    }
    if (errno != EEXIST || (flags & O_EXCL)) return -1;
    fd = open(path, flags & ~O_CREAT);
    if (fd >= 0 || errno != ENOENT) return fd;
  }
  errno = EAGAIN;
  return -1;
}

// Guest processes must not observe an owner-write window between the
// host chmod and publication of the narrower guest mode.
shm::Lock* g_open_mode_lock;

bool needs_write(int flags) {
  return (flags & O_ACCMODE) != O_RDONLY || (flags & O_TRUNC);
}

// The guest's mode can be narrower than the host owner's. Only check
// virtualized regular files, using the opened inode, not a mutable name. The file's group
// is the caller's when it is gid or one of cr's groups (proc::in_group), as for access().
int write_denied(const char* path, int fd, uid_t uid, gid_t gid, const proc::Cred& cr) {
  if (!uid) return 0;
  uint16_t mode;
  ssize_t n = fd >= 0 ? fgetxattr(fd, d::kModeAttr, &mode, sizeof mode)
                      : getxattr(path, d::kModeAttr, &mode, sizeof mode);
  if (n < 0 && (errno == ENODATA || errno == ENOTSUP)) return 0;
  // Linux denies user.* reads on genuinely write-only inodes. A
  // virtualized mode always has BOTH owner bits on the host.
  bool unreadable = n < 0 && errno == EACCES;
  if (!unreadable && n != sizeof mode) return EACCES;
  struct stat st;
  if ((fd >= 0 ? fstat(fd, &st) : stat(path, &st)) < 0) return errno;
  if (!S_ISREG(st.st_mode)) return 0;
  if (unreadable) return (st.st_mode & 0600) == 0200 ? 0 : EACCES;
  d::apply_guest_mode(st, path, fd, true, true, false);
  int shift = uid == st.st_uid ? 6 : proc::in_group(cr, st.st_gid, gid) ? 3 : 0;
  return (mode & (2 << shift)) ? 0 : EACCES;
}

// Only one slot left. Keep the O_PATH reference in a private file
// table while reusing its slot in this process. No tentative file
// description is closed here, which would release POSIX record locks.
int reopen_last_slot(int path, int flags) {
  pid_t parent = getpid();
  alignas(16) char stack[16384];
  int pid = proc::clone_helper([](void* arg) -> int {
    if (prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() != *static_cast<pid_t*>(arg)) return 1;
    for (;;) poll(nullptr, 0, -1);
  }, stack + sizeof stack, 0, &parent);
  int error = errno;
  close(path);
  if (pid < 0) {
    errno = error;
    return -1;
  }
  char link[64];
  path::format_proc_pid_fd(link, sizeof link, pid, path);
  int result = open(link, flags);
  error = errno;
  kill(pid, SIGKILL);
  while (proc::wait_helper(pid, nullptr) < 0 && errno == EINTR) {}
  errno = error;
  return result;
}

// Issues a potentially blocking open via the zero-window cancelable syscall helper when
// inside an active CancelPointGuard (open/openat), keeping nonblocking and _nocancel
// opens on ordinary libc open().
int cancelable_open(const char* name, int flags, mode_t mode = 0) {
  if (!(flags & (O_NONBLOCK | O_PATH | O_DIRECTORY)) && pthread_cancel::use_cancel_syscall()) {
    return static_cast<int>(pthread_cancel::raw_or_cancel(
        SYS_openat, AT_FDCWD, reinterpret_cast<long>(name), flags, static_cast<long>(mode)));
  }
  return open(name, flags, mode);
}

// open(), telling an FSEvents watcher whether it made the file, which a look beforehand cannot:
// another process may make or remove it in between. created is the caller's guess, tried first and
// kept where nobody watches or only the host could tell.
int open_telling(const char* name, int flags, mode_t mode, bool& created) {
  if (!(flags & O_CREAT) || (flags & (O_PATH | O_DIRECTORY)) || !fsevents::wanted(fsevents::kCreateFile) ||
      !strncmp(name, "/dev/", 5))
    return cancelable_open(name, flags, mode);
  bool make = created || (flags & O_EXCL);
  for (int i = 0; i < 32; ++i, make = !make) {
    if (make) {
      const int fd = cancelable_open(name, flags | O_EXCL, mode);
      if (fd >= 0) created = true;
      if (fd >= 0 || errno != EEXIST || (flags & O_EXCL)) return fd;
      continue;
    }
    const int fd = cancelable_open(name, flags & ~O_CREAT);
    if (fd < 0) {
      if (errno == ENOENT) continue;  // none, removed meanwhile, or a link to nothing
      return -1;
    }
    created = false;
    // O_CREAT refuses a directory, as writing does anyway.
    struct stat st;
    if (needs_write(flags) || fstat(fd, &st) || !S_ISDIR(st.st_mode)) return fd;
    close(fd);
    errno = EISDIR;
    return -1;
  }
  return cancelable_open(name, flags, mode);  // a link to nothing, which O_EXCL does not follow
}

// For an ordinary destructive open, pin the inode before checking the
// virtual mode. Closing O_PATH cannot release POSIX record locks. Keep
// the private slot protected, but do not hold the guard over a FIFO open.
int checked_write_open(const char* name, int flags, mode_t mode, bool& created) {
  const auto& cr = proc::cred();
  // resolve_impl maps these fixed system devices directly to the host.
  // They carry no guest mode and need only the returned slot, even for
  // a SETEXEC redirection with one descriptor left. Never match /dev/fd.
  if (!cr.euid || !needs_write(flags) || (flags & O_PATH) ||
      !strcmp(name, "/dev/null") || !strcmp(name, "/dev/zero") ||
      !strcmp(name, "/dev/random") || !strcmp(name, "/dev/urandom") ||
      !strcmp(name, "/dev/tty") || !strcmp(name, "/dev/full") ||
      // PTY master/slave: opening is what allocates or attaches the pair,
      // so it must not go through the O_PATH pin + /proc/self/fd reopen.
      !strcmp(name, "/dev/ptmx") || !strncmp(name, "/dev/pts/", 9) ||
      !strncmp(name, "/dev/ttys", 9)) {
    bool may_block_fifo = false;
    if (__builtin_expect(threads::t_constrained_worker, 0) &&
        !(flags & (O_NONBLOCK | O_PATH | O_DIRECTORY)) &&
        strcmp(name, "/dev/null") && strcmp(name, "/dev/zero") &&
        strcmp(name, "/dev/random") && strcmp(name, "/dev/urandom") &&
        strcmp(name, "/dev/full")) {
      struct stat st;
      may_block_fifo = stat(name, &st) == 0 && S_ISFIFO(st.st_mode);
    }
    threads::BlockingGuard bg(may_block_fifo);
    return open_telling(name, flags, mode, created);
  }
  int pinned;
  int reopen = flags & ~(O_CREAT | O_EXCL | O_NOFOLLOW);
  {
    Hold hold(g_open_lock);
    int how = O_PATH | O_CLOEXEC | (flags & (O_NOFOLLOW | O_DIRECTORY));
    created = false;
    for (int i = 0;; ++i) {
      if (flags & O_CREAT) {
        int fd = open(name, flags | O_EXCL, mode);
        if (fd >= 0) {
          created = true;
          return fd;
        }
        if (errno != EEXIST || (flags & O_EXCL)) return -1;
      }
      int path = open(name, how);
      if (path < 0) {
        if (errno == ENOENT && (flags & O_CREAT) && i < 15) continue;
        return -1;
      }
      struct stat st;
      if (fstat(path, &st) || S_ISLNK(st.st_mode)) {
        close(path);
        errno = ELOOP;
        return -1;
      }
      if (S_ISREG(st.st_mode)) {
        char link[64];
        path::format_proc_self_fd(link, sizeof link, path);
        shm::Hold mode_guard(*g_open_mode_lock);
        int error = write_denied(link, -1, cr.euid, cr.egid, cr);
        int fd = -1;
        if (!error) {
          // Return the lowest free slot, including a closed stdout.
          int moved = fcntl(path, F_DUPFD_CLOEXEC, 0);
          if (moved < 0 && errno == EMFILE) return reopen_last_slot(path, reopen);
          if (moved >= 0) {
            close(path);
            path = moved;
            path::format_proc_self_fd(link, sizeof link, path);
            fd = open(link, reopen);
            if (fd < 0 && errno == EMFILE) return reopen_last_slot(path, reopen);
          }
          error = errno;
        }
        close(path);
        errno = error;
        return fd;
      }
      pinned = fcntl(path, F_DUPFD_CLOEXEC, fileport::kPrivate);
      int error = errno;
      close(path);
      if (pinned < 0) {
        errno = error;
        return -1;
      }
      g_pending_opens.push_back(pinned);
      break;
    }
  }
  char link[64];
  path::format_proc_self_fd(link, sizeof link, pinned);
  int fd;
  {
    threads::BlockingGuard bg(!(reopen & (O_NONBLOCK | O_PATH | O_DIRECTORY)));
    fd = cancelable_open(link, reopen);
  }
  int error = errno;
  Hold hold(g_open_lock);
  std::erase(g_pending_opens, pinned);
  close(pinned);
  if (error) errno = error;
  return fd;
}

// Linux drops *all* of a process's POSIX locks on an inode when it closes
// even a failed tentative open. Do the open and flock in a separate file
// table and transfer only a successful description, like a Mach fileport.
// No SIGCHLD: only the opening thread waits for this non-guest helper.
struct OpenRequest {
  const char* path;
  int flags, op, sender;
  mode_t mode;
  pid_t parent;
  uid_t uid;
  gid_t gid;
  const proc::Cred* cred;  // the caller's, for its groups (in shared memory, or copied by clone)
  int keep;  // a descriptor path names through (pin_volume_path's folder), or -1
};

int acquire_open(void* arg) {
  const auto& r = *static_cast<OpenRequest*>(arg);
  if (prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() != r.parent) return EIO;
  // Do not retain a lock that the caller is about to release by close,
  // or either endpoint of an unrelated pipe. Avoid malloc after clone.
  // Closing inherited file descriptors isn't enough: an inherited mmap
  // also pins its open description. This clone has a private address space
  // and runs on a host stack, outside the guest reservation.
  if (munmap(reinterpret_cast<void*>(vm::reserved_lo()), vm::guest_hi() - vm::reserved_lo())) return errno;
  int dir = open("/proc/self/fd", O_DIRECTORY | O_RDONLY);
  if (dir < 0) return errno;
  alignas(dirent) char entries[4096];
  for (;;) {
    long len = syscall(SYS_getdents64, dir, entries, sizeof entries);
    if (len < 0) return errno;
    if (!len) break;
    for (long pos = 0; pos < len;) {
      auto* e = reinterpret_cast<dirent*>(entries + pos);
      pos += e->d_reclen;
      if (e->d_name[0] == '.') continue;
      int fd = atoi(e->d_name);
      if (fd != dir && fd != r.sender && fd != r.keep) close(fd);
    }
  }
  close(dir);
  int flags = r.flags & ~O_TRUNC;
  // An O_RDWR creator keeps write access even if its umask removes
  // owner write. As for narrow creation modes in do_open, represent
  // such a mode in the guest attribute so the mapping can have its
  // own description. Never change the mode of an existing file.
  bool creating;
  int fd = open_known(r.path, flags, r.mode, creating);
  if (fd < 0) return errno;
  if (!creating && needs_write(r.flags) && r.uid) {
    shm::Hold mode_guard(*g_open_mode_lock);
    if (int e = write_denied(nullptr, fd, r.uid, r.gid, *r.cred)) return e;
  }
  if (r.flags & O_TRUNC) {
    struct stat st;
    if (fstat(fd, &st)) return errno;
    if (S_ISDIR(st.st_mode)) return EISDIR;
  }
  if (flock(fd, r.op | ((r.flags & O_NONBLOCK) ? LOCK_NB : 0))) return errno;
  if (!creating && needs_write(r.flags) && r.uid) {
    shm::Hold mode_guard(*g_open_mode_lock);
    if (int e = write_denied(nullptr, fd, r.uid, r.gid, *r.cred)) return e;
  }
  // O_RDONLY alone does not check write access. Do that here, after
  // the lock wait and before sending anything to the caller. A failed
  // open or a close here cannot remove the caller's POSIX record locks.
  if ((r.flags & (O_ACCMODE | O_TRUNC)) == O_TRUNC) {
    struct stat st;
    if (fstat(fd, &st)) return errno;
    if (S_ISREG(st.st_mode)) {
      char path[64];
      path::format_proc_self_fd(path, sizeof path, fd);
      int writable = open(path, O_WRONLY | O_NONBLOCK);
      if (writable < 0) return errno;
      close(writable);
    }
  }
  char byte = creating;
  iovec iov{&byte, 1};
  alignas(cmsghdr) char control[CMSG_SPACE(sizeof fd)]{};
  msghdr msg{};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  msg.msg_control = control;
  msg.msg_controllen = sizeof control;
  auto* c = CMSG_FIRSTHDR(&msg);
  c->cmsg_level = SOL_SOCKET;
  c->cmsg_type = SCM_RIGHTS;
  c->cmsg_len = CMSG_LEN(sizeof fd);
  memcpy(CMSG_DATA(c), &fd, sizeof fd);
  return sendmsg(r.sender, &msg, MSG_NOSIGNAL) == 1 ? 0 : errno;
}

// The child never truncates. It is safe to cancel even between sendmsg
// and exit: closing the receiver discards the queued description.
int wait_open(ThreadHost* th, int child, int receiver) {
  pollfd event{receiver, POLLIN, 0};
  int status;
  for (;;) {
    int result = proc::wait_helper(child, &status, true);
    if (result == child) return WIFEXITED(status) ? WEXITSTATUS(status) : EIO;
    if (result < 0 && errno != EINTR) return errno;
    if (guest_signal_has_pending(th) ||
        (th && pthread_cancel::should_cancel_active(&th->cancel_flags))) {
      kill(child, SIGKILL);
      while (proc::wait_helper(child, &status) < 0 && errno == EINTR) {}
      return EINTR;
    }
    // Bound the gap if a guest signal arrived just before entering poll.
    if (pthread_cancel::use_cancel_syscall()) {
      timespec ts{0, 20000000L};
      pthread_cancel::raw_or_cancel(SYS_ppoll, reinterpret_cast<long>(&event), 1,
                                    reinterpret_cast<long>(&ts), 0, 0);
    } else {
      poll(&event, 1, 20);
    }
  }
}

int truncate_locked(int fd, int flags) {
  struct stat st;
  if (fstat(fd, &st)) return -1;
  if (!S_ISREG(st.st_mode)) return 0;
  if ((flags & O_ACCMODE) != O_RDONLY) return ftruncate(fd, 0);
  // Resolve the transferred inode, even if the original name has moved.
  // Keep the caller's description read-only.
  char path[64];
  path::format_proc_self_fd(path, sizeof path, fd);
  return truncate(path, 0);
}

int locked_open(ThreadHost* th, const char* name, int flags, mode_t mode, int op, bool& created, int keep) {
  int receiver, child;
  {
    Hold hold(g_open_lock);
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair)) return -1;
    receiver = fcntl(pair[0], F_DUPFD_CLOEXEC, fileport::kPrivate);
    int error = errno;
    close(pair[0]);
    if (receiver < 0) {
      close(pair[1]);
      errno = error;
      return -1;
    }
    OpenRequest request{name, flags, op, pair[1], mode, getpid(), proc::cred().euid, proc::cred().egid, &proc::cred(), keep};
    constexpr size_t size = 64 * 1024;
    void* stack = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    child = stack == MAP_FAILED ? -1 :
        proc::clone_helper(acquire_open, static_cast<char*>(stack) + size, 0, &request);
    error = errno;
    if (stack != MAP_FAILED) munmap(stack, size);
    close(pair[1]);
    if (child < 0) {
      close(receiver);
      errno = error;
      return -1;
    }
    g_pending_opens.push_back(receiver);
  }
  int error;
  {
    threads::BlockingGuard bg(!(flags & O_NONBLOCK));
    error = wait_open(th, child, receiver);
  }
  Hold hold(g_open_lock);
  std::erase(g_pending_opens, receiver);
  // Serialize descriptor installation and truncation with guest close,
  // replacement and fork. In particular, MSG_CTRUNC must leave data intact.
  int fd = -1;
  char byte = 0;
  if (!error) {
    iovec iov{&byte, 1};
    alignas(cmsghdr) char control[CMSG_SPACE(sizeof fd)]{};
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof control;
    int options = MSG_DONTWAIT | ((flags & O_CLOEXEC) ? MSG_CMSG_CLOEXEC : 0);
    ssize_t n = recvmsg(receiver, &msg, options);
    auto* c = CMSG_FIRSTHDR(&msg);
    if (n == 1 && c && c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS)
      memcpy(&fd, CMSG_DATA(c), sizeof fd);
    else error = n < 0 ? errno : (msg.msg_flags & MSG_CTRUNC) ? EMFILE : EIO;
  }
  close(receiver);
  if (fd >= 0 && (flags & O_TRUNC) && truncate_locked(fd, flags)) {
    error = errno;
    close(fd);
    fd = -1;
  }
  created = byte != 0;
  if (fd >= 0 && created && (flags & O_ACCMODE) == O_RDWR) {
    struct stat st;
    if (!fstat(fd, &st) && S_ISREG(st.st_mode) && (st.st_mode & 0600) == 0400) {
      // The host requires owner write for user xattrs. As in set_guest_mode,
      // record the guest restriction, restoring the host mode on failure.
      shm::Hold mode_guard(*g_open_mode_lock);
      uint16_t masked = st.st_mode & 07777;
      if (!fchmod(fd, (masked & 0777) | 0200) &&
          fsetxattr(fd, d::kModeAttr, &masked, sizeof masked, XATTR_CREATE))
        fchmod(fd, masked & 0777);
    }
  }
  if (error) errno = error;
  return fd;
}

std::atomic<uint32_t> g_in_flight_cloexec_opens{0};
bool g_fork_had_in_flight_cloexec = false;

// Marks a guest open/create call whose host syscall may allocate an O_CLOEXEC
// descriptor before record_exec_cloexec() registers it. If another thread forks
// in that window, the child sees g_in_flight_cloexec_opens > 0 and reconciles
// its inherited CLOEXEC descriptors after all subsystem after_fork cleanups run.
struct InFlightCloexecOpen {
  bool active;
  explicit InFlightCloexecOpen(bool on = true) : active(on) {
    if (active) g_in_flight_cloexec_opens.fetch_add(1, std::memory_order_acq_rel);
  }
  ~InFlightCloexecOpen() {
    if (active) g_in_flight_cloexec_opens.fetch_sub(1, std::memory_order_release);
  }
  InFlightCloexecOpen(const InFlightCloexecOpen&) = delete;
  InFlightCloexecOpen& operator=(const InFlightCloexecOpen&) = delete;
};

// The object of an open of /.vol/FSID/OBJID[/NAME...]. The id is looked up as a name, and that
// name can be given to another file before the open. So the open goes through a descriptor of the
// object (ObjectPin), never through its name: nothing else is created, emptied or returned.
struct OpenById {
  int32_t fsid = 0;
  uint64_t ino = 0;
  size_t name_len = 0;  // the part of the path that names the object; 0: not opened by id

  // Puts the object's name in the place of its id. 0 or a Darwin errno.
  int find(char* guest, size_t cap) {
    const size_t at = path::has_nofollow_prefix(guest) ? sizeof "/.nofollow" - 1 : 0;
    const char* rest;
    // No other folder replaces a volume's root, and its number is not its inode's.
    if (!path::volfs_name(guest + at, &fsid, &ino, &rest) || ino == 2 || volume_root_path(fsid, ino)) return 0;
    char object[path::kMax];
    if (!path_of_id(fsid, ino, object, sizeof object) || !path::to_process_name(object)) {
      // An id that names nothing here is looked up as it is written. "/." in front keeps the lookup
      // from asking for the id again, whose name may be found by then and not be held.
      const size_t len = strlen(guest + at);
      if (at + len + 2 >= cap) return d::ENAMETOOLONG_;
      memmove(guest + at + 2, guest + at, len + 1);
      memcpy(guest + at, "/.", 2);
      return 0;
    }
    if (!strcmp(object, "/")) return 0;  // the lookup finds the root
    const size_t n = strlen(object), r = strlen(rest);
    if (at + n + r >= cap) return d::ENAMETOOLONG_;
    memmove(guest + at + n, rest, r + 1);
    memcpy(guest + at, object, n);
    name_len = at + n;
    return 0;
  }
  // The host path of the object's name, a link itself. 0 or a Darwin errno; `stale` if the name
  // is no longer the object's.
  int named(char* guest, char* host, bool& stale) const {
    struct stat st;
    const char next = guest[name_len];
    guest[name_len] = 0;
    const int e = at_path_str(d::AT_FDCWD_, guest, false, host);
    guest[name_len] = next;
    stale = e ? e == d::ENOENT_ || e == d::ENOTDIR_
              : lstat(host, &st) || static_cast<uint64_t>(st.st_ino) != ino || !identity_matches(fsid, host);
    return stale ? d::ENOENT_ : e;
  }

  // Holds the object and walks the names after it from there. `below` gets them without a link,
  // "." or "..", and `host` the object's host path. A link or ".." that leads out of the object
  // leaves an ordinary path in `guest` (name_len 0). 0 or a Darwin errno; `stale` as above.
  int hold(char* guest, bool follow, ObjectPin& object, std::string& below, char* host, bool& stale) {
    if (int e = named(guest, host, stale)) return e;
    const bool nofollow = path::has_nofollow_prefix(guest);
    const std::string prefix = nofollow ? "/.nofollow" : "";
    const std::string name(guest + prefix.size(), name_len - prefix.size());
    const std::string parent = name.substr(0, name.rfind('/'));
    std::string rest = guest + name_len;
    auto leave = [&](const std::string& to) -> int {
      if (prefix.size() + to.size() >= path::kMax) return d::ENAMETOOLONG_;
      strcpy(guest, (prefix + to).c_str());
      name_len = 0;
      object.drop();
      return 0;
    };
    if (strncmp(host, path::root(), strlen(path::root()))) return leave(name + rest);  // the host's own devices
    if (int e = object.take(host, ino)) {
      stale = e == ESTALE;
      return stale ? d::ENOENT_ : d::err(e);
    }
    char target[path::kMax];
    auto read_link = [&](const char* at) {
      const ssize_t n = readlinkat(object.fd, at, target, sizeof target - 1);
      if (n > 0) target[n] = 0;
      return n > 0;
    };
    if (S_ISLNK(object.st.st_mode)) {
      if (!follow && rest.find_first_not_of('/') == rest.npos) return 0;
      if (nofollow) return d::ELOOP_;
      if (!read_link("")) return d::ENOENT_;
      return leave((target[0] == '/' ? "" : parent + "/") + target + rest);
    }
    for (int links = 0;;) {
      const size_t from = rest.find_first_not_of('/');
      if (from == rest.npos) break;
      const size_t to = std::min(rest.find('/', from), rest.size());
      const std::string part = rest.substr(from, to - from);
      rest.erase(0, to);
      if (part == "." || part == "..") {
        // Entries of a directory (path.cpp, resolve_impl): what they follow has to be one.
        struct stat at = object.st;
        if (!below.empty() && fstatat(object.fd, below.c_str() + 1, &at, AT_SYMLINK_NOFOLLOW)) return d::err(errno);
        if (!S_ISDIR(at.st_mode)) return d::ENOTDIR_;
        if (part == ".") continue;
        if (below.empty()) return leave(parent + "/" + rest);
        below.erase(below.rfind('/'));
        continue;
      }
      const std::string next = below + "/" + part;
      if (path::is_data_firmlink((name + next).c_str())) return leave(name + next + rest);  // not a link to the guest
      const bool last = rest.find_first_not_of('/') == rest.npos;
      struct stat st;
      if ((last && !follow) || fstatat(object.fd, next.c_str() + 1, &st, AT_SYMLINK_NOFOLLOW) || !S_ISLNK(st.st_mode)) {
        below = next;
        continue;
      }
      if (nofollow || ++links > 32) return d::ELOOP_;
      if (!read_link(next.c_str() + 1)) {
        stale = true;  // no longer a link
        return d::ENOENT_;
      }
      if (target[0] == '/') return leave(target + rest);
      rest = target + rest;
    }
    if (name_len + below.size() >= path::kMax) return d::ENAMETOOLONG_;
    strcpy(guest + name_len, below.c_str());
    return 0;
  }
};

// `stale`: the name found for an id was no longer the object's; looked up again, it may be found.
Sys do_open_impl(ThreadHost* th, int64_t dirfd, uint64_t p, int dflags, int mode, bool& forced_cloexec, bool& stale) {
  char gpth[path::kMax];
  if (int e = copy_in_str(p, gpth, sizeof gpth)) return Sys::fail(e);
  char host_path[path::kMax];
  // O_NOFOLLOW_ANY: no component of the path may be a link, the last one included, where
  // XNU's namei answers ELOOP at the first link it would have to follow.
  const bool no_links_anywhere = (dflags & d::O_NOFOLLOW_ANY_) != 0;
  bool follow = !(dflags & (d::O_NOFOLLOW_ | d::O_SYMLINK_));
  OpenById by_id;
  if (int e = by_id.find(gpth, sizeof gpth)) return Sys::fail(e);
  ObjectPin object;
  std::string below;  // the names after the object's
  char host_object[path::kMax];
  if (by_id.name_len) {
    if (int e = by_id.hold(gpth, follow, object, below, host_object, stale)) return Sys::fail(e);
  }
  if (int e = at_path_str(dirfd, gpth, follow, host_path, nullptr, nullptr, no_links_anywhere)) {
    if (by_id.name_len) by_id.named(gpth, host_object, stale);
    return Sys::fail(e);
  }
  // Another file had the name while it was looked up.
  if (by_id.name_len && host_object + below != host_path) {
    stale = true;
    return Sys::fail(d::ENOENT_);
  }
  int lflags = d::open_flags_to_linux(dflags, host_path);
  // Keep O_NOFOLLOW on host open(2) for "/.nofollow/" paths so a concurrent swap of the
  // final component to a symlink after path::resolve() cannot open or truncate its target.
  if (path::has_nofollow_prefix(gpth)) lflags |= O_NOFOLLOW;
  const bool destructive = (lflags & O_ACCMODE) != O_RDONLY || (lflags & (O_CREAT | O_TRUNC | O_APPEND));
  if (sandbox::host_path_denied(host_path, destructive)) return Sys::fail(d::EPERM_);
  if ((lflags & O_DIRECTORY) && sandbox::profile_vault_denied(host_path, -1)) return Sys::fail(d::EPERM_);
  // Under /Volumes, checked with its folder pinned against an attach placing a volume there
  // (pin_volume_path, VolumePin), and opened through that folder (open_name) with nothing held.
  std::optional<VolumePin> pin;
  const char* open_name = host_path;
  if (destructive) {
    pin.emplace(host_path);
    if (pin->fd == -2) {
      // Another file had the folder's name: the object is held all the same.
      stale = by_id.name_len && (pin->err == ENOENT || pin->err == ENOTDIR);
      return Sys::fail(d::err(pin->err));
    }
    if (pin->fd >= 0) open_name = pin->name;
  }
  int pinned = pin ? pin->fd : -1;
  if (pinned < 0 && destructive && d::is_read_only_host_path(host_path)) return Sys::fail(d::EROFS_);
  diskimage::opening(host_path, lflags);  // DiskImageMounter's image: attached (no return)
  if ((lflags & O_TRUNC) && is_log_file(-1, host_path)) {
    logf("ikernel: pid %d (%s) opens the kernel log with O_TRUNC (%s): not truncated", proc::self_pid(),
         g_exe_path, host_path);
    lflags &= ~O_TRUNC;
  }
  uint32_t want = static_cast<uint32_t>(mode) & 07777;
  bool narrow = (lflags & O_CREAT) && (want & 0600) != 0600;
  bool creating = (lflags & O_CREAT) && access(host_path, F_OK) != 0;
  bool raw;
  uint32_t rdev;
  char image[path::kMax];
  if (disk_node(host_path, &raw, &rdev, image)) {
    // A disk is uid 0, group operator (5), mode 0640 (disk_stat), and the node opens a file
    // of the host beside the guest tree, which no path policy covers: uid 0 may open one, and
    // a member of operator only for reading.
    // Membership, not the effective group alone: operator can be one of the groups a login
    // gave the caller, and the mode the disk reports (0640, group operator) reads that way.
    const auto& cr = proc::cred();
    if (cr.euid != 0 && ((lflags & O_ACCMODE) != O_RDONLY || !proc::in_group(cr, 5, cr.egid)))
      return Sys::fail(d::EACCES_);
    forced_cloexec = true;
    int fd = open(image, (lflags & O_ACCMODE) | O_CLOEXEC);
    ILOG(kPath, "open %s (disk image %s) -> %d", host_path, image, fd);
    return fd < 0 && errno == ENOENT ? Sys::fail(d::ENXIO_) : host(fd);
  }
  auto is_idroid_host_daemon = [](const char* exe) {
    return !strcmp(exe, "/usr/libexec/idroid-daemon") || !strcmp(exe, "/usr/libexec/idroid-installd");
  };
  // Android writes the host-side FIFO. Only the guest host daemon gets a read endpoint.
  // Keep it outside the mounted root: guest and host share a Linux uid.
  if (!strcmp(host_path, "/dev/idroid-quick-actions")) {
    if (!is_idroid_host_daemon(g_exe_path) || (lflags & O_ACCMODE) != O_RDONLY)
      return Sys::fail(d::EACCES_);
    char fifo[path::kMax];
    if (const int plen = snprintf(fifo, sizeof fifo, "%s/../quick-actions.fifo", path::root());
        plen < 0 || static_cast<size_t>(plen) >= sizeof fifo)
      return Sys::fail(d::ENAMETOOLONG_);
    if (mkfifo(fifo, 0600) != 0 && errno != EEXIST) return Sys::fail(d::err(errno));
    struct stat st;
    if (lstat(fifo, &st) != 0 || !S_ISFIFO(st.st_mode) || st.st_uid != getuid() || (st.st_mode & 0077))
      return Sys::fail(d::EACCES_);
    threads::BlockingGuard bg(!(lflags & O_NONBLOCK));
    forced_cloexec = true;
    return host(cancelable_open(fifo, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | (lflags & O_NONBLOCK)));
  }
  // Android creates a fresh report for one confirmed check. Never open a guest-provided
  // path, create the file here, or allow later writes to follow a replacement.
  if (!strcmp(host_path, "/dev/idroid-network-report")) {
    if (!is_idroid_host_daemon(g_exe_path) || (lflags & O_ACCMODE) != O_WRONLY)
      return Sys::fail(d::EACCES_);
    char file[path::kMax];
    if (const int plen = snprintf(file, sizeof file, "%s/../network-check.report", path::root());
        plen < 0 || static_cast<size_t>(plen) >= sizeof file)
      return Sys::fail(d::ENAMETOOLONG_);
    int fd = open(file, O_WRONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return host(fd);
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != getuid() || (st.st_mode & 0077) ||
        st.st_nlink != 1 || st.st_size != 0) {
      close(fd);
      return Sys::fail(d::EACCES_);
    }
    forced_cloexec = true;
    return host(fd);
  }
  // Only the guest host daemon may publish iOS's orientation lock state to the host.
  if (!strcmp(host_path, "/dev/idroid-orientation-lock")) {
    if (!is_idroid_host_daemon(g_exe_path) || (lflags & O_ACCMODE) != O_WRONLY)
      return Sys::fail(d::EACCES_);
    char file[path::kMax];
    if (const int plen = snprintf(file, sizeof file, "%s/../orientation-lock", path::root());
        plen < 0 || static_cast<size_t>(plen) >= sizeof file)
      return Sys::fail(d::ENAMETOOLONG_);
    int fd = open(file, O_WRONLY | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return host(fd);
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != getuid() || (st.st_mode & 0077) ||
        st.st_nlink != 1) {
      close(fd);
      return Sys::fail(d::EACCES_);
    }
    if (ftruncate(fd, 0) != 0) {
      int err = errno;
      close(fd);
      return Sys::fail(d::err(err));
    }
    forced_cloexec = true;
    return host(fd);
  }
  if (unsigned codec = avc::requested ? avc::device_codec(host_path) : 0) {
    if (!(avc::registered.load() & codec)) return Sys::fail(d::EACCES_);
    if (!avc::is_service(g_exe_path) || (lflags & O_ACCMODE) != O_RDWR)
      return Sys::fail(d::EACCES_);
    // A reattached listener must understand the entire negotiated protocol.
    unsigned required = codec;
    if (codec == avc::kHevc && avc::active.aerial) required |= avc::kAerial;
    if (avc::active.mac) required |= avc::kSurfaces;
    forced_cloexec = true;
    return open_bridge(lflags | O_CLOEXEC, "avc.sock", 0, required);
  }
  if (!strcmp(host_path, "/dev/idroid-folder")) {
    if ((lflags & O_ACCMODE) != O_RDWR || !folder_provider()) return Sys::fail(d::EACCES_);
    return open_bridge(lflags, "folder.sock", 0);
  }
  if (bluetooth::socket_path &&
      (!strcmp(host_path, bluetooth::kCommands) || !strcmp(host_path, bluetooth::kEvents))) {
    bool commands = !strcmp(host_path, bluetooth::kCommands);
    if (!bluetooth::daemon(g_exe_path) || (lflags & O_ACCMODE) != (commands ? O_WRONLY : O_RDONLY))
      return Sys::fail(d::EACCES_);
    forced_cloexec = true;
    return host(bluetooth::open_endpoint(commands, lflags));
  }
  // airplayd's display encoder has its own encoder-only device. Select mode 11
  // (low-latency real-time CarPlay/AirPlay AVC: BT.709, CBR, 30 fps operating rate,
  // dynamic PTS) before returning the socket. Camera capture nodes remain camera-only.
  if (!strcmp(host_path, "/dev/idroid-carplay-encoder")) {
    if (!carplay_encoder_allowed() || (lflags & O_ACCMODE) != O_RDWR) return Sys::fail(d::EACCES_);
    return open_bridge(lflags, "camera.sock", 11);
  }
  if (!strcmp(host_path, "/dev/idroid-camera-encoder")) return open_camera(lflags, 8);
  if (!strcmp(host_path, "/dev/idroid-screen-encoder")) return open_screen_encoder(lflags);
  if (!strcmp(host_path, "/dev/idroid-camera-stream")) return open_camera(lflags, 5);
  if (!strcmp(host_path, "/dev/idroid-camera-front-stream")) return open_camera(lflags, 7);
  if (!strcmp(host_path, "/dev/idroid-camera-ultrawide-stream")) return open_camera(lflags, 6);
  if (!strcmp(host_path, "/dev/idroid-camera-zoom")) return open_camera_zoom(lflags);
  if (!strcmp(host_path, "/dev/idroid-haptic")) return open_haptic(lflags);
  if (!strcmp(host_path, "/dev/idroid-mic-pcm")) return open_microphone(dflags, false);
  if (!strcmp(host_path, "/dev/idroid-mic-demand")) return open_microphone(dflags, true);
  if (!strcmp(host_path, hostlink::kAudioDevice)) {
    // The speaker is the audio server's alone: the volume link's owner is whoever holds it,
    // so nothing else may hold it first. On macOS 15+, CoreAudio hosts third-party HAL plug-ins
    // out-of-process in com.apple.audio.Core-Audio-Driver-Service.helper.
    static constexpr const char* kMacDriverHelper =
        "/System/Library/Frameworks/CoreAudio.framework/Versions/A/XPCServices/"
        "com.apple.audio.Core-Audio-Driver-Service.helper.xpc/Contents/MacOS/"
        "com.apple.audio.Core-Audio-Driver-Service.helper";
    bool allowed = identity::mac()
                       ? (!strcmp(g_exe_path, "/usr/sbin/coreaudiod") || !strcmp(g_exe_path, kMacDriverHelper))
                       : !strcmp(g_exe_path, "/usr/libexec/audiomxd");
    if (!allowed) return Sys::fail(d::EPERM_);
    return host(hostlink::audio_open(lflags & O_CLOEXEC));
  }
  if (!strcmp(host_path, hostlink::kVolumeDevice)) return host(hostlink::volume_open(lflags & O_CLOEXEC));
  if (!strcmp(host_path, "/dev/fsevents")) {
    if (proc::cred().euid) return Sys::fail(d::EPERM_);
    int fd = open("/dev/null", O_RDONLY | (lflags & O_CLOEXEC));
    if (fd >= 0 && !fsevents::note(fd)) {
      close(fd);
      return Sys::fail(d::EMFILE_);
    }
    return host(fd);
  }
  if (!strcmp(host_path, torch::kDevice))
    return host(torch::open_device(lflags & O_ACCMODE, (lflags & O_CLOEXEC) != 0,
                                   (lflags & O_NONBLOCK) != 0));
  // Darwin sys/fcntl.h: O_SHLOCK and O_EXLOCK acquire a flock before
  // truncating. A failed nonblocking open must leave existing data alone.
  int lock = (dflags & d::O_EXLOCK_) ? LOCK_EX : (dflags & d::O_SHLOCK_) ? LOCK_SH : 0;
  LockedOpen reservation(lock != 0);
  if (lock && !reservation.active) return Sys::fail(d::EBUSY_);
  mode_t create_mode = narrow ? (want | 0600) : want;
  VolumeAccess opening(host_path);
  if (!opening) return Sys::fail(d::EBUSY_);
  char object_way[path::kMax];
  if (by_id.name_len) {
    path::format_proc_self_fd(object_way, sizeof object_way, object.fd);
    if (strlen(object_way) + below.size() >= sizeof object_way) return Sys::fail(d::ENAMETOOLONG_);
    strcat(object_way, below.c_str());
    open_name = object_way;
    if (below.empty()) {
      // An id is of an object that exists.
      if ((lflags & O_CREAT) && (lflags & O_EXCL)) return Sys::fail(d::EEXIST_);
      if ((lflags & O_CREAT) && S_ISDIR(object.st.st_mode)) return Sys::fail(d::EISDIR_);
      lflags &= ~(O_CREAT | O_NOFOLLOW);
      if (S_ISLNK(object.st.st_mode)) {
        if (!(dflags & d::O_SYMLINK_)) return Sys::fail(d::ELOOP_);
        lflags &= ~O_TRUNC;
      }
      // What open_flags_to_linux answers for the object, not for what had its name.
      if (dflags & d::O_SYMLINK_)
        lflags = S_ISREG(object.st.st_mode) || S_ISDIR(object.st.st_mode) ? lflags & ~O_PATH : lflags | O_PATH;
    } else {
      if (dflags & d::O_SYMLINK_)
        lflags = (lflags & ~O_PATH) | (d::open_flags_to_linux(dflags, object_way) & O_PATH);
      if (pinned >= 0) {
        // VolumePin holds the folder it checked, which has to be the object's.
        const std::string folder(object_way, strrchr(object_way, '/'));
        struct stat a, b;
        if (stat(folder.c_str(), &a) || fstat(pinned, &b) || a.st_dev != b.st_dev || a.st_ino != b.st_ino) {
          stale = true;
          return Sys::fail(d::ENOENT_);
        }
        open_name = pin->name;
      }
    }
    if (open_name == object_way) pinned = object.fd;
    creating = (lflags & O_CREAT) && access(open_name, F_OK) != 0;
  }
  int fd = lock ? locked_open(th, open_name, lflags, create_mode, lock, creating, pinned)
                : checked_write_open(open_name, lflags, create_mode, creating);
  if (fd >= 0 && lock) note_description_lock(fd);
  if (fd >= 0 && download::writer(g_exe_path, host_path, lflags)) {
    note_description_lock(fd);
    if (int error = download::lock_writer(fd, host_path)) {
      close(fd);
      return Sys::fail(d::err(error));
    }
  }
  if (fd >= 0 && narrow && creating) d::set_guest_mode(nullptr, fd, want);
  if (fd >= 0 && creating) d::set_owner(host_path, fd, proc::cred().euid, proc::cred().egid, true, true);
  if (fd >= 0 && creating) event_created(host_path);
  // A new pair: its number may be one a closed pair had, whose grant is not this one's.
  if (unsigned ptn = 0; fd >= 0 && !strcmp(host_path, "/dev/ptmx") && ioctl(fd, 0x80045430u, &ptn) == 0)
    proc::forget_pty_owner(ptn);
  ILOG(kPath, "open %s -> %d", host_path, fd);
  return host(fd);
}

Sys do_open(ThreadHost* th, int64_t dirfd, uint64_t p, int dflags, int mode) {
  InFlightCloexecOpen in_flight(true);
  bool forced_cloexec = false;
  bool stale = false;
  Sys r = do_open_impl(th, dirfd, p, dflags, mode, forced_cloexec, stale);
  for (int left = 4; r.err && stale && left; --left) {
    stale = false;
    r = do_open_impl(th, dirfd, p, dflags, mode, forced_cloexec, stale);
  }
  if (!r.err && ((dflags & d::O_CLOEXEC_) || forced_cloexec))
    record_exec_cloexec(static_cast<int>(r.v0));
  return r;
}

// Checks access against the guest's virtualized owner and mode (set_guest_mode widens host
// owner bits while keeping the narrower guest mode in an xattr). Returns 0 or a Darwin errno.
int access_guest(const char* host_path, int mode, bool use_effective) {
  struct stat st;
  if (stat(host_path, &st) != 0) return d::err(errno);
  if (mode == F_OK) return 0;
  if (access(host_path, mode) != 0) {
    int e = d::err(errno);
    if (e != d::EACCES_) return e;
  }
  d::apply_guest_mode(st, host_path, -1, true);
  const proc::Cred& cr = proc::cred();
  const uint32_t uid = use_effective ? cr.euid : cr.ruid;
  const uint32_t gid = use_effective ? cr.egid : cr.rgid;
  return (mode & ~proc::granted_access(cr, uid, gid, st)) ? d::EACCES_ : 0;
}

// Match ATTR_CMN_FILEID on each mount, including a root found by openbyid_np.
void stat_volume(const char* host, d::stat64_* st, bool real = false) {
  uint64_t root;
  if (int32_t dev = volume_dev(host, &root, real); dev >= 0) {
    st->dev = dev;
    if (root && S_ISDIR(st->mode)) st->ino = root;
  }
}

}  // namespace

d::stat64_ stat_of_file(const char* host_path, struct stat st, int fd, bool follow) {
  d::stat64_ dst{};
  d::apply_guest_mode(st, host_path, fd, follow);
  d::sealed_volume_times(host_path, st);
  d::stat_from_linux(st, &dst);
  dst.flags = d::get_guest_flags(host_path, fd, follow);
  if (int64_t sec, nsec; (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode)) &&
                         d::get_guest_crtime(host_path, fd, follow, &sec, &nsec))
    dst.birthtime = {sec, nsec};
  stat_volume(host_path, &dst);
  return dst;
}

namespace {

// fstatat's AT_REALDEV: the answer at `out` with the volume the file is on (macOS joins two).
Sys stat_real_volume(Sys r, const char* host, uint64_t out) {
  d::stat64_ st;
  if (r.err) return r;
  if (!copy_in(&st, out, sizeof st)) return Sys::fail(d::EFAULT_);
  stat_volume(host, &st, true);
  return copy_out(out, &st, sizeof st) ? r : Sys::fail(d::EFAULT_);
}

Sys do_stat(const char* host_path, bool follow, uint64_t out, const struct stat* pre_st = nullptr) {
  if (!vm::range_in_guest(out, sizeof(d::stat64_))) return Sys::fail(d::EFAULT_);
  struct stat st;
  int r;
  if (pre_st) {
    st = *pre_st;
    r = 0;
  } else {
    r = follow ? stat(host_path, &st) : lstat(host_path, &st);
  }
  d::stat64_ dst{};
  bool raw;
  uint32_t rdev;
  if (r != 0 && errno == ENOENT && disk_node(host_path, &raw, &rdev, nullptr)) {
    disk_stat(&st, raw, rdev);
    d::stat_from_linux(st, &dst);
    dst.rdev = static_cast<int32_t>(rdev);  // Darwin's already (iokit)
    return copy_out(out, &dst, sizeof dst) ? Sys::ok() : Sys::fail(d::EFAULT_);
  }
  if (r != 0 && errno == ENOENT && !strcmp(host_path, torch::kDevice)) {
    memset(&st, 0, sizeof st);
    st.st_mode = S_IFCHR | 0666;
    st.st_nlink = 1;
    st.st_ino = 0x3fe;
    st.st_rdev = 0x0f01;
    st.st_blksize = 4096;
    d::stat_from_linux(st, &dst);
    return copy_out(out, &dst, sizeof dst) ? Sys::ok() : Sys::fail(d::EFAULT_);
  }
  if (r != 0) return Sys::fail(d::err(errno));
  dst = stat_of_file(host_path, st, -1, follow);
  return copy_out(out, &dst, sizeof dst) ? Sys::ok() : Sys::fail(d::EFAULT_);
}

int linux_prot(uint64_t p) { return static_cast<int>(p & 7); }

// A Linux file mapping pins the description that owns flock, even after the
// last close. XNU releases the open lock at last close (abi/openlock). Ask
// the kernel about the actual description, including dup and fork aliases.
enum class MappingLock { None, Held, Unknown };

MappingLock mapped_flock(int fd) {
  char path[64];
  path::format_proc_self_fdinfo(path, sizeof path, fd);
  int info = open(path, O_RDONLY | O_CLOEXEC);
  if (info < 0) return MappingLock::Unknown;
  char buf[1024];
  size_t keep = 0;
  MappingLock found = MappingLock::Unknown;
  for (;;) {
    ssize_t n = read(info, buf + keep, sizeof buf - keep);
    if (n < 0 && errno == EINTR) continue;
    if (!n) found = MappingLock::None;
    if (n <= 0) break;
    size_t len = keep + n;
    if (std::string_view(buf, len).find(" FLOCK ") != std::string_view::npos) {
      found = MappingLock::Held;
      break;
    }
    keep = len < 6 ? len : 6;
    memmove(buf, buf + len - keep, keep);
  }
  close(info);
  return found;
}

// The files a lock of an open file description was ever taken of, by any process: a bit for each, by
// inode. Two may share one, which only costs what a lock would.
constexpr uint32_t kLockedBits = 1u << 15;
std::atomic<uint32_t>* g_locked_files;
// As many again behind them: those whose first lock has waited for the processes that had left.
constexpr uint32_t kLockedWords = kLockedBits / 32;

// Those this process has mapped, by the same bit. More than fit, or one unknown: any.
constexpr uint32_t kMappedFiles = 64;
std::atomic<uint16_t> g_mapped_files[kMappedFiles];
std::atomic<uint32_t> g_mapped_count{0};

int locked_bit(int fd) {
  struct stat st;
  if (fstat(fd, &st)) return -1;
  return static_cast<int>(((st.st_ino ^ st.st_dev * 0x9e3779b97f4a7c15ull) * 0x9e3779b97f4a7c15ull) >> 49);
}

bool ever_locked(uint32_t bit) {
  return !g_locked_files || (g_locked_files[bit / 32].load() >> (bit % 32) & 1);
}

// Whether the file may have a lock that a mapping of this descriptor would keep.
bool note_mapped_file(int fd) {
  const int bit = locked_bit(fd);
  if (bit < 0) {
    g_mapped_count.store(kMappedFiles + 1);
    return true;
  }
  const uint32_t n = std::min(g_mapped_count.load(), kMappedFiles);
  bool known = false;
  for (uint32_t i = 0; i < n && !known; ++i) known = g_mapped_files[i].load(std::memory_order_relaxed) == bit;
  if (!known) {
    const uint32_t at = g_mapped_count.fetch_add(1);
    if (at < kMappedFiles) g_mapped_files[at].store(static_cast<uint16_t>(bit));
    else g_mapped_count.store(kMappedFiles + 1);
  }
  return ever_locked(static_cast<uint32_t>(bit));
}

struct MapRequest {
  void* addr;
  size_t len;
  int prot, flags, mode, source;
  bool probe;
  off_t offset;
  char path[64];
};

// Share the mapping but not the file table. Closing a temporary reopen
// in the caller would silently drop its POSIX locks. The parent is parked
// until this child exits, and the clone uses only host syscalls.
int map_reopened(void* arg) {
  const auto& r = *static_cast<MapRequest*>(arg);
  // Only the clone's private table is affected. Provide a scratch slot
  // even if every descriptor in the parent is occupied.
  close(r.source == 0 ? 1 : 0);
  if (r.probe && mapped_flock(r.source) == MappingLock::None)
    return mmap(r.addr, r.len, r.prot, r.flags, r.source, r.offset) == MAP_FAILED ? errno : 0;
  int fd = open(r.path, r.mode | O_NONBLOCK);
  // An existing descriptor may retain access that a new open cannot get
  // (e.g. restrictive umask). Never reduce a shared mapping's maximum
  // protection or change inode permissions. Keep the original mapping
  // semantics, including Linux's retained flock, if reopening is denied.
  if (fd < 0 && errno == EACCES) fd = r.source;
  if (fd < 0) return errno;
  return mmap(r.addr, r.len, r.prot, r.flags, fd, r.offset) == MAP_FAILED ? errno : 0;
}

Lock& fd_slot(int fd);

struct MapFileMeta {
  bool is_reg = false;
  int64_t size = 0;
};

void* map_file(void* addr, size_t len, int prot, int flags, int fd, off_t off,
               MapFileMeta* meta = nullptr) {
  if (fd < 0) return mmap(addr, len, prot, flags, fd, off);
  // Keep the probe, metadata lookup, access check and clone on the same description.
  Hold slot(fd_slot(fd));
  auto record_meta = [&]() {
    if (!meta) return;
    struct stat st;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
      meta->is_reg = true;
      meta->size = static_cast<int64_t>(st.st_size);
    }
  };
  MappingLock ownership = MappingLock::None;
  if (note_mapped_file(fd)) {
    // Protect the probe slot from guest close/dup2 and fork from allocation
    // through release. Never keep this guard across mmap or clone.
    Hold guard(g_open_lock);
    ownership = mapped_flock(fd);
  }
  if (ownership == MappingLock::None) {
    void* r = mmap(addr, len, prot, flags, fd, off);
    if (r != MAP_FAILED) record_meta();
    return r;
  }
  int status = fcntl(fd, F_GETFL);
  if (status < 0) return MAP_FAILED;
  int mode = status & O_ACCMODE;
  if (mode == O_WRONLY || (status & O_PATH)) {
    void* r = mmap(addr, len, prot, flags, fd, off);
    if (r != MAP_FAILED) record_meta();
    return r;
  }
  if (flags & MAP_PRIVATE) mode = O_RDONLY;
  MapRequest request{addr, len, prot, flags, mode, fd, ownership == MappingLock::Unknown, off, {}};
  path::format_proc_self_fd(request.path, sizeof request.path, fd);
  alignas(16) char stack[16384];
  int pid = proc::clone_helper(map_reopened, stack + sizeof stack, CLONE_VM | CLONE_VFORK, &request);
  if (pid < 0) return MAP_FAILED;
  int result;
  do result = proc::wait_helper(pid, &status); while (result < 0 && errno == EINTR);
  if (result < 0) return MAP_FAILED;
  if (WIFEXITED(status) && !WEXITSTATUS(status)) {
    record_meta();
    return addr;  // always MAP_FIXED
  }
  errno = WIFEXITED(status) ? WEXITSTATUS(status) : EIO;
  return MAP_FAILED;
}

Sys do_mmap(const uint64_t* a) {
  uint64_t addr = a[0], len = vm::round_up(a[1]);
  int prot = linux_prot(a[2]);
  int flags = static_cast<int>(a[3]);
  int fd = static_cast<int>(a[4]);
  int64_t off = static_cast<int64_t>(a[5]);
  if (len == 0) return Sys::fail(d::EINVAL_);
  bool anon = flags & d::MAP_ANON_;
  if (flags & d::MAP_FIXED_) {
    if (addr & (vm::kPage - 1)) return Sys::fail(d::EINVAL_);
    // Check the guest offset before anonymous mappings discard it. An invalid
    // request must never reach MAP_FIXED and replace a live page.
    constexpr int sharing = d::MAP_PRIVATE_ | d::MAP_SHARED_;
    if (anon && (off < 0 || (off & (vm::kPage - 1)) || !(flags & sharing) || (flags & d::MAP_JIT_)))
      return Sys::fail(d::EINVAL_);
    // XNU reports ENOMEM for an otherwise valid anonymous fixed mapping
    // below the map minimum. Never pass such an address to the host.
    constexpr int ordinary = d::MAP_FIXED_ | d::MAP_ANON_ | d::MAP_NORESERVE_ | d::MAP_UNIX03_ | sharing;
    if (addr < vm::guest_lo() && anon && !(flags & ~ordinary) && len <= UINT64_MAX - addr)
      return Sys::fail(d::ENOMEM_);
    if (!vm::range_in_guest(addr, len)) return Sys::fail(d::EINVAL_);
    vm::note_ro_cache_write(addr, len);
  } else if (!(addr && !(addr & (vm::kPage - 1)) && vm::claim_if_free(addr, len))) {
    bool heap = anon && vm::is_heap_tag(static_cast<uint32_t>(fd) >> 24);
    addr = vm::allocate(len, heap ? vm::kHeapRangeLo : (addr ? addr : vm::kAllocHint), vm::kPage, heap);
    if (!addr) return Sys::fail(d::ENOMEM_);
  }
  // JavaScriptCore remaps MAP_JIT pages into a writable alias. A private
  // executable mapping would be copied by remap, leaving the code view empty.
  bool shared = (flags & d::MAP_SHARED_) || (anon && (flags & d::MAP_JIT_));
  int lflags = MAP_FIXED | (shared ? MAP_SHARED : MAP_PRIVATE);
  if (anon) lflags |= MAP_ANONYMOUS;
  // Only large sparse anonymous reservations (e.g. WebKit's 128 GiB Gigacage) need
  // MAP_NORESERVE to bypass Linux overcommit; setting it on small stacks/heaps lets
  // mprotect(PROT_NONE) guard pages merge their anon_vma into reserve_all()'s giant
  // PROT_NONE|MAP_NORESERVE VMA, which slows down fork().
  if ((flags & d::MAP_NORESERVE_) || (anon && !shared && len >= (256ull << 20))) lflags |= MAP_NORESERVE;
  memobj::on_unmap(addr, len);
  // Code dyld maps from a file (an app's own frameworks and dylibs: everything not in the shared
  // cache or the executable, which the loader rewrites) gets the loader's rewrite too: its inline
  // TSD accesses (`mrs xN, tpidrro_el0`) read the guest thread pointer from x18, as the host's
  // TPIDRRO_EL0 is 0. Unity's UnityFramework wrote its TSD slot through it at start (Sneaky
  // Sasquatch: SIGSEGV at 0x860). Mapped writable for the rewrite, which copies only the pages it
  // changes, then given the asked protection; only the file's own bytes are scanned.
  static const uint64_t host_page = []() {
    long p = sysconf(_SC_PAGESIZE);
    return p > 0 ? static_cast<uint64_t>(p) : 4096ull;
  }();
  const bool code = !anon && !(flags & d::MAP_SHARED_) && (prot & PROT_EXEC);
  const bool need_meta =
      !anon && !shared && off >= 0 && (code || host_page < vm::kPage || readahead::launch_file_prefetch_enabled());
  MapFileMeta meta{};
  void* r = map_file(reinterpret_cast<void*>(addr), len, code ? prot | PROT_WRITE : prot, lflags,
                     anon ? -1 : fd, anon ? 0 : off, need_meta ? &meta : nullptr);
  if (r == MAP_FAILED) {
    int e = errno;
    if (!(flags & d::MAP_FIXED_)) vm::release(addr, len);
    return Sys::fail(d::err(e));
  }
  if (code) {
    if (meta.is_reg && meta.size > off) {
      uint64_t in_file = static_cast<uint64_t>(meta.size - off);
      const uint64_t bytes = (in_file < len ? in_file : len) & ~3ull;
      const uint64_t seq_len = std::min((bytes + host_page - 1) & ~(host_page - 1), len);
      const bool seq = bytes >= 64 * 1024;
      if (seq) (void)madvise(r, seq_len, MADV_SEQUENTIAL);
      loader::rewrite_tpidrro(addr, bytes);
      if (seq) (void)madvise(r, seq_len, MADV_NORMAL);
      if (prot == (PROT_READ | PROT_EXEC)) isa_compat::note_image(addr, bytes);
    }
    mprotect(r, len, prot);
  } else if (!anon && !shared && meta.is_reg && meta.size > off && (prot & PROT_READ) &&
             !(prot & PROT_WRITE)) {
    const uint64_t in_file = static_cast<uint64_t>(meta.size - off);
    const uint64_t take = readahead::claim_launch_file_prefetch(std::min<uint64_t>(in_file, len));
    if (take > 0) {
      const uint64_t aligned = std::min((take + host_page - 1) & ~(host_page - 1), len);
      readahead::advise_willneed_chunked(addr, aligned, aligned, [](uint64_t p, uint64_t n) {
        (void)madvise(reinterpret_cast<void*>(p), n, MADV_WILLNEED);
      });
    }
  }
  // XNU arm64 uses 16 KiB pages, so the partial final 16 KiB page of a regular file is zero-filled
  // to the 16 KiB boundary. On a 4 KiB Linux host, Linux only backs through the 4 KiB boundary
  // and raises SIGBUS (BUS_ADRERR) on the remaining sub-pages of that guest page (e.g. searchd
  // mapping 8 KiB Spotlight index files with MAP_PRIVATE and a guard page at +16 KiB). Overlay
  // those sub-pages with private anonymous zero pages while leaving pages at or past
  // round_up(in_file) file-backed so out-of-range accesses still raise SIGBUS as on XNU.
  if (meta.is_reg && meta.size > off && host_page < vm::kPage) {
    const vm::Range tail = vm::private_file_tail(static_cast<uint64_t>(meta.size - off), len, host_page);
    if (tail.hi > tail.lo) {
      void* p = reinterpret_cast<void*>(addr + tail.lo);
      size_t n = static_cast<size_t>(tail.hi - tail.lo);
      if (mmap(p, n, prot, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED) {
        int e = errno;
        if (!(flags & d::MAP_FIXED_)) {
          vm::release(addr, len);
        } else {
          (void)mmap(reinterpret_cast<void*>(addr), len, PROT_NONE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
          vm::mark(addr, len, false);
        }
        memobj::bump_maps_gen();
        return Sys::fail(d::err(e));
      }
    }
  }
  if (flags & d::MAP_FIXED_) vm::mark(addr, len, true);
  memobj::bump_maps_gen(addr, addr + len);
  // Fresh private anonymous memory is what mach_vm_region asks of next (Metal's no-copy buffers
  // over pages just mapped): the note answers it without reading the host's map again.
  if (anon && !shared && prot == (PROT_READ | PROT_WRITE)) memobj::note_region(addr, len);
  ILOG(kVm, "mmap %#llx+%#llx prot %d flags %#x fd %d off %#llx", (unsigned long long)addr,
       (unsigned long long)len, prot, flags, fd, (unsigned long long)off);
  return Sys::ok(addr);
}

int fcntl_flags_from_linux(int l) {
  int r = l & 3;
  if (l & O_NONBLOCK) r |= d::O_NONBLOCK_;
  if (l & O_APPEND) r |= d::O_APPEND_;
  return r;
}

void dev_synth_duplicated(int from, int to);

Sys duplicated(int from, int to, bool clofork = false) {
  if (to >= 0) {
    kevent::fd_duplicated(from, to);
    necp_duplicated(from, to, clofork);
    fsevents::fd_duplicated(from, to);
    dev_synth_duplicated(from, to);
  }
  return host(to);
}

// All four read-modify-write paths (F_SETFL, F_SETNOSIGPIPE, SO_NOSIGPIPE and FIONBIO)
// share this lock across fork and descriptor passing. Never hold it over a write.
shm::Lock* g_status_lock;

bool anonymous_pipe(int fd) {
  struct statfs fs;
  return fstatfs(fd, &fs) == 0 && fs.f_type == PIPEFS_MAGIC;
}

// F_SETNOSIGPIPE and SO_NOSIGPIPE belong to the open file description. A Linux
// flag hidden from Darwin (O_NOATIME) keeps the bit across dup, fork and
// descriptor passing, and drops it on last close. That works for pipes, named
// FIFOs, and sockets: none has an access time that matters, and every guest
// pipe, FIFO, or socket inode is owned by the host user ikernel runs as.
bool nosigpipe_fd(int fd) {
  struct stat st;
  return fstat(fd, &st) == 0 && (S_ISFIFO(st.st_mode) || S_ISSOCK(st.st_mode));
}

// Guest exec replaces the image without a host execve, so Linux never honors
// FD_CLOEXEC/O_CLOEXEC on guest descriptors. Host internals (log, image,
// fileport, kevent, wifi, gpu pidfd, open receivers, network helpers) also
// carry FD_CLOEXEC, so remember only guest-created/marked CLOEXEC descriptors
// by (st_dev, st_ino) plus a monotonic generation to guard against close+reuse
// races. Recheck identity and FD_CLOEXEC at exec time; serialize marking
// syscalls and registration together with fork.
struct ExecCloseFd {
  dev_t dev;
  ino_t ino;
  uint64_t gen;
};
constexpr int kExecFdBits = 2048;
Lock g_pipe_exec_lock;
std::unordered_map<int, ExecCloseFd> g_exec_pipes;
std::atomic<uint64_t> g_exec_fd_bits[kExecFdBits / 64];
std::atomic<size_t> g_exec_high_fds{0};
uint64_t g_exec_close_gen = 0;
std::vector<int> g_pending_pipe_dups;

void set_exec_fd_bit(int fd, bool on) {
  if (fd < 0 || fd >= kExecFdBits) return;
  const uint64_t bit = 1ull << (fd & 63);
  if (on) g_exec_fd_bits[fd >> 6].fetch_or(bit, std::memory_order_release);
  else g_exec_fd_bits[fd >> 6].fetch_and(~bit, std::memory_order_release);
}

void clear_exec_fd_bits() {
  for (auto& w : g_exec_fd_bits) w.store(0, std::memory_order_release);
  g_exec_high_fds.store(0, std::memory_order_release);
}

bool maybe_exec_fd(int fd) {
  if (fd < 0) return false;
  if (fd < kExecFdBits)
    return (g_exec_fd_bits[fd >> 6].load(std::memory_order_acquire) & (1ull << (fd & 63))) != 0;
  return g_exec_high_fds.load(std::memory_order_acquire) != 0;
}

void erase_exec_pipe_locked(int fd) {
  if (g_exec_pipes.erase(fd)) {
    if (fd < kExecFdBits) set_exec_fd_bit(fd, false);
    else g_exec_high_fds.fetch_sub(1, std::memory_order_release);
  }
}

void note_exec_pipe(int fd) {
  if (fd < 0 || fd == kLogFd) return;
  int flags = fcntl(fd, F_GETFD);
  struct stat st;
  if (flags >= 0 && (flags & FD_CLOEXEC) && !fstat(fd, &st)) {
    if (g_exec_pipes.insert_or_assign(fd, ExecCloseFd{st.st_dev, st.st_ino, ++g_exec_close_gen}).second) {
      if (fd < kExecFdBits) set_exec_fd_bit(fd, true);
      else g_exec_high_fds.fetch_add(1, std::memory_order_release);
    }
  } else {
    erase_exec_pipe_locked(fd);
  }
}

uint64_t exec_fd_gen(int fd) {
  if (!maybe_exec_fd(fd)) return 0;
  Hold hold(g_pipe_exec_lock);
  auto it = g_exec_pipes.find(fd);
  return it == g_exec_pipes.end() ? 0 : it->second.gen;
}

int set_fd_flags(int fd, int flags) {
  Hold hold(g_pipe_exec_lock);
  int result = fcntl(fd, F_SETFD, flags);
  if (!result) {
    if (flags & FD_CLOEXEC) note_exec_pipe(fd);
    else if (fd >= 0) erase_exec_pipe_locked(fd);
  }
  return result;
}

// A broken pipe, FIFO, or socket still reports EPIPE. On sockets, send/sendmsg
// with MSG_NOSIGNAL avoids generating SIGPIPE at all; on pipes and FIFOs, block
// SIGPIPE only for this writer and consume only a newly pending signal before
// restoring the thread's mask.
template <typename Write, typename SockWrite, typename ShortWrite>
ssize_t nosigpipe_write(int fd, Write op, SockWrite sock_op, ShortWrite short_write) {
  int flags = fcntl(fd, F_GETFL);
  const bool may_block = flags >= 0 && !(flags & O_NONBLOCK);
  if (flags < 0 || !(flags & O_NOATIME)) {
    threads::BlockingGuard bg(may_block);
    return op();
  }
  struct stat st;
  if (fstat(fd, &st) != 0) {
    threads::BlockingGuard bg(may_block);
    return op();
  }
  if (S_ISSOCK(st.st_mode)) {
    threads::BlockingGuard bg(may_block);
    return sock_op();
  }
  if (!S_ISFIFO(st.st_mode)) {
    threads::BlockingGuard bg(may_block);
    return op();
  }
  sigset_t set, old, pending;
  sigemptyset(&set);
  sigaddset(&set, SIGPIPE);
  int error = pthread_sigmask(SIG_BLOCK, &set, &old);
  if (error) {
    errno = error;
    return -1;
  }
  bool had = sigpending(&pending) != 0 || sigismember(&pending, SIGPIPE);
  ssize_t result;
  {
    threads::BlockingGuard bg(may_block);
    result = op();
  }
  int saved = errno;
  // Linux can signal after copying some bytes when the reader closes during
  // a blocking write. In that case the syscall returns progress, not EPIPE.
  // A full write cannot generate SIGPIPE: leave any external signal pending.
  if (!had && ((result < 0 && saved == EPIPE) ||
               (result > 0 && !sigpending(&pending) && sigismember(&pending, SIGPIPE) &&
                short_write(static_cast<size_t>(result))))) {
    timespec zero{};
    while (sigtimedwait(&set, nullptr, &zero) < 0 && errno == EINTR) {}
  }
  pthread_sigmask(SIG_SETMASK, &old, nullptr);
  errno = saved;
  return result;
}

// Keep validation and hole punching on one description. Closing even a
// private dup would discard POSIX record locks held by the guest process.
// Stripe by destination so unrelated close/dup calls can proceed.
Lock fd_slots[256];
Lock& fd_slot(int fd) { return fd_slots[static_cast<unsigned>(fd) % std::size(fd_slots)]; }

// A descriptor number that a call uses over more than one step (sendfile). A close or dup2
// onto it marks the watch. The lists go with fd_slots' stripes, under their locks.
struct FdWatch {
  int fd;
  bool replaced;
  FdWatch* next;
};
FdWatch* fd_watches[std::size(fd_slots)];
FdWatch*& fd_watch_list(int fd) { return fd_watches[static_cast<unsigned>(fd) % std::size(fd_slots)]; }

void fd_replaced(int fd) {  // the caller holds fd_slot(fd)
  for (FdWatch* w = fd_watch_list(fd); w; w = w->next)
    if (w->fd == fd) w->replaced = true;
}

struct WatchedFd : FdWatch {
  explicit WatchedFd(int number) : FdWatch{number, false, nullptr} {
    Hold hold(fd_slot(fd));
    next = fd_watch_list(fd);
    fd_watch_list(fd) = this;
  }
  ~WatchedFd() {
    Hold hold(fd_slot(fd));
    FdWatch** at = &fd_watch_list(fd);
    while (*at != this) at = &(*at)->next;
    *at = next;
  }
  WatchedFd(const WatchedFd&) = delete;
  WatchedFd& operator=(const WatchedFd&) = delete;
};

// The calls that wait on a guest's descriptor (waiting_call.h). Their lock is held for moments
// only, not over a close as fd_slot's is, which can take as long as a socket lingers: a call on
// a new socket that has the number by then is not to wait for that.
struct Waits {
  Lock lock;
  Wait* list = nullptr;
  // The close or dup2 under way, one at a time as fd_slot goes by the same stripes: the number
  // and what it takes from there.
  struct Change { int fd; dev_t dev; ino_t ino; };
  const Change* change = nullptr;
};
Waits g_waits[std::size(fd_slots)];
Waits& waits_at(int fd) { return g_waits[static_cast<unsigned>(fd) % std::size(g_waits)]; }

// Holds the slot of a number that is about to be closed or replaced, with no call left that
// waits on a socket there. A signal can arrive just before the thread enters the host's call,
// and is then lost, so it is sent until the thread is out of it.
class EndedCalls {
 public:
  explicit EndedCalls(int fd) : EndedCalls(fd, false, -1) {}
  EndedCalls(int to, int from) : EndedCalls(to, true, from) {}
  ~EndedCalls() {
    if (!open_) return;
    Hold hold(waits_.lock);
    waits_.change = nullptr;
    for (Wait* w = waits_.list; w; w = w->next) {
      if (w->fd != change_.fd || w->gone) continue;
      if (w->ended) w->spared = true;
      w->ended = w->out = w->before = false;
    }
  }
  EndedCalls(const EndedCalls&) = delete;
  EndedCalls& operator=(const EndedCalls&) = delete;
  // dup2 is to fail with EBADF, whatever has the source's number by now: calls may be left.
  bool no_source() const { return no_source_; }
  // The number no longer is what it was, or is about to be closed.
  void replaced() {
    if (!open_) return;
    Hold hold(waits_.lock);
    for (Wait* w = waits_.list; w; w = w->next)
      if (w->fd == change_.fd && w->before) w->gone = true;
  }

 private:
  EndedCalls(int fd, bool replacing, int from) : slot_(fd_slot(fd)), waits_(waits_at(fd)) {
    struct stat st;
    if ((replacing && from == fd) || fstat(fd, &st) != 0) return;
    open_ = true;
    change_ = {fd, st.st_dev, st.st_ino};
    for (int tries = 0;; ++tries) {
      {
        Hold hold(waits_.lock);
        bool any = false;
        // Only a socket's: a close does not end a read of a file, and a pipe's is left waiting.
        for (Wait* w = S_ISSOCK(st.st_mode) ? waits_.list : nullptr; w; w = w->next) {
          // A signal's handler may close what its own thread waits on: that call is not running.
          if (w->fd != fd || w->out || w->gone || w->tid == shm::tid()) continue;
          if (!any && replacing && fcntl(from, F_GETFD) < 0) {
            no_source_ = true;
            return;
          }
          any = true;
          if (tries == 1000) break;
          w->ended = true;
          syscall(SYS_tgkill, getpid(), w->tid, kCancelSignal);
        }
        if (!any || tries == 1000) {
          if (any) logf("ikernel: close: a call on descriptor %d did not end in a second", fd);
          for (Wait* w = waits_.list; w; w = w->next)
            if (w->fd == fd) w->before = true;
          waits_.change = &change_;
          return;
        }
      }
      const timespec nap{0, tries < 10 ? 50'000 : 1'000'000};
      nanosleep(&nap, nullptr);
    }
  }
  Hold slot_;
  Waits& waits_;
  Waits::Change change_{};
  bool open_ = false;
  bool no_source_ = false;
};

// What XNU has as a vnode behind a descriptor (DTYPE_VNODE): a file, a directory, a device,
// a FIFO that has a name. Not a pipe, a socket, or what ikernel keeps a host descriptor for.
bool fd_of_a_file(int fd, const struct stat& st) {
  return S_ISREG(st.st_mode) || S_ISDIR(st.st_mode) || S_ISCHR(st.st_mode) || S_ISBLK(st.st_mode) ||
         (S_ISFIFO(st.st_mode) && !anonymous_pipe(fd));
}

Sys do_fcntl(const uint64_t* a) {
  int fd = static_cast<int>(a[0]);
  int cmd = static_cast<int>(a[1]);
  uint64_t arg = a[2];
  switch (cmd) {
    case 73:  // F_SETNOSIGPIPE (Darwin sys/fcntl.h)
    case 74: {  // F_GETNOSIGPIPE
      shm::Hold hold(*g_status_lock);
      int flags = fcntl(fd, F_GETFL);
      if (flags < 0) return host(flags);
      if (!nosigpipe_fd(fd)) return Sys::fail(d::EINVAL_);
      if (cmd == 74) return Sys::ok((flags & O_NOATIME) != 0);
      const bool on = static_cast<int>(arg) != 0;
      return host(fcntl(fd, F_SETFL, on ? flags | O_NOATIME : flags & ~O_NOATIME));
    }
    case 58: {  // F_CHECK_OPENEVT: report opens of this file to the Mac's AV hooks, which do not exist
      struct stat st;  // here. The answer is the mark it had: none.
      if (fstat(fd, &st) != 0) return Sys::fail(d::err(errno));
      return fd_of_a_file(fd, st) ? Sys::ok() : Sys::fail(d::EBADF_);
    }
    case 0: return duplicated(fd, fcntl(fd, F_DUPFD, static_cast<int>(arg)));
    case 67: {
      int copy;
      {
        Hold hold(g_pipe_exec_lock);
        copy = fcntl(fd, F_DUPFD_CLOEXEC, static_cast<int>(arg));
        note_exec_pipe(copy);
      }
      return duplicated(fd, copy);
    }
    case 1: {
      int flags = fcntl(fd, F_GETFD);
      return flags < 0 ? host(flags) : Sys::ok(flags | necp_clofork(fd));
    }
    case 2: {
      int r = set_fd_flags(fd, static_cast<int>(arg));
      if (!r) necp_clofork(fd, static_cast<int>(arg & 2));
      return host(r);
    }
    case 3: {
      int r = fcntl(fd, F_GETFL);
      return r < 0 ? host(r) : Sys::ok(fcntl_flags_from_linux(r));
    }
    case 4: {
      shm::Hold hold(*g_status_lock);
      int cur = fcntl(fd, F_GETFL);
      if (cur < 0) return host(cur);
      int next = d::open_flags_to_linux(static_cast<int>(arg)) & (O_NONBLOCK | O_APPEND);
      // A kqueue's eventfd is drained under the kevent lock. Keep the host
      // descriptor nonblocking even when a guest clears its status flags.
      if ((cur & O_NONBLOCK) && !(next & O_NONBLOCK) && kevent::is_kqueue(fd)) next |= O_NONBLOCK;
      next |= cur & O_NOATIME;  // Keep the F_SETNOSIGPIPE / SO_NOSIGPIPE bit.
      // Preserve Linux's O_DIRECT packet-mode flag on pipes (e.g. /dev/idroid-torch one-way opens).
      if (cur & O_DIRECT) {
        struct stat st;
        if (fstat(fd, &st) == 0 && S_ISFIFO(st.st_mode)) next |= O_DIRECT;
      }
      return host(fcntl(fd, F_SETFL, next));
    }
    case 50:    // F_GETPATH
    case 102: { // F_GETPATH_NOFIRMLINK
      char guest[path::kMax];
      if (!fd_guest_path(fd, guest)) return Sys::fail(d::EBADF_);
      // XNU reports the last path of an open, unlinked temporary file. Linux
      // appends a marker in /proc/self/fd. Only trim one, and only for an
      // unlinked regular file: a live filename can end in the same text.
      constexpr char marker[] = " (deleted)";
      constexpr size_t suffix = sizeof(marker) - 1;
      size_t len = strlen(guest);
      auto marked = [&] { return len >= suffix && !strcmp(guest + len - suffix, marker); };
      if (marked()) {
        struct stat st;
        if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_nlink == 0) {
          // Unlink may have raced the first read of a literal suffix. Only
          // remove the marker from a path sampled after seeing zero links.
          if (!fd_guest_path(fd, guest)) return Sys::fail(d::EBADF_);
          len = strlen(guest);
          if (marked()) len -= suffix;
        }
      }
      guest[len] = '\0';
      // Inside a chroot the name starts at the process's root, not at a volume's.
      const bool inside_root = path::chrooted() && path::to_process_name(guest);
      if (inside_root) len = strlen(guest);
      const char* prefix = cmd == 102 && !inside_root ? firmlink_mount(guest) : nullptr;
      if (prefix) {
        size_t offset = strlen(prefix);
        if (len + offset >= 1024) return Sys::fail(d::ENAMETOOLONG_);
        memmove(guest + offset, guest, len);
        memcpy(guest, prefix, offset);
        len += offset;
      }
      if (len > 1023) len = 1023;
      guest[len] = '\0';
      return copy_out(arg, guest, len + 1) ? Sys::ok() : Sys::fail(d::EFAULT_);
    }
    case 99: {  // F_PUNCHHOLE, fpunchhole_t from Darwin sys/fcntl.h
      struct Range { uint32_t flags, reserved; int64_t offset, length; } range;
      Hold guard(fd_slot(fd));
      int flags = fcntl(fd, F_GETFL);
      if (flags < 0) return Sys::fail(d::err(errno));
      if (!copy_in(&range, arg, sizeof range)) return Sys::fail(d::EFAULT_);
      if ((flags & O_ACCMODE) == O_RDONLY || range.flags || is_log_file(fd)) return Sys::fail(d::EPERM_);
      if (sandbox::fd_denied(fd, true)) return Sys::fail(d::EPERM_);
      if (d::is_read_only_fd(fd)) return Sys::fail(d::EROFS_);
      struct stat st;
      if (fstat(fd, &st)) return Sys::fail(d::err(errno));
      // Use the guest volume's block size (fill_statfs), independent of
      // the host page size. Linux would silently zero a partial block.
      if (!S_ISREG(st.st_mode) || fd_is_disk(fd, &st) || range.reserved || range.offset < 0 || range.length < 0 ||
          range.offset > INT64_MAX - range.length || (range.offset | range.length) % 4096)
        return Sys::fail(d::EINVAL_);
      if (!range.length || range.offset >= st.st_size) return Sys::ok();
      return host(fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, range.offset, range.length));
    }
    case 42: {  // F_PREALLOCATE, fstore_t from Darwin sys/fcntl.h
      // Room on the volume for what the file is about to grow by: the file's length stays,
      // its blocks grow. XNU wants a file (EBADF of a pipe or a socket) that is open for
      // writing (EBADF), then reads the request, sets what it allocated to nothing, and
      // takes the room from the end of what the file has (F_PEOFPOSMODE, with no offset)
      // or near a place on the volume (F_VOLPOSMODE, with one, which is only a wish and is
      // not followed here). What it allocated is written back also when that failed.
      // Not as XNU: a request counts from the file's length, so one made again before the
      // file has grown is for the same room (bsd_fd::reserve); one that the volume has no
      // room for is refused as a whole, also without F_ALLOCATEALL; and the room stays when
      // the file is closed without F_ALLOCATEPERSIST (it goes when the file is truncated,
      // as there).
      struct Store { uint32_t flags; int32_t posmode; int64_t offset, length, bytesalloc; } store;
      Hold guard(fd_slot(fd));
      struct stat st;
      if (fstat(fd, &st) != 0 || !fd_of_a_file(fd, st)) return Sys::fail(d::EBADF_);
      const int flags = fcntl(fd, F_GETFL);
      if (flags < 0 || (flags & O_ACCMODE) == O_RDONLY) return Sys::fail(d::EBADF_);
      if (!copy_in(&store, arg, sizeof store)) return Sys::fail(d::EFAULT_);
      store.bytesalloc = 0;
      if (store.posmode == 3 /* F_PEOFPOSMODE */ ? store.offset != 0
          : store.posmode == 4 /* F_VOLPOSMODE */ ? store.offset <= 0 : true)
        return Sys::fail(d::EINVAL_);
      int error = 0;
      // Only a file's file system allocates (a device's has no such operation: ENOTSUP).
      // A directory does not come this far: none is open for writing.
      if (!S_ISREG(st.st_mode) || fd_is_disk(fd, &st)) error = d::ENOTSUP_;
      else if (store.length < 0) error = d::EINVAL_;
      else if (is_log_file(fd) || sandbox::fd_denied(fd, true)) error = d::EPERM_;
      else if (d::is_read_only_fd(fd)) error = d::EROFS_;
      else if (store.length) error = bsd_fd::reserve(fd, store.length, &store.bytesalloc);
      if (!copy_out(arg, &store, sizeof store) && !error) error = d::EFAULT_;
      return error ? Sys::fail(error) : Sys::ok();
    }
    case 76: {  // F_SINGLE_WRITER: a hint for throttled writes, on or off; of a file only
      struct stat st;
      if (fstat(fd, &st) != 0 || !fd_of_a_file(fd, st)) return Sys::fail(d::EBADF_);
      return Sys::ok();
    }
    case 48:   // F_NOCACHE
    case 44:   // F_RDADVISE
    case 45:   // F_RDAHEAD
    case 51:   // F_FULLFSYNC
    case 85:   // F_BARRIERFSYNC
    case 101: { // F_SPECULATIVE_READ
      // Hints about a file's own reading and writing, and the two that write it out: of a
      // file only. XNU answers EBADF for a descriptor that is not open and for one that is
      // no file's (a pipe, a socket). Regular-file read/cache hints translate to posix_fadvise.
      struct stat st;
      if (fstat(fd, &st) != 0) return Sys::fail(d::EBADF_);
      if (S_ISSOCK(st.st_mode) || (S_ISFIFO(st.st_mode) && anonymous_pipe(fd))) return Sys::fail(d::EBADF_);
      // The two that name a range to read ahead are EINVAL of a directory, which has none.
      if ((cmd == 44 || cmd == 101) && S_ISDIR(st.st_mode)) return Sys::fail(d::EINVAL_);
      if (cmd == 51 || cmd == 85) return file_sync(fd, cmd == 85);
      if (S_ISREG(st.st_mode)) {
        auto fadvise_willneed = [fd](uint64_t off, uint64_t n) {
          (void)posix_fadvise(fd, static_cast<off_t>(off), static_cast<off_t>(n),
                              POSIX_FADV_WILLNEED);
        };
        if (cmd == 44 && arg) {
          struct {
            int64_t ra_offset;
            int32_t ra_count;
          } ra{};
          if (copy_in(&ra, arg, sizeof ra)) {
            readahead::advise_file_willneed_chunked(
                ra.ra_offset, ra.ra_count, static_cast<int64_t>(st.st_size),
                readahead::kMaxGuestMadvWillneed, fadvise_willneed);
          }
        } else if (cmd == 101 && arg) {
          struct {
            uint32_t fsr_flags;
            uint32_t fsr_reserved;
            int64_t fsr_offset;
            int64_t fsr_length;
          } sr{};
          if (copy_in(&sr, arg, sizeof sr)) {
            readahead::advise_file_willneed_chunked(
                sr.fsr_offset, sr.fsr_length, static_cast<int64_t>(st.st_size),
                readahead::kMaxGuestMadvWillneed, fadvise_willneed);
          }
        } else if (cmd == 45) {
          (void)posix_fadvise(fd, 0, 0, arg ? POSIX_FADV_NORMAL : POSIX_FADV_RANDOM);
        } else if (cmd == 48 && arg) {
          (void)posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
        }
      }
      return Sys::ok();
    }
    case 68: { // F_SETSTATICCONTENT: advisory storage hint used by CoreMedia's FigFile cache
      struct stat st;
      if (fstat(fd, &st) != 0) return Sys::fail(d::err(errno));
      if (S_ISCHR(st.st_mode) || S_ISBLK(st.st_mode) || fd_is_disk(fd, &st))
        return Sys::fail(d::ENODEV_);
      if (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode) ||
          (S_ISFIFO(st.st_mode) && !anonymous_pipe(fd)))
        return Sys::ok();
      return Sys::fail(d::EBADF_);
    }
    case 59:   // F_ADDSIGS
    case 61:   // F_ADDFILESIGS
    case 97:   // F_ADDFILESIGS_RETURN (dyld: code signature registered; nothing to check)
    case 98:   // F_CHECK_LV
    case 104:  // F_ADDFILESUPPL
      if (cmd == 97 && arg) {
        // fsignatures_t.fs_file_start <- end of the signed range: say the whole file
        struct stat st;
        if (fstat(fd, &st) == 0 && !copy_out(arg, &st.st_size, 8)) return Sys::fail(d::EFAULT_);
      }
      return Sys::ok();
    case 83: {  // F_ADDFILESIGS_FOR_DYLD_SIM: dyld_sim hands over its signature and reads back
      // where the range that signature covers ends. Left at zero, the loader aborts with
      // "code signature does not cover all of dyld_sim": it requires the reported end to reach
      // the start of the signature. XNU answers with the end of the range the blob signs.
      struct FSignatures {
        int64_t file_start;
        uint64_t blob_start;
        uint64_t blob_size;
      } sig;
      struct stat st;
      if (!copy_in(&sig, arg, sizeof sig)) return Sys::fail(d::EFAULT_);
      if (fstat(fd, &st) != 0) return Sys::fail(d::EBADF_);
      if (!S_ISREG(st.st_mode) || sig.file_start < 0 || sig.blob_size == 0)
        return Sys::fail(d::EINVAL_);
      const uint64_t size = static_cast<uint64_t>(st.st_size);
      const uint64_t start = static_cast<uint64_t>(sig.file_start);
      if (start > size || sig.blob_start > size - start ||
          sig.blob_size > size - start - sig.blob_start)
        return Sys::fail(d::EINVAL_);
      uint32_t signed_end = 0;
      if (!codesign_parse::read_superblob_code_limit(fd, start + sig.blob_start, sig.blob_size,
                                                     &signed_end))
        return Sys::fail(d::EINVAL_);
      // Relative to the start of the image and rounded up to the signing page, which is the
      // end XNU reports; dyld_sim compares it against where its own signature begins.
      const int64_t end = static_cast<int64_t>(signed_end);
      return copy_out(arg, &end, sizeof end) ? Sys::ok() : Sys::fail(d::EFAULT_);
    }
    case 7: case 8: case 9:      // F_GETLK, F_SETLK, F_SETLKW
    case 10: case 93:            // F_SETLKWTIMEOUT, F_OFD_SETLKWTIMEOUT
    case 90: case 91: case 92:    // F_OFD_SETLK, F_OFD_SETLKW, F_OFD_GETLK
      return do_fcntl_lock(fd, cmd, arg);
    case 95:   // F_SETCONFINED: the fd stays in this process (no effect here)
      return Sys::ok();
    case 96:   // F_GETCONFINED
      return Sys::ok(0);
    case 63:   // F_GETPROTECTIONCLASS
      return Sys::ok(4);  // NSFileProtectionNone... class D
    case 64:   // F_SETPROTECTIONCLASS
      return Sys::ok();
    case 53:   // F_FREEZE_FS: writes to the file system wait until F_THAW_FS (a live fsck
    case 54:   // reads the disk meanwhile). Nothing writes to a disk's image, so nothing waits.
      return Sys::ok();
    default:
      ILOG(kMissing, "fcntl cmd %d", cmd);
      return Sys::fail(d::EINVAL_);
  }
}

// Translate between Linux struct termios and Darwin 64-bit struct termios (72 bytes:
// four uint64_t flag words, uint8_t c_cc[20], 4-byte pad, two uint64_t baud rates).
struct DarwinTermios {
  uint64_t iflag;
  uint64_t oflag;
  uint64_t cflag;
  uint64_t lflag;
  uint8_t cc[20];
  uint8_t pad[4];
  uint64_t ispeed;
  uint64_t ospeed;
};
static_assert(sizeof(DarwinTermios) == 72);

struct FlagMap { uint64_t darwin; tcflag_t linux_f; };
constexpr FlagMap kTermIflags[] = {
  {0x00000001u, IGNBRK},  {0x00000002u, BRKINT},  {0x00000004u, IGNPAR},
  {0x00000008u, PARMRK},  {0x00000010u, INPCK},   {0x00000020u, ISTRIP},
  {0x00000040u, INLCR},   {0x00000080u, IGNCR},   {0x00000100u, ICRNL},
  {0x00000200u, IXON},    {0x00000400u, IXOFF},   {0x00000800u, IXANY},
  {0x00002000u, IMAXBEL}, {0x00004000u, IUTF8},
};
constexpr FlagMap kTermOflags[] = {
  {0x00000001u, OPOST},  {0x00000002u, ONLCR},  {0x00000004u, XTABS},
  {0x00000020u, ONOCR},  {0x00000040u, ONLRET},
};
constexpr FlagMap kTermCflags[] = {
  {0x00000400u, CSTOPB}, {0x00000800u, CREAD},  {0x00001000u, PARENB},
  {0x00002000u, PARODD}, {0x00004000u, HUPCL},  {0x00008000u, CLOCAL},
  {0x00030000u, CRTSCTS},
};
constexpr FlagMap kTermLflags[] = {
  {0x00000001u, ECHOKE}, {0x00000002u, ECHOE},  {0x00000004u, ECHOK},
  {0x00000008u, ECHO},   {0x00000010u, ECHONL}, {0x00000020u, ECHOPRT},
  {0x00000040u, ECHOCTL},{0x00000080u, ISIG},   {0x00000100u, ICANON},
  {0x00000400u, IEXTEN}, {0x00000800u, EXTPROC},{0x00400000u, TOSTOP},
  {0x00800000u, FLUSHO}, {0x20000000u, PENDIN}, {0x80000000u, NOFLSH},
};
struct CcMap { uint8_t darwin_idx; uint8_t linux_idx; bool raw; };
constexpr CcMap kTermCc[] = {
  {0, VEOF, false},     {1, VEOL, false},     {2, VEOL2, false},
  {3, VERASE, false},   {4, VWERASE, false},  {5, VKILL, false},
  {6, VREPRINT, false}, {8, VINTR, false},    {9, VQUIT, false},
  {10, VSUSP, false},   {12, VSTART, false},  {13, VSTOP, false},
  {14, VLNEXT, false},  {15, VDISCARD, false},{16, VMIN, true},
  {17, VTIME, true},
};
struct BaudMap { speed_t linux_b; uint64_t rate; };
constexpr BaudMap kTermBauds[] = {
  {B0, 0}, {B50, 50}, {B75, 75}, {B110, 110}, {B134, 134}, {B150, 150}, {B200, 200},
  {B300, 300}, {B600, 600}, {B1200, 1200}, {B1800, 1800}, {B2400, 2400}, {B4800, 4800},
  {B9600, 9600}, {B19200, 19200}, {B38400, 38400}, {B57600, 57600}, {B115200, 115200},
  {B230400, 230400},
};

uint64_t baud_to_darwin(speed_t b) {
  for (const auto& m : kTermBauds) if (m.linux_b == b) return m.rate;
  return 38400;
}

speed_t baud_to_linux(uint64_t rate) {
  for (const auto& m : kTermBauds) if (m.rate == rate) return m.linux_b;
  return B38400;
}

void termios_to_darwin(const struct termios& lt, DarwinTermios* dt) {
  *dt = {};
  for (const auto& m : kTermIflags) if (lt.c_iflag & m.linux_f) dt->iflag |= m.darwin;
  for (const auto& m : kTermOflags) if ((lt.c_oflag & m.linux_f) == m.linux_f) dt->oflag |= m.darwin;
  switch (lt.c_cflag & CSIZE) {
    case CS5: dt->cflag |= 0x000u; break;
    case CS6: dt->cflag |= 0x100u; break;
    case CS7: dt->cflag |= 0x200u; break;
    default:  dt->cflag |= 0x300u; break;
  }
  for (const auto& m : kTermCflags) if (lt.c_cflag & m.linux_f) dt->cflag |= m.darwin;
  for (const auto& m : kTermLflags) if (lt.c_lflag & m.linux_f) dt->lflag |= m.darwin;
  memset(dt->cc, 0xff, sizeof dt->cc);  // Darwin _POSIX_VDISABLE
  for (const auto& m : kTermCc) {
    uint8_t v = lt.c_cc[m.linux_idx];
    dt->cc[m.darwin_idx] = (!m.raw && v == 0) ? 0xffu : v;
  }
  dt->ispeed = baud_to_darwin(cfgetispeed(&lt));
  dt->ospeed = baud_to_darwin(cfgetospeed(&lt));
}

void termios_to_linux(const DarwinTermios& dt, struct termios* lt) {
  tcflag_t imask = 0, omask = 0, cmask = CSIZE, lmask = 0;
  for (const auto& m : kTermIflags) imask |= m.linux_f;
  for (const auto& m : kTermOflags) omask |= m.linux_f;
  for (const auto& m : kTermCflags) cmask |= m.linux_f;
  for (const auto& m : kTermLflags) lmask |= m.linux_f;
  lt->c_iflag &= ~imask;
  lt->c_oflag &= ~omask;
  lt->c_cflag &= ~cmask;
  lt->c_lflag &= ~lmask;
  for (const auto& m : kTermIflags) if (dt.iflag & m.darwin) lt->c_iflag |= m.linux_f;
  for (const auto& m : kTermOflags) if (dt.oflag & m.darwin) lt->c_oflag |= m.linux_f;
  switch (dt.cflag & 0x300u) {
    case 0x000u: lt->c_cflag |= CS5; break;
    case 0x100u: lt->c_cflag |= CS6; break;
    case 0x200u: lt->c_cflag |= CS7; break;
    default:     lt->c_cflag |= CS8; break;
  }
  for (const auto& m : kTermCflags) if (dt.cflag & m.darwin) lt->c_cflag |= m.linux_f;
  for (const auto& m : kTermLflags) if (dt.lflag & m.darwin) lt->c_lflag |= m.linux_f;
  for (const auto& m : kTermCc) {
    uint8_t v = dt.cc[m.darwin_idx];
    lt->c_cc[m.linux_idx] = (!m.raw && v == 0xffu) ? 0u : v;
  }
  cfsetispeed(lt, baud_to_linux(dt.ispeed));
  cfsetospeed(lt, baud_to_linux(dt.ospeed));
}

Sys do_ioctl_termios(int fd, uint32_t req, uint64_t arg) {
  if (!arg || !vm::range_in_guest(arg, sizeof(DarwinTermios))) return Sys::fail(d::EFAULT_);
  struct termios lt{};
  if (tcgetattr(fd, &lt) != 0) return Sys::fail(d::err(errno));
  if (req == 0x40487413u) {  // TIOCGETA
    DarwinTermios dt;
    termios_to_darwin(lt, &dt);
    return copy_out(arg, &dt, sizeof dt) ? Sys::ok() : Sys::fail(d::EFAULT_);
  }
  DarwinTermios dt;
  if (!copy_in(&dt, arg, sizeof dt)) return Sys::fail(d::EFAULT_);
  termios_to_linux(dt, &lt);
  int act = req == 0x80487415u ? TCSADRAIN : req == 0x80487416u ? TCSAFLUSH : TCSANOW;
  return tcsetattr(fd, act, &lt) == 0 ? Sys::ok() : Sys::fail(d::err(errno));
}

// The guest's /dev has no PTY slave nodes, but ttyname(3) finds a terminal
// by scanning /dev for its device number, and shells glob /dev/tty*. After
// the real entries, list the host's live PTY slaves as ttysNNN.
//
// Synthetic progress is tracked per descriptor, not in the host directory
// offset: Linux directory cookies are opaque (an indexed ext4 directory can
// hand out hash cookies above 2^60, including an EOF cookie of
// 0x7fffffffffffffff), and some filesystems reject a seek to a synthetic
// offset, which would leave the descriptor at real EOF and repeat the
// synthetic block forever. The host descriptor simply stays at its EOF
// cookie while synthetic entries are served; a guest seek to a synthetic
// cookie (d_seekoff of a synthetic record) is intercepted in B_lseek and
// only moves this state. The association between a description and the
// synthetic cookies issued for it survives rewinds until close, so a saved
// synthetic position can be restored; a seek to anything that was not
// issued as synthetic is a real cookie and goes to the host, leaving the
// synthetic phase only once that seek succeeds. Dup aliases share one
// group, established at dup time even before enumeration begins.
constexpr off_t kDevSynthBase = off_t{1} << 60;
constexpr off_t kDevSynthDone = kDevSynthBase + 1000000;

struct DevSynthState {
  int fd = -1;
  dev_t dev = 0;
  ino_t ino = 0;
  off_t host_eof = 0;  // host cookie at real EOF; -1 until EOF is reached
  size_t index = 0;    // next synthetic entry to serve
  bool done = false;
  uint64_t group = 0;  // dup aliases of one description share a group
  bool active = false; // currently in the synthetic phase
  // Synthetic cookies actually issued for this description: indices up to
  // issued_max (basep and record d_seekoff values), plus the done cookie
  // once issued_done. Anything else is an opaque host cookie.
  size_t issued_max = 0;
  bool issued_any = false;
  bool issued_done = false;
};
uint64_t g_dev_synth_next_group = 1;
Lock g_dev_synth_lock;
std::vector<DevSynthState> g_dev_synth;

DevSynthState* dev_synth_find(int fd) {
  for (auto& st : g_dev_synth)
    if (st.fd == fd) return &st;
  return nullptr;
}

void dev_synth_drop(int fd) {
  Hold hold(g_dev_synth_lock);
  std::erase_if(g_dev_synth, [fd](const DevSynthState& st) { return st.fd == fd; });
}

// The cursor belongs to the open file description, so a dup alias shares
// it: copy the state to the new descriptor (replacing any stale state the
// target number carried), and keep aliases in step by validating against
// the shared host offset on every read.
void dev_synth_sync_group(const DevSynthState& src) {
  for (auto& other : g_dev_synth)
    if (other.fd != src.fd && other.group == src.group) {
      other.host_eof = src.host_eof;
      other.index = src.index;
      other.done = src.done;
      other.active = src.active;
      other.issued_max = src.issued_max;
      other.issued_any = src.issued_any;
      other.issued_done = src.issued_done;
    }
}

void dev_synth_duplicated(int from, int to) {
  char dir[path::kMax];
  const bool is_dev = fd_guest_path(from, dir) && !strcmp(dir, "/dev");
  Hold hold(g_dev_synth_lock);
  DevSynthState copy;
  bool have = false;
  if (DevSynthState* st = dev_synth_find(from)) {
    copy = *st;
    copy.fd = to;
    have = true;
  } else if (is_dev) {
    // Establish the shared association now, before enumeration begins,
    // so an alias duplicated early cannot replay the synthetic block.
    struct stat fst;
    if (fstat(from, &fst) == 0) {
      DevSynthState assoc;
      assoc.fd = from;
      assoc.dev = fst.st_dev;
      assoc.ino = fst.st_ino;
      assoc.host_eof = -1;
      assoc.group = g_dev_synth_next_group++;
      g_dev_synth.push_back(assoc);
      copy = assoc;
      copy.fd = to;
      have = true;
    }
  }
  std::erase_if(g_dev_synth, [to](const DevSynthState& st) { return st.fd == to; });
  if (have) g_dev_synth.push_back(copy);
}

// Serves synthetic entries starting at *index, advancing it past the ones
// written. Returns bytes written, 0 at synthetic EOF, or -1 with *err set
// when the first pending record cannot fit (matching the real helper: the
// caller must not move the position or write basep then).
int64_t dev_synth_entries(uint8_t* out, size_t cap, size_t* index, int* err) {
  std::vector<unsigned> ptns;
  if (DIR* d = opendir("/dev/pts")) {
    while (dirent* e = readdir(d)) {
      unsigned ptn = 0;
      bool digits = e->d_name[0] != 0;
      for (const char* p = e->d_name; *p; ++p) {
        if (*p < '0' || *p > '9') { digits = false; break; }
        ptn = ptn * 10 + static_cast<unsigned>(*p - '0');
      }
      if (digits) ptns.push_back(ptn);
    }
    closedir(d);
  }
  // Listing /dev/pts may be denied to the app; this process's own slave
  // descriptors are the ones ttyname(3) is looking for anyway.
  if (DIR* d = opendir("/proc/self/fd")) {
    while (dirent* e = readdir(d)) {
      char link[64], target[64];
      snprintf(link, sizeof link, "/proc/self/fd/%s", e->d_name);
      ssize_t n = readlink(link, target, sizeof target - 1);
      if (n <= 0) continue;
      target[n] = 0;
      if (strncmp(target, "/dev/pts/", 9) != 0 || !target[9]) continue;
      unsigned ptn = 0;
      bool digits = true;
      for (const char* p = target + 9; *p; ++p) {
        if (*p < '0' || *p > '9') { digits = false; break; }
        ptn = ptn * 10 + static_cast<unsigned>(*p - '0');
      }
      if (digits) ptns.push_back(ptn);
    }
    closedir(d);
  }
  std::sort(ptns.begin(), ptns.end());
  ptns.erase(std::unique(ptns.begin(), ptns.end()), ptns.end());
  size_t used = 0;
  size_t i = *index;
  for (; i < ptns.size(); ++i) {
    char name[32];
    int namlen = snprintf(name, sizeof name, "ttys%03u", ptns[i]);
    size_t rec = (21 + static_cast<size_t>(namlen) + 1 + 7) & ~size_t{7};
    if (used + rec > cap) break;
    char host[32];
    snprintf(host, sizeof host, "/dev/pts/%u", ptns[i]);
    struct stat st;
    uint64_t ino = stat(host, &st) == 0 ? static_cast<uint64_t>(st.st_ino) : 0;
    uint8_t* r = out + used;
    uint64_t seek = static_cast<uint64_t>(kDevSynthBase + static_cast<off_t>(i) + 1);
    uint16_t reclen = static_cast<uint16_t>(rec), nl = static_cast<uint16_t>(namlen);
    memcpy(r, &ino, 8);
    memcpy(r + 8, &seek, 8);
    memcpy(r + 16, &reclen, 2);
    memcpy(r + 18, &nl, 2);
    r[20] = 2;  // DT_CHR
    memcpy(r + 21, name, static_cast<size_t>(namlen) + 1);
    if (rec > 21 + static_cast<size_t>(namlen) + 1)
      memset(r + 21 + namlen + 1, 0, rec - (21 + static_cast<size_t>(namlen) + 1));
    used += rec;
  }
  if (used == 0 && i < ptns.size()) {
    *err = d::EINVAL_;
    return -1;
  }
  *index = i;
  return static_cast<int64_t>(used);
}

// TIOCGETD and TIOCSETD: Darwin's TTYDISC (0) is Linux's N_TTY, the only line
// discipline a host pty has. stty asks for it before changing terminal modes.
Sys do_ioctl_ldisc(int fd, uint32_t req, uint64_t arg) {
  if (!arg || !vm::range_in_guest(arg, 4)) return Sys::fail(d::EFAULT_);
  struct termios lt{};
  if (tcgetattr(fd, &lt) != 0) return Sys::fail(d::err(errno));
  if (req == 0x4004741au) {  // TIOCGETD
    int32_t ldisc = 0;       // TTYDISC
    return copy_out(arg, &ldisc, sizeof ldisc) ? Sys::ok() : Sys::fail(d::EFAULT_);
  }
  int32_t ldisc = 0;
  if (!copy_in(&ldisc, arg, sizeof ldisc)) return Sys::fail(d::EFAULT_);
  return ldisc == 0 ? Sys::ok() : Sys::fail(d::ENXIO_);
}

Sys do_getdirentries64(const uint64_t* a) {
  if (a[2] && !vm::range_in_guest(a[1], a[2])) return Sys::fail(d::EFAULT_);
  if (a[3] && !vm::range_in_guest(a[3], sizeof(int64_t))) return Sys::fail(d::EFAULT_);
  const int fd = static_cast<int>(a[0]);
  char dev_dir[path::kMax];
  const bool have_guest_path = fd_guest_path(fd, dev_dir);
  if (sandbox::profile_vault_denied(nullptr, fd)) return Sys::fail(d::EPERM_);
  const bool is_dev = have_guest_path && !strcmp(dev_dir, "/dev");
  uint8_t stage[16384];
  const size_t cap = std::min<size_t>(a[2], sizeof stage);
  auto rewrite_volume_roots = [&](int64_t bytes) {
    if (bytes <= 0 || !have_guest_path) return;
    char dir[path::kMax];
    strcpy(dir, dev_dir);
    char g[path::kMax];
    const size_t dlen = (dir[0] == '/' && dir[1] == '\0') ? 0 : strlen(dir);
    if (dlen + 2 >= sizeof g) return;
    if (dlen) memcpy(g, dir, dlen);
    g[dlen] = '/';
    const size_t base_len = dlen + 1;
    size_t at = 0;
    bsd_fd::Listed e;
    while (at < static_cast<size_t>(bytes)) {
      size_t record = at;
      if (!bsd_fd::listed_at(stage, static_cast<size_t>(bytes), &at, &e)) break;
      if (!e.namlen) continue;
      if (bsd_fd::listed_is_dot(e)) {
        // Match stat(".") and stat(".."), even at the guest root.
        uint64_t root = volume_root_id(dir);
        if (e.namlen == 2 && dlen) {
          char* slash = strrchr(dir, '/');
          root = slash == dir ? 2 : 0;
          if (slash && !root) {
            *slash = 0;
            root = volume_root_id(dir);
            *slash = '/';
          }
        }
        if (root) memcpy(stage + record, &root, sizeof root);
        continue;
      }
      if (base_len + e.namlen < sizeof g) {
        memcpy(g + base_len, e.name, e.namlen);
        g[base_len + e.namlen] = '\0';
        struct stat entry;
        if (const uint64_t root = volume_root_id(g);
            root && !fstatat(static_cast<int>(a[0]), e.name, &entry, AT_SYMLINK_NOFOLLOW) && S_ISDIR(entry.st_mode))
          memcpy(stage + record, &root, sizeof root);
        // A firmlink of the Data volume is the folder it names (path::resolve).
        uint8_t& type = stage[record + 20];
        char host[path::kMax];
        if (type == DT_LNK && path::is_data_firmlink(g) && !path::resolve(g, false, host) && !lstat(host, &entry) &&
            S_ISDIR(entry.st_mode)) {
          const uint64_t id = entry.st_ino;
          memcpy(stage + record, &id, sizeof id);
          type = DT_DIR;
        }
      }
    }
  };
  auto write_reply = [&](int64_t bytes, int64_t reply_base) {
    rewrite_volume_roots(bytes);
    if (bytes > 0 && !copy_out(a[1], stage, static_cast<size_t>(bytes))) return false;
    if (a[3] && !copy_out(a[3], &reply_base, sizeof reply_base)) return false;
    return true;
  };
  int64_t base = 0;
  int64_t n;
  if (is_dev) {
    Hold hold(g_dev_synth_lock);
    struct stat fst;
    const bool have_stat = fstat(fd, &fst) == 0;
    DevSynthState* st = dev_synth_find(fd);
    if (st && (!have_stat || st->dev != fst.st_dev || st->ino != fst.st_ino)) {
      std::erase_if(g_dev_synth, [fd](const DevSynthState& x) { return x.fd == fd; });
      st = nullptr;
    }
    if (st && st->active && st->host_eof >= 0 &&
        lseek(fd, 0, SEEK_CUR) != st->host_eof) {
      // The shared host offset moved under us (an alias seeked in the
      // real phase): suspend synthetic enumeration, keep the association.
      st->active = false;
      dev_synth_sync_group(*st);
    }
    if (st && st->active) {
      // Synthetic phase: the host descriptor stays at its EOF cookie.
      base = st->done ? kDevSynthDone
                      : kDevSynthBase + static_cast<off_t>(st->index);
      if (st->done) {
        n = 0;
        if (!write_reply(n, base)) return Sys::fail(d::EFAULT_);
      } else {
        int e = 0;
        size_t next_index = st->index;
        n = dev_synth_entries(stage, cap, &next_index, &e);
        if (n < 0) return Sys::fail(e);
        if (!write_reply(n, base)) return Sys::fail(d::EFAULT_);
        st->index = next_index;
        if (n == 0) {
          st->done = true;
          st->issued_done = true;
        }
        st->issued_any = true;
        if (st->index > st->issued_max) st->issued_max = st->index;
        dev_synth_sync_group(*st);
      }
    } else {
      const off_t saved_off = lseek(fd, 0, SEEK_CUR);
      int e = 0;
      n = bsd_fd::getdirentries64(fd, stage, cap, a[3] ? &base : nullptr, &e);
      if (n < 0) return Sys::fail(e);
      if (n == 0 && have_stat) {
        // Real EOF: serve the synthetic phase, but commit the state only
        // after a successful read and copy_out. A short buffer fails with EINVAL
        // and must leave the reported offset (and basep) exactly as it was,
        // like the real helper; a larger retry then re-enters here.
        size_t index = 0;
        int se = 0;
        n = dev_synth_entries(stage, cap, &index, &se);
        if (n < 0) return Sys::fail(se);
        base = kDevSynthBase;
        if (!write_reply(n, base)) {
          if (saved_off >= 0) lseek(fd, saved_off, SEEK_SET);
          return Sys::fail(d::EFAULT_);
        }
        if (!st) {
          DevSynthState fresh;
          fresh.fd = fd;
          fresh.dev = fst.st_dev;
          fresh.ino = fst.st_ino;
          fresh.group = g_dev_synth_next_group++;
          g_dev_synth.push_back(fresh);
          st = &g_dev_synth.back();
        }
        st->host_eof = lseek(fd, 0, SEEK_CUR);
        st->index = index;
        st->done = n == 0;
        st->active = true;
        st->issued_any = true;
        if (index > st->issued_max) st->issued_max = index;
        if (n == 0) st->issued_done = true;
        dev_synth_sync_group(*st);
      } else if (!write_reply(n, base)) {
        if (saved_off >= 0) lseek(fd, saved_off, SEEK_SET);
        return Sys::fail(d::EFAULT_);
      }
    }
  } else {
    const off_t saved_off = lseek(fd, 0, SEEK_CUR);
    int e = 0;
    n = bsd_fd::getdirentries64(fd, stage, cap, a[3] ? &base : nullptr, &e);
    if (n < 0) return Sys::fail(e);
    if (!write_reply(n, base)) {
      if (saved_off >= 0) lseek(fd, saved_off, SEEK_SET);
      return Sys::fail(d::EFAULT_);
    }
  }
  // What the read returned names files: their inodes are worth keeping, so that a call
  // that comes back with one (openbyid_np) can find the file again. The folder is the one the
  // descriptor names, and only a descriptor that names one of the guest's has such a name:
  // without it there is nothing to put a listed entry under, and no table to fill.
  char dir[path::kMax];
  if (have_guest_path) strcpy(dir, dev_dir);
  if (n > 0 && have_guest_path) {
    const int32_t fsid = volume_dev(static_cast<int>(a[0]));
    char g[path::kMax];
    const size_t dlen = (dir[0] == '/' && dir[1] == '\0') ? 0 : strlen(dir);
    if (dlen + 2 < sizeof g) {
      if (dlen) memcpy(g, dir, dlen);
      g[dlen] = '/';
      const size_t base_len = dlen + 1;
      size_t at = 0;
      bsd_fd::Listed e;
      while (at < static_cast<size_t>(n)) {
        if (!bsd_fd::listed_at(stage, static_cast<size_t>(n), &at, &e)) break;
        if (!e.namlen || bsd_fd::listed_is_dot(e)) continue;
        if (base_len + e.namlen < sizeof g) {
          memcpy(g + base_len, e.name, e.namlen);
          g[base_len + e.namlen] = '\0';
          if (volume_root_id(g) == e.ino) continue;
          // A firmlink is kept as the folder it names.
          char host[path::kMax], named[path::kMax];
          const bool firm = path::is_data_firmlink(g) && !path::resolve(g, false, host, named);
          const char* kept = firm ? named : g;
          note_inode_path(fsid, e.ino, kept);
          if (e.type == DT_DIR) record_dir_path(fsid, e.ino, kept);
        }
      }
    }
  }
  return Sys::ok(static_cast<uint64_t>(n));
}

// ulock: the low byte of op is the type (XNU: 1 COMPARE_AND_WAIT, 2 UNFAIR_LOCK,
// 3 COMPARE_AND_WAIT_SHARED, 4 UNFAIR_LOCK64_SHARED, 5 COMPARE_AND_WAIT64,
// 6 COMPARE_AND_WAIT64_SHARED); ULF_* flags above it. With ULF_NO_ERRNO (0x01000000) an
// error is the negative return value, not errno.
bool ulock_shared(uint32_t type) { return type == 3 || type == 4 || type == 6; }
bool ulock_64(uint32_t type) { return type == 4 || type == 5 || type == 6; }

Sys ulock_result(uint32_t op, int err, uint64_t value = 0) {
  if (!err) return Sys::ok(value);
  if (op & 0x01000000u) return Sys::ok(static_cast<uint64_t>(-static_cast<int64_t>(err)));
  return Sys::fail(err);
}

// psynch condition variables (pthread condvars over non-ulock mutexes). The userspace
// side keeps the L/S/U sequence words; an ordinary signaller advances U before calling in. A
// waiter sleeps on U (a shared futex: process-shared condvars live in shared memory)
// for the value it saw, so a signal that came first is never lost, and returns EINTR:
// libpthread treats that as a wakeup and settles S itself (one waiter fewer).
uint32_t* cv_useq(uint64_t cv) {
  if (!vm::range_in_guest(cv, 48)) return nullptr;
  uint32_t bits = 0;
  if (!copy_in(&bits, cv + 12, sizeof bits)) return nullptr;
  uint64_t u_addr = cv + (((bits >> 29) & 1) ? 24 : 32);
  if ((u_addr & 3) || !vm::range_in_guest(u_addr, 4)) return nullptr;
  return reinterpret_cast<uint32_t*>(u_addr);
}

Sys psynch_mutexdrop(uint64_t m);

Sys psynch_cvwait(ThreadHost* th, const uint64_t* a) {
  // (cv, cvlsgen, cvugen, mutex, mugen, flags, sec, nsec)
  uint32_t* u = cv_useq(a[0]);
  if (!u) return Sys::fail(d::EFAULT_);
  uint32_t seen = static_cast<uint32_t>(a[2]);
  int64_t sec = static_cast<int64_t>(a[6]);
  int32_t nsec = static_cast<int32_t>(a[7]);
  struct timespec ts{static_cast<time_t>(sec), nsec}, *tp = (sec || nsec) ? &ts : nullptr;
  // A mutex passed in had waiters when libpthread released it: the kernel hands it on
  // (XNU's mutexdrop) before the waiter sleeps.
  if (a[3]) psynch_mutexdrop(a[3]);
  // XNU calls __pthread_testcancel(0) in psynch_cvwait: clear UT_NOTCANCELPT and abort
  // immediately if cancellation is pending and enabled (after handing off the mutex).
  pthread_cancel::CancelPointGuard cancel_guard(th ? &th->cancel_flags : nullptr);
  if (cancel_guard.should_cancel_now()) return Sys::fail(d::EINTR_);
  threads::BlockingGuard bg;
  long r = pthread_cancel::use_cancel_syscall()
               ? pthread_cancel::raw_or_cancel(SYS_futex, reinterpret_cast<long>(u), FUTEX_WAIT,
                                               static_cast<long>(seen), reinterpret_cast<long>(tp), 0, 0)
               : syscall(SYS_futex, u, FUTEX_WAIT, seen, tp, nullptr, 0);
  if (r < 0 && errno == EFAULT) return Sys::fail(d::EFAULT_);
  if (r < 0 && errno == ETIMEDOUT) return Sys::fail(d::ETIMEDOUT_);
  return Sys::fail(d::EINTR_);
}

Sys psynch_cvwake(uint64_t cv, bool all) {
  uint32_t* u = cv_useq(cv);
  if (!u) return Sys::fail(d::EFAULT_);
  if (syscall(SYS_futex, u, FUTEX_WAKE, all ? INT32_MAX : 1, nullptr, nullptr, 0) < 0 && errno == EFAULT)
    return Sys::fail(d::EFAULT_);
  return Sys::ok(0);
}

Sys psynch_cvsignal(const uint64_t* a) {
  if (!a[3]) return psynch_cvwake(a[0], false);

  // We deliver directed signals as broadcasts. Unlike pthread_cond_broadcast,
  // pthread_cond_signal_thread_np does not advance U before entering the kernel.
  // Publish the signaller's L before waking: a waiter may have released its
  // mutex and sampled U without having reached FUTEX_WAIT yet.
  uint32_t* u = cv_useq(a[0]);
  if (!u) return Sys::fail(d::EFAULT_);

  uint32_t seen = static_cast<uint32_t>(a[2]);
  uint32_t limit = static_cast<uint32_t>(a[1]) & ~0xffu;
  for (int faults = 0; static_cast<int32_t>(limit - seen) > 0;) {
    int r = idroid_guest_cas32(u, &seen, limit);
    if (r > 0) break;
    if (r < 0) {
      // Retry briefly in case another thread concurrently restored a CoW snapshot page
      // right before our fault reached memobj::on_write_fault().
      if (++faults >= 3) return Sys::fail(d::EFAULT_);
      sched_yield();
    }
  }
  syscall(SYS_futex, u, FUTEX_WAKE, INT32_MAX, nullptr, nullptr, 0);
  return Sys::ok(0);
}

// psynch mutexes (fairshare and firstfit policies, chosen per mutex). The userspace side
// keeps the sequence words; the kernel only parks lockers and hands the lock on. Here a
// mutex's handoffs are counted (a drop that comes before its waiter is not lost): a
// waiter takes one and returns, and libpthread then takes the lock or, if another
// thread got it first (firstfit), waits again.
//
// A mutex is here while it has a waiter or a handoff nobody took, as XNU keeps its queue: a
// process can wait on any number of mutexes in its life (objects with a lock of their own),
// and an error is no answer for libpthread, which aborts on one from mutexdrop and asks again
// for ever on one from mutexwait. An entry nobody uses goes to its bucket's spare ones and is
// never freed, so a late wake of its futex finds memory and at worst makes a waiter of another
// mutex look again.
struct MutexGrant {
  MutexGrant* next = nullptr;
  uint64_t addr = 0;
  uint32_t waiters = 0;
  std::atomic<uint32_t> grants{0};
};
struct MutexBucket {
  Lock lock;
  MutexGrant* used = nullptr;
  MutexGrant* spare = nullptr;
};
constexpr int kMutexBuckets = 256;
MutexBucket g_mutex_grants[kMutexBuckets];

MutexBucket& mutex_bucket(uint64_t m) {
  return g_mutex_grants[static_cast<uint32_t>((m >> 3) * 2654435761u) >> 24];  // the top bits, of 256: all of m counts
}

// The mutex's entry, made if it has none. The caller holds the bucket's lock. Null: no memory.
MutexGrant* mutex_grant(MutexBucket& b, uint64_t m) {
  for (MutexGrant* g = b.used; g; g = g->next)
    if (g->addr == m) return g;
  MutexGrant* g = b.spare;
  if (g) b.spare = g->next;
  else if (!(g = new (std::nothrow) MutexGrant)) return nullptr;
  g->addr = m;
  g->next = b.used;
  b.used = g;
  return g;
}

// Puts an entry nobody waits at and with no handoff kept among the spare ones.
void mutex_release(MutexBucket& b, MutexGrant* g) {
  if (g->waiters || g->grants.load()) return;
  MutexGrant** at = &b.used;
  while (*at != g) at = &(*at)->next;
  *at = g->next;
  g->next = b.spare;
  b.spare = g;
}

// psynch read-write locks. libpthread keeps the lock's L/S/U sequence words and comes here
// only when a locker has to wait (psynch_rw_rdlock, psynch_rw_wrlock) or when the last
// holder leaves a lock that has waiters (psynch_rw_unlock: U has reached S and L carries
// K, E or W). What XNU's kern_synch.c does is done here: lockers queue by their sequence
// number; an unlock that finds all of them (L - U) queued grants the lowest, one writer or
// every reader below the lowest writer, and answers the bits libpthread folds into L and S;
// an unlock that came before its lockers is kept (a prepost) and granted by the locker
// that completes the count. After readers were granted with no writer behind them, a reader
// that still saw the K bit is let through at once (the overlap).
//
// A lock is known by its address in this process: one that processes share is not carried
// across them.
constexpr uint32_t kRwInc = 0x100, kRwCount = ~0xffu;
constexpr uint32_t kRwlK = 0x01, kRwlE = 0x02, kRwlW = 0x04, kRwlM = 0x40, kRwlI = 0x80;
constexpr uint32_t kRwsS = 0x01, kRwsSave = 0x04;

bool rw_lower(uint32_t x, uint32_t y) {
  x &= kRwCount, y &= kRwCount;
  return x < y ? (y - x) < (kRwCount / 2) : (x - y) > (kRwCount / 2);
}
bool rw_higher(uint32_t x, uint32_t y) {
  x &= kRwCount, y &= kRwCount;
  return x > y ? (x - y) < (kRwCount / 2) : (y - x) > (kRwCount / 2);
}
bool rw_same(uint32_t x, uint32_t y) { return (x & kRwCount) == (y & kRwCount); }

// How many lockers lie between two sequence words.
uint32_t rw_diff(uint32_t upto, uint32_t lowest) {
  upto &= kRwCount, lowest &= kRwCount;
  if (upto == lowest) return 0;
  if (rw_lower(upto, lowest)) std::swap(upto, lowest);
  uint32_t d = upto > lowest ? upto - lowest : (kRwCount - lowest) + upto + kRwInc;
  return d >> 8;
}

struct RwWaiter {
  RwWaiter* next = nullptr;
  uint32_t seq = 0;
  uint32_t bits = 0;  // what its call answers
  std::atomic<uint32_t> granted{0};
};

struct RwQueue {
  uint64_t addr = 0;
  RwWaiter* first[2] = {nullptr, nullptr};  // readers, writers: by sequence number
  uint32_t count[2] = {0, 0};
  bool init_cleared = false;   // the lock was seen reset (I bit) and what was kept is dropped
  bool overlap_guard = false;  // readers were granted and no writer waits
  uint32_t next_seq = kRwsS, last_seq = kRwsS, last_unlock_seq = kRwlI;
  uint32_t prepost_count = 0, prepost_lseq = 0, prepost_sseq = kRwsS;
  int64_t used_at = 0;  // seconds

  bool in_use() const { return count[0] || count[1] || prepost_count; }
  void clear() {
    next_seq = kRwsS, overlap_guard = false;
    prepost_count = 0, prepost_lseq = 0, prepost_sseq = kRwsS;
    last_unlock_seq = kRwlI, last_seq = kRwsS;
  }
};
constexpr int kRwQueues = 512;
constexpr int64_t kRwIdleSeconds = 10;  // XNU frees a queue nobody used for this long
RwQueue g_rw_queues[kRwQueues];
Lock g_rw_lock;

void rw_table_lock() { g_rw_lock.lock(); }
void rw_table_unlock() { g_rw_lock.unlock(); }

// The lock's queue, made if it has none. Null when every queue has waiters.
RwQueue* rw_queue(uint64_t addr) {
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  RwQueue* spare = nullptr;
  for (auto& q : g_rw_queues) {
    if (q.addr == addr) {
      // Left alone this long, it is the kernel's freed one: the lock starts over.
      if (!q.in_use() && now.tv_sec - q.used_at >= kRwIdleSeconds) {
        q.clear();
        q.init_cleared = false;
      }
      q.used_at = now.tv_sec;
      return &q;
    }
    if (q.in_use()) continue;
    // One never used, or else the one left alone the longest.
    if (!spare || (spare->addr && (!q.addr || q.used_at < spare->used_at))) spare = &q;
  }
  if (!spare) return nullptr;
  spare->clear();
  spare->init_cleared = false;
  spare->addr = addr;
  spare->used_at = now.tv_sec;
  return spare;
}

void rw_enqueue(RwQueue& q, int kind, RwWaiter* w) {
  RwWaiter** at = &q.first[kind];
  while (*at && !rw_higher((*at)->seq, w->seq)) at = &(*at)->next;
  w->next = *at;
  *at = w;
  ++q.count[kind];
}

// The first waiter of a kind leaves with `bits`.
void rw_wake_first(RwQueue& q, int kind, uint32_t bits) {
  RwWaiter* w = q.first[kind];
  q.first[kind] = w->next;
  --q.count[kind];
  w->bits = bits;
  w->granted.store(1, std::memory_order_release);
  syscall(SYS_futex, &w->granted, FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
}

// Waiters of a kind up to a sequence number.
uint32_t rw_count_to(const RwQueue& q, int kind, uint32_t upto) {
  if (!q.count[kind] || rw_higher(q.first[kind]->seq, upto)) return 0;
  uint32_t n = 0;
  for (RwWaiter* w = q.first[kind]; w; w = w->next) {
    if (rw_higher(w->seq, upto)) break;
    ++n;
    if (rw_same(w->seq, upto)) break;
  }
  return n;
}

// The lock was reset in userspace (I bit): the first call to notice drops what was kept.
bool rw_check_init(RwQueue& q, uint32_t lgen) {
  if (!(lgen & kRwlI)) return false;
  if (!q.init_cleared) {
    q.clear();
    q.init_cleared = true;
  }
  return true;
}

// An unlock's grants (XNU: kwq_handle_unlock). `self` is -1 for an unlock; for a locker
// that completes a prepost it is its kind (0 reader, 1 writer) and `self_seq` its sequence
// number, and `self_granted` says whether it is among those granted. The update bits.
uint32_t rw_grant(RwQueue& q, uint32_t rw_wc, int self, uint32_t self_seq, bool* self_granted) {
  q.last_seq = rw_wc;
  q.last_unlock_seq = rw_wc & kRwCount;
  q.overlap_guard = false;
  if (self_granted) *self_granted = false;

  bool present[2];
  uint32_t low[2] = {0, 0};
  for (int k = 0; k < 2; ++k) {
    present[k] = q.count[k] || self == k;
    if (!present[k]) continue;
    low[k] = q.count[k] ? q.first[k]->seq : self_seq;
    if (q.count[k] && self == k && rw_lower(self_seq, low[k])) low[k] = self_seq;
  }
  if (!present[0] && !present[1]) return 0;

  uint32_t bits = 0;
  if (present[0] && !(present[1] && rw_lower(low[1], low[0]))) {
    // Readers: all of them, or those below the lowest writer.
    uint32_t n;
    bool mine = false;
    if (present[1]) {
      bits |= kRwlW | kRwlK;
      n = rw_count_to(q, 0, low[1]);
      mine = self == 0 && rw_lower(self_seq, low[1]);
    } else {
      q.overlap_guard = true;
      n = q.count[0];
      mine = self == 0;
    }
    if (mine) ++n;
    bits += n << 8;
    q.next_seq = (rw_wc & kRwCount) + bits;
    if (mine && self_granted) *self_granted = true;
    while (q.count[0] && (!present[1] || rw_lower(q.first[0]->seq, low[1]))) rw_wake_first(q, 0, bits);
  } else {
    // One writer.
    bits = kRwInc | kRwlK | kRwlE;
    if (self == 1 && low[1] == (self_seq & kRwCount)) {
      if (q.count[1]) bits |= kRwlW;
      if (self_granted) *self_granted = true;
    } else {
      if (q.count[1] > 1 || self == 1) bits |= kRwlW;
      rw_wake_first(q, 1, bits);
    }
    q.next_seq = (rw_wc & kRwCount) + bits;
  }
  return bits;
}

Sys psynch_rw_lock(int kind, const uint64_t* a) {
  // (rwlock, lgenval, ugenval, rw_wc, flags)
  uint32_t lgen = static_cast<uint32_t>(a[1]), rw_wc = static_cast<uint32_t>(a[3]);
  uint32_t seq = lgen & kRwCount;
  RwWaiter self;
  self.seq = seq;

  rw_table_lock();
  RwQueue* q = rw_queue(a[0]);
  if (!q) {
    rw_table_unlock();
    logf("psynch rwlock %#llx: every queue is in use", static_cast<unsigned long long>(a[0]));
    return Sys::fail(d::ENOMEM_);
  }
  rw_check_init(*q, lgen);

  // A reader after readers were granted with no writer behind them: through at once.
  if (kind == 0 && q->overlap_guard && !(rw_wc & kRwsSave) && !(lgen & kRwlW) &&
      (rw_lower(rw_wc, q->next_seq) || rw_same(rw_wc, q->next_seq) ||
       rw_higher(q->last_seq, rw_wc) || rw_same(q->last_seq, rw_wc))) {
    q->next_seq += kRwInc;
    uint32_t bits = kRwInc | (q->next_seq & 0xff) | kRwlM;
    rw_table_unlock();
    return Sys::ok(bits);
  }

  // An unlock came before its lockers: the one that completes their count grants.
  if (q->prepost_count && (rw_lower(seq, q->prepost_lseq) || rw_same(seq, q->prepost_lseq))) {
    if (--q->prepost_count == 0) {
      uint32_t sseq = q->prepost_sseq;
      q->prepost_lseq = 0, q->prepost_sseq = kRwsS;
      q->init_cleared = false;
      bool mine = false;
      uint32_t bits = rw_grant(*q, sseq, kind, seq, &mine);
      if (mine) {
        rw_table_unlock();
        return Sys::ok(bits);
      }
    }
  }

  rw_enqueue(*q, kind, &self);
  rw_table_unlock();
  while (!self.granted.load(std::memory_order_acquire)) {
    if (thread_ending()) {
      // The queue holds our stack address until grant or removal.
      rw_table_lock();
      RwWaiter** link = &q->first[kind];
      while (*link && *link != &self) link = &(*link)->next;
      if (*link) {
        *link = self.next;
        --q->count[kind];
      }
      rw_table_unlock();
      return Sys::fail(d::EINTR_);
    }
    threads::BlockingGuard bg;
    syscall(SYS_futex, &self.granted, FUTEX_WAIT_PRIVATE, 0, nullptr, nullptr, 0);
  }
  return Sys::ok(self.bits);
}

Sys psynch_rw_unlock(const uint64_t* a) {
  // (rwlock, lgenval, ugenval, rw_wc, flags)
  uint32_t lgen = static_cast<uint32_t>(a[1]), ugen = static_cast<uint32_t>(a[2]);
  uint32_t rw_wc = static_cast<uint32_t>(a[3]);
  uint32_t seq = lgen & kRwCount;

  rw_table_lock();
  RwQueue* q = rw_queue(a[0]);
  if (!q) {
    rw_table_unlock();
    logf("psynch rwlock %#llx: every queue is in use", static_cast<unsigned long long>(a[0]));
    return Sys::fail(d::ENOMEM_);
  }
  bool init = rw_check_init(*q, lgen);
  uint32_t bits = 0;
  // Older than the last unlock handled: a spurious one.
  if (q->last_unlock_seq == kRwlI || !rw_lower(ugen, q->last_unlock_seq)) {
    uint32_t want = rw_diff(lgen, ugen);
    uint32_t have = rw_count_to(*q, 0, seq);
    if (have < want) have += rw_count_to(*q, 1, seq);
    if (have == 0 || have < want) {
      // Lockers still on their way in: kept for them.
      if ((q->prepost_sseq & kRwsS) || rw_higher(rw_wc, q->prepost_sseq) || rw_same(rw_wc, q->prepost_sseq)) {
        q->prepost_count = want - have;
        q->prepost_lseq = seq;
        q->prepost_sseq = rw_wc;
        bits = lgen;
      }
    } else {
      if (init) q->init_cleared = false;
      q->prepost_count = 0, q->prepost_lseq = 0, q->prepost_sseq = kRwsS;
      bits = rw_grant(*q, rw_wc, -1, 0, nullptr);
    }
  }
  rw_table_unlock();
  return Sys::ok(bits);
}

// Waiters per unfair-lock address in this process. XNU returns how many waiters remain
// after this one leaves: libplatform keeps the lock's "waiters" bit from it (its unlock
// then wakes the next one), and pthread_dependency_wait_np accepts only 0.
// Sharded into 64 independent stripes so concurrent unfair locks do not serialize on a
// process-global lock, with a lock-free per-stripe waiter count that lets ulock_wait
// mismatches and ulock_wake with no waiters avoid SYS_futex altogether.
struct UlockWaiterSlot {
  uint64_t addr;
  int32_t n;
};
constexpr size_t kUlockStripes = 64;
constexpr size_t kUlockStripeSlots = 16;
constexpr size_t kUlockOverflowSlots = 512;
struct alignas(64) UlockStripe {
  Lock lock;
  std::atomic<uint32_t> total{0};
  UlockWaiterSlot slots[kUlockStripeSlots]{};
};
UlockStripe g_ulock_stripes[kUlockStripes];
// Overflow table used only when a single stripe holds more than kUlockStripeSlots distinct
// contended unfair-lock addresses simultaneously. Lock order is always stripe.lock -> overflow.
Lock g_ulock_overflow_lock;
std::atomic<uint32_t> g_ulock_overflow_total{0};
UlockWaiterSlot g_ulock_overflow[kUlockOverflowSlots];

inline UlockStripe& ulock_stripe(uint64_t addr) {
  return g_ulock_stripes[(static_cast<uint32_t>(addr >> 2) * 0x9e3779b1u) >> 26];
}

}  // namespace

// Serialize pipe creation and retirement with fork, never a socket or
// fence wait. The high slots also keep guest fd operations off the pipe.
VideoFence::VideoFence() {
  Hold hold(g_open_lock);
  int pair[2];
  if (g_execing || pipe2(pair, O_CLOEXEC | O_NONBLOCK)) return;
  reader = fcntl(pair[0], F_DUPFD_CLOEXEC, fileport::kPrivate);
  if (reader >= 0) writer = fcntl(pair[1], F_DUPFD_CLOEXEC, fileport::kPrivate);
  close(pair[0]);
  close(pair[1]);
  if (writer < 0) {
    if (reader >= 0) close(std::exchange(reader, -1));
    return;
  }
  g_pending_opens.push_back(reader);
  g_pending_opens.push_back(writer);
  ++g_opening;
}

void VideoFence::drop_reader() {
  Hold hold(g_open_lock);
  std::erase(g_pending_opens, reader);
  close(std::exchange(reader, -1));
}

VideoFence::~VideoFence() {
  if (writer < 0) return;
  Hold hold(g_open_lock);
  if (reader >= 0) {
    std::erase(g_pending_opens, reader);
    close(reader);
  }
  std::erase(g_pending_opens, writer);
  close(writer);
  --g_opening;
}

// SETEXEC can otherwise replace a descriptor under an outstanding flock
// and unmap the waiting thread's stack before the syscall returns.
bool begin_open_exec() {
  Hold hold(g_open_lock);
  if (g_opening || g_execing) return false;
  g_execing = true;
  return true;
}
void end_open_exec() {
  Hold hold(g_open_lock);
  g_execing = false;
}
void open_before_fork() {
  g_pipe_exec_lock.lock();
  g_open_lock.lock();
  // Also freeze the synthetic /dev cursor table: the child must not
  // inherit g_dev_synth_lock locked by a thread that exists only in the
  // parent (every close takes it), nor a vector mid-mutation.
  g_dev_synth_lock.lock();
}
void open_after_fork(bool child) {
  if (child) {
    g_fork_had_in_flight_cloexec = g_in_flight_cloexec_opens.exchange(0, std::memory_order_relaxed) > 0;
    for (int fd : g_pending_opens) close(fd);
    g_pending_opens.clear();
    g_record_locked = false;  // a child has none of its parent's
    if (g_collector_fd >= 0) {
      close(g_collector_fd);
      g_collector_fd = -1;
    }
    if (g_clock_fd >= 0) {
      close(g_clock_fd);
      g_clock_fd = -1;
    }
    // A concurrent dup3 may already have installed its pipe while the old
    // socket lingers. Only the child knows which slot it actually inherited.
    for (int fd : g_pending_pipe_dups) note_exec_pipe(fd);
    g_pending_pipe_dups.clear();
    g_opening = 0;
    g_execing = false;
  }
  g_dev_synth_lock.unlock();
  g_open_lock.unlock();
  g_pipe_exec_lock.unlock();
}

int spawn_open(const char* name, int flags, unsigned mode) {
  // As do_open: nothing written, made or truncated on a read-only volume (an attached disk
  // image, whose files an eject or the next boot deletes; the sealed System volume), and under
  // /Volumes opened through its pinned folder with nothing held (pin_volume_path).
  bool created = false;
  if ((flags & O_ACCMODE) != O_RDONLY || (flags & (O_CREAT | O_TRUNC | O_APPEND))) {
    if (sandbox::host_path_denied(name, true)) {
      errno = EPERM;
      return -1;
    }
    VolumePin pin(name);
    if (pin.fd == -2) {
      errno = pin.err;
      return -1;
    }
    if (pin.fd >= 0) {
      const int fd = checked_write_open(pin.name, flags, mode, created);
      if (fd >= 0 && created) event_created(name);
      if (fd >= 0) {
        if (flags & O_CLOEXEC) record_exec_cloexec(fd);
        else forget_exec_fd(fd, 0);
      }
      return fd;
    }
    if (d::is_read_only_host_path(name)) {
      errno = EROFS;
      return -1;
    }
  }
  VolumeAccess opening(name);
  if (!opening) {
    errno = EBUSY;
    return -1;
  }
  const int fd = checked_write_open(name, flags, mode, created);
  if (fd >= 0 && created) event_created(name);
  if (fd >= 0) {
    if (flags & O_CLOEXEC) record_exec_cloexec(fd);
    else forget_exec_fd(fd, 0);
  }
  return fd;
}

Sys checked_truncate(const char* name, int64_t length) {
  const auto& cr = proc::cred();
  if (!cr.euid) return host(truncate(name, length));
  Hold hold(g_open_lock);
  struct Request {
    const char* path;
    int64_t length;
    uid_t uid;
    gid_t gid;
    const proc::Cred* cred;
    bool private_table;
  } request{name, length, cr.euid, cr.egid, &cr, false};
  auto run = [](void* arg) -> int {
    auto& r = *static_cast<Request*>(arg);
    if (r.private_table) {
      close(0);
      shm::clear_tid_cache();
    }
    int path = open(r.path, O_PATH | O_CLOEXEC);
    if (path < 0) return errno;
    char link[64];
    path::format_proc_self_fd(link, sizeof link, path);
    shm::Hold mode_guard(*g_open_mode_lock);
    int error = write_denied(link, -1, r.uid, r.gid, *r.cred);
    if (!error && truncate(link, r.length)) error = errno;
    close(path);
    return error;
  };
  int error = run(&request);
  if (error == EMFILE) {
    // Pathname truncation needs no free caller slot. Borrow one in
    // a private file table without dropping the caller's record locks.
    request.private_table = true;
    alignas(16) char stack[16384];
    int pid = proc::clone_helper(run, stack + sizeof stack, CLONE_VM | CLONE_VFORK, &request);
    shm::clear_tid_cache();
    if (pid < 0) return host(-1);
    int status, result;
    do result = proc::wait_helper(pid, &status); while (result < 0 && errno == EINTR);
    if (result < 0) return host(-1);
    error = WIFEXITED(status) ? WEXITSTATUS(status) : EIO;
  }
  return error ? Sys::fail(d::err(error)) : Sys::ok();
}

bool is_open_receiver(int fd) {
  if (fd < fileport::kPrivate) return false;
  Hold hold(g_open_lock);
  if (fd == g_collector_fd || fd == g_clock_fd) return true;
  for (int pending : g_pending_opens)
    if (pending == fd) return true;
  return false;
}

bool synthetic_device(const char* host_path) {
  bool raw;
  uint32_t rdev;
  return !strcmp(host_path, torch::kDevice) || disk_node(host_path, &raw, &rdev, nullptr);
}

bool is_anonymous_pipe(int fd) { return anonymous_pipe(fd); }

namespace {

bool parse_uuid_36(const std::string& s, uint8_t out[16]) {
  if (s.size() != 36 || s[8] != '-' || s[13] != '-' || s[18] != '-' || s[23] != '-') return false;
  auto hex = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  size_t si = 0;
  for (size_t i = 0; i < 16; ++i) {
    if (s[si] == '-') ++si;
    int hi = hex(s[si++]), lo = hex(s[si++]);
    if (hi < 0 || lo < 0) return false;
    out[i] = static_cast<uint8_t>((hi << 4) | lo);
  }
  return true;
}

bool resolve_apfs_volume_uuid(const char* bsd, uint8_t out[16]) {
  if (!bsd || !bsd[0]) return false;
  std::string uuid_str;
  if (!iokit::apfs_volume(bsd, nullptr, &uuid_str)) return false;
  return parse_uuid_36(uuid_str, out);
}

}  // namespace

void init_status_lock() {
  g_status_lock = new (shm::alloc(sizeof(shm::Lock))) shm::Lock();
  g_open_mode_lock = new (shm::alloc(sizeof(shm::Lock))) shm::Lock();
  set_volume_uuid_resolver(resolve_apfs_volume_uuid);
}

Sys set_fd_nosigpipe(int fd, bool on) {
  auto update = [&] {
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0) return Sys::fail(d::err(errno));
    if (fcntl(fd, F_SETFL, on ? flags | O_NOATIME : flags & ~O_NOATIME) < 0)
      return Sys::fail(d::err(errno));
    return Sys::ok();
  };
  if (!g_status_lock) return update();
  shm::Hold hold(*g_status_lock);
  return update();
}

void reset_sync_after_fork(bool exec) {
  bsd_aio::reset();
  memobj::reset_lock_after_fork();
  vm::reset_reclaim_lock_after_fork();
  reset_volume_uuid_cache_after_fork();
  for (auto& s : g_ulock_stripes) {
    new (&s.lock) Lock();
    s.total.store(0, std::memory_order_relaxed);
    for (auto& w : s.slots) w = {0, 0};
  }
  new (&g_ulock_overflow_lock) Lock();
  g_ulock_overflow_total.store(0, std::memory_order_relaxed);
  for (auto& w : g_ulock_overflow) w = {0, 0};
  // A fork's child has none of the threads that waited. One may have been changing a list, so
  // the child leaves the entries alone. An exec has seen every other thread out of its call:
  // the lists are whole, no lock is held, and the entries serve the new image.
  for (auto& b : g_mutex_grants) {
    if (!exec) new (&b) MutexBucket();
    while (MutexGrant* g = b.used) {
      g->waiters = 0;
      g->grants = 0;
      mutex_release(b, g);
    }
  }
  for (auto& q : g_rw_queues) q = RwQueue{};
  new (&g_rw_lock) Lock();
}

void reset_fd_slots_after_fork() {
  for (auto& slot : fd_slots) new (&slot) Lock();
  for (auto& list : fd_watches) list = nullptr;  // other threads' stacks: gone
  for (auto& waits : g_waits) new (&waits) Waits();
}

void enter_wait(Wait& w) {
  Waits& waits = waits_at(w.fd);
  for (;;) {
    {
      Hold hold(waits.lock);
      // What is being closed or replaced right now is not waited on any more. The host gives the
      // number away before it lets a socket linger, so this is over as soon.
      const Waits::Change* change = waits.change;
      struct stat st;
      if (!change || change->fd != w.fd || fstat(w.fd, &st) != 0 || st.st_dev != change->dev ||
          st.st_ino != change->ino) {
        w.next = waits.list;
        waits.list = &w;
        return;
      }
    }
    const timespec nap{0, 50'000};
    nanosleep(&nap, nullptr);
  }
}

void leave_wait(Wait& w) {
  Waits& waits = waits_at(w.fd);
  Hold hold(waits.lock);
  Wait** at = &waits.list;
  while (*at != &w) at = &(*at)->next;
  *at = w.next;
}

Interrupted interrupted(Wait& w) {
  for (;;) {
    {
      Hold hold(waits_at(w.fd).lock);
      if (!w.ended) {
        // A signal of the guest's own is handled once the call has returned.
        ThreadHost* th = current_thread();
        if (!w.spared || thread_ending() || (th && guest_signal_has_pending(th))) return Interrupted::ByOther;
        w.spared = false;
        return Interrupted::GoOn;
      }
      if (w.gone) return Interrupted::Gone;
      w.out = true;
    }
    const timespec nap{0, 50'000};
    nanosleep(&nap, nullptr);
  }
}

int close_guest_slot(int fd) {
  if (gpu::is_host_pidfd(fd)) { errno = EBADF; return -1; }
  EndedCalls guard(fd);
  fd_replaced(fd);
  guard.replaced();
  const uint64_t gen = exec_fd_gen(fd);
  int result = change_fd(fd, [&] { return close(fd); });
  if (result == 0 && gen) forget_exec_fd(fd, gen);
  return result;
}

int replace_guest_slot(int from, int to, int flags) {
  if (gpu::is_host_pidfd(from) || gpu::is_host_pidfd(to)) { errno = EBADF; return -1; }
  EndedCalls guard(to, from);
  if (guard.no_source()) { errno = EBADF; return -1; }
  if (!flags) {
    const uint64_t gen = from != to ? exec_fd_gen(to) : 0;
    int result = change_fd(to, [&] { return dup2(from, to); });
    if (result >= 0 && from != to) {
      fd_replaced(to);
      guard.replaced();
      if (gen) forget_exec_fd(to, gen);
    }
    return result;
  }
  // The slot stripe serializes replacements of this destination. Keep
  // fork and unrelated registrations free to proceed during SO_LINGER.
  {
    Hold hold(g_pipe_exec_lock);
    g_pending_pipe_dups.push_back(to);
  }
  int result = change_fd(to, [&] { return dup3(from, to, flags); });
  if (result >= 0) {
    fd_replaced(to);
    guard.replaced();
  }
  {
    Hold hold(g_pipe_exec_lock);
    std::erase(g_pending_pipe_dups, to);
    note_exec_pipe(result);
  }
  return result;
}

int replace_matching_slot(int source, int target, dev_t old_dev, ino_t old_ino) {
  if (target < 0 || gpu::is_host_pidfd(target)) { errno = EBADF; return -1; }
  Hold guard(fd_slot(target));
  Hold hold(g_pipe_exec_lock);
  int flags = fcntl(target, F_GETFD);
  struct stat current{};
  if (flags < 0 || fstat(target, &current) != 0 ||
      current.st_dev != old_dev || current.st_ino != old_ino) {
    errno = EBADF;
    return -1;
  }
  auto it = g_exec_pipes.find(target);
  const bool was_tracked = it != g_exec_pipes.end() &&
                           it->second.dev == old_dev && it->second.ino == old_ino;
  if (dup3(source, target, (flags & FD_CLOEXEC) ? O_CLOEXEC : 0) < 0) return -1;
  fd_replaced(target);
  if ((flags & FD_CLOEXEC) && was_tracked) note_exec_pipe(target);
  else if (was_tracked) erase_exec_pipe_locked(target);
  return 0;
}

int guest_pipe2(int* fds, int flags) {
  if (!(flags & O_CLOEXEC)) return pipe2(fds, flags);
  Hold hold(g_pipe_exec_lock);
  if (pipe2(fds, flags)) return -1;
  note_exec_pipe(fds[0]);
  note_exec_pipe(fds[1]);
  return 0;
}

void begin_in_flight_cloexec() {
  g_in_flight_cloexec_opens.fetch_add(1, std::memory_order_acq_rel);
}

void end_in_flight_cloexec() {
  g_in_flight_cloexec_opens.fetch_sub(1, std::memory_order_release);
}

void record_exec_cloexec(int fd) {
  Hold hold(g_pipe_exec_lock);
  note_exec_pipe(fd);
}

void forget_exec_fd(int fd, uint64_t gen) {
  if (!maybe_exec_fd(fd)) return;
  Hold hold(g_pipe_exec_lock);
  auto it = g_exec_pipes.find(fd);
  if (it != g_exec_pipes.end() && (!gen || it->second.gen == gen)) {
    g_exec_pipes.erase(it);
    if (fd < kExecFdBits) set_exec_fd_bit(fd, false);
    else g_exec_high_fds.fetch_sub(1, std::memory_order_release);
  }
}

bool is_internal_exec_fd(int fd) {
  return fd == kLogFd || proc::is_image_fd(fd) || fileport::is_internal_fd(fd) ||
         kevent::is_internal_fd(fd) || wifi::is_internal_fd(fd) || gpu::is_internal_fd(fd) ||
         torch::is_internal_fd(fd) || hostlink::is_internal_fd(fd) ||
         is_open_receiver(fd) || net_is_internal_fd(fd);
}

void reconcile_exec_fd(int fd) {
  if (fd < 0) return;
  int fl = fcntl(fd, F_GETFD);
  if (fl < 0 || !(fl & FD_CLOEXEC) || is_internal_exec_fd(fd)) return;
  Hold hold(g_pipe_exec_lock);
  note_exec_pipe(fd);
}

void reconcile_exec_fds_fallback() {
  struct rlimit rl{};
  rlim_t limit = fileport::kOpenFiles;
  if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY)
    limit = std::min<rlim_t>(rl.rlim_cur, 1048576);
  for (int fd = 0; fd < static_cast<int>(limit); ++fd) reconcile_exec_fd(fd);
}

void reconcile_exec_fds_after_fork() {
  if (!g_fork_had_in_flight_cloexec) return;
  g_fork_had_in_flight_cloexec = false;
  int dir;
  do {
    dir = open("/proc/self/fd", O_DIRECTORY | O_RDONLY | O_CLOEXEC);
  } while (dir < 0 && errno == EINTR);
  if (dir < 0) {
    reconcile_exec_fds_fallback();
    return;
  }
  alignas(dirent) char entries[4096];
  bool failed = false;
  for (;;) {
    long len = syscall(SYS_getdents64, dir, entries, sizeof entries);
    if (len < 0) {
      if (errno == EINTR) continue;
      failed = true;
      break;
    }
    if (len == 0) break;
    for (long pos = 0; pos < len;) {
      auto* e = reinterpret_cast<dirent*>(entries + pos);
      if (e->d_reclen == 0) {
        failed = true;
        break;
      }
      pos += e->d_reclen;
      if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
      int fd = atoi(e->d_name);
      if (fd == dir) continue;
      reconcile_exec_fd(fd);
    }
    if (failed) break;
  }
  close(dir);
  if (failed) reconcile_exec_fds_fallback();
}

int open_file_list() {
  int dir;
  do dir = open("/proc/self/fd", O_DIRECTORY | O_RDONLY | O_CLOEXEC);
  while (dir < 0 && errno == EINTR);
  if (dir < 0) return -1;
  const int spare = fcntl(dir, F_DUPFD_CLOEXEC, 0);
  close(spare < 0 ? dir : spare);
  return spare < 0 ? -1 : dir;
}

bool close_all_files(int dir) {
  alignas(dirent) char entries[4096];
  long len;
  while ((len = syscall(SYS_getdents64, dir, entries, sizeof entries)) > 0 || (len < 0 && errno == EINTR)) {
    for (long pos = 0; pos < len;) {
      auto* e = reinterpret_cast<dirent*>(entries + pos);
      pos += e->d_reclen;
      const int fd = atoi(e->d_name);
      if (e->d_name[0] == '.' || fd == dir) continue;
      // The host does not wait for a socket that lingers at a process's end, as it does in close.
      struct linger l{};
      socklen_t size = sizeof l;
      if (!getsockopt(fd, SOL_SOCKET, SO_LINGER, &l, &size) && l.l_onoff && l.l_linger > 0) {
        close(dir);
        return false;
      }
      close(fd);
    }
  }
  close(dir);
  return len == 0;
}

void init_locked_files() { g_locked_files = shm::make<std::atomic<uint32_t>>(2 * kLockedWords); }

void note_description_lock(int fd) {
  const int bit = locked_bit(fd);
  if (bit < 0 || !g_locked_files) return;
  const uint32_t mask = 1u << (bit % 32);
  std::atomic<uint32_t>& waited = g_locked_files[kLockedWords + bit / 32];
  if (waited.load() & mask) return;
  // The first of this file: a process that left before may still have it mapped in the host. Another
  // caller meanwhile waits as well.
  g_locked_files[bit / 32].fetch_or(mask);
  proc::wait_for_leaving();
  waited.fetch_or(mask);
}

void forget_mapped_files() { g_mapped_count.store(0); }

bool may_hold_mapped_lock() {
  const uint32_t n = g_mapped_count.load();
  if (n > kMappedFiles) return true;
  for (uint32_t i = 0; i < n; ++i)
    if (ever_locked(g_mapped_files[i].load())) return true;
  return false;
}

void close_exec_pipes() {
  // The only surviving guest thread, after spawn actions and queue reset.
  auto tracked = std::move(g_exec_pipes);
  g_exec_pipes.clear();
  clear_exec_fd_bits();
  for (const auto& [fd, entry] : tracked) {
    struct stat st;
    if (is_internal_exec_fd(fd) || fstat(fd, &st) || st.st_dev != entry.dev || st.st_ino != entry.ino)
      continue;
    int flags = fcntl(fd, F_GETFD);
    if (flags >= 0 && (flags & FD_CLOEXEC)) {
      int lo = net_lo_closing(fd);
      net_fd_closed(fd);
      fsevents::forget(fd);
      dev_synth_drop(fd);
      close_guest_slot(fd);
      net_lo_closed(lo);
    }
  }
  // Left by threads that exec ended in a wait. An open counted in g_opening refuses the exec.
  Hold hold(g_open_lock);
  for (int fd : g_pending_opens) close(fd);
  g_pending_opens.clear();
}

namespace {

Sys psynch_mutexwait(uint64_t m) {
  MutexBucket& b = mutex_bucket(m);
  MutexGrant* g;
  Sys r = Sys::ok(0);
  bool pass_on = false;
  {
    Hold hold(b.lock);
    g = mutex_grant(b, m);
    if (!g) return Sys::fail(d::ENOMEM_);
    ++g->waiters;
    while (true) {
      if (thread_ending()) {  // takes nothing; the wake it may have had is another waiter's
        r = Sys::fail(d::EINTR_);
        pass_on = g->grants.load() && g->waiters > 1;
        break;
      }
      if (g->grants.load()) {
        g->grants.fetch_sub(1);
        break;
      }
      b.lock.unlock();
      {
        threads::BlockingGuard bg;
        syscall(SYS_futex, &g->grants, FUTEX_WAIT_PRIVATE, 0, nullptr, nullptr, 0);
      }
      b.lock.lock();
    }
    --g->waiters;
    mutex_release(b, g);
  }
  if (pass_on) syscall(SYS_futex, &g->grants, FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
  return r;
}

Sys psynch_mutexdrop(uint64_t m) {
  MutexBucket& b = mutex_bucket(m);
  MutexGrant* g;
  bool wake;
  {
    Hold hold(b.lock);
    g = mutex_grant(b, m);
    if (!g) return Sys::fail(d::ENOMEM_);
    g->grants.fetch_add(1);
    wake = g->waiters != 0;
  }
  // Not under the lock, which the woken waiter takes first. The entry is never freed.
  if (wake) syscall(SYS_futex, &g->grants, FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
  return Sys::ok(0);
}

int32_t ulock_waiter_count(uint64_t addr) {
  UlockStripe& s = ulock_stripe(addr);
  if (s.total.load(std::memory_order_acquire) == 0) return 0;
  Hold h(s.lock);
  for (const auto& w : s.slots)
    if (w.n > 0 && w.addr == addr) return w.n;
  if (g_ulock_overflow_total.load(std::memory_order_acquire) > 0) {
    Hold oh(g_ulock_overflow_lock);
    for (const auto& w : g_ulock_overflow)
      if (w.n > 0 && w.addr == addr) return w.n;
  }
  return 0;
}

void ulock_waiter_enter(uint64_t addr) {
  UlockStripe& s = ulock_stripe(addr);
  Hold h(s.lock);
  int free_slot = -1;
  for (size_t i = 0; i < kUlockStripeSlots; ++i) {
    if (s.slots[i].n > 0 && s.slots[i].addr == addr) {
      ++s.slots[i].n;
      s.total.fetch_add(1, std::memory_order_seq_cst);
      return;
    }
    if (free_slot < 0 && s.slots[i].n == 0) free_slot = static_cast<int>(i);
  }
  // If overflow entries exist, check whether addr already lives in overflow so we never
  // split one address's waiters across both the stripe and the overflow table.
  if (free_slot < 0 || g_ulock_overflow_total.load(std::memory_order_acquire) > 0) {
    Hold oh(g_ulock_overflow_lock);
    int ov_free = -1;
    for (size_t i = 0; i < kUlockOverflowSlots; ++i) {
      if (g_ulock_overflow[i].n > 0 && g_ulock_overflow[i].addr == addr) {
        ++g_ulock_overflow[i].n;
        g_ulock_overflow_total.fetch_add(1, std::memory_order_release);
        s.total.fetch_add(1, std::memory_order_seq_cst);
        return;
      }
      if (ov_free < 0 && g_ulock_overflow[i].n == 0) ov_free = static_cast<int>(i);
    }
    if (free_slot < 0) {
      if (ov_free >= 0) {
        g_ulock_overflow[ov_free] = {addr, 1};
        g_ulock_overflow_total.fetch_add(1, std::memory_order_release);
      }
      s.total.fetch_add(1, std::memory_order_seq_cst);
      return;
    }
  }
  s.slots[free_slot] = {addr, 1};
  s.total.fetch_add(1, std::memory_order_seq_cst);
}

// Leaves and returns the waiters that remain on this exact address.
int32_t ulock_waiter_leave(uint64_t addr) {
  UlockStripe& s = ulock_stripe(addr);
  Hold h(s.lock);
  for (auto& w : s.slots)
    if (w.n > 0 && w.addr == addr) {
      int32_t left = --w.n;
      s.total.fetch_sub(1, std::memory_order_acq_rel);
      return left;
    }
  int32_t left = 0;
  if (g_ulock_overflow_total.load(std::memory_order_acquire) > 0) {
    Hold oh(g_ulock_overflow_lock);
    for (auto& w : g_ulock_overflow)
      if (w.n > 0 && w.addr == addr) {
        left = --w.n;
        g_ulock_overflow_total.fetch_sub(1, std::memory_order_acq_rel);
        break;
      }
  }
  s.total.fetch_sub(1, std::memory_order_acq_rel);
  return left;
}

// Whether the unfair lock at addr still has the word `value`, and that names no thread of this task.
// The word is its holder's thread port, whose two low bits are the lock's flags.
bool ulock_owner_gone(uint64_t addr, uint32_t value) {
  const uint32_t owner = value | 3;
  // A thread may have dropped the right to its own port, and hold the lock under that name yet.
  if (ipc::kobject_key(owner, mig::Kobj::kThread) || live_thread_named(owner)) return false;
  uint64_t now = 0;
  if (idroid_guest_load_acq(reinterpret_cast<const void*>(addr), &now, 4) != 0 || static_cast<uint32_t>(now) != value)
    return false;
  logf("ikernel: the lock at %#llx is held by no thread (%#x)", static_cast<unsigned long long>(addr), value);
  return true;
}

Sys do_ulock_wait(ThreadHost* th, uint32_t op, uint64_t addr, uint64_t value, uint64_t timeout_ns) {
  uint32_t type = op & 0xFF;
  bool shared = ulock_shared(type);
  bool is64 = ulock_64(type);
  bool unfair = type == 2 || type == 4;
  if (!vm::range_in_guest(addr, is64 ? 8 : 4)) return ulock_result(op, d::EFAULT_);
  if (addr & 3) return ulock_result(op, d::EINVAL_);
  // Early value check before waiter registration, BlockingGuard, or SYS_futex (matching
  // XNU's early copyin mismatch check in sys_ulock_wait2): contended short unfair locks
  // (such as libobjc's runtimeLock during app launch) frequently unlock before the waiter
  // enters the kernel. Avoiding waiter_enter also prevents transient EAGAIN callers from
  // inflating remaining-waiter counts and triggering spurious ulock_wake traps.
  if (is64) {
    uint64_t cur = 0;
    if (!copy_in(&cur, addr, 8)) return ulock_result(op, d::EFAULT_);
    if (cur != value) return ulock_result(op, 0);
  } else {
    uint64_t cur64 = 0;
    if (idroid_guest_load_acq(reinterpret_cast<const void*>(addr), &cur64, 4) != 0)
      return ulock_result(op, d::EFAULT_);
    if (static_cast<uint32_t>(cur64) != static_cast<uint32_t>(value)) {
      uint64_t left = type == 2 ? static_cast<uint64_t>(ulock_waiter_count(addr)) : 1;
      return unfair ? Sys::ok(left) : ulock_result(op, 0);
    }
  }
  struct timespec ts, *tp = nullptr;
  if (timeout_ns) {
    ts.tv_sec = static_cast<time_t>(timeout_ns / 1000000000ull);
    ts.tv_nsec = static_cast<long>(timeout_ns % 1000000000ull);
    tp = &ts;
  }
  // Unfair locks report the waiters that remain (process-private ones are counted here;
  // a shared one across processes reports one, which costs at most a needless wake).
  if (type == 2) ulock_waiter_enter(addr);
  int err = 0;
  bool did_futex = true;
  if (type == 2) {
    // Re-check after seq_cst publication in ulock_waiter_enter so a concurrent unlocker
    // that skipped FUTEX_WAKE upon seeing total == 0 cannot cause a lost wakeup.
    uint64_t cur64 = 0;
    if (idroid_guest_load_acq(reinterpret_cast<const void*>(addr), &cur64, 4) != 0) {
      ulock_waiter_leave(addr);
      return ulock_result(op, d::EFAULT_);
    }
    if (static_cast<uint32_t>(cur64) != static_cast<uint32_t>(value)) {
      did_futex = false;
      err = EAGAIN;
    }
  }
  if (did_futex && (op & pthread_cancel::kUlfWaitCancelPoint) && th &&
      pthread_cancel::should_cancel_active(&th->cancel_flags)) {
    did_futex = false;
    err = EINTR;
  }
  if (did_futex) {
    threads::BlockingGuard bg;
    const int fop = shared ? FUTEX_WAIT : FUTEX_WAIT_PRIVATE;
    const auto wait = [&](const struct timespec* limit) {
      long r = pthread_cancel::use_cancel_syscall()
                   ? pthread_cancel::raw_or_cancel(SYS_futex, static_cast<long>(addr), fop,
                                                   static_cast<long>(static_cast<uint32_t>(value)),
                                                   reinterpret_cast<long>(limit), 0, 0)
                   : syscall(SYS_futex, addr, fop, static_cast<uint32_t>(value), limit, 0, 0);
      return r < 0 ? errno : 0;
    };
    if (type == 2 && !tp) {
      // XNU answers EOWNERDEAD where the word names no thread of the task: the program ends ("os_unfair_lock
      // is corrupt") and launchd starts it again, where it would wait here for ever, and with it whoever
      // waits for its answer. The look takes the IPC lock, so only a wait that has lasted this long has one.
      constexpr struct timespec kLook{1, 0};
      err = wait(&kLook);
      if (err == ETIMEDOUT) err = ulock_owner_gone(addr, static_cast<uint32_t>(value)) ? EOWNERDEAD : wait(nullptr);
    } else {
      err = wait(tp);
    }
  }
  uint64_t left = type == 2 ? static_cast<uint64_t>(ulock_waiter_leave(addr)) : 1;
  if (err == ETIMEDOUT) return ulock_result(op, d::ETIMEDOUT_);
  if (err == EINTR) return ulock_result(op, d::EINTR_);
  if (err && err != EAGAIN) return ulock_result(op, d::err(err));
  return unfair ? Sys::ok(left) : ulock_result(op, 0);  // EAGAIN: the value changed
}

Sys do_ulock_wake(uint32_t op, uint64_t addr) {
  uint32_t type = op & 0xFF;
  bool shared = ulock_shared(type);
  bool all = op & 0x100;  // ULF_WAKE_ALL
  if (type == 2) {
    if (!vm::range_in_guest(addr, 4)) return ulock_result(op, d::EFAULT_);
    if (addr & 3) return ulock_result(op, d::EINVAL_);
    // Pairs with waiter's seq_cst fetch_add before load_acq(*addr): the guest has already
    // stored the unlocked word before trapping into ulock_wake.
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (ulock_stripe(addr).total.load(std::memory_order_relaxed) == 0)
      return ulock_result(op, d::ENOENT_);
  }
  long r = syscall(SYS_futex, addr, shared ? FUTEX_WAKE : FUTEX_WAKE_PRIVATE, all ? 0x7fffffff : 1, 0, 0, 0);
  if (r < 0) return ulock_result(op, d::err(errno));
  if (r == 0) return ulock_result(op, d::ENOENT_);
  return ulock_result(op, 0);
}

[[noreturn]] void do_exit(int status) {
  ILOG(kTrap, "exit(%d)", status);
  const int32_t pid = proc::self_pid();
  proc::on_exit(status << 8);
  proc::leave(pid);
  _exit(status);
}

// The eventlink traps answer as libsystem_kernel unpacks them: the count in the low 56
// bits, the kern_return_t in the high 8 (and never an errno).
Sys eventlink_result(uint64_t kr, uint64_t count) {
  return Sys::ok(kr << 56 | (count & 0x00FFFFFFFFFFFFFFull));
}

// (port, wait count, [signal count,] deadline, clock id, option): a deadline in mach
// absolute time, 0 for none; MELSW_OPTION_NO_WAIT (1) does not wait at all.
Sys eventlink_wait_trap(const uint64_t* a, bool signal) {
  const uint64_t deadline = a[signal ? 3 : 2], option = a[signal ? 5 : 4];
  int64_t timeout_ns = -1;
  if (option & 1) {
    timeout_ns = 0;
  } else if (deadline) {
    const uint64_t now = commpage::absolute_time();
    if (deadline <= now) {
      timeout_ns = 0;
    } else {
      const unsigned __int128 ns = static_cast<unsigned __int128>(deadline - now) * commpage::kTimebaseNumer /
                                   commpage::kTimebaseDenom;
      timeout_ns = ns > INT64_MAX ? -1 : static_cast<int64_t>(ns);
    }
  }
  uint64_t count = a[1];
  uint64_t kr = ipc::eventlink_wait(static_cast<uint32_t>(a[0]), &count, signal, timeout_ns);
  return eventlink_result(kr, count);
}

}  // namespace

static bool is_loopback_addr(const sockaddr_storage& ss) {
  if (ss.ss_family == AF_INET)
    return (ntohl(reinterpret_cast<const sockaddr_in&>(ss).sin_addr.s_addr) >> 24) == 127;
  if (ss.ss_family == AF_INET6) {
    const in6_addr& a6 = reinterpret_cast<const sockaddr_in6&>(ss).sin6_addr;
    static constexpr uint8_t kV6Lo[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    static constexpr uint8_t kV4Map[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
    return memcmp(a6.s6_addr, kV6Lo, 16) == 0 ||
           (memcmp(a6.s6_addr, kV4Map, 12) == 0 && a6.s6_addr[12] == 127);
  }
  return false;
}

static bool is_loopback_darwin_addr(uint64_t addr, uint64_t len) {
  uint8_t p[28];
  const size_t need = len < sizeof p ? static_cast<size_t>(len) : sizeof p;
  if (!addr || len < 8 || !copy_in(p, addr, need)) return false;
  uint8_t af = p[1];
  if (af == 2 /*AF_INET*/ && len >= 8) return p[4] == 127;
  if (af == 30 /*Darwin AF_INET6*/ && len >= 24) {
    static constexpr uint8_t kV6Lo[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    static constexpr uint8_t kV4Map[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
    return memcmp(p + 8, kV6Lo, 16) == 0 || (memcmp(p + 8, kV4Map, 12) == 0 && p[20] == 127);
  }
  return false;
}

// Darwin backpatches a file even when opened for append. Linux pwrite and
// pwritev append instead. Never clear O_APPEND on a shared description, even
// briefly: a concurrent write through a dup must still go to EOF.
static ssize_t positioned_writev(int fd, const iovec* vec, int count, off_t offset) {
  // pwritev2 assigns a special meaning to -1 (use and advance the cursor).
  if (offset < 0) return pwritev(fd, vec, count, offset);
  constexpr int no_append = 0x20;  // RWF_NOAPPEND, Linux uapi linux/fs.h
  ssize_t n = syscall(SYS_pwritev2, fd, vec, count, offset, 0, no_append);
  if (n >= 0 || (errno != EOPNOTSUPP && errno != ENOSYS)) return n;

  // Older Android kernels lack RWF_NOAPPEND. Only reopen writable regular
  // files, in a private fd table so closing the temporary descriptor cannot
  // release the guest's POSIX locks. Like map_reopened, keep the source stable.
  Hold slot(fd_slot(fd));
  int flags = fcntl(fd, F_GETFL);
  struct stat st;
  if (flags < 0 || !(flags & O_APPEND) || (flags & O_ACCMODE) == O_RDONLY ||
      (flags & O_PATH) || fstat(fd, &st) || !S_ISREG(st.st_mode))
    return pwritev(fd, vec, count, offset);

  struct Request {
    int source, mode;
    const iovec* vec;
    int count;
    off_t offset;
    ssize_t result;
    char path[64];
  } request{fd, O_WRONLY | (flags & (O_SYNC | O_DIRECT)), vec, count, offset, -1, {}};
  path::format_proc_self_fd(request.path, sizeof request.path, fd);
  auto run = [](void* arg) -> int {
    auto& r = *static_cast<Request*>(arg);
    close(r.source == 0 ? 1 : 0);
    int tmp = open(r.path, r.mode | O_CLOEXEC);
    if (tmp < 0) return errno;
    r.result = pwritev(tmp, r.vec, r.count, r.offset);
    return r.result < 0 ? errno : 0;
  };
  alignas(16) char stack[16384];
  int pid = proc::clone_helper(run, stack + sizeof stack, CLONE_VM | CLONE_VFORK, &request);
  if (pid < 0) return -1;
  int status, waited;
  do waited = proc::wait_helper(pid, &status); while (waited < 0 && errno == EINTR);
  if (waited < 0) return -1;
  if (request.result < 0) errno = WIFEXITED(status) ? WEXITSTATUS(status) : EIO;
  return request.result;
}

static ssize_t positioned_write(int fd, void* buf, size_t len, off_t offset) {
  const iovec vec{buf, len};
  return positioned_writev(fd, &vec, 1, offset);
}

// Count successful guest file I/O (virtual disk) and IPv4/IPv6 socket transfers,
// excluding pipes, Mach traffic and host-side bookkeeping. TCP packet counts are
// estimated from byte lengths using a 1460-byte MSS; loopback transfers are charged
// to lo0 rather than en0.
static Sys transfer(int fd, bool write, Sys result, uint64_t darwin_peer = 0, uint64_t darwin_peer_len = 0) {
  if (result.err || !result.v0 || !identity::mac()) return result;
  struct stat st{};
  if (fstat(fd, &st)) return result;
  if (S_ISREG(st.st_mode)) {
    auto& t = proc::transfers();
    (write ? t.writes : t.reads).fetch_add(1, std::memory_order_relaxed);
    (write ? t.written_bytes : t.read_bytes).fetch_add(result.v0, std::memory_order_relaxed);
  } else if (S_ISSOCK(st.st_mode)) {
    int domain = 0, type = 0;
    socklen_t len = sizeof domain;
    if (!getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &domain, &len) && (domain == AF_INET || domain == AF_INET6)) {
      len = sizeof type;
      bool is_tcp = getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &len) == 0 && type == SOCK_STREAM;
      bool is_lo = is_loopback_darwin_addr(darwin_peer, darwin_peer_len);
      if (!is_lo) {
        sockaddr_storage ss{};
        socklen_t slen = sizeof ss;
        if (getpeername(fd, reinterpret_cast<sockaddr*>(&ss), &slen) == 0) {
          is_lo = is_loopback_addr(ss);
        } else {
          slen = sizeof ss;
          if (getsockname(fd, reinterpret_cast<sockaddr*>(&ss), &slen) == 0) is_lo = is_loopback_addr(ss);
        }
      }
      uint64_t pkts = is_tcp ? (result.v0 + 1459) / 1460 : 1;
      if (!pkts) pkts = 1;
      proc::record_net(is_tcp, write, is_lo, result.v0, pkts);
    }
  }
  return result;
}

// Runs a step that does not block while neither of the two numbers can be closed or
// replaced, and fails it with EBADF when one already was.
template <class Step>
ssize_t unreplaced(const FdWatch& a, const FdWatch& b, Step step) {
  Lock* x = &fd_slot(a.fd);
  Lock* y = &fd_slot(b.fd);
  if (y < x) std::swap(x, y);
  Hold first(*x);
  std::optional<Hold> second;
  if (y != x) second.emplace(*y);
  if (a.replaced || b.replaced) {
    errno = EBADF;
    return -1;
  }
  return step();
}

struct SendFile {
  Ctx& c;
  const WatchedFd &in, &out;
  bool may_block;
  int64_t timeout_ms;  // SO_SNDTIMEO of each wait for room; 0: none
  off_t sent = 0;      // headers, file data and trailers
};

static int64_t monotonic_ms() {
  timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

// Sends all of `iov`, waiting for room as a blocking socket's writer does; returns a Darwin
// errno. No send blocks: the wait is guest_masked_poll's, which a signal's handler cannot
// slip past between the check and the sleep. It is taken in slices, for a signal that another
// host thread received.
static int sendfile_push(SendFile& f, iovec* iov, int count) {
  constexpr int64_t kSliceMs = 100;
  int64_t deadline = 0;
  while (true) {
    // exec and thread_terminate: a transfer that never has to wait must stop for them too.
    if (thread_ending()) return d::EINTR_;
    while (count && !iov->iov_len) ++iov, --count;
    if (!count) return 0;
    msghdr message{};
    message.msg_iov = iov;
    message.msg_iovlen = static_cast<size_t>(count);
    ssize_t put = unreplaced(f.in, f.out, [&] { return sendmsg(f.out.fd, &message, MSG_NOSIGNAL | MSG_DONTWAIT); });
    if (put >= 0) {
      f.sent += put;
      deadline = 0;
      for (size_t left = put; left;) {
        const size_t part = std::min(left, iov->iov_len);
        iov->iov_base = static_cast<uint8_t*>(iov->iov_base) + part;
        iov->iov_len -= part;
        left -= part;
        if (!iov->iov_len) ++iov, --count;
      }
      continue;
    }
    if (errno == EINTR) continue;
    if (errno != EAGAIN || !f.may_block) return d::err(errno);
    int64_t slice = kSliceMs;
    if (f.timeout_ms) {
      const int64_t now = monotonic_ms();
      if (!deadline) deadline = now + f.timeout_ms;
      if (now >= deadline) return d::EAGAIN_;
      slice = std::min(slice, deadline - now);
    }
    pollfd room{f.out.fd, POLLOUT, 0};
    const uint32_t mask = f.c.th ? f.c.th->guest_sigmask : 0;
    if (guest_masked_poll(f.c.th, mask, &room, 1, static_cast<int>(slice)) < 0) {
      if (errno != EINTR) return d::err(errno);
      if (thread_ending() || (f.c.th && guest_signal_has_pending(f.c.th))) return d::EINTR_;
    }
  }
}

// Copy and validate a guest iovec array into host storage before passing it to host I/O.
// Returns 0 on success, or a Darwin errno (EINVAL_ / EFAULT_).
static int copy_guest_iovecs(uint64_t addr, int count, iovec* out, int max_count) {
  if (count <= 0 || count > max_count) return d::EINVAL_;
  if (!copy_in(out, addr, static_cast<size_t>(count) * sizeof(iovec))) return d::EFAULT_;
  for (int i = 0; i < count; ++i) {
    uint64_t base = reinterpret_cast<uint64_t>(out[i].iov_base);
    if (out[i].iov_len && !vm::range_in_guest(base, out[i].iov_len)) return d::EFAULT_;
  }
  return 0;
}

// sendfile(2)'s headers or trailers. As XNU's writev, no vectors is an error.
static int sendfile_vectors(SendFile& f, uint64_t addr, int count) {
  if (count <= 0 || count > 1024) return d::EINVAL_;
  std::vector<iovec> iov(count);
  if (int e = copy_guest_iovecs(addr, count, iov.data(), 1024)) return e;
  return sendfile_push(f, iov.data(), count);
}

// sendfile(fd, s, offset, off_t* nbytes, struct sf_hdtr*, flags): the checks and their order
// are XNU's. As a limit, *nbytes (0: up to the end of the file) counts the headers and not
// the trailers. `sent` is what the caller puts back there, on success and on failure, and
// counts both. The file is read with pread, so its own offset stays. XNU holds both files
// for the call; here a close or dup2 onto either number ends it with EBADF.
static Sys send_file(Ctx& c, const uint64_t* a, off_t& sent) {
  WatchedFd in(static_cast<int>(a[0])), out(static_cast<int>(a[1]));
  const off_t offset = static_cast<off_t>(a[2]);
  struct stat st{};
  if (fstat(in.fd, &st)) return Sys::fail(d::err(errno));
  // Sockets and pipes are no files at all; then the access mode, then the kind of file.
  if (S_ISSOCK(st.st_mode) || (S_ISFIFO(st.st_mode) && anonymous_pipe(in.fd)))
    return Sys::fail(d::ENOTSUP_);
  if ((fcntl(in.fd, F_GETFL) & O_ACCMODE) == O_WRONLY) return Sys::fail(d::EBADF_);
  if (!S_ISREG(st.st_mode) || fd_is_disk(in.fd, &st)) return Sys::fail(d::ENOTSUP_);
  if (out.fd >= fileport::kPrivate && (is_open_receiver(out.fd) || gpu::is_host_pidfd(out.fd)))
    return Sys::fail(d::EBADF_);
  int type = 0;
  socklen_t type_len = sizeof type;
  if (getsockopt(out.fd, SOL_SOCKET, SO_TYPE, &type, &type_len)) return Sys::fail(d::err(errno));
  if (type != SOCK_STREAM) return Sys::fail(d::EINVAL_);
  sockaddr_storage peer;
  socklen_t peer_len = sizeof peer;
  if (getpeername(out.fd, reinterpret_cast<sockaddr*>(&peer), &peer_len)) return Sys::fail(d::err(errno));
  if (offset < 0 || !a[3] || static_cast<int>(a[5])) return Sys::fail(d::EINVAL_);
  if (g_carplay && stale_carplay_socket(out.fd)) return Sys::fail(d::err(ENETUNREACH));
  off_t nbytes = 0;
  if (!copy_in(&nbytes, a[3], sizeof nbytes)) return Sys::fail(d::EFAULT_);
  struct {  // <sys/socket.h>'s struct sf_hdtr
    uint64_t headers;
    int32_t hdr_cnt, pad0;
    uint64_t trailers;
    int32_t trl_cnt, pad1;
  } hdtr{};
  static_assert(sizeof hdtr == 32);
  if (a[4] && !copy_in(&hdtr, a[4], sizeof hdtr)) return Sys::fail(d::EFAULT_);

  timeval timeout{};
  socklen_t timeout_len = sizeof timeout;
  getsockopt(out.fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, &timeout_len);
  SendFile f{c, in, out, !(fcntl(out.fd, F_GETFL) & O_NONBLOCK),
             timeout.tv_sec * 1000 + (timeout.tv_usec + 999) / 1000};
  int err = hdtr.headers ? sendfile_vectors(f, hdtr.headers, hdtr.hdr_cnt) : 0;

  off_t done = 0;
  if (!err) {
    off_t left = st.st_size - offset;
    if (nbytes) left = std::min(left, nbytes > f.sent ? nbytes - f.sent : 0);
    std::vector<uint8_t> buf(left > 0 ? std::min<off_t>(left, 64 * 1024) : 0);
    while (done < left && !err) {
      const size_t want = std::min<off_t>(left - done, buf.size());
      ssize_t got = unreplaced(in, out, [&] { return pread(in.fd, buf.data(), want, offset + done); });
      if (got <= 0) {  // 0: the file got shorter
        if (got < 0) err = d::err(errno);
        break;
      }
      iovec data{buf.data(), static_cast<size_t>(got)};
      const off_t before = f.sent;
      err = sendfile_push(f, &data, 1);
      done += f.sent - before;
    }
  }

  if (!err && hdtr.trailers) {
    const off_t before = f.sent;
    err = sendfile_vectors(f, hdtr.trailers, hdtr.trl_cnt);
    // As XNU's writev: a part that went before a signal or a timeout is success.
    if ((err == d::EINTR_ || err == d::EAGAIN_) && f.sent > before && !thread_ending()) err = 0;
  }

  sent = f.sent;
  if (done) transfer(in.fd, false, Sys::ok(static_cast<uint64_t>(done)));
  if (sent) transfer(out.fd, true, Sys::ok(static_cast<uint64_t>(sent)));
  return err ? Sys::fail(err) : Sys::ok(0);
}

// Only interpret argument zero as a descriptor on descriptor operations.
static bool takes_fd(int n) {
  switch (n) {
    case B_read: case B_read_nocancel: case B_readv: case B_readv_nocancel:
    case B_write: case B_write_nocancel: case B_writev: case B_writev_nocancel:
    case B_recvmsg: case B_recvmsg_nocancel: case B_recvmsg_x:
    case B_recvfrom: case B_recvfrom_nocancel: case B_shutdown:
    case B_sendmsg: case B_sendmsg_nocancel: case B_sendmsg_x:
    case B_sendto: case B_sendto_nocancel: case B_sendfile:
    case B_ioctl: case B_fcntl: case B_fcntl_nocancel:
    case B_dup: case B_dup2: case B_dup3: case B_fileport_makeport:
    case B_getsockname: case B_getpeername: case B_getsockopt: case B_setsockopt:
    case B_bind: case B_listen: case B_connect: case B_connect_nocancel:
    case B_accept: case B_accept_nocancel: case B_flock:
    case B_fstat: case B_fstat64: case B_fstat_extended: case B_fstat64_extended:
    case B_freadlink:
    case B_close: case B_close_nocancel: case B_guarded_close_np:
    case B_guarded_write_np: case B_guarded_writev_np:
      return true;
    default: return false;
  }
}

// What the *stat64_extended calls add: the file's ACL (a kauth_filesec) where `xsec` has room
// for it, and its size, 0 for none. Apart from bsd() for the size of its stack.
__attribute__((noinline)) static Sys give_acl(const char* host_path, int fd, bool follow, uint64_t xsec,
                                              uint64_t size_at) {
  if (!xsec) return Sys::ok();
  uint8_t acl[d::kAclMaxSize];
  uint64_t room = 0;
  const ssize_t n = d::get_guest_acl(host_path, fd, follow, acl, sizeof acl);
  const uint64_t size = n > 0 ? static_cast<uint64_t>(n) : 0;
  if (!copy_in(&room, size_at, sizeof room) || !copy_out(size_at, &size, sizeof size)) return Sys::fail(d::EFAULT_);
  if (size && room >= size && !copy_out(xsec, acl, size)) return Sys::fail(d::EFAULT_);
  return Sys::ok();
}

// The ioctls of /dev/fsevents and of a watcher. Apart from bsd() for the size of its stack.
__attribute__((noinline)) static Sys fsevents_ioctl(int fd, uint32_t req, uint64_t arg) {
  if (req == fsevents::kClone) {
    struct { uint64_t list; int32_t count, depth; uint64_t fd; } args;  // fsevent_clone_args
    int8_t list[fsevents::kMaxListed];
    if (!fsevents::is_device(fd)) return Sys::fail(d::ENOTTY_);
    if (!copy_in(&args, arg, sizeof args)) return Sys::fail(d::EFAULT_);
    if (args.count <= 0 || args.count > fsevents::kMaxListed) return Sys::fail(d::EINVAL_);
    if (!copy_in(list, args.list, static_cast<size_t>(args.count))) return Sys::fail(d::EFAULT_);
    int e = 0;
    const int32_t made = fsevents::clone(list, args.count, args.depth, &e);
    if (made < 0) return Sys::fail(e);
    if (copy_out(args.fd, &made, sizeof made)) return Sys::ok();
    close_guest_slot(made);
    return Sys::fail(d::EFAULT_);
  }
  const uint64_t watcher = fsevents::watcher(fd);
  if (!watcher) return Sys::fail(d::ENOTTY_);
  int e = 0;
  if (req == fsevents::kGetCurrentId) {
    uint64_t id;
    if (!(e = fsevents::current_id(watcher, &id)) && !copy_out(arg, &id, sizeof id)) e = d::EFAULT_;
  } else if (req == fsevents::kDeviceFilter) {
    uint32_t count;  // fsevent_dev_filter_args, packed to 4: { count, int32_t *devices }
    uint64_t from;
    int32_t devices[fsevents::kMaxDevices];
    uint8_t args[sizeof count + sizeof from];
    if (!copy_in(args, arg, sizeof args)) return Sys::fail(d::EFAULT_);
    memcpy(&count, args, sizeof count);
    memcpy(&from, args + sizeof count, sizeof from);
    if (count > fsevents::kMaxDevices) return Sys::fail(d::EINVAL_);
    if (count && !copy_in(devices, from, count * sizeof *devices)) return Sys::fail(d::EFAULT_);
    e = fsevents::filter_devices(watcher, devices, count);
  } else {
    e = fsevents::want(watcher, req);
  }
  return e ? Sys::fail(e) : Sys::ok();
}

// Before a read of a file, at *offset or at the file's own position: Linux ends the read short at
// a protected page (memobj.h), which looks like the file's end. So the protected pages it will
// store to are let go first, and nothing where the call cannot store: at the end of the file, or
// on a descriptor not open for reading. A second call for the rest instead could begin at a
// position another reader has moved, or read what dup2 has put at fd meanwhile. Only regular
// files, as others may end a read short anywhere; procfs says 0 for a file's size.
static void prepare_file_read(int fd, const iovec* iov, int count, const off_t* offset) {
  // Within one page the read fails whole, with EFAULT, and is then made again.
  const uint64_t first = reinterpret_cast<uint64_t>(iov->iov_base);
  if (count == 1 && (!iov->iov_len || !((first ^ (first + iov->iov_len - 1)) & ~uint64_t{4095}))) return;
  bool held = false;
  for (int i = 0; i < count && !held; ++i) {
    const uint64_t at = reinterpret_cast<uint64_t>(iov[i].iov_base), len = iov[i].iov_len;
    held = len && memobj::first_protected(at, len) < at + len;
  }
  if (__builtin_expect(!held, 1)) return;
  const int flags = fcntl(fd, F_GETFL);
  struct stat st;
  if (flags < 0 || (flags & O_PATH) || (flags & O_ACCMODE) == O_WRONLY || fstat(fd, &st) != 0 || !S_ISREG(st.st_mode))
    return;
  const off_t from = offset ? *offset : lseek(fd, 0, SEEK_CUR);
  if (from < 0 || from >= st.st_size) return;
  uint64_t left = static_cast<uint64_t>(st.st_size - from);
  for (int i = 0; i < count && left; ++i) {
    const uint64_t len = std::min<uint64_t>(left, iov[i].iov_len);
    memobj::prepare_write(reinterpret_cast<uint64_t>(iov[i].iov_base), len);
    left -= len;
  }
}

// put(at, from, n) stores n bytes of the read at at, counted from addr.
template <typename Put>
__attribute__((noinline)) static Sys read_watcher(uint64_t watcher, int fd, uint64_t addr, size_t len, Put&& put) {
  // From here to the last look at the doorbell, which a duplicate of the guest's shares.
  const WatcherPin pin(watcher, fd);
  if (pin.fd < 0) return Sys::fail(d::err(pin.err));
  int e;
  // The doorbell is left for settle, so two readers waiting both look.
  auto wait = [](int f) {
    char bell;
    ssize_t r = pthread_cancel::use_cancel_syscall()
                    ? pthread_cancel::raw_or_cancel(SYS_recvfrom, f, reinterpret_cast<long>(&bell),
                                                    sizeof bell, MSG_PEEK, 0, 0)
                    : recv(f, &bell, sizeof bell, MSG_PEEK);
    return r < 0 ? errno : 0;
  };
  const long n = fsevents::read_events(watcher, pin.fd, addr, len, &e, wait, put, fsevents::settle);
  return n < 0 ? Sys::fail(e) : Sys::ok(static_cast<uint64_t>(n));
}

// parts are count of them, checked by copy_guest_iovecs.
__attribute__((noinline)) static Sys readv_watcher(uint64_t watcher, int fd, const iovec* parts, int count) {
  size_t room = 0;
  for (int i = 0; i < count; ++i) room += parts[i].iov_len;
  return read_watcher(watcher, fd, 0, room, [&](uint64_t at, const void* from, size_t n) {
    auto* bytes = static_cast<const uint8_t*>(from);
    for (int i = 0; i < count && n; ++i) {
      const iovec& part = parts[i];
      if (at >= part.iov_len) {
        at -= part.iov_len;
        continue;
      }
      const size_t fits = std::min(n, part.iov_len - static_cast<size_t>(at));
      if (!copy_out(reinterpret_cast<uint64_t>(part.iov_base) + at, bytes, fits)) return false;
      bytes += fits;
      n -= fits;
      at = 0;
    }
    return true;
  });
}

Sys bsd(Ctx& c, int n, const uint64_t* a) {
  if (static_cast<int>(a[0]) >= fileport::kPrivate && takes_fd(n) &&
      (is_open_receiver(a[0]) || gpu::is_host_pidfd(static_cast<int>(a[0]))))
    return Sys::fail(d::EBADF_);
  switch (n) {
    case B_exit: do_exit(static_cast<int>(a[0]));
    case B_read: case B_read_nocancel: {
      if (a[2] && !vm::range_in_guest(a[1], a[2])) return Sys::fail(d::EFAULT_);
      const int fd = static_cast<int>(a[0]);
      threads::BlockingGuard bg(threads::fd_may_block(fd));
      if (const uint64_t watcher = fsevents::watcher(fd)) return read_watcher(watcher, fd, a[1], a[2], copy_out);
      const iovec iov{gp<void>(a[1]), a[2]};
      if (!prepare_datagram(fd, &iov, 1, 0)) return Sys::fail(d::EAGAIN_);
      prepare_file_read(fd, &iov, 1, nullptr);
      auto do_read = [&] {
        return pthread_cancel::use_cancel_syscall()
                   ? static_cast<ssize_t>(pthread_cancel::raw_or_cancel(
                         SYS_read, fd, static_cast<long>(a[1]), static_cast<long>(a[2])))
                   : read(fd, gp<void>(a[1]), a[2]);
      };
      WaitingCall call(fd);
      ssize_t r;
      do {
        r = do_read();
        if (r < 0 && errno == EFAULT && memobj::prepare_write(a[1], a[2])) r = do_read();
      } while (call.again(r));
      return transfer(a[0], false, host(r));
    }
    case B_write: case B_write_nocancel: case B_guarded_write_np: {
      int fd = static_cast<int>(a[0]);
      if (torch::is_inherited_writable(fd)) return Sys::fail(d::EPERM_);
      if (g_carplay && stale_carplay_socket(fd)) return Sys::fail(d::err(ENETUNREACH));
      bool guarded = n == B_guarded_write_np;
      const uint64_t* args = a + (guarded ? 2 : 1);  // skip guard*
      void* buf = gp<void>(args[0]);
      size_t len = args[1];
      bool dgram = local_dgram(fd);
      if (dgram && net_route_fd(fd)) return net_route_write(fd, args[0], len);
      if (dgram && net_ctl_fd(fd)) {
        if (len > 65536) return Sys::fail(d::EINVAL_);
        std::vector<uint8_t> staged(len);
        if (len && !copy_in(staged.data(), args[0], len)) return Sys::fail(d::EFAULT_);
        return net_ctl_write(fd, staged.data(), len);
      }
      if (len && !vm::range_in_guest(args[0], len)) return Sys::fail(d::EFAULT_);
      if (!guarded && log_on(Log::kTrap) && len < 1024 && len > 0) {
        char t[200];
        size_t m = len < sizeof t - 1 ? len : sizeof t - 1;
        if (copy_in(t, args[0], m)) {
          for (size_t q = 0; q < m; ++q) if (t[q] < 0x20 || t[q] > 0x7e) t[q] = '.';
          t[m] = 0;
          logf("  write fd %d: %s", fd, t);
        }
      }
      if (dgram) {
        iovec iov{buf, len};
        return net_dgram_write(fd, &iov, 1);
      }
      if (net_tcp_unconnected(fd)) return Sys::fail(d::err(ENOTCONN));
      long r = nosigpipe_write(
          fd,
          [&] {
            return pthread_cancel::use_cancel_syscall()
                       ? static_cast<ssize_t>(pthread_cancel::raw_or_cancel(
                             SYS_write, fd, reinterpret_cast<long>(buf), static_cast<long>(len)))
                       : write(fd, buf, len);
          },
          [&] {
            return pthread_cancel::use_cancel_syscall()
                       ? static_cast<ssize_t>(pthread_cancel::raw_or_cancel(
                             SYS_sendto, fd, reinterpret_cast<long>(buf), static_cast<long>(len),
                             MSG_NOSIGNAL, 0, 0))
                       : send(fd, buf, len, MSG_NOSIGNAL);
          },
          [len](size_t written) { return written < len; });
      if (!guarded && r < 0 && errno == EBADF && (fd == 1 || fd == 2) && len > 0) {
        // stdout/stderr closed by the guest's setup: keep the text in the kernel log.
        char t[900];
        size_t m = len > sizeof t ? sizeof t : len;
        if (copy_in(t, args[0], m))
          logf("[pid %d fd %d] %.*s", proc::self_pid(), fd, static_cast<int>(m), t);
      }
      return transfer(fd, true, host(r));
    }
    case B_pread: case B_pread_nocancel: {
      if (a[2] && !vm::range_in_guest(a[1], a[2])) return Sys::fail(d::EFAULT_);
      const iovec iov{gp<void>(a[1]), a[2]};
      const off_t offset = static_cast<off_t>(a[3]);
      prepare_file_read(static_cast<int>(a[0]), &iov, 1, &offset);
      ssize_t r = pread(static_cast<int>(a[0]), gp<void>(a[1]), a[2], static_cast<off_t>(a[3]));
      if (r < 0 && errno == EFAULT && memobj::prepare_write(a[1], a[2]))
        r = pread(static_cast<int>(a[0]), gp<void>(a[1]), a[2], static_cast<off_t>(a[3]));
      return transfer(a[0], false, host(r));
    }
    case B_pwrite: case B_pwrite_nocancel:
      if (a[2] && !vm::range_in_guest(a[1], a[2])) return Sys::fail(d::EFAULT_);
      return transfer(a[0], true, host(positioned_write(static_cast<int>(a[0]), gp<void>(a[1]), a[2], static_cast<off_t>(a[3]))));
    case B_preadv: case B_preadv_nocancel: {
      int cnt = static_cast<int>(a[2]);
      if (cnt <= 0 || cnt > 1024) return Sys::fail(d::EINVAL_);
      iovec iovs[1024];
      if (int e = copy_guest_iovecs(a[1], cnt, iovs, 1024)) return Sys::fail(e);
      const off_t offset = static_cast<off_t>(a[3]);
      prepare_file_read(static_cast<int>(a[0]), iovs, cnt, &offset);
      ssize_t r = preadv(static_cast<int>(a[0]), iovs, cnt, static_cast<off_t>(a[3]));
      if (r < 0 && errno == EFAULT) {
        bool hit = false;
        for (int i = 0; i < cnt; ++i)
          hit |= memobj::prepare_write(reinterpret_cast<uint64_t>(iovs[i].iov_base), iovs[i].iov_len);
        if (hit) r = preadv(static_cast<int>(a[0]), iovs, cnt, static_cast<off_t>(a[3]));
      }
      return transfer(a[0], false, host(r));
    }
    case B_pwritev: case B_pwritev_nocancel: {
      int cnt = static_cast<int>(a[2]);
      if (cnt <= 0 || cnt > 1024) return Sys::fail(d::EINVAL_);
      iovec iovs[1024];
      if (int e = copy_guest_iovecs(a[1], cnt, iovs, 1024)) return Sys::fail(e);
      return transfer(a[0], true, host(positioned_writev(static_cast<int>(a[0]), iovs, cnt, static_cast<off_t>(a[3]))));
    }
    // Guarded variants (fd, guard*, ...): the guard only makes misuse of the fd fatal.
    case B_guarded_pwrite_np:
      if (a[3] && !vm::range_in_guest(a[2], a[3])) return Sys::fail(d::EFAULT_);
      return transfer(a[0], true, host(positioned_write(static_cast<int>(a[0]), gp<void>(a[2]), a[3], static_cast<off_t>(a[4]))));
    case B_readv: case B_readv_nocancel: {
      const int fd = static_cast<int>(a[0]);
      int cnt = static_cast<int>(a[2]);
      if (cnt <= 0 || cnt > 1024) return Sys::fail(d::EINVAL_);
      iovec iovs[1024];
      if (int e = copy_guest_iovecs(a[1], cnt, iovs, 1024)) return Sys::fail(e);
      threads::BlockingGuard bg(threads::fd_may_block(fd));
      if (const uint64_t watcher = fsevents::watcher(fd)) return readv_watcher(watcher, fd, iovs, cnt);
      if (!prepare_datagram(fd, iovs, cnt, 0)) return Sys::fail(d::EAGAIN_);
      prepare_file_read(fd, iovs, cnt, nullptr);
      auto do_readv = [&] {
        return pthread_cancel::use_cancel_syscall()
                   ? static_cast<ssize_t>(pthread_cancel::raw_or_cancel(
                         SYS_readv, fd, reinterpret_cast<long>(iovs), cnt))
                   : readv(fd, iovs, cnt);
      };
      WaitingCall call(fd);
      ssize_t r;
      do {
        r = do_readv();
        if (r < 0 && errno == EFAULT) {
          bool hit = false;
          for (int i = 0; i < cnt; ++i)
            hit |= memobj::prepare_write(reinterpret_cast<uint64_t>(iovs[i].iov_base), iovs[i].iov_len);
          if (hit) r = do_readv();
        }
      } while (call.again(r));
      return transfer(a[0], false, host(r));
    }
    case B_writev: case B_writev_nocancel: case B_guarded_writev_np: {
      int fd = static_cast<int>(a[0]);
      if (torch::is_inherited_writable(fd)) return Sys::fail(d::EPERM_);
      if (g_carplay && stale_carplay_socket(fd)) return Sys::fail(d::err(ENETUNREACH));
      bool guarded = n == B_guarded_writev_np;
      const uint64_t* args = a + (guarded ? 2 : 1);
      int count = static_cast<int>(args[1]);
      bool dgram = local_dgram(fd);
      if (dgram && net_ctl_fd(fd)) {
        iovec ctl_iov[64];
        if (int e = copy_guest_iovecs(args[0], count, ctl_iov, 64)) return Sys::fail(e);
        std::vector<uint8_t> flat;
        for (int k = 0; k < count; ++k) {
          if (ctl_iov[k].iov_len > 65536 - flat.size()) return Sys::fail(d::EINVAL_);
          size_t off = flat.size();
          flat.resize(off + ctl_iov[k].iov_len);
          if (ctl_iov[k].iov_len &&
              !copy_in(flat.data() + off, reinterpret_cast<uint64_t>(ctl_iov[k].iov_base),
                       ctl_iov[k].iov_len))
            return Sys::fail(d::EFAULT_);
        }
        return net_ctl_write(fd, flat.data(), flat.size());
      }
      // sendmsg would send an empty datagram for zero vectors and return
      // EMSGSIZE for too many. Keep writev's count check before either.
      if (count <= 0 || count > 1024) return Sys::fail(d::EINVAL_);
      iovec iovs[1024];
      if (int e = copy_guest_iovecs(args[0], count, iovs, 1024)) return Sys::fail(e);
      if (!guarded && log_on(Log::kTrap) && (fd == 1 || fd == 2)) {
        for (int k = 0; k < count && k < 8; ++k) {
          char t[600];
          size_t m = iovs[k].iov_len < sizeof t - 1 ? iovs[k].iov_len : sizeof t - 1;
          if (m && !copy_in(t, reinterpret_cast<uint64_t>(iovs[k].iov_base), m)) continue;
          for (size_t q = 0; q < m; ++q) if (t[q] < 0x20 || t[q] > 0x7e) t[q] = '.';
          t[m] = 0;
          logf("  writev fd %d: %s", fd, t);
        }
      }
      if (dgram) return net_dgram_write(fd, iovs, count);
      if (net_tcp_unconnected(fd)) return Sys::fail(d::err(ENOTCONN));
      auto short_write = [&](size_t written) {
        for (int i = 0; i < count; ++i) {
          if (iovs[i].iov_len > written) return true;
          written -= iovs[i].iov_len;
        }
        return false;
      };
      return transfer(
          fd, true,
          host(nosigpipe_write(
              fd,
              [&] {
                return pthread_cancel::use_cancel_syscall()
                           ? static_cast<ssize_t>(pthread_cancel::raw_or_cancel(
                                 SYS_writev, fd, reinterpret_cast<long>(iovs), count))
                           : writev(fd, iovs, count);
              },
              [&] {
                msghdr msg{};
                msg.msg_iov = iovs;
                msg.msg_iovlen = static_cast<size_t>(count);
                return pthread_cancel::use_cancel_syscall()
                           ? static_cast<ssize_t>(pthread_cancel::raw_or_cancel(
                                 SYS_sendmsg, fd, reinterpret_cast<long>(&msg), MSG_NOSIGNAL))
                           : sendmsg(fd, &msg, MSG_NOSIGNAL);
              },
              short_write)));
    }
    case B_sendfile: {
      off_t sent = 0;
      Sys r = send_file(c, a, sent);
      // XNU writes the count whenever there is somewhere to write it, and ignores a fault.
      if (a[3]) copy_out(a[3], &sent, sizeof sent);
      return r;
    }
    case B_guarded_close_np:
    case B_close: case B_close_nocancel: {
      int fd = static_cast<int>(a[0]);
      if (fd == kLogFd || fileport::is_endpoint(fd) || proc::is_image_fd(fd)) return Sys::fail(d::EBADF_);
      if (fd >= 0) {
        if (int err = kevent::fd_closed(fd)) return Sys::fail(err);
        net_fd_closed(fd);
        fsevents::forget(fd);  // the number can be another file's again
        dev_synth_drop(fd);
      }
      int lo = fd >= 0 ? net_lo_closing(fd) : -1;
      Sys r = host(close_guest_slot(fd));
      net_lo_closed(lo);
      return r;
    }
    case B_lseek: {
      // Darwin unistd.h assigns SEEK_HOLE and SEEK_DATA in the opposite order to Linux.
      int whence = static_cast<int>(a[2]);
      if (whence == 3) whence = SEEK_HOLE;
      else if (whence == 4) whence = SEEK_DATA;
      const int fd = static_cast<int>(a[0]);
      const off_t off = static_cast<off_t>(a[1]);
      char dev_dir[path::kMax];
      if (fd_guest_path(fd, dev_dir) && !strcmp(dev_dir, "/dev")) {
        Hold hold(g_dev_synth_lock);
        DevSynthState* st = dev_synth_find(fd);
        if (st && (whence == SEEK_SET || whence == SEEK_CUR)) {
          // Only cookies actually issued as synthetic for this
          // description are ours. A large real cookie (ext4 hash
          // cookies can exceed the whole synthetic range) passes
          // through to the host below, even mid-enumeration.
          const off_t virtual_pos =
              st->done ? kDevSynthDone
                       : kDevSynthBase + static_cast<off_t>(st->index);
          const off_t target = whence == SEEK_SET ? off : virtual_pos + off;
          const bool issued_synth =
              (target == kDevSynthDone && st->issued_done) ||
              (st->issued_any && target >= kDevSynthBase &&
               target - kDevSynthBase <= static_cast<off_t>(st->issued_max));
          if (issued_synth && (whence == SEEK_SET || st->active)) {
            // A rewind moved the shared host descriptor back into the real entries.
            // Restore its EOF cookie before making the synthetic cursor active again.
            if (!st->active && st->host_eof >= 0 && lseek(fd, st->host_eof, SEEK_SET) < 0)
              return Sys::fail(d::err(errno));
            if (target == kDevSynthDone) {
              st->done = true;
            } else {
              st->done = false;
              st->index = static_cast<size_t>(target - kDevSynthBase);
            }
            st->active = true;
            dev_synth_sync_group(*st);
            return Sys::ok(static_cast<uint64_t>(target));
          }
          if (whence == SEEK_CUR && off == 0 && st->active)
            return Sys::ok(static_cast<uint64_t>(virtual_pos));
          // Real seek: leave the synthetic phase only if the host
          // accepts it, preserving the cursor on failure. The
          // association (and issued cookies) survives for restore.
          const off_t host_off = whence == SEEK_CUR && st->active
                                     ? st->host_eof + off
                                     : off;
          const int host_whence = whence == SEEK_CUR && st->active
                                      ? SEEK_SET
                                      : whence;
          off_t result = lseek(fd, host_off, host_whence);
          if (result < 0) return Sys::fail(d::err(errno));
          st->active = false;
          dev_synth_sync_group(*st);
          return Sys::ok(static_cast<uint64_t>(result));
        }
      }
      return host(lseek(fd, off, whence));
    }
    // Guarded descriptors (path, guard*, guardflags, flags, mode): the guard only makes
    // misuse of the fd fatal, so they are plain descriptors here.
    case B_change_fdguard_np: {
      // (fd, guard*, guardflags, nguard*, nguardflags, fdflagsp*): guards are not enforced
      // here, but preserve XNU's FD_CLOEXEC transition and return the previous fd flags.
      int fd = static_cast<int>(a[0]);
      if (gpu::is_host_pidfd(fd)) return Sys::fail(d::EBADF_);
      if (a[5] && !vm::range_in_guest(a[5], sizeof(int))) return Sys::fail(d::EFAULT_);
      int old_flags = fcntl(fd, F_GETFD);
      if (old_flags < 0) return Sys::fail(d::err(errno));
      int new_flags = old_flags;
      if (a[3] && (a[4] & 2 /*GUARD_DUP*/)) {
        new_flags = FD_CLOEXEC;
      } else if (!a[3]) {
        int in_flags = 0;
        if (a[5] && !copy_in(&in_flags, a[5], sizeof in_flags)) return Sys::fail(d::EFAULT_);
        new_flags = in_flags & FD_CLOEXEC;
      }
      if (a[5] && !copy_out(a[5], &old_flags, sizeof old_flags)) return Sys::fail(d::EFAULT_);
      if (new_flags != old_flags && set_fd_flags(fd, new_flags) < 0) return Sys::fail(d::err(errno));
      return Sys::ok();
    }
    case B_guarded_open_np: return do_open(c.th, d::AT_FDCWD_, a[0], static_cast<int>(a[3]), static_cast<int>(a[4]));
    case B_guarded_open_dprotected_np: return do_open(c.th, d::AT_FDCWD_, a[0], static_cast<int>(a[3]), static_cast<int>(a[6]));
    case B_open: case B_open_nocancel: return do_open(c.th, d::AT_FDCWD_, a[0], static_cast<int>(a[1]), static_cast<int>(a[2]));
    // (path, flags, class, dpflags, mode) / (fd, path, flags, class, dpflags, mode): data
    // protection classes do not exist here; the file is opened as usual.
    case B_open_dprotected_np: return do_open(c.th, d::AT_FDCWD_, a[0], static_cast<int>(a[1]), static_cast<int>(a[4]));
    case B_openat_dprotected_np: return do_open(c.th, static_cast<int64_t>(a[0]), a[1], static_cast<int>(a[2]), static_cast<int>(a[5]));
    // open_extended(path, flags, uid, gid, mode, xsecurity): the owner a new file is to get
    // and an ACL it is to carry. Ownership here is the guest's own record, kept beside the file
    // (an extended attribute, darwin::set_owner), and a new file takes its creator's
    // credentials there, so an explicit uid and gid are not acted on: the file is the caller's.
    // No file here carries an ACL either, so xsecurity is unused, and the open is open(2)'s.
    case B_open_extended: return do_open(c.th, d::AT_FDCWD_, a[0], static_cast<int>(a[1]), static_cast<int>(a[4]));
    case B_openat: case B_openat_nocancel: return do_open(c.th, static_cast<int64_t>(a[0]), a[1], static_cast<int>(a[2]), static_cast<int>(a[3]));
    case B_dup: return duplicated(static_cast<int>(a[0]), dup(static_cast<int>(a[0])));
    case B_dup2: {
      int from = static_cast<int>(a[0]), to = static_cast<int>(a[1]), lo = -1;
      if (to == kLogFd || fileport::is_endpoint(to) || proc::is_image_fd(to) || gpu::is_host_pidfd(to)) return Sys::fail(d::EBADF_);
      bool replacing = from != to && to >= 0 && fcntl(from, F_GETFD) >= 0;
      kevent::FdReplacement reserve(replacing ? to : -1);
      if (replacing) {
        if (int err = kevent::fd_closed(to)) return Sys::fail(err);
        net_fd_closed(to);
        lo = net_lo_closing(to);
      }
      Sys r = duplicated(from, replace_guest_slot(from, to, 0));
      net_lo_closed(lo);
      return r;
    }
    case B_dup3: {
      int from = static_cast<int>(a[0]), to = static_cast<int>(a[1]), flags = static_cast<int>(a[2]), lo = -1;
      if (flags & ~(d::O_CLOEXEC_ | d::O_CLOFORK_)) return Sys::fail(d::EINVAL_);
      if (from == to) return Sys::fail(d::EINVAL_);
      if (to == kLogFd || fileport::is_endpoint(to) || proc::is_image_fd(to) || gpu::is_host_pidfd(to)) return Sys::fail(d::EBADF_);
      bool replacing = to >= 0 && fcntl(from, F_GETFD) >= 0;
      kevent::FdReplacement reserve(replacing ? to : -1);
      if (replacing) {
        if (int err = kevent::fd_closed(to)) return Sys::fail(err);
        net_fd_closed(to);
        lo = net_lo_closing(to);
      }
      Sys r = duplicated(from, replace_guest_slot(from, to, (flags & d::O_CLOEXEC_) ? O_CLOEXEC : 0),
                         flags & d::O_CLOFORK_);
      net_lo_closed(lo);
      return r;
    }
    case B_fstat64: {
      if (!vm::range_in_guest(a[1], sizeof(d::stat64_))) return Sys::fail(d::EFAULT_);
      int fd = static_cast<int>(a[0]);
      struct stat st;
      if (fstat(fd, &st) != 0) return Sys::fail(d::err(errno));
      // Resolve the fd's host path once: reused for disk detection, immutable-system
      // xattr skipping, default_owner, and volume_dev (instead of three readlinks).
      char hp_buf[path::kMax];
      const char* hp = nullptr;
      if (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode) || S_ISLNK(st.st_mode)) {
        char proc[64];
        path::format_proc_self_fd(proc, sizeof proc, fd);
        ssize_t n = readlink(proc, hp_buf, sizeof hp_buf - 1);
        if (n > 0) { hp_buf[n] = 0; hp = hp_buf; }
      }
      // (Whether it was opened by its block or its raw name is not kept: raw.)
      d::stat64_ dst{};
      uint32_t rdev;
      if (S_ISREG(st.st_mode) && host_path_is_disk(hp, &rdev)) {
        disk_stat(&st, true, rdev);
        d::stat_from_linux(st, &dst);
        dst.rdev = static_cast<int32_t>(rdev);  // Darwin's already (iokit)
        return copy_out(a[1], &dst, sizeof dst) ? Sys::ok() : Sys::fail(d::EFAULT_);
      }
      d::apply_guest_mode(st, hp, fd);
      if (hp) d::sealed_volume_times(hp, st);
      d::stat_from_linux(st, &dst);
      dst.flags = d::get_guest_flags(hp, fd);
      // Only regular files and directories keep a creation time (darwin.h set_guest_crtime):
      // nothing is looked up for a pipe's, a socket's or a terminal's.
      if (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode)) {
        if (int64_t sec, nsec; d::get_guest_crtime(hp, fd, true, &sec, &nsec))
          dst.birthtime = {sec, nsec};
      }
      // A symbolic link opened with O_SYMLINK is on its volume too: lstat says so, and
      // copyfile refuses a link whose fstat and lstat differ ("changed behind our feet").
      if (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode) || S_ISLNK(st.st_mode)) {
        if (hp) stat_volume(hp, &dst);
        else if (int32_t dev = volume_dev(fd); dev >= 0) dst.dev = dev;
      }
      return copy_out(a[1], &dst, sizeof dst) ? Sys::ok() : Sys::fail(d::EFAULT_);
    }
    case B_stat64: case B_lstat64: case B_stat64_extended: case B_lstat64_extended: {
      // _extended: (path, stat*, xsecurity*, size_t* xsecurity_size) also gives the
      // file's ACL.
      char gpth[path::kMax], hp[path::kMax];
      if (int e = copy_in_str(a[0], gpth, sizeof gpth)) return Sys::fail(e);
      bool follow = n == B_stat64 || n == B_stat64_extended;
      struct stat st;
      bool have_st = false, missing = false;
      if (int e = follow ? path::resolve_stat(gpth, true, hp, &st, &have_st, nullptr, nullptr,
                                              &missing)
                         : path::resolve(gpth, false, hp))
        return Sys::fail(e);
      if (sandbox::host_path_denied(hp, false)) return Sys::fail(d::EPERM_);
      if (missing && vm::range_in_guest(a[1], sizeof(d::stat64_))) return Sys::fail(d::ENOENT_);
      Sys r = do_stat(hp, follow, a[1], have_st ? &st : nullptr);
      if (r.err || n == B_stat64 || n == B_lstat64) return r;
      return give_acl(hp, -1, follow, a[2], a[3]);
    }
    case B_fstat64_extended: {
      uint64_t args[2] = {a[0], a[1]};
      Sys r = bsd(c, B_fstat64, args);
      return r.err ? r : give_acl(nullptr, static_cast<int>(a[0]), true, a[2], a[3]);
    }
    case B_fstatat64: {
      char gpth[path::kMax], hp[path::kMax];
      if (static_cast<uint32_t>(a[3]) & ~d::AT_STAT_FLAGS_) return Sys::fail(d::EINVAL_);
      // AT_FDONLY: XNU stats the descriptor and ignores the name, which may be NULL (mds
      // checks each volume it indexes with fstatat(fd, NULL, &st, AT_REALDEV | AT_FDONLY)).
      // AT_FDCWD is no descriptor: EBADF.
      if (a[3] & 0x400) {
        if (static_cast<int32_t>(a[0]) == -2 /*AT_FDCWD*/) return Sys::fail(d::EBADF_);
        uint64_t args[2] = {a[0], a[2]};
        Sys r = bsd(c, B_fstat64, args);
        if (r.err || !(a[3] & 0x200 /*AT_REALDEV*/)) return r;
        char proc[64];
        path::format_proc_self_fd(proc, sizeof proc, static_cast<int>(a[0]));
        const ssize_t len = readlink(proc, hp, sizeof hp - 1);
        if (len <= 0) return r;
        hp[len] = 0;
        return stat_real_volume(r, hp, a[2]);
      }
      if (int e = copy_in_str(a[1], gpth, sizeof gpth)) return Sys::fail(e);
      // ditto and a bundle's copyfile ask with AT_SYMLINK_NOFOLLOW_ANY: a last link they are
      // told is a folder or a file is copied as one (a framework's Versions/Current, ...).
      const bool no_links = a[3] & d::AT_SYMLINK_NOFOLLOW_ANY_;
      const bool as_dir = path::names_directory(gpth);
      bool follow = as_dir || !(a[3] & (d::AT_SYMLINK_NOFOLLOW_ | d::AT_SYMLINK_NOFOLLOW_ANY_));
      struct stat st;
      bool have_st = false;
      if (int e = at_path_str(static_cast<int64_t>(a[0]), gpth, follow, hp,
                              follow ? &st : nullptr, follow ? &have_st : nullptr, no_links))
        return Sys::fail(e);
      struct stat dst;
      if (as_dir && stat(hp, &dst) == 0 && !S_ISDIR(dst.st_mode)) return Sys::fail(d::ENOTDIR_);
      if (sandbox::host_path_denied(hp, false)) return Sys::fail(d::EPERM_);
      Sys r = do_stat(hp, follow, a[2], have_st ? &st : nullptr);
      return a[3] & 0x200 /*AT_REALDEV*/ ? stat_real_volume(r, hp, a[2]) : r;
    }
    case B_access: case B_faccessat: {
      char asked[path::kMax], hp[path::kMax];
      // faccessat's flags: AT_EACCESS, and AT_SYMLINK_NOFOLLOW, which asks about a
      // link itself and not what it names (a link that names nothing is there). XNU takes
      // AT_SYMLINK_NOFOLLOW_ANY (0x800), AT_RESOLVE_BENEATH (0x2000) and AT_UNIQUE (0x8000)
      // as well; any other bit is EINVAL before the path is looked at.
      const uint32_t aflags = n == B_faccessat ? static_cast<uint32_t>(a[3]) : 0;
      if (aflags & ~(d::AT_EACCESS_ | d::AT_SYMLINK_NOFOLLOW_ | d::AT_SYMLINK_NOFOLLOW_ANY_ | 0x2000u | 0x8000u))
        return Sys::fail(d::EINVAL_);
      const bool no_links = aflags & d::AT_SYMLINK_NOFOLLOW_ANY_;
      // A name that ends in a slash asks for the directory it names: a last link is
      // followed whatever the flags say, and what is found has to be a directory. The
      // resolver drops the slash, so it is looked for here.
      if (int e = copy_in_str(n == B_access ? a[0] : a[1], asked, sizeof asked))
        return Sys::fail(e);
      const bool as_dir = path::names_directory(asked);
      const bool link_itself = (aflags & (d::AT_SYMLINK_NOFOLLOW_ | d::AT_SYMLINK_NOFOLLOW_ANY_)) && !as_dir;
      int e = n == B_access ? path::resolve(asked, true, hp)
                            : at_path_str(static_cast<int64_t>(a[0]), asked, !link_itself, hp, nullptr, nullptr, no_links);
      if (e) return Sys::fail(e);
      struct stat lst;
      if (as_dir && stat(hp, &lst) == 0 && !S_ISDIR(lst.st_mode)) return Sys::fail(d::ENOTDIR_);
      bool raw;
      uint32_t rdev;
      if (disk_node(hp, &raw, &rdev, nullptr)) return Sys::ok();
      int amode = static_cast<int>(n == B_access ? a[1] : a[2]) & 7;
      if (!strcmp(hp, torch::kDevice)) {
        return (amode & X_OK) ? Sys::fail(d::EACCES_) : Sys::ok();
      }
      if (!strcmp(hp, "/dev/idroid-carplay-encoder")) {
        if (!carplay_encoder_allowed()) return Sys::fail(d::ENOENT_);
        return (amode & X_OK) ? Sys::fail(d::EACCES_) : Sys::ok();
      }
      if ((amode & W_OK) && d::is_read_only_host_path(hp)) return Sys::fail(d::EROFS_);
      if (sandbox::host_path_denied(hp, (amode & W_OK) != 0)) return Sys::fail(d::EPERM_);
      const bool use_eff = n == B_faccessat && (a[3] & d::AT_EACCESS_);
      // The link itself was asked about: it is there, and a link's own mode refuses nobody.
      if (link_itself && lstat(hp, &lst) == 0 && S_ISLNK(lst.st_mode)) return Sys::ok();
      int r = access_guest(hp, amode, use_eff);
      return r ? Sys::fail(r) : Sys::ok();
    }
    case B_access_extended: {
      // (accessx_descriptor* entries, size, int* results, uid): descriptors {name offset,
      // flags, pad[2]} then the names; an offset of 0 reuses the previous name. Each
      // result is an errno. The extended rights (delete, append, ...) map onto W_OK.
      if (a[1] < 16 || a[1] > 65536) return Sys::fail(d::EINVAL_);
      std::vector<uint8_t> buf(a[1]);
      if (!copy_in(buf.data(), a[0], a[1])) return Sys::fail(d::EFAULT_);
      uint32_t first;
      memcpy(&first, buf.data(), 4);
      uint32_t count = first / 16;
      if (!count || first > a[1]) return Sys::fail(d::EINVAL_);
      std::vector<int32_t> results(count);
      const char* name = nullptr;
      for (uint32_t i = 0; i < count; ++i) {
        uint32_t off;
        int32_t flags;
        memcpy(&off, buf.data() + i * 16, 4);
        memcpy(&flags, buf.data() + i * 16 + 4, 4);
        if (off) {
          if (off >= a[1] || !memchr(buf.data() + off, '\0', a[1] - off))
            return Sys::fail(d::EINVAL_);
          name = reinterpret_cast<const char*>(buf.data() + off);
        }
        int32_t res = d::EINVAL_;
        char hp[path::kMax];
        if (name && !(res = path::resolve(name, true, hp))) {
          int mode = 0;
          if (flags & ((1 << 9) | 4)) mode |= R_OK;
          if (flags & ((1 << 11) | 1)) mode |= X_OK;
          // Only the rights that change something are writes: _WRITE_OK, _DELETE_OK,
          // _APPEND_OK, _RMFILE_OK, _WATTR_OK, _WEXT_OK and _WPERM_OK (and W_OK).
          // _RATTR_OK, _REXT_OK and _RPERM_OK read, and a read-only volume grants them.
          constexpr int32_t kWrites = (1 << 10) | (1 << 12) | (1 << 13) | (1 << 14) | (1 << 16) |
                                      (1 << 18) | (1 << 20) | 2;
          if (flags & kWrites) mode |= W_OK;
          if (sandbox::host_path_denied(hp, (mode & W_OK) != 0)) res = d::EPERM_;
          else if ((mode & W_OK) && d::is_read_only_host_path(hp)) res = d::EROFS_;
          else res = access_guest(hp, mode, true);
        }
        results[i] = res;
      }
      if (a[2] && !copy_out(a[2], results.data(), results.size() * sizeof(int32_t)))
        return Sys::fail(d::EFAULT_);
      return Sys::ok();
    }
    case B_freadlink:
      return freadlink(static_cast<int>(a[0]), a[1], static_cast<size_t>(a[2]));
    case B_readlink: case B_readlinkat: {
      char hp[path::kMax];
      int e;
      if (n == B_readlink) {
        char gpth[path::kMax];
        if ((e = copy_in_str(a[0], gpth, sizeof gpth))) return Sys::fail(e);
        e = path::resolve(gpth, false, hp);
      } else {
        e = at_path(static_cast<int64_t>(a[0]), a[1], false, hp);
      }
      if (e) return Sys::fail(e);
      if (sandbox::host_path_denied(hp, false)) return Sys::fail(d::EPERM_);
      char target[path::kMax];
      ssize_t r = readlink(hp, target, sizeof target);
      if (r < 0) return host(r);
      const uint64_t buf_addr = n == B_readlink ? a[1] : a[2];
      const size_t cap = n == B_readlink ? a[2] : a[3];
      const size_t out_n = std::min<size_t>(static_cast<size_t>(r), cap);
      if (out_n > 0 && !copy_out(buf_addr, target, out_n)) return Sys::fail(d::EFAULT_);
      return Sys::ok(out_n);
    }
    case B_getdirentries64: return do_getdirentries64(a);
    case B_fcntl: case B_fcntl_nocancel: return do_fcntl(a);
    case B_ioctl: {
      // isatty(): TIOCGETA. Answer "not a tty" except for real terminals.
      const uint32_t req = static_cast<uint32_t>(a[1]);
      const int fd = static_cast<int>(a[0]);
      if (req == avc::kVideoSurface) return send_video_surface(fd, a[2]);
      if (req == 0x40487413u || req == 0x80487414u || req == 0x80487415u || req == 0x80487416u)
        return do_ioctl_termios(fd, req, a[2]);
      if (req == 0x4004741au || req == 0x8004741bu)  // TIOCGETD, TIOCSETD
        return do_ioctl_ldisc(fd, req, a[2]);
      if (req == 0x40087468u) {  // TIOCGWINSZ
        struct winsize ws{};
        if (ioctl(fd, 0x5413, &ws) != 0) return Sys::fail(d::err(errno));
        return copy_out(a[2], &ws, sizeof ws) ? Sys::ok() : Sys::fail(d::EFAULT_);
      }
      if (req == 0x80087467u) {  // TIOCSWINSZ
        // XNU's sys_ioctl copies in IOC_IN arguments before fd lookup, so a bad
        // pointer returns EFAULT even on a closed descriptor.
        struct winsize ws{};
        if (!copy_in(&ws, a[2], sizeof ws)) return Sys::fail(d::EFAULT_);
        return host(ioctl(fd, 0x5414, &ws));
      }
      if (req == 0x20007454u) {  // TIOCPTYGRANT: a pty's master alone has it, as it alone
        unsigned int ptn = 0;      // answers Linux's TIOCGPTN.
        if (ioctl(fd, 0x80045430u, &ptn) == 0) {
          // XNU's pty_grant gives the far end to the caller's real user, group tty.
          proc::set_pty_owner(ptn, proc::cred().ruid);
          return Sys::ok();
        }
        // Of anything else that is open the host's refusal varies (an app's policy says
        // EACCES, and EBADF of a descriptor opened with O_SYMLINK, which is O_PATH here):
        // ENOTTY for all of it, and EBADF only for what is not open.
        return Sys::fail(fcntl(fd, F_GETFD) < 0 ? d::EBADF_ : d::ENOTTY_);
      }
      if (req == 0x20007452u) {  // TIOCPTYUNLK -> Linux TIOCSPTLCK(0)
        int unlock = 0;
        return host(ioctl(fd, 0x40045431u, &unlock));
      }
      if (req == 0x40807453u) {  // TIOCPTYGNAME: the slave's name, "/dev/ttysNNN"
        if (!a[2]) return Sys::fail(d::EFAULT_);
        unsigned int ptn = 0;
        if (ioctl(fd, 0x80045430u, &ptn) != 0) {  // Linux TIOCGPTN: master only
          const int ioctl_err = errno;
          // Only ENOTTY means "open, but not a master" and is worth the
          // slave recovery below. Anything else (EBADF for a closed
          // descriptor, ...) is the caller's real error; do not mask it.
          if (ioctl_err != ENOTTY) return Sys::fail(d::err(ioctl_err));
          // On the slave (ttyname(3) on stdin), Linux answers ENOTTY; the
          // number is the minor of its device (pts major is 136).
          struct stat st;
          if (fstat(fd, &st) != 0) return Sys::fail(d::err(errno));
          if (!S_ISCHR(st.st_mode) || ((st.st_rdev >> 8) & 0xfff) != 136)
            return Sys::fail(d::ENOTTY_);
          ptn = static_cast<unsigned int>((st.st_rdev & 0xff) |
                                          ((st.st_rdev >> 12) & 0xfff00));
        }
        char pty[128] = {};
        snprintf(pty, sizeof pty, "/dev/ttys%03u", ptn);
        return copy_out(a[2], pty, sizeof pty) ? Sys::ok() : Sys::fail(d::EFAULT_);
      }
      if (req == 0x20007461u)  // TIOCSCTTY -> Linux TIOCSCTTY
        return host(ioctl(fd, 0x540Eu, 0));
      if (req == 0x40047477u) {  // TIOCGPGRP -> Linux TIOCGPGRP (translate host -> guest pgid)
        if (!a[2]) return Sys::fail(d::EFAULT_);
        pid_t hpgrp = 0;
        if (ioctl(fd, 0x540Fu, &hpgrp) != 0) return Sys::fail(d::err(errno));
        int32_t gpgrp = proc::guest_pgid_of_host(static_cast<int32_t>(hpgrp));
        return copy_out(a[2], &gpgrp, sizeof gpgrp) ? Sys::ok() : Sys::fail(d::EFAULT_);
      }
      if (req == 0x80047476u) {  // TIOCSPGRP -> Linux TIOCSPGRP (translate guest -> host pgid)
        if (!a[2]) return Sys::fail(d::EFAULT_);
        int32_t gpgrp = 0;
        if (!copy_in(&gpgrp, a[2], sizeof gpgrp)) return Sys::fail(d::EFAULT_);
        if (gpgrp <= 0) return Sys::fail(d::EINVAL_);
        pid_t hpgrp = proc::host_pgid_of_guest(gpgrp);
        if (hpgrp <= 0) return Sys::fail(d::EPERM_);
        return host(ioctl(fd, 0x5410u, &hpgrp));
      }
      Sys net_res;
      if (wifi::handle_ioctl(fd, req, a[2], &net_res)) return net_res;
      if (net_ioctl(fd, req, a[2], &net_res)) return net_res;
      switch (req) {
        case 0x800c6502u: {  // SIOCSKEVFILT: the kernel event socket's filter
          if (wifi::enabled() && wifi::set_kev_filter(fd, a[2], &net_res)) return net_res;
          return Sys::ok();
        }
        case 0xc0644e03u: {  // CTLIOCGINFO (struct ctl_info: id, name[96])
          char name[96];
          if (!a[2] || a[2] > UINT64_MAX - 100 || !copy_in(name, a[2] + 4, sizeof name))
            return Sys::fail(d::EFAULT_);
          uint32_t id = !strncmp(name, "com.apple.network.statistics", sizeof name) ? 2u : 1u;
          return copy_out(a[2], &id, sizeof id) ? Sys::ok() : Sys::fail(d::EFAULT_);
        }
        case fsevents::kClone: case fsevents::kWantCompact: case fsevents::kWantExtended:
        case fsevents::kDeviceFilter: case fsevents::kGetCurrentId:
          return fsevents_ioctl(fd, req, a[2]);
        case 0x8004667eu: {  // FIONBIO
          int fd = static_cast<int>(a[0]), on = 0;
          if (!copy_in(&on, a[2], sizeof on)) return Sys::fail(d::EFAULT_);
          shm::Hold hold(*g_status_lock);
          int fl = fcntl(fd, F_GETFL);
          if (fl < 0) return Sys::fail(d::err(errno));
          if (!on && (fl & O_NONBLOCK) && kevent::is_kqueue(fd)) return Sys::ok();
          return host(fcntl(fd, F_SETFL, on ? fl | O_NONBLOCK : fl & ~O_NONBLOCK));
        }
        case 0x4004667fu: {  // FIONREAD
          int avail = 0;
          if (ioctl(static_cast<int>(a[0]), 0x541B, &avail) != 0) return Sys::fail(d::err(errno));
          return copy_out(a[2], &avail, sizeof avail) ? Sys::ok() : Sys::fail(d::EFAULT_);
        }
        case 0x4004667au: {  // FIODTYPE, Darwin sys/filio.h and sys/conf.h
          struct stat st;
          if (fstat(fd, &st) != 0) return Sys::fail(d::err(errno));
          if (S_ISSOCK(st.st_mode)) return Sys::fail(d::EOPNOTSUPP_);
          int32_t type;
          if (isatty(fd)) type = 3;  // D_TTY
          else if (S_ISCHR(st.st_mode) && major(st.st_rdev) == 1) {
            switch (minor(st.st_rdev)) {
              case 3: case 5: type = 2; break;  // null and zero: D_DISK on XNU
              case 8: case 9: type = 0; break;  // random and urandom
              default: return Sys::fail(d::ENOTTY_);
            }
          } else if (fd_is_disk(fd, &st)) type = 2;
          else return Sys::fail(d::ENOTTY_);
          return copy_out(a[2], &type, sizeof type) ? Sys::ok() : Sys::fail(d::EFAULT_);
        }
        case 0x20006601u:  // FIOCLEX
          return host(set_fd_flags(static_cast<int>(a[0]), FD_CLOEXEC));
        case 0x20006602u:  // FIONCLEX
          return host(set_fd_flags(static_cast<int>(a[0]), 0));
        case 0x40046501u: {  // SIOCGKEVID: the id of the last event
          uint32_t zero = 0;
          if (a[2] && !copy_out(a[2], &zero, sizeof zero)) return Sys::fail(d::EFAULT_);
          return Sys::ok();
        }
      }
      if (struct stat img; (static_cast<uint32_t>(a[1]) & 0xff00) == ('d' << 8) &&
                           fd_is_disk(static_cast<int>(a[0]), &img)) {
        // <sys/disk.h>: the disk has 4096-byte blocks.
        constexpr uint32_t kBlock = 4096;
        switch (static_cast<uint32_t>(a[1])) {
          case 0x40046418u:  // DKIOCGETBLOCKSIZE
          case 0x4004644du:  // DKIOCGETPHYSICALBLOCKSIZE
            return copy_out(a[2], &kBlock, sizeof kBlock) ? Sys::ok() : Sys::fail(d::EFAULT_);
          case 0x40086419u: {  // DKIOCGETBLOCKCOUNT
            uint64_t count = static_cast<uint64_t>(img.st_size) / kBlock;
            return copy_out(a[2], &count, sizeof count) ? Sys::ok() : Sys::fail(d::EFAULT_);
          }
          case 0x20006416u:  // DKIOCSYNCHRONIZECACHE
            return host(fsync(static_cast<int>(a[0])));
          case 0x4004644cu: {  // DKIOCGETFEATURES: DK_FEATURE_UNMAP
            uint32_t features = 0x10;
            return copy_out(a[2], &features, sizeof features) ? Sys::ok() : Sys::fail(d::EFAULT_);
          }
          case 0x4004644fu: {  // DKIOCISSOLIDSTATE
            uint32_t yes = 1;
            return copy_out(a[2], &yes, sizeof yes) ? Sys::ok() : Sys::fail(d::EFAULT_);
          }
          case 0x8010641fu: {  // DKIOCUNMAP(dk_unmap_t: extents*, count): the blocks read as zeros
            uint64_t extents = 0;
            uint32_t count = 0;
            if (!a[2] || a[2] > UINT64_MAX - 12 ||
                !copy_in(&extents, a[2], sizeof extents) ||
                !copy_in(&count, a[2] + 8, sizeof count))
              return Sys::fail(d::EFAULT_);
            for (uint32_t k = 0; k < count; ++k) {
              uint64_t ext[2];  // offset, length
              if (k > (UINT64_MAX - extents) / 16 ||
                  !copy_in(ext, extents + 16ull * k, sizeof ext))
                return Sys::fail(d::EFAULT_);
              if (fallocate(static_cast<int>(a[0]), FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                            static_cast<off_t>(ext[0]), static_cast<off_t>(ext[1])) != 0)
                return Sys::fail(d::err(errno));
            }
            return Sys::ok();
          }
        }
      }
      // A request nothing here answers is ENOTTY of an open descriptor only: one that is
      // not open is EBADF whatever is asked of it, and is nothing missing.
      if (fcntl(fd, F_GETFD) < 0) return Sys::fail(d::EBADF_);
      ILOG(kMissing, "ioctl %#llx", (unsigned long long)a[1]);
      return Sys::fail(d::ENOTTY_);
    }

    case B_mmap: return do_mmap(a);
    case B_munmap: {
      // A length of nothing is EINVAL, as an address off a page is: XNU unmaps no empty range.
      uint64_t addr = a[0], len = vm::round_up(a[1]);
      if (!a[1] || (addr & (vm::kPage - 1)) || !vm::range_in_guest(addr, len)) return Sys::fail(d::EINVAL_);
      vm::release(addr, len);
      return Sys::ok();
    }
    case B_mprotect: {
      uint64_t addr = a[0], len = 0;
      if (!vm::mprotect_range(addr, a[1], &len)) return Sys::fail(d::EINVAL_);
      int prot = linux_prot(a[2]);
      if (vm::cache_data_protect(addr, len, prot)) return Sys::ok();
      if (prot & PROT_WRITE) vm::note_ro_cache_write(addr, len);
      memobj::on_protect(addr, len, prot);
      Sys r = host(mprotect(reinterpret_cast<void*>(addr), len, prot));
      memobj::bump_maps_gen();
      return r;
    }
    case B_mincore: {
      // mincore(addr, len, vec): a byte per (16 KiB) page: MINCORE_INCORE (1) when the page
      // is in memory (any of the host's pages in it: touching one faults the guest's page).
      // As XNU (tests/abi/mincore.c): no address is refused, not even one no process can
      // have; a page nothing is mapped at reads as MINCORE_ANONYMOUS (0x80) alone.
      // (libsqlite3 checks callers' function pointers this way before it calls them.)
      // A range whose end wraps, by its length or by the end's rounding to a page, is
      // EINVAL; a vector that cannot be written is EFAULT, wherever the range is.
      if (!a[1]) return Sys::ok();
      uint64_t end = a[0] + a[1];
      uint64_t lo = vm::round_down(a[0]), hi = vm::round_up(end);
      if (end < a[0] || hi < end) return Sys::fail(d::EINVAL_);
      uint64_t pages = (hi - lo) / vm::kPage;
      // The bytes go out as XNU's copyout would write them: memory of the guest's that is
      // not there, or not writable, is the caller's EFAULT and no fault of ikernel's.
      uint8_t out[256];
      size_t filled = 0;
      uint64_t written = 0;
      long host_page = sysconf(_SC_PAGESIZE);
      uint64_t per = vm::kPage / static_cast<uint64_t>(host_page);  // host pages in a guest page
      for (uint64_t i = 0; i < pages; ++i) {
        unsigned char hv[16] = {};
        bool in = false, mapped = false;
        // The allocator says whether the guest has anything there (the host has the whole of
        // the guest's address space reserved, so it knows no hole).
        // Each page by itself: a range may begin inside the guest's space and end past it.
        uint64_t page = lo + i * vm::kPage;
        if (per <= sizeof hv && vm::range_in_guest(page, vm::kPage) && !vm::is_free(page, vm::kPage)) {
          // The host refuses a range with a hole in it: one of its pages at a time.
          for (uint64_t k = 0; k < per; ++k) {
            void* at = reinterpret_cast<void*>(page + k * static_cast<uint64_t>(host_page));
            if (::mincore(at, static_cast<size_t>(host_page), hv + k) == 0) {
              mapped = true;
              in |= hv[k] & 1;
            }
          }
        }
        out[filled++] = mapped ? (in ? 1 : 0) : 0x80;
        if (filled == sizeof out || i + 1 == pages) {
          if (!copy_out(a[2] + written, out, filled)) return Sys::fail(d::EFAULT_);
          written += filled;
          filled = 0;
        }
      }
      return Sys::ok();
    }
    case B_madvise: {
      // MADV_ZERO (11): every guest page the range touches reads as zeroes afterwards, or the
      // call fails and malloc and WebKit clear the memory themselves. WebKit asks whether the
      // kernel knows this advice by giving it for a page it mapped PROT_NONE.
      if (a[2] == 11 && a[1]) {
        if (!vm::range_in_guest(a[0], a[1])) return Sys::fail(d::EINVAL_);
        const uint64_t lo = vm::round_down(a[0]);
        switch (memobj::zero(lo, vm::round_up(a[0] + a[1]) - lo)) {
          case 0: break;
          case 2: return Sys::fail(d::EPERM_);    // KERN_PROTECTION_FAILURE
          case 6: return Sys::fail(d::ENOMEM_);   // KERN_RESOURCE_SHORTAGE
          case 8: return Sys::fail(d::ENOTSUP_);  // KERN_NO_ACCESS
          default: return Sys::fail(d::EINVAL_);  // KERN_INVALID_ADDRESS
        }
      }
      // MADV_FREE (5), MADV_FREE_REUSABLE (7): the contents are not needed any more (how
      // malloc gives freed pages back). Linux's MADV_FREE is the same promise: the pages
      // are dropped when memory is short, and a write before that keeps them. It takes
      // private anonymous memory only, which is the only kind this is safe for.
      if ((a[2] == 5 || a[2] == 7) && a[1] && vm::range_in_guest(a[0], a[1])) {
        uint64_t plo = (a[0] + 4095) & ~4095ull, phi = (a[0] + a[1]) & ~4095ull;
        if (plo < phi) madvise(reinterpret_cast<void*>(plo), phi - plo, 8 /*MADV_FREE*/);
      }
      int ladvice = 0;
      if (readahead::darwin_madvise_to_linux(a[2], &ladvice) && a[1]) {
        static const uint64_t host_page = []() {
          long p = sysconf(_SC_PAGESIZE);
          return p > 0 ? static_cast<uint64_t>(p) : 4096ull;
        }();
        uint64_t plo = 0, plen = 0;
        if (readahead::align_advice_range(a[0], a[1], host_page, vm::guest_lo(), vm::guest_hi(),
                                          &plo, &plen)) {
          if (ladvice == MADV_WILLNEED) {
            readahead::advise_willneed_chunked(
                plo, plen, readahead::kMaxGuestMadvWillneed,
                [](uint64_t p, uint64_t n) { (void)madvise(reinterpret_cast<void*>(p), n, MADV_WILLNEED); });
          } else {
            (void)madvise(reinterpret_cast<void*>(plo), plen, ladvice);
          }
        }
      }
      return Sys::ok();
    }
    case B_minherit: return Sys::ok();
    case B_mlock: case B_munlock: return Sys::ok();
    case B_msync: case B_msync_nocancel: {
      // <sys/mman.h>'s flags, whose values are not Linux's. As XNU: the address is on a page,
      // the length is not nothing, and every page of the range is mapped (ENOMEM). The call
      // waits for the data unless it says MS_ASYNC, or only kills or deactivates pages.
      constexpr uint64_t kAsync = 0x1, kKillPages = 0x4, kDeactivate = 0x8, kSync = 0x10;
      uint64_t addr = a[0], len = vm::round_up(a[1]), flags = a[2];
      if (!a[1] || (addr & (vm::kPage - 1)) || len < a[1] || addr + len < addr ||
          (flags & (kSync | kAsync)) == (kSync | kAsync))
        return Sys::fail(d::EINVAL_);
      // The host has the whole of the guest's space reserved, so it knows no hole.
      if (!vm::range_in_guest(addr, len)) return Sys::fail(d::ENOMEM_);
      for (uint64_t page = addr; page < addr + len; page += vm::kPage)
        if (!memobj::remote_pending(page) && vm::page_free_unlocked(page)) return Sys::fail(d::ENOMEM_);
      int how = flags & (kAsync | kKillPages | kDeactivate) ? MS_ASYNC : MS_SYNC;
      return host(msync(reinterpret_cast<void*>(addr), len, how));
    }

    case B_msgget: return sysv_msg::get(static_cast<int32_t>(a[0]), static_cast<int>(a[1]));
    case B_msgsnd: case B_msgsnd_nocancel:
      return sysv_msg::send(static_cast<int>(a[0]), a[1], a[2], static_cast<int>(a[3]));
    case B_msgrcv: case B_msgrcv_nocancel:
      return sysv_msg::receive(static_cast<int>(a[0]), a[1], a[2], static_cast<int64_t>(a[3]),
                               static_cast<int>(a[4]));
    case B_msgctl: return sysv_msg::control(static_cast<int>(a[0]), static_cast<int>(a[1]), a[2]);
    case B_semget: return sysv_sem::get(a[0], a[1], a[2]);
    case B_semctl: return sysv_sem::control(a[0], a[1], a[2], a[3]);
    case B_semop: return sysv_sem::operate(a[0], a[1], a[2]);
    case B_shmget: return sysv_shm::get(static_cast<int32_t>(a[0]), a[1], static_cast<int>(a[2]));
    case B_shmat: return sysv_shm::attach(static_cast<int>(a[0]), a[1], static_cast<int>(a[2]));
    case B_shmdt: return sysv_shm::detach(a[0]);
    case B_shmctl: return sysv_shm::control(static_cast<int>(a[0]), static_cast<int>(a[1]), a[2]);
    case B_getpid: return Sys::ok(static_cast<uint64_t>(proc::self_pid()));
    case B_getppid: return proc::getppid();
    case B_posix_spawn: return proc::posix_spawn(c, a);
    case B_execve: return proc::execve(c, a);
    case B_fork: return proc::fork();
    case B_wait4: case B_wait4_nocancel: return proc::wait4(c, a);
    case B_waitid: case B_waitid_nocancel: return proc::wait_id(c, a);
    case B_pid_suspend: return proc::pid_suspend_resume(static_cast<int32_t>(a[0]), true);
    case B_pid_resume: return proc::pid_suspend_resume(static_cast<int32_t>(a[0]), false);
    case B_getuid: return Sys::ok(proc::cred().ruid);
    case B_geteuid: return Sys::ok(proc::cred().euid);
    case B_getgid: return Sys::ok(proc::cred().rgid);
    case B_getegid: return Sys::ok(proc::cred().egid);
    case B_issetugid: return Sys::ok(proc::cred().sugid ? 1 : 0);
    case B_thread_selfid: return Sys::ok(static_cast<uint64_t>(gettid()));
    case B_getentropy: {
      // getentropy(2) gives at most 256 bytes a call: more is EINVAL, before the buffer is
      // looked at. The bytes go through copy_out, so a buffer that is not the guest's is
      // EFAULT, and none at all is asked of nothing.
      const size_t len = a[1];
      if (len > 256) return Sys::fail(d::EINVAL_);
      if (!len) return Sys::ok();
      uint8_t bytes[256];
      if (getrandom(bytes, len, 0) != static_cast<ssize_t>(len)) return Sys::fail(d::EIO_);
      return copy_out(a[0], bytes, len) ? Sys::ok() : Sys::fail(d::EFAULT_);
    }
    case B_getitimer:
    case B_setitimer: {
      // Darwin arm64 timeval has 32-bit microseconds followed by padding.
      // Linux arm64 uses the whole word. Never treat guest padding as time.
      struct Time { int64_t sec; int32_t usec; int32_t pad; };
      struct Timer { Time interval, value; };
      static_assert(sizeof(Timer) == 32);
      // XNU's selector is unsigned, so a negative one is out of range too.
      const uint32_t which = static_cast<uint32_t>(a[0]);
      if (which > ITIMER_PROF) return Sys::fail(d::EINVAL_);
      // One host process per guest process. The signal bridge maps ALRM, VTALRM and PROF.
      // XNU's order: copy the new value in, copy the old one out, then check the new one
      // and only then arm. A fault or a bad value leaves the timer as it was, and
      // setitimer(which, NULL, old) queries without disarming.
      const uint64_t in = n == B_setitimer ? a[1] : 0;
      const uint64_t out = n == B_getitimer ? a[1] : a[2];
      if (n == B_getitimer && !out) return Sys::fail(d::EFAULT_);
      Timer next{};
      if (in && !copy_in(&next, in, sizeof next)) return Sys::fail(d::EFAULT_);
      if (out) {
        itimerval old{};
        if (getitimer(static_cast<int>(which), &old) < 0) return host(-1);
        Timer t = {{old.it_interval.tv_sec, static_cast<int32_t>(old.it_interval.tv_usec), 0},
                   {old.it_value.tv_sec, static_cast<int32_t>(old.it_value.tv_usec), 0}};
        if (!copy_out(out, &t, sizeof t)) return Sys::fail(d::EFAULT_);
      }
      if (!in) return Sys::ok();
      // XNU's itimerfix: at most 100000000 seconds, microseconds below one second.
      auto valid = [](const Time& v) {
        return v.sec >= 0 && v.sec <= 100000000 && v.usec >= 0 && v.usec < 1000000;
      };
      if (!valid(next.value) || !valid(next.interval)) return Sys::fail(d::EINVAL_);
      itimerval host_next{{next.interval.sec, next.interval.usec}, {next.value.sec, next.value.usec}};
      if (setitimer(static_cast<int>(which), &host_next, nullptr) < 0) return host(-1);
      return Sys::ok();
    }
    case B_gettimeofday: {
      struct timeval tv;
      gettimeofday(&tv, nullptr);
      if (a[0]) {
        int64_t v[2] = {tv.tv_sec, tv.tv_usec};
        if (!copy_out(a[0], v, sizeof v)) return Sys::fail(d::EFAULT_);
      }
      if (a[2]) {
        uint64_t t = commpage::absolute_time();
        if (!copy_out(a[2], &t, sizeof t)) return Sys::fail(d::EFAULT_);
      }
      return Sys::ok(0, 0);
    }
    case B_getrlimit: case B_setrlimit: {
      // Darwin's resource number: _RLIMIT_POSIX_FLAG is bit 12, and the rest is one of
      // RLIM_NLIMITS (XNU's getrlimit and dosetrlimit).
      unsigned which = static_cast<unsigned>(a[0]) & ~0x1000u;
      int r = rlimit::host_resource(which);
      if (r < 0) return Sys::fail(d::EINVAL_);
      struct rlimit rl;
      static_assert(sizeof(rl) == 16);
      // Keep the host's RLIMIT_NOFILE intact: ikernel places internal descriptors (log,
      // inert control sockets, fileports) at high numbers (>= 900, 2000+), and lowering
      // the hard limit in an unprivileged process would permanently break them.
      static std::atomic<uint64_t> g_nofile_cur{rlimit::kInfinity},
          g_nofile_max{rlimit::kInfinity};
      // No limit is RLIM_INFINITY on both sides, which Darwin spells INT64_MAX and Linux
      // ~0: as Linux's, a guest reads a limit of -1 (V8 CHECKs RLIMIT_DATA's is not).
      constexpr uint64_t kDarwinInfinity = 0x7fffffffffffffffull;
      if (n == B_setrlimit) {
        if (!copy_in(&rl, a[1], sizeof rl)) return Sys::fail(d::EFAULT_);
        struct rlimit old;
        uint64_t remembered = g_nofile_max.load(std::memory_order_relaxed);
        if (r == RLIMIT_NOFILE && remembered != rlimit::kInfinity) {
          old.rlim_max = remembered;
        } else if (getrlimit(r, &old) != 0) {
          return Sys::fail(d::err(errno));
        }
        // A soft limit above the hard one is EINVAL; raising the hard limit (or the soft
        // one above it) is the superuser's, EPERM (XNU dosetrlimit).
        switch (rlimit::check_set(rl.rlim_cur, rl.rlim_max, old.rlim_max,
                                  proc::cred().euid == 0)) {
          case rlimit::SetResult::kOk: break;
          case rlimit::SetResult::kInvalid: return Sys::fail(d::EINVAL_);
          case rlimit::SetResult::kPerm: return Sys::fail(d::EPERM_);
        }
        if (r == RLIMIT_NOFILE) {
          g_nofile_cur.store(rl.rlim_cur, std::memory_order_relaxed);
          g_nofile_max.store(rl.rlim_max, std::memory_order_relaxed);
          return Sys::ok();
        }
        if (rl.rlim_cur >= kDarwinInfinity) rl.rlim_cur = RLIM_INFINITY;
        if (rl.rlim_max >= kDarwinInfinity) rl.rlim_max = RLIM_INFINITY;
        setrlimit(r, &rl);  // best effort
        return Sys::ok();
      }
      if (r == RLIMIT_NOFILE) {
        uint64_t cur = g_nofile_cur.load(std::memory_order_relaxed);
        if (cur != rlimit::kInfinity) {
          rl.rlim_cur = cur;
          rl.rlim_max = g_nofile_max.load(std::memory_order_relaxed);
          return copy_out(a[1], &rl, sizeof rl) ? Sys::ok() : Sys::fail(d::EFAULT_);
        }
      }
      if (getrlimit(r, &rl) != 0) return Sys::fail(d::err(errno));
      if (rl.rlim_cur >= kDarwinInfinity) rl.rlim_cur = kDarwinInfinity;
      if (rl.rlim_max >= kDarwinInfinity) rl.rlim_max = kDarwinInfinity;
      return copy_out(a[1], &rl, sizeof rl) ? Sys::ok() : Sys::fail(d::EFAULT_);
    }
    case B_sigsuspend: case B_sigsuspend_nocancel: {
      int err = guest_sigsuspend(c.th, static_cast<uint32_t>(a[0]));
      return err ? Sys::fail(err) : Sys::ok();
    }
    case B_sigaction: {
      int err = guest_sigaction(static_cast<int>(a[0]), a[1], a[2]);
      return err ? Sys::fail(err) : Sys::ok();
    }
    case B_sigprocmask: case B___pthread_sigmask: {
      int err = guest_sigprocmask(c.th, static_cast<int>(a[0]), a[1], a[2]);
      return err ? Sys::fail(err) : Sys::ok();
    }
    case B_sigaltstack: {
      int err = guest_sigaltstack(c.th, a[0], a[1]);
      return err ? Sys::fail(err) : Sys::ok();
    }
    case B___sigwait: case B___sigwait_nocancel: {
      int err = guest_sigwait(c.th, a[0], a[1], n == B___sigwait);
      return err ? Sys::fail(err) : Sys::ok();
    }
    case B_kill: return proc::kill(c, a);
    case B___pthread_kill:
      // Signal zero only probes for a live thread. A joinable pthread can
      // outlive its kernel thread, so check the port in the caller's task.
      if (static_cast<int>(a[1]) == 0) {
        const bool live = thread_with_port(static_cast<uint32_t>(a[0]), [](ThreadHost*, void*) {}, nullptr);
        return live ? Sys::ok() : Sys::fail(d::ESRCH_);
      }
      ILOG(kMissing, "%s(%llu, %llu)", bsd_name(n), (unsigned long long)a[0], (unsigned long long)a[1]);
      return Sys::ok();
    case B___pthread_markcancel:
      return thread_markcancel_port(static_cast<uint32_t>(a[0])) ? Sys::ok() : Sys::fail(d::ESRCH_);
    case B___disable_threadsignal:
      // A thread on its way out (pthread_exit) calls this before its cleanup handlers run: XNU
      // then sets UT_CANCELDISABLE, or a cancellation point in a handler would cancel the thread
      // again. (Its UT_NO_SIGMASK, no more signals for the thread, is not kept here.)
      if (c.th) pthread_cancel::canceled(&c.th->cancel_flags, pthread_cancel::kActionDisable);
      return Sys::ok();
    case B___pthread_canceled:
      return (c.th && pthread_cancel::canceled(&c.th->cancel_flags, static_cast<int32_t>(a[0])))
                 ? Sys::ok()
                 : Sys::fail(d::EINVAL_);

    case B_shared_region_check_np:
      // -1 (DYLD_VM_END_MWL): dyld is done with map_with_linking_np.
      if (a[0] == ~0ull) return Sys::ok();
      return copy_out(a[0], &loader::g_cache.base, 8) ? Sys::ok() : Sys::fail(d::EFAULT_);
    case B_csops: return csops(c, a, false);
    case B_csops_audittoken: return csops(c, a, true);
    case B_ptrace:
      // PT_DENY_ATTACH (31): no debugger is attached; accept cleanly.
      return a[0] == 31 ? Sys::ok() : Sys::fail(d::EPERM_);
    case B___mac_syscall: {
      char policy[64];
      if (int e = copy_in_str(a[0], policy, sizeof policy)) return Sys::fail(e);
      uint32_t call = static_cast<uint32_t>(a[1]);
      if (strcmp(policy, "AMFI") == 0 && call == 90) {
        // amfi_check_dyld_policy_self: allow everything (paths, interposing, printing).
        struct { uint64_t in; uint64_t out_ptr; } args;
        if (!copy_in(&args, a[2], sizeof args)) return Sys::fail(d::EFAULT_);
        uint64_t out = 0x3FF;
        if (args.out_ptr && !copy_out(args.out_ptr, &out, sizeof out)) return Sys::fail(d::EFAULT_);
        return Sys::ok();
      }
      if (strcmp(policy, "AMFI") == 0 && call == 102) {
        // amfi_launch_constraint_matches_process(audit token, lwcr, size, result): every
        // process satisfies every constraint. The result (0x404 bytes) starts with the code,
        // 0 for a match.
        uint64_t result = 0;
        if (!a[2] || a[2] > UINT64_MAX - 0x38 || !copy_in(&result, a[2] + 0x30, sizeof result))
          return Sys::fail(d::EFAULT_);
        uint32_t zero = 0;
        return copy_out(result, &zero, sizeof zero) ? Sys::ok() : Sys::fail(d::EFAULT_);
      }
      if (strcmp(policy, "Sandbox") == 0 && call == 4) {
        // sandbox_container_path_for_pid / _for_audit_token: {pid, pidversion, buffer, size,
        // is_audit_token}. Real XNU returns ENOTSUP when the process has no container, and
        // writes the container path + returns 0 when it does.
        uint64_t args[4];
        if (!copy_in(args, a[2], sizeof args)) return Sys::fail(d::EFAULT_);
        if (args[3] && !vm::range_in_guest(args[2], args[3])) return Sys::fail(d::EFAULT_);
        char cpath[512];
        if (!proc::container_of_pid(static_cast<int32_t>(args[0]), cpath, sizeof cpath))
          return Sys::fail(d::ENOTSUP_);
        size_t need = strlen(cpath) + 1;
        if (args[3] < need) return Sys::fail(d::ENOMEM_);
        return copy_out(args[2], cpath, need) ? Sys::ok() : Sys::fail(d::EFAULT_);
      }
      if (strcmp(policy, "Sandbox") == 0 && call == 0x42) {
        // sandbox_set_container_path_for_audit_token: {pid, pidversion, path_ptr}.
        uint64_t args[3];
        if (!copy_in(args, a[2], sizeof args)) return Sys::fail(d::EFAULT_);
        if (!sandbox::caller_may_manage_containers()) return Sys::fail(d::EPERM_);
        if (!args[2]) return Sys::fail(d::EINVAL_);
        char cpath[512];
        if (int e = copy_in_str(args[2], cpath, sizeof cpath)) return Sys::fail(e);
        if (cpath[0] && cpath[0] != '/') return Sys::fail(d::EINVAL_);
        if (!proc::set_container(static_cast<int32_t>(args[0]), cpath)) return Sys::fail(d::ESRCH_);
        return Sys::ok();
      }
      // With a yes, a program takes its temporary directory inside its container. The argument's
      // shape is only known from an iOS guest, so the other systems keep the answer below.
      if (strcmp(policy, "Sandbox") == 0 && call == 0x43 && identity::ios()) {
        const int e = sandbox::container_expected(a[2]);
        return e ? Sys::fail(e) : Sys::ok();
      }
      if (strcmp(policy, "Sandbox") == 0 && (call == 0 || call == 1 || call == 0x1e)) {
        // sandbox_apply_bytecode, sandbox_init_with_parameters, sandbox_init_from_pid: the
        // process enters a sandbox.
        proc::set_sandboxed();
        return Sys::ok();
      }
      if (strcmp(policy, "Sandbox") == 0 && call == 2) {
        // sandbox_check: {result*, pid, operation, type, filter_arg, ...}. The answer goes to
        // result (the caller presets 0): nonzero for "denied", or, with no operation, for "is
        // sandboxed".
        uint64_t args[3];
        if (!copy_in(args, a[2], sizeof args)) return Sys::fail(d::EFAULT_);
        const int32_t target_pid = static_cast<int32_t>(args[1]);
        uint64_t result = 0;
        if (!args[2]) {
          result = proc::sandboxed(target_pid) ? 1 : 0;
        } else {
          char op[64];
          if (int e = copy_in_str(args[2], op, sizeof op)) return Sys::fail(e);
          // "file-test-existence" is a known path-filtered operation that resolves a path
          // against the subject's policy, with /Applications restricted for containerized
          // non-root iOS apps in the sandbox evaluator. Callers that invoke the raw
          // __mac_syscall("Sandbox", 2, ...) directly, such as Microsoft Authenticator's
          // +[AZFaceAnalyzerCreateOptions load] probing /Applications/Cydia.app/Cydia, expect
          // a denied /Applications probe to surface as an error from the mac syscall rather
          // than result=1; other denied operations and paths keep the result-word convention.
          const bool is_read = strncmp(op, "file-read", 9) == 0;
          const bool is_write = strncmp(op, "file-write", 10) == 0;
          const bool is_test_existence = strcmp(op, "file-test-existence") == 0;
          if (is_read || is_write || is_test_existence) {
            uint64_t extra[2] = {};
            if (copy_in(extra, a[2] + sizeof args, sizeof extra) &&
                (extra[0] & 0xffu) == 1 /*SANDBOX_FILTER_PATH*/ && extra[1]) {
              char gpth[sandbox::kMaxSubjectLen];
              if (copy_in_str(extra[1], gpth, sizeof gpth) == 0 && gpth[0]) {
                char hp[path::kMax], canon[path::kMax];
                const char* target = gpth;
                if (path::resolve(gpth, true, hp, canon) == 0 && canon[0] == '/') target = canon;
                // The sandbox evaluator normalizes its input before applying policy. For
                // existence probes, use the same normalized path to select the syscall
                // response so a failed resolution (e.g. /missing/../Applications/example)
                // cannot disagree with the evaluator. Read/write probes keep their existing
                // path handling.
                char norm[sandbox::kMaxSubjectLen];
                const char* decision_path = target;
                if (is_test_existence && sandbox::normalize_guest_path(target, norm, sizeof norm))
                  decision_path = norm;
                const sandbox::CheckResult sb_check = sandbox::check_path_for_pid(
                    target_pid, decision_path, is_write, is_test_existence && identity::ios());
                switch (sb_check) {
                  case sandbox::CheckResult::kAllow:
                    result = 0;
                    break;
                  case sandbox::CheckResult::kDeny:
                    if (is_test_existence && sandbox::is_app_sandbox_probe_path(decision_path)) {
                      return Sys::fail(d::EPERM_);
                    }
                    result = 1;
                    break;
                  case sandbox::CheckResult::kNoSuchProcess:
                    return Sys::fail(d::ESRCH_);
                  case sandbox::CheckResult::kUnsupported:
                    return Sys::fail(d::ENOTSUP_);
                }
              }
            }
          }
        }
        if (args[2]) {
          // sandbox_query_approval_policy_for_path passes SYSCALL_CHECK_POLICY (call 2) with
          // bit 28 set in args[5], an output buffer in args[8], and an in/out length pointer in
          // args[9]. Report no approval category (*len = 0) so libsystem_sandbox yields NULL
          // instead of strdup("") (which makes QuickLookSupport deny Finder thumbnails/previews).
          uint64_t ext[5] = {};  // args[5..9]: {flags, ..., approval_buf, &approval_len}
          if (copy_in(ext, a[2] + 5 * sizeof(uint64_t), sizeof ext) &&
              (ext[0] & sandbox::kSandboxCheckApprovalPolicyFlag) != 0 && ext[3] && ext[4]) {
            uint64_t cap = 0;
            if (copy_in(&cap, ext[4], sizeof cap) &&
                sandbox::is_approval_policy_query(ext[0], ext[3], ext[4], cap) &&
                vm::range_in_guest(ext[3], cap)) {
              uint8_t nul = 0;
              uint64_t zero = 0;
              if (!copy_out(ext[3], &nul, sizeof nul) || !copy_out(ext[4], &zero, sizeof zero))
                return Sys::fail(d::EFAULT_);
            }
          }
        }
        if (!copy_out(args[0], &result, sizeof result)) return Sys::fail(d::EFAULT_);
        return Sys::ok();
      }
      if (strcmp(policy, "Sandbox") == 0 && call == 0x105) {
        // rootless_set_storage_class: {int64_t fd, const char* storage_class}. Writes the
        // com.apple.rootless extended attribute checked by rootless_check_datavault_flag.
        uint64_t args[2];
        if (!copy_in(args, a[2], sizeof args)) return Sys::fail(d::EFAULT_);
        int fd = static_cast<int>(args[0]);
        if (!args[1]) return Sys::fail(d::EINVAL_);
        char sc[256];
        if (int e = copy_in_str(args[1], sc, sizeof sc)) return Sys::fail(e);
        int r = fsetxattr(fd, "user.com.apple.rootless", sc, strlen(sc), 0);
        if (r < 0 && errno != ENOTSUP && errno != EOPNOTSUPP) return Sys::fail(d::err(errno));
        return Sys::ok();
      }
      if (strcmp(policy, "Sandbox") == 0 && call == 5) {
        // SYSCALL_EXTENSION_ISSUE: {ext_class, type, subject, flags, out_buf, pid, pidversion}.
        // Issues a per-boot HMAC-SHA256 authenticated token into out_buf (libsystem_sandbox
        // allocates 0x3ff0).
        uint64_t args[7];
        if (!copy_in(args, a[2], sizeof args)) return Sys::fail(d::EFAULT_);
        char cls[sandbox::kMaxClassLen] = "com.apple.app-sandbox.read-write";
        if (args[0]) {
          if (int e = copy_in_str(args[0], cls, sizeof cls)) return Sys::fail(e);
        }
        char subj[sandbox::kMaxSubjectLen] = "";
        if (args[2]) {
          if (int e = copy_in_str(args[2], subj, sizeof subj)) return Sys::fail(e);
        }
        char tok[sandbox::kMaxTokenLen];
        const int32_t target_pid = static_cast<int32_t>(args[5]);
        int e = sandbox::issue_extension(cls, static_cast<uint32_t>(args[1]), subj, args[3],
                                         target_pid, tok, sizeof tok);
        if (e) return Sys::fail(e);
        size_t len = strlen(tok) + 1;
        if (!copy_out(args[4], tok, len)) return Sys::fail(d::EFAULT_);
        if (strcmp(cls, "com.apple.sandbox.container") == 0) proc::issue_container(target_pid, subj);
        return Sys::ok();
      }
      if (strcmp(policy, "Sandbox") == 0 && call == 6) {
        // SYSCALL_EXTENSION_CONSUME: {token, token_len, int64_t* handle_out}.
        uint64_t args[3];
        if (!copy_in(args, a[2], sizeof args)) return Sys::fail(d::EFAULT_);
        if (!args[0] || args[1] == 0 || args[1] > sandbox::kMaxTokenLen) return Sys::fail(d::EINVAL_);
        if (args[2] && !vm::range_in_guest(args[2], sizeof(int64_t))) return Sys::fail(d::EFAULT_);
        char tok[sandbox::kMaxTokenLen];
        if (!copy_in(tok, args[0], args[1])) return Sys::fail(d::EFAULT_);
        int64_t h = -1;
        char cpath[sandbox::kMaxSubjectLen] = {};
        if (int e = sandbox::consume_extension(tok, args[1], &h, cpath, sizeof cpath))
          return Sys::fail(e);
        if (args[2] && !copy_out(args[2], &h, sizeof h)) {
          sandbox::release_extension(h);
          return Sys::fail(d::EFAULT_);
        }
        if (cpath[0]) sandbox::assign_container(h, cpath);
        return Sys::ok();
      }
      if (strcmp(policy, "Sandbox") == 0 && call == 7) {
        // SYSCALL_EXTENSION_RELEASE: {int64_t handle}.
        int64_t handle = 0;
        if (!copy_in(&handle, a[2], sizeof handle)) return Sys::fail(d::EFAULT_);
        if (int e = sandbox::release_extension(handle)) return Sys::fail(e);
        return Sys::ok();
      }
      if (strcmp(policy, "Sandbox") == 0) return Sys::ok();
      if (strcmp(policy, "Quarantine") == 0) {
        if (d::g_macos_ssv && call >= 80 && call <= 83) return quarantine_file(call, a[2]);
        if (call == 87) return Sys::ok();  // qtn_proc_apply_to_self
        if (call == 180) {
          // responsibility_get_pid_responsible_for_pid (libquarantine): {pid, u64* responsible
          // pid, u64* its unique id, 0, 0}. A child answers to its parent's (proc::responsible_of),
          // and any process to the one call 181, 183 or 184 named. The unique id is the pid, as
          // proc_info's.
          // Chromium PCHECKs the answer (base/process/process_info_mac.mm): with ENOATTR,
          // Electron apps end at launch.
          uint64_t args[3] = {};
          if (!copy_in(args, a[2], sizeof args)) return Sys::fail(d::EFAULT_);
          if (args[0] == 0 || args[0] > INT32_MAX) return Sys::fail(d::ESRCH_);
          const uint64_t responsible = proc::responsible_of(static_cast<int32_t>(args[0]));
          if (!responsible) return Sys::fail(d::ESRCH_);
          if (args[1] && !copy_out(args[1], &responsible, 8)) return Sys::fail(d::EFAULT_);
          if (args[2] && !copy_out(args[2], &responsible, 8)) return Sys::fail(d::EFAULT_);
          return Sys::ok();
        }
        if (call == 181) {
          // responsibility_set_pid_responsible_for_pid / responsibility_init (libquarantine):
          // {int64_t target_pid, int64_t responsible_pid}. Record when valid, keep returning ok
          // so callers like xpcproxy are never blocked.
          uint64_t args[2] = {};
          if (a[2] && copy_in(args, a[2], sizeof args)) {
            int64_t raw_target = static_cast<int64_t>(args[0]);
            int64_t raw_resp = static_cast<int64_t>(args[1]);
            int32_t tpid = raw_target == 0 ? proc::self_pid() :
                           (raw_target > 0 && raw_target <= INT32_MAX
                                ? static_cast<int32_t>(raw_target)
                                : 0);
            int32_t rpid = raw_resp <= 0 ? 0 :
                           (raw_resp <= INT32_MAX ? static_cast<int32_t>(raw_resp) : -1);
            if (tpid && rpid >= 0) proc::set_responsible(tpid, rpid);
          }
          return Sys::ok();
        }
        if (call == 182) {
          // Process responsibility query (libquarantine responsibility_get_*).
          // macOS tccd calls this on every request to resolve the responsible audit token
          // and executable path when building attribution chains (e.g. Dock's
          // kTCCServiceScreenCapture check for minimized window thumbnails). Without it,
          // ENOATTR fails every attribution lookup. An app's permission covers the tools it
          // runs (/usr/sbin/screencapture) because they answer to the app.
          // Supports both:
          //   - Legacy 10-slot query (responsibility_get_responsible_audit_token_for_audit_token,
          //     and prebuilt tests/guest/bootfixes.c): [0] pid, [1] pidversion,
          //     [2] audit_token_t*, [3..4] path len/buf, [5] unique_id, [6..9] secondary bufs.
          //   - Full 25-slot attribution query (responsibility_get_attribution_for_audittoken):
          //     [2] is null and [10..24] are all non-null pointers:
          //       [10] 16-byte buffer (DO NOT write 32-byte audit_token_t here),
          //       [11] uint64_t* flags (bit 0 = platform binary),
          //       [12..13] size_t* ents_len / void* ents_buf (raw XML plist, ERANGE retries),
          //       [14..15] hosted_path len/buf, [16] 32-byte responsible audit_token_t*,
          //       [17] uint32_t* platform, [18] uint32_t* sdk, [19] uint64_t* csflags,
          //       [20] uint32_t* fsid, [21] uint64_t* fileid, [22..23] hosted_team len/buf,
          //       [24] uint8_t* has_fileid.
          uint64_t args[10] = {};
          if (!copy_in(args, a[2], sizeof args)) return Sys::fail(d::EFAULT_);
          if (args[0] == 0 || args[0] > INT32_MAX) return Sys::fail(d::ESRCH_);
          proc::ResponsibleProcess owner;
          int32_t auid;
          if (!trap::responsible_identity(static_cast<int32_t>(args[0]), &owner, &auid))
            return Sys::fail(d::ESRCH_);
          const proc::Cred& cr = owner.cred;
          int32_t tok[8] = {auid, static_cast<int32_t>(cr.euid),
                            static_cast<int32_t>(cr.egid), static_cast<int32_t>(cr.ruid),
                            static_cast<int32_t>(cr.rgid), owner.pid, owner.asid, 1};

          uint64_t ext[15] = {};  // args[10..24]
          uint64_t ent_cap = 0, hp_cap = 0, ht_cap = 0;
          bool full_attr = false;
          if (args[2] == 0 && copy_in(ext, a[2] + sizeof args, sizeof ext)) {
            bool all_nonnull = true;
            for (uint64_t p : ext) {
              if (!p) { all_nonnull = false; break; }
            }
            if (all_nonnull &&
                copy_in(&ent_cap, ext[2], sizeof ent_cap) &&
                copy_in(&hp_cap, ext[4], sizeof hp_cap) &&
                copy_in(&ht_cap, ext[12], sizeof ht_cap)) {
              full_attr = true;
            }
          }

          if (args[2]) {
            if (!copy_out(args[2], tok, sizeof tok)) return Sys::fail(d::EFAULT_);
          }
          if (args[3] && args[4]) {
            uint64_t cap = 0;
            if (!copy_in(&cap, args[3], sizeof cap)) return Sys::fail(d::EFAULT_);
            const uint64_t len = strlen(owner.path) + 1;
            if (cap < len) return Sys::fail(d::ERANGE_);
            if (!copy_out(args[4], owner.path, len)) return Sys::fail(d::EFAULT_);
            if (!copy_out(args[3], &len, sizeof len)) return Sys::fail(d::EFAULT_);
          }
          if (!full_attr) {
            uint64_t zero = 0;
            if (args[6] && args[7] && !copy_out(args[6], &zero, sizeof zero))
              return Sys::fail(d::EFAULT_);
            if (args[8] && args[9] && !copy_out(args[8], &zero, sizeof zero))
              return Sys::fail(d::EFAULT_);
            return Sys::ok();
          }

          trap::ResponsibilityCodeInfo info{};
          (void)trap::responsibility_code_info(owner.pid, &info);
          auto write_str = [](uint64_t len_ptr, uint64_t buf_ptr, const char* s) -> int {
            uint64_t cap = 0;
            if (!copy_in(&cap, len_ptr, sizeof cap)) return d::EFAULT_;
            if (!s || !s[0]) {
              uint64_t zero = 0;
              return copy_out(len_ptr, &zero, sizeof zero) ? 0 : d::EFAULT_;
            }
            uint64_t len = strlen(s) + 1;
            if (cap < len) {
              if (!copy_out(len_ptr, &len, sizeof len)) return d::EFAULT_;
              return d::ERANGE_;
            }
            if (!copy_out(buf_ptr, s, len)) return d::EFAULT_;
            return copy_out(len_ptr, &len, sizeof len) ? 0 : d::EFAULT_;
          };

          if (args[5]) {
            uint64_t uid = static_cast<uint64_t>(owner.pid);
            if (!copy_out(args[5], &uid, sizeof uid)) return Sys::fail(d::EFAULT_);
          }
          if (args[6] && args[7]) {
            if (int e = write_str(args[6], args[7], info.ident)) return Sys::fail(e);
          }
          if (args[8] && args[9]) {
            if (int e = write_str(args[8], args[9], info.team)) return Sys::fail(e);
          }
          uint64_t fl = info.is_platform ? 1ull : 0ull;
          if (!copy_out(ext[1], &fl, sizeof fl)) return Sys::fail(d::EFAULT_);

          if (info.entitlements_xml.empty()) {
            uint64_t zero = 0;
            if (!copy_out(ext[2], &zero, sizeof zero)) return Sys::fail(d::EFAULT_);
          } else {
            uint64_t need = info.entitlements_xml.size();
            if (ent_cap < need) {
              if (!copy_out(ext[2], &need, sizeof need)) return Sys::fail(d::EFAULT_);
              return Sys::fail(d::ERANGE_);
            }
            if (!copy_out(ext[3], info.entitlements_xml.data(), need) ||
                !copy_out(ext[2], &need, sizeof need))
              return Sys::fail(d::EFAULT_);
          }

          uint64_t z64 = 0;
          uint32_t z32 = 0;
          uint8_t z8 = 0;
          uint64_t cf = info.csflags;
          if (!copy_out(ext[4], &z64, sizeof z64) ||
              !copy_out(ext[6], tok, sizeof tok) ||
              !copy_out(ext[7], &info.platform, sizeof info.platform) ||
              !copy_out(ext[8], &info.sdk, sizeof info.sdk) ||
              !copy_out(ext[9], &cf, sizeof cf) ||
              !copy_out(ext[10], &z32, sizeof z32) ||
              !copy_out(ext[11], &z64, sizeof z64) ||
              !copy_out(ext[12], &z64, sizeof z64) ||
              !copy_out(ext[14], &z8, sizeof z8))
            return Sys::fail(d::EFAULT_);
          return Sys::ok();
        }
        if (call == 183 || call == 184) {
          // responsibility_set_audittoken_responsible_for_self (183) / _for_caller (184):
          // {uint64_t pid, uint64_t pidversion}. Xcode SwiftUI Previews calls 184 for
          // PreviewShellMac and fails with code -1 on ENOATTR.
          uint64_t args[2] = {};
          if (!copy_in(args, a[2], sizeof args)) return Sys::fail(d::EFAULT_);
          if (args[0] == 0) {
            proc::set_responsible(proc::self_pid(), 0);
            return Sys::ok();
          }
          if (args[0] > INT32_MAX ||
              !proc::set_responsible(proc::self_pid(), static_cast<int32_t>(args[0])))
            return Sys::fail(d::ESRCH_);
          return Sys::ok();
        }
        if (call == 185) return Sys::ok();  // responsibility_set_caller_responsible_for_self
        if (call == 186 || call == 187) {
          // responsibility_set_hosted_path (186) / _hosted_team_id (187): {const char*}.
          uint64_t ptr = 0;
          if (!copy_in(&ptr, a[2], sizeof ptr)) return Sys::fail(d::EFAULT_);
          return Sys::ok();
        }
        return Sys::fail(d::ENOATTR_);     // no quarantine attribute on proc/file
      }
      ILOG(kMissing, "__mac_syscall %s %u", policy, call);
      return Sys::fail(d::ENOSYS_);
    }
    case B_sysctl: return sysctl(c, a);
    case B_sysctlbyname: return sysctlbyname(c, a);
    case B_bsdthread_register: {
      uint64_t dq_off = a[5];
      uint32_t tsd_off = threads::g_reg.tsd_offset;
      uint32_t mts_off = threads::g_reg.mach_thread_self_offset;
      const bool has_56 = a[3] && a[4] >= 56;
      const bool has_16 = a[3] && a[4] >= 16;
      const bool app = proc::interactive_main_thread();
      if (has_56) {
        uint8_t data[56];
        if (!copy_in(data, a[3], sizeof data)) return Sys::fail(d::EFAULT_);
        memcpy(&dq_off, data + 8, 8);
        memcpy(&tsd_off, data + 24, 4);
        memcpy(&mts_off, data + 32, 4);
        // main_qos: the main thread's QoS as a pthread priority (1 << (8 + class - 1), the
        // relative priority 0xff). As XNU starts it: user-interactive (class 6) where the
        // process was spawned as an app, otherwise the legacy class (4: qos_class_main() is then
        // QOS_CLASS_DEFAULT, never unspecified).
        uint64_t main_qos = qos_nice::main_priority(app), hint = 0x16f000000ull;
        // mutex_default_policy: what a mutex without a policy of its own gets. 0 is XNU's
        // default (its sysctl kern.pthread_mutex_default_policy): first-fit, on psynch.
        uint32_t policy = 0;
        // The structure is packed: stack_addr_hint, eight bytes, follows
        // mach_thread_self_offset at 36, not at the next multiple of eight
        // (tests/abi/pthread_defaults.c).
        memcpy(data + 16, &main_qos, 8);
        memcpy(data + 36, &hint, 8);   // stack_addr_hint
        memcpy(data + 44, &policy, 4);
        if (!copy_out(a[3] + 16, data + 16, 8) ||
            !copy_out(a[3] + 36, data + 36, 12))
          return Sys::fail(d::EFAULT_);
      } else if (has_16) {
        if (!copy_in(&dq_off, a[3] + 8, 8)) return Sys::fail(d::EFAULT_);
      }
      threads::g_reg.thread_start = a[0];
      threads::g_reg.wqthread = a[1];
      threads::g_reg.pthread_size = a[2];
      threads::g_reg.dispatchqueue_offset = dq_off;
      set_dispatchqueue_offset(dq_off);
      if (has_56) {
        threads::g_reg.tsd_offset = tsd_off;
        threads::g_reg.mach_thread_self_offset = mts_off;
        // An app's main thread draws its frames: the GPU's host gives it the frame's
        // performance hint (gpu.h). Cold-launching foreground apps already registered in
        // exec_image_impl before dyld ran, and background widget/poster/complication .appex
        // extensions are excluded so they do not evict foreground apps from the 31-slot ADPF
        // guest session.
        if (proc::should_send_frame_thread()) gpu::frame_thread();
      }
      threads::registered();
      // FINEPRIO | BSDTHREADCTL | SETSELF | QOS_MAINTENANCE | DISPATCHFUNC | KEVENT |
      // QOS_DEFAULT (no WORKLOOP: libdispatch then delivers events with kevent threads)
      return Sys::ok(0x400000DF);  // + WORKLOOP
    }
    case B_kqueue: return kevent::kqueue_create();
    case B_guarded_kqueue_np: return kevent::kqueue_create();  // (guard*, guardflags)
    case B_kevent: return kevent::kevent(c, 363, a);
    case B_kevent64: return kevent::kevent(c, 369, a);
    case B_kevent_qos: return kevent::kevent(c, 374, a);
    case B_kevent_id: return kevent::kevent(c, 375, a);
    case B_kqueue_workloop_ctl: return kevent::workloop_ctl(a);
    case B_bsdthread_create: return threads::bsdthread_create(c, a);
    case B_bsdthread_terminate: return threads::bsdthread_terminate(c, a);
    case B_workq_open: return Sys::ok();
    case B_workq_kernreturn: return threads::workq_kernreturn(c, a);
    case B_bsdthread_ctl: {
      // (cmd, arg1, arg2, arg3): parallelism queries and SET_SELF QoS updates; QOS_OVERRIDE_*
      // and retired/other commands stay accepted no-ops.
      switch (a[0]) {
        case qos_nice::kCtlQosMaxParallelism: {  // 0x800
          if (a[3] != 0) return Sys::fail(d::EINVAL_);
          int n = cpu_topo::qos_max_parallelism(cpu_topo::info(), a[1], a[2]);
          if (n == -2) return Sys::fail(d::ENOTSUP_);
          return n < 0 ? Sys::fail(d::EINVAL_) : Sys::ok(static_cast<uint64_t>(n));
        }
        case qos_nice::kCtlSetSelf: {  // 0x100: (priority, voucher, flags)
          const auto act = qos_nice::decode_bsdthread_set_self(a[1], a[3]);
          if (!act.err && (act.update_qos || act.clear_rt)) threads::qos_nice_set_self(act);
          int voucher_err = 0;
          if (a[3] & qos_nice::kSetSelfVoucherFlag) {
            uint64_t key = 0;
            if (c.th) {
              key = __atomic_load_n(&c.th->thread_port_key, __ATOMIC_ACQUIRE);
              if (!key && c.th->thread_port) {
                key = ipc::kobject_key(c.th->thread_port, mig::Kobj::kThread);
                if (key) __atomic_store_n(&c.th->thread_port_key, key, __ATOMIC_RELEASE);
              }
            }
            if (ipc::thread_set_voucher_by_key(key, static_cast<uint32_t>(a[2])) != 0)
              voucher_err = d::ENOENT_;
          }
          if (act.err && voucher_err) return Sys::fail(d::EBADMSG_);
          if (act.err) return Sys::fail(act.err);
          if (voucher_err) return Sys::fail(voucher_err);
          return Sys::ok();
        }
        case 0x4000: {  // WORKQ_ALLOW_SIGMASK: (signals)
          const int err = threads::allow_worker_signals(static_cast<uint32_t>(a[1]));
          return err ? Sys::fail(err) : Sys::ok();
        }
        default:
          return Sys::ok();
      }
    }
    case B___semwait_signal: case B___semwait_signal_nocancel: {
      // (cond_sem, mutex_sem, timeout, relative, tv_sec, tv_nsec): nanosleep and the
      // legacy condition variables.
      uint32_t cond = static_cast<uint32_t>(a[0]), mutex = static_cast<uint32_t>(a[1]);
      if (mutex) ipc::semaphore_signal(mutex, false);
      int64_t ns = -1;
      if (a[2]) {
        int64_t sec = static_cast<int64_t>(a[4]), nsec = static_cast<int64_t>(a[5]);
        if (sec < 0) sec = 0;
        if (nsec < 0) nsec = 0;
        if (sec > INT64_MAX / 1000000000ll - 1) ns = INT64_MAX;
        else {
          int64_t s = sec * 1000000000ll;
          ns = nsec > INT64_MAX - s ? INT64_MAX : s + nsec;
        }
      }
      // XNU enters the cancellation point in __semwait_signal after signaling mutex_sem
      // and only aborts when the wait would actually block (an already-signaled cond_sem
      // consumes its token and returns 0, and an invalid cond_sem returns EINVAL).
      pthread_cancel::CancelPointGuard cancel_guard(
          n == B___semwait_signal && c.th ? &c.th->cancel_flags : nullptr);
      if (cond) {
        uint64_t kr = ipc::semaphore_wait(cond, ns, std::nullopt, n == B___semwait_signal ? c.th : nullptr);
        if (kr == 0) return Sys::ok();
        if (kr == 49) return Sys::fail(d::ETIMEDOUT_);
        // KERN_ABORTED: a signal or cancellation ended the wait, which XNU reports as EINTR;
        // a destroyed semaphore is EINVAL.
        return Sys::fail(kr == 14 ? d::EINTR_ : d::EINVAL_);
      }
      if (ns > 0) {
        if (cancel_guard.should_cancel_now()) return Sys::fail(d::EINTR_);
        struct timespec ts = {static_cast<time_t>(ns / 1000000000), static_cast<long>(ns % 1000000000)};
        if (n == B___semwait_signal && c.th) {
          if (guest_cancelable_sleep(c.th, &ts)) return Sys::fail(d::EINTR_);
        } else {
          threads::BlockingGuard bg;
          if (nanosleep(&ts, nullptr) < 0 && errno == EINTR) return Sys::fail(d::EINTR_);
        }
      }
      return Sys::fail(d::ETIMEDOUT_);
    }
    case B_gettid: {
      // gettid(uid*, gid*): the real ids of the identity the calling thread assumed (settid).
      // A thread that assumed none has none to give: ESRCH, and neither pointer is written, as
      // XNU's gettid (bsd/kern/kern_prot.c). Otherwise each id is copied out. An address that
      // is not the guest's is EFAULT here, on purpose: XNU's suword fails with -1, which its
      // arm64 dispatch takes as ERESTART and runs the call again, so the caller never gets
      // past it; EFAULT lets it go on.
      if (!proc::assumed_identity()) return Sys::fail(d::ESRCH_);
      const proc::Cred& cr = proc::cred();
      if (!copy_out(a[0], &cr.ruid, sizeof cr.ruid) || !copy_out(a[1], &cr.rgid, sizeof cr.rgid))
        return Sys::fail(d::EFAULT_);
      return Sys::ok();
    }
    case B_psynch_mutexwait: return psynch_mutexwait(a[0]);
    case B_psynch_mutexdrop: return psynch_mutexdrop(a[0]);
    case B_psynch_cvwait: return psynch_cvwait(c.th, a);
    case B_psynch_cvsignal: return psynch_cvsignal(a);
    case B_psynch_cvbroad: return psynch_cvwake(a[0], true);
    case B_psynch_cvclrprepost: return Sys::ok(0);
    case B_psynch_rw_rdlock: return psynch_rw_lock(0, a);
    case B_psynch_rw_wrlock: return psynch_rw_lock(1, a);
    case B_psynch_rw_unlock: return psynch_rw_unlock(a);
    case B_ulock_wait: return do_ulock_wait(c.th, static_cast<uint32_t>(a[0]), a[1], a[2], a[3] * 1000);
    case B_ulock_wait2: return do_ulock_wait(c.th, static_cast<uint32_t>(a[0]), a[1], a[2], a[3]);
    case B_ulock_wake: return do_ulock_wake(static_cast<uint32_t>(a[0]), a[1]);
    case B_mach_eventlink_signal: return eventlink_result(ipc::eventlink_signal(static_cast<uint32_t>(a[0])), 0);
    case B_mach_eventlink_wait_until: return eventlink_wait_trap(a, false);
    case B_mach_eventlink_signal_wait_until: return eventlink_wait_trap(a, true);
    case B_kdebug_trace64: case B_kdebug_trace: case B_kdebug_trace_string: return Sys::ok();
    case B_kdebug_typefilter: return Sys::fail(d::EINVAL_);
    case B_terminate_with_payload: case B_abort_with_payload: {
      // abort_with_payload(reason_namespace, reason_code, payload, size, reason_string, flags)
      uint64_t str = n == B_abort_with_payload ? a[4] : a[5];
      // terminate_with_payload names one process: XNU refuses pid <= 0 (EINVAL) before it
      // looks at anything else. kill would take it as a process group.
      if (n == B_terminate_with_payload && static_cast<int32_t>(a[0]) <= 0) return Sys::fail(d::EINVAL_);
      char reason[256] = {};
      if (str && copy_in_str(str, reason, sizeof reason) != 0) reason[0] = 0;
      if (n == B_terminate_with_payload && static_cast<int32_t>(a[0]) != proc::self_pid()) {
        // terminate_with_payload(pid, namespace, code, payload, size, reason_string, flags):
        // another process (RunningBoard ending an app or extension): SIGKILL with a reason.
        ILOG(kMissing, "terminate_with_payload: pid %d ends pid %d: %s", proc::self_pid(),
             static_cast<int32_t>(a[0]), reason);
        const uint64_t k[3] = {a[0], 9, 0};
        return proc::kill(c, k);
      }
      logf("ikernel: %s (pid %d %s) namespace %llu code %#llx: %s", bsd_name(n), proc::self_pid(), g_exe_path,
           (unsigned long long)a[n == B_abort_with_payload ? 0 : 1],
           (unsigned long long)a[n == B_abort_with_payload ? 1 : 2], reason);
      log_guest_frames(c.x()[29]);
      log_crash_messages();
      {
        kcdata::CrashInfo ci{};
        ci.darwin_sig = 6;  // SIGABRT
        ci.exc_type = 10;   // EXC_CRASH
        for (int i = 0; i < 29; ++i) ci.x[i] = c.x()[i];
        ci.fp = c.x()[29];
        ci.lr = c.x()[30];
        ci.sp = c.uc->uc_mcontext.sp;
        ci.pc = c.uc->uc_mcontext.pc;
        ci.cpsr = static_cast<uint32_t>(c.uc->uc_mcontext.pstate);
        if (c.th) {
          ci.thread_id = c.th->guest_tid;
        }
        kcdata::report_crash(ci);
      }
      proc::on_exit(6);
      _exit(134);
    }
    case B_openbyid_np: {
      // openbyid_np(fsid_t *fsid, uint64_t *objid, int oflags) -> fd: open what the volume's
      // (fsid, inode) names, with no path in the call at all. Foundation takes this after it
      // has an inode and wants the file again - replacing one in place, and the Files app's zip
      // of a folder, are written that way - so a call that fails here fails a rename that had
      // nothing else wrong with it.
      //
      // XNU reads the two as the separate pointers the call declares, answers the descriptor as
      // the call's own result, and leaves both inputs as the caller wrote them.
      int32_t fsid_pair[2];
      uint64_t ino;
      if (!copy_in(fsid_pair, a[0], sizeof fsid_pair) || !copy_in(&ino, a[1], sizeof ino))
        return Sys::fail(d::EFAULT_);
      const int32_t fsid = fsid_pair[0];
      const int dflags = static_cast<int>(a[2]);
      // The flags are open(2)'s, with O_SYMLINK and O_NOFOLLOW_ANY already among them.
      const int lflags = d::open_flags_to_linux(dflags);
      // The descriptor is the call's result, and it is answered only if it is the file that was
      // named: the volume it is on and its number in it. A cached path that has since been
      // replaced (the same name, another file) would otherwise hand back the wrong one.
      //
      // Nothing that changes the file is asked of open: a path that has been replaced names
      // another file by now, and O_TRUNC or O_CREAT on it would empty or make that other file
      // before the identity below could say it is the wrong one. O_CREAT has nothing to make
      // here in any case - an object number is a file that already exists - so it is dropped
      // and the truncation is the descriptor's own, once the descriptor is known to be right.
      const int destructive = lflags & (O_TRUNC | O_APPEND);
      // getattrlist returns object 2 for a volume root. revisiond reopens
      // that directory by ID before it will store a document version. It
      // has no entry in the inode cache and its Linux inode need not be 2.
      const char* root = volume_root_path(fsid, ino);
      if (ino == 2 && !root) return Sys::fail(d::ENOENT_);
      char guest[path::kMax], local[path::kMax];
      auto try_open = [&](const char* guest, int* err_out, bool* stale_out,
                          bool* walked_link_out) -> int {
        *stale_out = false;
        *walked_link_out = false;
        char name[path::kMax], host[path::kMax];
        strcpy(name, guest);
        // What the process's own root does not hold is not found.
        if (int e = path::to_process_name(name)
                        ? path::resolve(name, !(lflags & O_NOFOLLOW), host, nullptr, nullptr,
                                        (dflags & d::O_NOFOLLOW_ANY_) != 0)
                        : d::ENOENT_) {
          *err_out = e;
          *stale_out = (e == d::ENOENT_ || e == d::ENOTDIR_);
          // ELOOP here is the resolver refusing a link it walked: the path itself is what
          // changed, not only the name at its end.
          *walked_link_out = e == d::ELOOP_;
          return -1;
        }
        auto path_stale = [&]() {
          struct stat st;
          int rc = (lflags & O_NOFOLLOW) ? lstat(host, &st) : stat(host, &st);
          if (rc != 0) return errno == ENOENT || errno == ENOTDIR;
          return static_cast<uint64_t>(st.st_ino) != ino || !identity_matches(fsid, host);
        };
        const bool want_write =
            (lflags & O_ACCMODE) != O_RDONLY || (lflags & (O_CREAT | O_TRUNC | O_APPEND)) != 0;
        if (sandbox::host_path_denied(host, want_write)) {
          *err_out = d::EPERM_;
          *stale_out = path_stale();
          return -1;
        }
        if (want_write && d::is_read_only_host_path(host)) {
          *err_out = d::EROFS_;
          *stale_out = path_stale();
          return -1;
        }
        bool created = false;
        VolumeAccess opening(host);
        if (!opening) {
          *err_out = d::EBUSY_;
          *stale_out = false;
          return -1;
        }
        // O_SYMLINK needs the resolved path: only a link (or a special
        // file) needs O_PATH. A regular file or directory must be readable.
        const int flags = d::open_flags_to_linux(dflags, host);
        int fd = checked_write_open(host, flags & ~(O_CREAT | O_TRUNC), 0, created);
        if (fd < 0) {
          const int e = errno;
          *err_out = d::err(e);
          *stale_out = (e == ENOENT || e == ENOTDIR) || path_stale();
          return -1;
        }
        // The number must be the file's, and the volume the one asked for. A volume this kernel
        // does not mount is not answered: XNU's vnode_getfromid, given an id whose mount it
        // cannot resolve, fails too (bsd/vfs/vfs_syscalls.c), and every id a caller can have
        // come from a call that answers with one of this kernel's own (stat's st_dev,
        // getattrlist's ATTR_CMN_FSID, statfs's f_fsid).
        struct stat got;
        if (fstat(fd, &got) != 0 || !identity_matches(fsid, host) ||
            (root ? !S_ISDIR(got.st_mode) || !fd_guest_path(fd, local) || strcmp(local, root) != 0
                  : static_cast<uint64_t>(got.st_ino) != ino)) {
          close(fd);
          *err_out = d::ENOENT_;
          *stale_out = true;
          return -1;
        }
        return fd;
      };
      InFlightCloexecOpen in_flight((lflags & O_CLOEXEC) != 0);
      int fd = -1;
      int err = d::ENOENT_;
      bool stale = true;
      // A cached pathname whose ancestor has since become a link is as stale as one that is
      // gone: the inode is looked up again below and every candidate is resolved with the same
      // no_link_anywhere, so a link in the path it finds is still refused. The rejected path is
      // not handed back as the hint it is looked up from - unless only its last component is a
      // link, which leaves the directory it names intact: the file renamed inside that
      // directory is still found from the hint, and the walk from the volume's root cannot
      // reach it when it sits below the walk's depth limit.
      bool link_rejected = false;
      bool walked_link = false;
      const bool cached = !root && lookup_inode_path(fsid, ino, guest, sizeof guest);
      if (root) {
        fd = try_open(root, &err, &stale, &walked_link);
      } else if (cached) {
        fd = try_open(guest, &err, &stale, &walked_link);
        if (fd < 0 && err == d::ELOOP_) {
          stale = true;
          link_rejected = walked_link;
        }
        if (fd < 0 && stale && lookup_local_inode_path(fsid, ino, local, sizeof local) &&
            strcmp(local, guest) != 0) {
          fd = try_open(local, &err, &stale, &walked_link);
          if (fd < 0 && err == d::ELOOP_) {
            stale = true;
            link_rejected = link_rejected || walked_link;
          }
        }
      }
      if (!root && fd < 0 && stale) {
        if (find_inode_path(fsid, ino, guest, sizeof guest,
                            cached && !link_rejected ? guest : nullptr)) {
          fd = try_open(guest, &err, &stale, &walked_link);
        } else {
          ILOG(kMissing, "openbyid_np dev %#x ino %llu: not seen", fsid, (unsigned long long)ino);
          err = d::ENOENT_;
        }
      }
      if (fd < 0) return Sys::fail(err);
      if ((destructive & O_TRUNC) && ftruncate(fd, 0) != 0) {
        const int e2 = errno;
        close(fd);
        return Sys::fail(d::err(e2));
      }
      if (destructive & O_APPEND) fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_APPEND);
      if (lflags & O_CLOEXEC) record_exec_cloexec(fd);
      return Sys::ok(static_cast<uint64_t>(fd));
    }
    case B_fsgetpath:
    case B_fsgetpath_ext: {
      // fsgetpath(buf, size, fsid_t*, objid) / fsgetpath_ext(buf, size, fsid_t*, objid, flags)
      uint32_t fsid[2];
      if (!copy_in(fsid, a[2], sizeof fsid)) return Sys::fail(d::EFAULT_);
      char known[path::kMax];
      if (!path_of_id(static_cast<int32_t>(fsid[0]), a[3], known, sizeof known)) {
        ILOG(kMissing, "fsgetpath dev %#x ino %llu", fsid[0], (unsigned long long)a[3]);
        return Sys::fail(d::ENOENT_);
      }
      if (sandbox::guest_path_denied(known, false)) return Sys::fail(d::EPERM_);
      // As XNU's build_path, which finds no way up to the process's root from a file outside it.
      if (!path::to_process_name(known)) return Sys::fail(d::ENOENT_);
      size_t len = strlen(known) + 1;
      if (len > a[1]) return Sys::fail(d::ENOSPC_);
      if (!copy_out(a[0], known, len)) return Sys::fail(d::EFAULT_);
      return Sys::ok(len);
    }
    case B_crossarch_trap: return Sys::fail(d::ENOTSUP_);
    case B_proc_info: return proc_info(c, a);
    case B_proc_info_extended_id: return proc_info_extended_id(c, a);
    default: {
      Sys r;
      if (net_call(n, a, &r)) {
        switch (n) {
          case B_sendto: case B_sendto_nocancel:
            return transfer(a[0], true, r, a[4], a[5]);
          case B_sendmsg: case B_sendmsg_nocancel:
            return transfer(a[0], true, r);
          case B_recvfrom: case B_recvfrom_nocancel: {
            if (a[3] & 2) return r;  // MSG_PEEK
            uint32_t plen = 0;
            if (a[4] && a[5]) (void)copy_in(&plen, a[5], sizeof plen);
            return transfer(a[0], false, r, a[4], plen);
          }
          case B_recvmsg: case B_recvmsg_nocancel:
            return (a[2] & 2) ? r : transfer(a[0], false, r);
          default: return r;
        }
      }
      if (n == B_shm_open || n == B_sem_open) {
        Hold hold(g_pipe_exec_lock);
        if (fs_call(c, n, a, &r)) {
          if (!r.err) note_exec_pipe(static_cast<int>(r.v0));
          return r;
        }
      } else if (fs_call(c, n, a, &r)) {
        return r;
      }
      if (misc_call(c, n, a, &r)) return r;
      static constexpr bsd_aio::Ops kAioOps{
          copy_in,
          vm::range_in_guest,
          memobj::prepare_write,
          prepare_file_read,
          proc::signal_self,
          kLogFd,
      };
      if (bsd_aio::call(n, a, &r, kAioOps, c.th)) return r;
      ILOG(kMissing, "bsd %s (%d)", bsd_name(n), n);
      return Sys::fail(d::ENOSYS_);
    }
  }
}

}  // namespace idroid::trap
