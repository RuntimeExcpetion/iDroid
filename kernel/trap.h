// SPDX-License-Identifier: GPL-3.0-or-later

// Trap dispatch: every guest `svc #0x80` arrives here (SIGSYS from seccomp).
//
// x16 selects the call, as XNU's handle_svc does:
//   0x80000000      platform call (x3 = code: 2 set cthread, 3 get cthread)
//   negative        Mach trap -x16; result (kern_return_t) in x0
//   0               indirect BSD syscall, number in x0, arguments from x1
//   positive        BSD syscall; on error PSTATE.C is set and x0 = errno
#pragma once
#include <sys/stat.h>
#include <sys/types.h>
#include <cstddef>
#include <cstdint>
#include <ucontext.h>
#include <vector>

#include "fsevents.h"

namespace idroid {
struct ThreadHost;
namespace darwin {
struct stat64_;
}
namespace proc {
struct ResponsibleProcess;
}
}

namespace idroid::trap {

struct Ctx {
  ucontext_t* uc;
  ThreadHost* th;
  uint64_t* x() { return reinterpret_cast<uint64_t*>(uc->uc_mcontext.regs); }
};

// A BSD result: err == 0 -> v0 (and v1 for the calls that return two values).
struct Sys {
  int err = 0;
  uint64_t v0 = 0, v1 = 0;
  static Sys ok(uint64_t v = 0, uint64_t v1 = 0) { return {0, v, v1}; }
  static Sys fail(int e) { return {e, 0, 0}; }
};

void dispatch(ucontext_t* uc);
[[noreturn]] void guest_crashed(int sig);

// The guest's memory as XNU's copyin/copyout reach it (bsd_sysctl.cpp): false where the
// bytes are not the guest's or not mapped, which is EFAULT for the caller.
bool copy_in(void* dst, uint64_t src, size_t n);
bool copy_out(uint64_t dst, const void* src, size_t n);

// Implemented per family.
Sys bsd(Ctx& c, int num, const uint64_t* a);
void task_counters(int host_pid, uint8_t (&task)[96], bool want_vsize = true);
uint64_t mach(Ctx& c, int num, const uint64_t* a);

// In a forked child, or on exec once the other threads have ended: forget the old psynch
// mutex handoffs.
void reset_sync_after_fork(bool exec = false);
bool synthetic_device(const char* host_path);
bool is_anonymous_pipe(int fd);
int guest_pipe2(int* fds, int flags);
void close_exec_pipes();
void begin_in_flight_cloexec() __attribute__((weak));
void end_in_flight_cloexec() __attribute__((weak));
void record_exec_cloexec(int fd) __attribute__((weak));
void forget_exec_fd(int fd, uint64_t gen = 0) __attribute__((weak));
void reconcile_exec_fds_after_fork() __attribute__((weak));
int replace_matching_slot(int source, int target, dev_t old_dev, ino_t old_ino) __attribute__((weak));

// NECP result readiness and lifetime (bsd_net.cpp) and effective en0 IPv4 (bsd_if.cpp).
uint32_t net_ipv4_source();
bool net_en0_ipv4(uint32_t* addr, uint32_t* mask);
void necp_route_event();
bool necp_has_route_watch();
void necp_route_tick();
void necp_duplicated(int from, int to, bool clofork = false, bool fileport = false);
int necp_clofork(int fd, int flags = -1);
void net_fd_closed(int fd);
void net_fd_received(int fd);
bool net_is_internal_fd(int fd);
bool icmp_poll_err_is_readable(int fd);
ssize_t icmp_format_errqueue_packet(int fd, uint8_t ee_type, uint8_t ee_code, uint32_t offender_ip,
                                    uint32_t orig_dst_ip, const uint8_t* err_payload,
                                    size_t err_payload_len, bool peek, uint8_t* dst_buf,
                                    size_t dst_cap, bool* truncated_out = nullptr);
uint32_t net_guest_ifindex_to_host(uint32_t gif);
uint32_t net_host_ifindex_to_guest(uint32_t hif);
void necp_before_fork();
void necp_after_fork();
enum class NecpReset { Fork, Spawn, Exec };
void necp_reset(NecpReset how);

// The value of an entitlement in a program's code signature (codesign.cpp): false when it
// is absent or false; otherwise out gets its first string, or "true".
bool entitlement(const char* guest_path, const char* key, char* out, size_t cap);
// Every string of a string or list-of-strings entitlement, each ending in NUL in out: how many.
int entitlement_strings(const char* guest_path, const char* key, char* out, size_t cap);
// Code-signature metadata and raw XML entitlements (without the 8-byte 0xfade7171 blob
// header) for Quarantine call 182 (responsibility_get_attribution_for_audittoken).
struct ResponsibilityCodeInfo {
  char ident[256];
  char team[64];
  uint32_t platform;
  uint32_t sdk;
  uint32_t csflags;
  bool is_platform;
  std::vector<uint8_t> entitlements_xml;
};
bool responsibility_code_info(int32_t pid, ResponsibilityCodeInfo* out);
void codesign_before_fork();
void codesign_after_fork(bool child);

// Shared lock for file status flag changes, initialized before the first fork.
void init_status_lock();
Sys set_fd_nosigpipe(int fd, bool on);
// Hook registered by bsd.cpp so bsd_fs.cpp resolves fixed APFS volume UUIDs from IOKit
// without pulling iokit.cpp into standalone host tests.
using VolumeUuidFn = bool (*)(const char* bsd, uint8_t out[16]);
void set_volume_uuid_resolver(VolumeUuidFn fn);
void reset_volume_uuid_cache_after_fork();
int spawn_open(const char* name, int flags, unsigned mode);
Sys checked_truncate(const char* name, int64_t length);
bool is_open_receiver(int fd);
bool begin_open_exec();
void end_open_exec();
void open_before_fork();
void open_after_fork(bool child);

// Serialize close and replacement against file range operations.
void reset_fd_slots_after_fork();
// Every descriptor of the process, the kernel's own too: only right before its end. False: some
// may still be open.
int open_file_list();  // for close_all_files; -1 also where no other descriptor would be left
bool close_all_files(int list);
// A lock of an open file description (flock, F_OFD_SETLK) outlives the last close where the file is
// mapped, whichever process took it. Whether this one, or the one it was forked from, maps a file
// that may have such a one.
void note_description_lock(int fd);  // before it is taken
void forget_mapped_files();          // exec: the mappings are gone
bool may_hold_mapped_lock();
int close_guest_slot(int fd);
int replace_guest_slot(int from, int to, int flags);

// Shared (fsid, inode) -> guest path cache in shm (bsd_fs.cpp), used by fsgetpath /
// openbyid_np to resolve file-reference URLs and bookmarks across processes.
void init_ino_cache();
void init_locked_files();  // note_description_lock's, before the first fork
// Optional Mac volume backed by an existing casefold directory. Set once at boot.
bool set_casefold_volume(const char* guest);
// Set kern.bootsessionuuid and kern.boottime once before any guest forks.
void init_boot_session();
void record_inode_path(int32_t fsid, uint64_t ino, const char* guest_path, bool listed = false);
void note_inode_path(int32_t fsid, uint64_t ino, const char* guest_path);
void record_dir_path(int32_t fsid, uint64_t ino, const char* guest_path);
bool lookup_inode_path(int32_t fsid, uint64_t ino, char* out, size_t cap);
bool lookup_local_inode_path(int32_t fsid, uint64_t ino, char* out, size_t cap);
// The real name of a file by volume and inode: fsgetpath's answer (path::g_path_of_id).
bool path_of_id(int32_t fsid, uint64_t ino, char* out, size_t cap);
bool find_inode_path(int32_t fsid, uint64_t ino, char* out, size_t cap,
                     const char* stale = nullptr);

// The volumes attached at run time (disk images: kernel/diskimage.cpp), kept in the mount
// table (bsd_fs.cpp) with the fixed ones; the table is in shm (init_ino_cache makes it).
// add_volume gives the new volume's fsid, -1 when the table is full, or -2 when a volume is
// attached or reserved at on already (a reservation whose attach was killed is freed first).
// Guest paths. from: f_mntfromname; name: the volume's (getattrlist ATTR_VOL_NAME); image: the
// image's path; size and free: the volume's (statfs), in bytes. pending: only reserved (its
// folder is not there yet): read-only already (on_attached_volume), but no query sees it (the
// mount table, is_volume, volume_of_image, list_volumes) until publish_volume with its fsid;
// cancel_volume with it gives the slot back. Both only from the process that reserved it. A
// reservation whose process is gone (an attach killed in the middle: no such process, or a
// zombie) is settled by the next add_volume or read-only check that meets it: freed, unless its
// folder is in place already, carrying token (diskimage::kMarkAttr; the attach was killed
// between moving it there and publishing it), then published: a volume mounted, read-only,
// that an eject takes away, never a writable folder the next boot deletes. One whose process
// cannot be told about (/proc unreadable) is kept.
int add_volume(const char* on, const char* from, const char* name, uint32_t flags, const char* image,
               uint64_t image_dev, uint64_t image_ino, uint64_t size, uint64_t free, bool pending = false,
               const char* token = nullptr);
bool publish_volume(int32_t fsid);
bool cancel_volume(int32_t fsid);
// The attached volumes (hdiutil info): at most cap of them, and how many.
struct AttachedVolume {
  char on[256], image[1024];
  int32_t fsid;
  uint64_t size;
};
int list_volumes(AttachedVolume* out, int cap);
bool remove_volume(const char* on);
// An attach or eject is about to make (or move a volume into) a hidden folder of /Volumes
// (diskimage::in_hidden_folder), and it is gone again: while one may be there, a descriptor's
// file is looked at by the read-only checks too (read_only_folders). Their paths are read-only
// whatever this says. One killed in the middle never says it is gone: its folder stays, until
// the next boot, and so does the look at descriptors.
void hidden_folder_made();
void hidden_folder_gone();

// The places of /Volumes, against an attach putting a volume where a guest is making something.
// A guest call that makes a new entry under /Volumes (open with O_CREAT, mkdir, mkfifo,
// symlink, link, rename's or clonefile's destination) holds this from its read-only check to
// its host call; an attach holds it while it reserves its mount point (add_volume). So the
// entry is made either before the reservation, and the mount point is no longer empty for the
// volume to move into (the attach takes another name or fails), or after it, and the check
// refuses it (EROFS): never into a volume placed in between, which an eject or the next boot
// deletes. A shared lock, taken over from a holder that died. Held only for paths under
// /Volumes; with nothing attached ever, nothing is taken.
class VolumePlaces {
 public:
  explicit VolumePlaces(const char* host_path);  // held when host_path is under the guest's /Volumes
  VolumePlaces(const char* a, const char* b);    // held when either is (a rename: RENAME_SWAP makes both)
  VolumePlaces();                                // held (an attach)
  ~VolumePlaces();
  VolumePlaces(const VolumePlaces&) = delete;
  VolumePlaces& operator=(const VolumePlaces&) = delete;

 private:
  bool held_ = false;
};

// Whether a host path is in the guest's /Volumes (not /Volumes itself).
bool under_volumes(const char* host_path);

// A destructive open (write, create, truncate, append) of host_path under /Volumes, which may
// wait (a FIFO's peer, a flock) and must not hold VolumePlaces meanwhile. Under it: the read-only
// check, and the path's folder pinned (O_PATH). The open then goes through out
// ("/proc/self/fd/N/name", the pinned folder's entry), with nothing held: never into a volume
// placed at that folder in between, since the folder it replaced is gone (nothing is made or
// found in it: ENOENT). Gives the pinned folder's descriptor (close it after the open; one of
// the kernel's own, past fileport::kPrivate), -1 for a path not under /Volumes (open host_path
// itself), or -2 with *err a Linux errno (EROFS: read-only; the folder's open error).
int pin_volume_path(const char* host_path, char* out, size_t cap, int* err);
// The mount point of the volume attached from the image file (dev, ino), if there is one.
bool volume_of_image(uint64_t image_dev, uint64_t image_ino, char* on, size_t cap);
// A non-forced eject owns the volume exclusively from before its busy scan
// through removal. Readers register only until their fd or mapping is visible.
// No shared lock is held across a potentially blocking open, flock or /proc walk.
class VolumeAccess {
 public:
  enum class Kind { Open, Eject };
  explicit VolumeAccess(const char* host_path, Kind kind = Kind::Open);
  ~VolumeAccess();
  explicit operator bool() const { return allowed_; }
  VolumeAccess(const VolumeAccess&) = delete;
  VolumeAccess& operator=(const VolumeAccess&) = delete;

 private:
  int volume_ = -1, slot_ = -1;
  uint64_t generation_ = 0;
  bool allowed_ = true;
};

bool is_volume(const char* on);
// Whether any volume is attached; whether there may be any read-only folder of /Volumes (a
// volume attached or reserved, or an attach's or eject's hidden folder); and whether a host
// path is in one (diskimage.h: they are read-only, and darwin::is_read_only_host_path says so).
bool volumes_attached();
bool read_only_folders();
bool on_attached_volume(const char* host_path);

// The device number of the volume a file is on (bsd_fs.cpp): what stat's st_dev, the
// first word of an fsid (statfs, getattrlist) and dyld's file identities all are, one per
// guest mount. By host path (resolved, as path::resolve leaves it) or descriptor; -1 when
// the file is outside the guest's root (pipes, sockets, the host's device nodes).
// root_id: volume_root_id. real: the volume the file is on, not the one the joined volumes report
// (fstatat's AT_REALDEV), where the root is 2.
int32_t volume_dev(const char* host_path, uint64_t* root_id = nullptr, bool real = false);
// Whether the file at host_path answers to fsid: the device it reports (volume_dev), or, for
// a file of a Mac's joined System and Data volumes, also the fsid that statfs gives for "/".
bool identity_matches(int32_t fsid, const char* host_path);
// The device a Mac's joined System and Data volumes report (Data's) when fsid is that of "/";
// fsid itself otherwise.
int32_t joined_dev(int32_t fsid);
int32_t volume_dev(int fd);
// What the guest's stat tells of the file at host_path (bsd.cpp), from the host's `st` of it:
// the guest's owner, mode, flags and times, and the device of its volume. fd: the file opened
// by this process, or -1.
darwin::stat64_ stat_of_file(const char* host_path, struct stat st, int fd = -1, bool follow = true);
Sys quarantine_file(uint32_t call, uint64_t arg);
Sys unlink_file(const char* name);
Sys rename_files(const char* from, const char* to, unsigned flags);
// The object number of the volume root at a guest path (0: it is none), and the path of the root
// with that number on the volume fsid names (nullptr: none).
uint64_t volume_root_id(const char* guest);
const char* volume_root_path(int32_t fsid, uint64_t id);
// Prefix for the physical spelling of a Mac firmlink, or nullptr.
const char* firmlink_mount(const char* guest);

// The FSEvents (fsevents.h) of a call that changes what is at a host path. For a file about to
// be removed or renamed this is made before the call, and posted after it if it succeeded. It
// looks nothing up unless a watcher wants the event.
struct EventFile {
  int32_t type;
  bool known = false;
  fsevents::File file;
  EventFile(int32_t event, const char* host);
  void post(const EventFile* to = nullptr) const;  // to: a rename's destination, before it
};
// After a file or directory was made at host.
void event_created(const char* host);

// The audit user id (auid) for an audit session id (bsd_misc.cpp), or -1 (AU_DEFAUDITID).
int32_t audit_auid_of(int32_t asid);

// The persona a voucher received in a message has for this process (bsd_misc.cpp), given
// the one it was sent with.
uint32_t received_persona(uint32_t sent);

// Snapshot membership and metadata across session adoption/reclamation. Call outside
// the IPC lock; message construction already pins its lookup with that lock.
struct AuditIdentity { int32_t asid, auid; };
AuditIdentity audit_identity_of_pid(int32_t pid);
// The same for the process that answers for pid (proc::responsible_process_of), with its
// session's auid. false: no such process.
bool responsible_identity(int32_t pid, proc::ResponsibleProcess* out, int32_t* auid);

// fchmod_extended(fd, uid, gid, mode, xsecurity) (bsd_fs.cpp): the owner, the mode and the ACL
// (a kauth_filesec; null leaves it, a length of 0 removes it) of a descriptor together, an id
// of -1 or proc::kAuthIdNone or a mode of -1 leaving it alone; the superuser moves the owner and
// the owner moves the group to one of its own. No other thread may close `held` meanwhile. 0 or
// an errno.
int fchmod_extended(int held, uint32_t uid, uint32_t gid, int32_t mode, const void* acl = nullptr,
                    size_t acl_len = 0);

// POSIX named semaphores (bsd_fs.cpp).
Sys named_sem_open(const char* name, int oflag, uint32_t value);
Sys freadlink(int fd, uint64_t buf, size_t cap);
// fsync, fdatasync (data_only) and fcntl's F_FULLFSYNC and F_BARRIERFSYNC: the file is on the
// host's disk when this returns. SQLite and whoever saves a document count on that order.
Sys file_sync(int fd, bool data_only);
Sys make_node(const char* guest_path, int64_t dirfd, uint32_t mode, uint32_t dev);
Sys named_sem_unlink(const char* name);

// APFS fsctl/ffsctl handlers, path getattrlist, and fd setattrlist (bsd_fs.cpp).
bool apfs_fsctl(int fd, uint64_t path_addr, uint32_t req, uint64_t data, uint64_t options, Sys* out);
Sys getattrlist_path(const char* guest_path, uint64_t alist, uint64_t buf, size_t size, uint64_t options);
Sys fsetattrlist_fd(int fd, uint64_t alist, uint64_t buf, size_t size, uint64_t options);

const char* bsd_name(int num);
const char* mach_name(int num);
bool is_internal_exec_fd(int fd);
void reset_darwin_proc_prio();

}  // namespace idroid::trap
