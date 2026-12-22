#pragma once

#include "lib.c"

#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

// `strerror_r` and not `strerror`: `strerror` hands back a buffer shared by
// the whole process, which is one caller's to hold on to and no other's. This
// is the XSI spelling, the one `_POSIX_C_SOURCE` selects, which answers with 0
// or an error number rather than with a `char *`.
__attribute__((warn_unused_result)) static bool
platform_error_describe(u64 os_error, char *dst, usize dst_len) {
  assert(dst);
  assert(dst_len > 0);

  return 0 == strerror_r((i32)os_error, dst, dst_len);
}

// Map an `errno` onto our own errors. Shared by every syscall wrapper: an
// `errno` means the same thing whichever call produced it, so the mapping
// lives in one place rather than being repeated per wrapper.
//
// Anything not listed is this code calling the kernel wrong, which is what
// `ErrInvalidData` covers: a bad descriptor, a misaligned address, a length
// of zero, an unsupported protection, a socket option that does not apply.
__attribute__((warn_unused_result)) static Error unix_error_from_errno(i32 e) {
  ErrorKind kind = ErrKindInvalidData;

  switch (e) {
  case EACCES:
  case EPERM:
    kind = ErrOSKindPermission;
    break;

  case ENOMEM:
  case ENOBUFS:
    kind = ErrKindOOM;
    break;

  case EOVERFLOW:
    kind = ErrKindRange;
    break;

  case EADDRINUSE:
    kind = ErrKindAddrInUse;
    break;

  // `EAGAIN` and `EWOULDBLOCK` are permitted to be the same value, and on
  // this platform they are, so the second label would be a duplicate case.
  case EAGAIN:
#if EAGAIN != EWOULDBLOCK
  case EWOULDBLOCK:
#endif
    kind = ErrKindAgain;
    break;

  case EINTR:
    kind = ErrKindInterrupted;
    break;

  case ECONNABORTED:
  case ECONNRESET:
  case EPIPE:
    kind = ErrKindConnReset;
    break;

  case EMFILE: // Per process limit.
  case ENFILE: // System wide limit.
    kind = ErrKindTooManyFiles;
    break;

  case EHOSTUNREACH:
    kind = ErrKindHostUnreachable;
    break;

  default:
    kind = ErrKindInvalidData;
    break;
  }

  // The `errno` value rides along with the kind so a caller can render the
  // system's own description. `errno` is never 0 on a real failure, so a
  // `data` of 0 reads as "no OS detail", which is also what the `e == 0`
  // case produces.
  return (Error){.kind = kind, .data = (u64)e};
}

// On success `*res` is the mapping; on failure it is left alone and the
// `errno` `mmap` set is mapped onto an `Error`.
__attribute__((warn_unused_result)) static Error
unix_valloc(Platform *platform, usize bytes_count, u8 **res) {
  (void)platform;

  assert(bytes_count > 0);
  assert(res);

  void *const alloc = mmap(NULL, bytes_count, PROT_READ | PROT_WRITE,
                           MAP_ANON | MAP_PRIVATE, -1, 0);

  if ((void *)-1 == alloc) {
    return unix_error_from_errno(errno);
  }

  *res = alloc;
  return (Error){.kind = ErrKindNone};
}

// Same contract as `unix_valloc`.
__attribute__((warn_unused_result)) static Error
unix_vreserve(Platform *platform, usize bytes_count, u8 **res) {
  (void)platform;

  assert(bytes_count > 0);
  assert(res);

  void *const alloc =
      mmap(NULL, bytes_count, PROT_NONE, MAP_ANON | MAP_PRIVATE, -1, 0);

  if ((void *)-1 == alloc) {
    return unix_error_from_errno(errno);
  }

  *res = alloc;
  return (Error){.kind = ErrKindNone};
}

__attribute__((warn_unused_result)) static usize
unix_get_page_size(Platform *platform) {
  (void)platform;

  const i64 res = sysconf(_SC_PAGE_SIZE);
  assert(-1 != res && "unreachable");

  return (usize)res;
}

__attribute__((warn_unused_result)) static Error
unix_vprotect_none(Platform *platform, void *ptr, usize size) {
  (void)platform;

  if (-1 == mprotect(ptr, size, PROT_NONE)) {
    return unix_error_from_errno(errno);
  }

  return (Error){.kind = ErrKindNone};
}

__attribute__((warn_unused_result)) static Error
unix_vprotect_rw(Platform *platform, void *ptr, usize size) {
  (void)platform;

  if (-1 == mprotect(ptr, size, PROT_READ | PROT_WRITE)) {
    return unix_error_from_errno(errno);
  }

  return (Error){.kind = ErrKindNone};
}

// Every descriptor that reaches the loop is non-blocking. That is not a tuning
// choice: the loop waits for readiness and then retries the syscall, which only
// works if the retry can answer `EAGAIN`. One blocking descriptor would park
// the single thread that runs the loop on the first peer to go quiet, and with
// it every other connection.
__attribute__((warn_unused_result)) static Error unix_set_nonblocking(i32 fd) {
  const i32 flags = fcntl(fd, F_GETFL, 0);
  if (-1 == flags) {
    return unix_error_from_errno(errno);
  }

  if (-1 == fcntl(fd, F_SETFL, flags | O_NONBLOCK)) {
    return unix_error_from_errno(errno);
  }

  return (Error){.kind = ErrKindNone};
}

__attribute__((warn_unused_result)) static Error
unix_socket(Platform *platform, SocketDomain domain, SocketType type, i32 *fd) {
  (void)platform;

  assert(fd);

  i32 unix_domain = 0;
  switch (domain) {
  case SocketDomainIpv4:
    unix_domain = AF_INET;
    break;
  default:
    assert(0 && "todo");
  }

  i32 unix_type = 0;
  switch (type) {
  case SocketTypeUdp:
    unix_type = SOCK_DGRAM;
    break;
  case SocketTypeTcp:
    unix_type = SOCK_STREAM;
    break;
  default:
    assert(0 && "todo");
  }

  const i32 ret = socket(unix_domain, unix_type, 0);

  if (-1 == ret) {
    return unix_error_from_errno(errno);
  }

  {
    const Error err = unix_set_nonblocking(ret);
    if (ErrKindNone != err.kind) {
      (void)close(ret);
      return err;
    }
  }

  *fd = ret;

  return (Error){.kind = ErrKindNone};
}

__attribute__((warn_unused_result)) static Error
unix_listen(Platform *platform, i32 fd, i32 backlog) {
  (void)platform;

  const i32 ret = listen(fd, backlog);

  if (-1 == ret) {
    return unix_error_from_errno(errno);
  }

  return (Error){.kind = ErrKindNone};
}

__attribute__((warn_unused_result)) static i32
unix_open_flags(FileOpenOptions options) {
  i32 unix_options = 0;
  if (FileOpenOptionsReadOnly & options) {
    unix_options |= O_RDONLY;
  } else if (FileOpenOptionsWriteOnly & options) {
    unix_options |= O_WRONLY;
  }
  if (FileOpenOptionsCreate & options) {
    unix_options |= O_CREAT;
  }
  if (FileOpenOptionsTruncate & options) {
    unix_options |= O_TRUNC;
  }
  if (FileOpenOptionsNoFollow & options) {
    unix_options |= O_NOFOLLOW;
  }
  if (FileOpenOptionsDirectory & options) {
    unix_options |= O_DIRECTORY;
  }
  return unix_options;
}

__attribute__((warn_unused_result)) static Error
unix_open_at(Platform *platform, i32 dir_fd, Bytes name,
             FileOpenOptions options, i32 *dst_fd) {
  (void)platform;
  assert(dir_fd >= 0 || PLATFORM_FD_CWD == dir_fd);
  assert(dst_fd);
  // Never created: no mode.
  assert(!(FileOpenOptionsCreate & options));

  char unix_name[4096] = {0};
  if (0 == name.len || bytes_contains_byte(name, 0)) {
    return (Error){.kind = ErrKindInvalidData};
  }
  if (name.len >= sizeof(unix_name)) {
    return (Error){.kind = ErrKindRange, .data = sizeof(unix_name) - 1};
  }
  memcpy(unix_name, name.data, name.len);

  const i32 unix_dir = PLATFORM_FD_CWD == dir_fd ? AT_FDCWD : dir_fd;
  i32 ret = 0;
  do {
    ret = openat(unix_dir, unix_name, unix_open_flags(options) | O_CLOEXEC);
  } while (-1 == ret && EINTR == errno);
  if (-1 == ret) {
    return unix_error_from_errno(errno);
  }
  *dst_fd = ret;
  return (Error){.kind = ErrKindNone};
}

__attribute__((warn_unused_result)) static Error
unix_open(Platform *platform, Bytes path, FileOpenOptions options, i32 *fd) {
  (void)platform;
  assert(fd);

  const i32 unix_options = unix_open_flags(options);

  // Only consulted when `O_CREAT` actually creates the file, and the process
  // umask reduces it from there, so the usual outcome is `0644`. `0666` and
  // not `0777`: nothing this opens is meant to be executable.
  const mode_t unix_mode = 0666;

  // FILE_PATH_MAX
  char unix_path[4096] = {0};
  const usize unix_path_max_len = sizeof(unix_path) - 1;

  if (!path.data || 0 == path.len) {
    return (Error){.kind = ErrKindInvalidData};
  }

  if (path.len > unix_path_max_len) {
    return (Error){.kind = ErrKindRange, .data = unix_path_max_len};
  }

  memcpy(unix_path, path.data, path.len);

  i32 ret = 0;
  do {
    ret = open(unix_path, unix_options, unix_mode);
  } while (-1 == ret && EINTR == errno);

  if (-1 == ret) {
    return unix_error_from_errno(errno);
  }

  *fd = ret;

  return (Error){.kind = ErrKindNone};
}

__attribute__((warn_unused_result)) static Error
unix_tcp_bind_ipv4(Platform *platform, i32 listen_socket, Ipv4Addr *addr) {

  (void)platform;
  assert(addr);

  const Ipv4Addr requested = *addr;
  struct sockaddr_in sock_addr_in = {
      .sin_family = AF_INET,
      .sin_port = htons(addr->port),
      .sin_addr.s_addr = htonl(addr->ip),
  };

  i32 ret = 0;
  do {
    ret = bind(listen_socket, (struct sockaddr *)&sock_addr_in,
               sizeof(sock_addr_in));
  } while (-1 == ret && EINTR == errno);

  if (-1 == ret) {
    return unix_error_from_errno(errno);
  }

  socklen_t sock_size = sizeof(sock_addr_in);
  ret =
      getsockname(listen_socket, (struct sockaddr *)&sock_addr_in, &sock_size);
  if (-1 == ret) {
    return unix_error_from_errno(errno);
  }
  assert(sizeof(sock_addr_in) == sock_size);
  assert(AF_INET == sock_addr_in.sin_family);

  addr->ip = ntohl(sock_addr_in.sin_addr.s_addr);
  addr->port = ntohs(sock_addr_in.sin_port);
  // Port 0 asks the OS to pick one; anything else is kept as is.
  assert(0 != addr->port);
  assert(0 == requested.port || requested.port == addr->port);
  assert(0 == requested.ip || requested.ip == addr->ip);

  return (Error){.kind = ErrKindNone};
}

__attribute__((warn_unused_result)) static Error
unix_accept(Platform *platform, i32 listen_socket, i32 *dst_accept_socket,
            Ipv4Addr *dst_accept_addr) {
  (void)platform;

  assert(dst_accept_socket);
  assert(dst_accept_addr);

  struct sockaddr_in sock_addr_in = {0};
  socklen_t sock_addr_in_len = sizeof(sock_addr_in);

  i32 ret = 0;
  do {
    ret = accept(listen_socket, (struct sockaddr *)&sock_addr_in,
                 &sock_addr_in_len);
  } while (-1 == ret && EINTR == errno);

  if (-1 == ret) {
    return unix_error_from_errno(errno);
  }

  {
    const Error err = unix_set_nonblocking(ret);
    if (ErrKindNone != err.kind) {
      (void)close(ret);
      return err;
    }
  }

  *dst_accept_socket = ret;
  dst_accept_addr->port = ntohs(sock_addr_in.sin_port);
  dst_accept_addr->ip = ntohl(sock_addr_in.sin_addr.s_addr);

  return (Error){.kind = ErrKindNone};
}

__attribute__((warn_unused_result)) static Error
unix_thread_create(Platform *platform, ThreadCallback cb, void *data) {
  (void)platform;

  assert(cb);

  // Nothing ever joins these threads, so the implementation has to reclaim
  // the stack and the thread structure itself once the callback returns.
  pthread_attr_t attr = {0};
  const i32 ret_init = pthread_attr_init(&attr);
  if (0 != ret_init) {
    return unix_error_from_errno(ret_init);
  }
  // Only fails on an invalid detach state, and this one is a constant.
  assert(0 == pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED));

  pthread_t thread = {0};
  // Unlike every other wrapper here, the `pthread_*` calls return the error
  // number directly and leave `errno` untouched.
  const i32 ret = pthread_create(&thread, &attr, cb, data);

  assert(0 == pthread_attr_destroy(&attr));

  if (0 != ret) {
    return unix_error_from_errno(ret);
  }

  return (Error){.kind = ErrKindNone};
}

__attribute__((warn_unused_result)) static Error unix_close(Platform *platform,
                                                            i32 fd) {
  (void)platform;

  const i32 ret = close(fd);

  if (-1 == ret) {
    return unix_error_from_errno(errno);
  }

  return (Error){.kind = ErrKindNone};
}

__attribute__((warn_unused_result)) static Error
unix_close_socket(Platform *platform, i32 fd) {
  (void)platform;

  if (-1 == close(fd)) {
    return unix_error_from_errno(errno);
  }

  return (Error){.kind = ErrKindNone};
}

__attribute__((warn_unused_result)) static Error
unix_enable_socket_reuse(Platform *platform, i32 fd) {
  (void)platform;

  int val = 1;
  const int ret = setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &val, sizeof(val));

  if (-1 == ret) {
    return unix_error_from_errno(errno);
  }

  return (Error){.kind = ErrKindNone};
}

__attribute__((warn_unused_result)) static Error
unix_read(Platform *platform, i32 fd, Bytes data, usize *dst_read) {
  (void)platform;
  assert(dst_read);

  isize ret = 0;
  do {
    ret = read(fd, data.data, data.len);
  } while (-1 == ret && EINTR == errno);

  if (-1 == ret) {
    return unix_error_from_errno(errno);
  }

  assert(ret >= 0);
  *dst_read = (usize)ret;

  return (Error){.kind = ErrKindNone};
}

__attribute__((warn_unused_result)) static Error
unix_write(Platform *platform, i32 fd, Bytes data, usize *dst_written) {
  (void)platform;
  assert(dst_written);

  isize ret = 0;
  do {
    ret = write(fd, data.data, data.len);
  } while (-1 == ret && EINTR == errno);

  if (-1 == ret) {
    return unix_error_from_errno(errno);
  }

  assert(ret >= 0);
  *dst_written = (usize)ret;

  return (Error){.kind = ErrKindNone};
}
__attribute__((warn_unused_result)) static Error
unix_udp_multicast_open_ipv4(Platform *platform, u32 ipv4, i32 *dst_fd) {
  (void)platform;

  assert(dst_fd);

  const i32 fd = socket(AF_INET, SOCK_DGRAM, 0);
  if (-1 == fd) {
    return unix_error_from_errno(errno);
  }

  const u8 ttl = 1;
  if (-1 == setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl))) {
    const Error err = unix_error_from_errno(errno);
    (void)close(fd);
    return err;
  }

  const struct in_addr iface = {.s_addr = htonl(ipv4)};
  if (-1 ==
      setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &iface, sizeof(iface))) {
    const Error err = unix_error_from_errno(errno);
    (void)close(fd);
    return err;
  }

  {
    const Error err = unix_set_nonblocking(fd);
    if (ErrKindNone != err.kind) {
      (void)close(fd);
      return err;
    }
  }

  *dst_fd = fd;

  return (Error){.kind = ErrKindNone};
}

// A connect on a non-blocking socket almost never finishes in the call that
// starts it: it answers `EINPROGRESS`, the loop waits for the socket to become
// writable, and calls this again. That second call is what reports the outcome
// -- `EISCONN` for a connection that came up, the real reason otherwise -- so
// there is no handshake state to keep anywhere.
__attribute__((warn_unused_result)) static Error
unix_connect(Platform *platform, i32 fd, Ipv4Addr addr) {
  (void)platform;

  const struct sockaddr_in sock_addr_in = {
      .sin_family = AF_INET,
      .sin_port = htons(addr.port),
      .sin_addr.s_addr = htonl(addr.ip),
  };

  i32 ret = 0;
  do {
    ret = connect(fd, (const struct sockaddr *)&sock_addr_in,
                  sizeof(sock_addr_in));
  } while (-1 == ret && EINTR == errno);

  if (0 == ret) {
    return (Error){.kind = ErrKindNone};
  }

  switch (errno) {
  // Already up: this was the call after the socket became writable.
  case EISCONN:
    return (Error){.kind = ErrKindNone};

  // Still going. Not a failure, and the answer that tells the loop to wait.
  case EINPROGRESS:
  case EALREADY:
    return (Error){.kind = ErrKindAgain, .data = (u64)errno};

  default:
    return unix_error_from_errno(errno);
  }
}

__attribute__((warn_unused_result)) static Error
unix_send_to(Platform *platform, i32 fd, Ipv4Addr addr, Bytes msg,
             usize *dst_sent) {
  (void)platform;
  assert(dst_sent);

  const struct sockaddr_in sock_addr_in = {
      .sin_family = AF_INET,
      .sin_port = htons(addr.port),
      .sin_addr.s_addr = htonl(addr.ip),
  };

  isize ret = 0;
  do {
    ret = sendto(fd, msg.data, msg.len, 0,
                 (const struct sockaddr *)&sock_addr_in, sizeof(sock_addr_in));
  } while (-1 == ret && EINTR == errno);

  if (-1 == ret) {
    return unix_error_from_errno(errno);
  }

  *dst_sent = (usize)ret;

  return (Error){.kind = ErrKindNone};
}

__attribute__((warn_unused_result)) static Error
unix_file_size(Platform *platform, i32 fd, usize *dst_size) {
  (void)platform;
  assert(dst_size);

  struct stat st = {0};
  const isize ret = fstat(fd, &st);

  if (-1 == ret) {
    return unix_error_from_errno(errno);
  }

  *dst_size = (usize)st.st_size;

  return (Error){.kind = ErrKindNone};
}

__attribute__((warn_unused_result)) static Error
unix_remove_file(Platform *platform, Bytes path) {
  (void)platform;

  // Same bound and the same reason as `unix_open`: the name has to reach the
  // kernel as a NUL terminated string, and `Bytes` carries no terminator.
  char unix_path[4096] = {0};
  const usize unix_path_max_len = sizeof(unix_path) - 1;

  if (!path.data || 0 == path.len) {
    return (Error){.kind = ErrKindInvalidData};
  }

  if (path.len > unix_path_max_len) {
    return (Error){.kind = ErrKindRange, .data = unix_path_max_len};
  }

  memcpy(unix_path, path.data, path.len);

  if (-1 == unlink(unix_path)) {
    return unix_error_from_errno(errno);
  }

  return (Error){.kind = ErrKindNone};
}

__attribute__((warn_unused_result)) static usize
unix_get_process_id(Platform *platform) {
  (void)platform;

  // `getpid` cannot fail, and a pid is never negative.
  const i64 res = (i64)getpid();
  assert(res >= 0);

  return (usize)res;
}

__attribute__((warn_unused_result)) static Error
unix_stdout_silence(Platform *platform, i32 *dst_saved) {
  (void)platform;
  assert(dst_saved);

  // Anything already buffered belongs on the real stdout, so it has to go out
  // before the descriptor underneath it is replaced.
  (void)fflush(stdout);

  const i32 saved = dup(STDOUT_FILENO);
  if (-1 == saved) {
    return unix_error_from_errno(errno);
  }

  const i32 devnull = open("/dev/null", O_WRONLY);
  if (-1 == devnull) {
    const Error err = unix_error_from_errno(errno);
    (void)close(saved);
    return err;
  }

  if (-1 == dup2(devnull, STDOUT_FILENO)) {
    const Error err = unix_error_from_errno(errno);
    (void)close(devnull);
    (void)close(saved);
    return err;
  }

  // `dup2` gave `STDOUT_FILENO` its own reference to the same description.
  (void)close(devnull);

  *dst_saved = saved;

  return (Error){.kind = ErrKindNone};
}

__attribute__((warn_unused_result)) static Error
unix_stdout_restore(Platform *platform, i32 saved) {
  (void)platform;

  // Whatever the silenced stretch wrote went to `/dev/null` and is of no
  // interest, but the stream still has to be emptied against the descriptor
  // it was written for.
  (void)fflush(stdout);

  if (-1 == dup2(saved, STDOUT_FILENO)) {
    const Error err = unix_error_from_errno(errno);
    (void)close(saved);
    return err;
  }

  if (-1 == close(saved)) {
    return unix_error_from_errno(errno);
  }

  return (Error){.kind = ErrKindNone};
}

// The mapping half of `platform_map_file`. What is left of `unix_map_file`:
// opening the file and asking how big it is are operations the loop submits
// now, and this is the part it has no business in, because `mmap` only records
// what a later page fault will do. Nothing waits, so it is not submitted.
__attribute__((warn_unused_result)) static Error
unix_map_fd(Platform *platform, i32 fd, usize size, FileOpenOptions opts,
            Bytes *dst) {
  (void)platform;
  assert(dst);

  i32 unix_opts = 0;
  if (opts & FileOpenOptionsReadOnly) {
    unix_opts = PROT_READ;
  } else if (opts & FileOpenOptionsWriteOnly) {
    unix_opts = PROT_WRITE;
  }

  void *const data = mmap(NULL, size, unix_opts, MAP_PRIVATE, fd, 0);
  if ((void *)-1 == data) {
    return unix_error_from_errno(errno);
  }

  dst->data = data;
  dst->len = size;

  return (Error){.kind = ErrKindNone};
}

// ---------- Watching a directory ----------
//
// A watch is a descriptor that turns readable when files change, so the
// readiness backends wait on it like on a socket, and `watch_async` is one more
// operation of their loop: no thread, and no lock. On Linux it is an inotify
// descriptor, whose events carry the names. On Darwin it is a kqueue of its
// own, holding one `EVFILT_VNODE` registration for the directory and one per
// file; a kqueue turns readable when it has events, and the names are those of
// the files the registrations are for.

// Add `name` to `names` unless it is there. False when there is no room.
__attribute__((warn_unused_result)) static bool
unix_watch_names_add(Bytes *names, usize *names_len, usize names_cap,
                     Bytes name) {
  assert(names);
  assert(names_len);
  assert(*names_len <= names_cap);
  assert(name.len > 0);

  for (usize i = 0; i < *names_len; i++) {
    if (bytes_eq(names[i], name)) {
      return true;
    }
  }
  if (*names_len == names_cap) {
    return false;
  }
  names[*names_len] = name;
  *names_len += 1;
  return true;
}

// `path` as a C string, for the OS, in `arena`.
__attribute__((warn_unused_result)) static char *
unix_watch_path_cstr(Bytes path, Arena *arena) {
  assert(arena);
  assert(path.len > 0);
  assert(!bytes_contains_byte(path, 0));

  char *const res = arena_alloc(arena, 1, 1, path.len + 1);
  if (!res) {
    return NULL;
  }
  memcpy(res, path.data, path.len);
  res[path.len] = 0;
  return res;
}

#ifdef PLATFORM_LINUX
#include <sys/inotify.h>

// Room for many events at once: each is a header and a name of at most
// `NAME_MAX` bytes and a terminator.
#define UNIX_WATCH_BUF_SIZE (64 * KiB)

struct PlatformWatch {
  i32 fd;
  // Read into by `watch_async`. The names it reports point here.
  union {
    struct inotify_event event;
    u8 bytes[UNIX_WATCH_BUF_SIZE];
  } buf;
};

// A save is a write, or a rename over the file, depending on the editor.
#define UNIX_WATCH_INOTIFY_MASK                                                \
  (IN_MODIFY | IN_CLOSE_WRITE | IN_MOVED_TO | IN_MOVED_FROM | IN_DELETE |      \
   IN_ONLYDIR)

__attribute__((warn_unused_result)) static Error
unix_watch_open(Platform *platform, Bytes dir, Arena *arena,
                PlatformWatch **dst) {
  (void)platform;
  assert(arena);
  assert(dst);

  PlatformWatch *const watch =
      arena_alloc(arena, __alignof__(PlatformWatch), sizeof(PlatformWatch), 1);
  char *const dir_cstr = unix_watch_path_cstr(dir, arena);
  if (!watch || !dir_cstr) {
    return (Error){.kind = ErrKindOOM};
  }

  // Non-blocking: an empty read answers `EAGAIN`, which the loop waits on.
  const i32 fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
  if (-1 == fd) {
    return unix_error_from_errno(errno);
  }
  if (-1 == inotify_add_watch(fd, dir_cstr, UNIX_WATCH_INOTIFY_MASK)) {
    const Error err = unix_error_from_errno(errno);
    (void)close(fd);
    return err;
  }

  watch->fd = fd;
  *dst = watch;
  return (Error){.kind = ErrKindNone};
}

static void unix_watch_close(Platform *platform, PlatformWatch *watch) {
  (void)platform;
  assert(watch);
  assert(watch->fd >= 0);

  (void)close(watch->fd);
  watch->fd = -1;
}

// The changes the kernel has, as names. `ErrKindAgain` when there are none.
__attribute__((warn_unused_result)) static Error
unix_watch_read(PlatformWatch *watch, Bytes *names, usize names_cap,
                bool *dst_overflow, usize *dst_len) {
  assert(watch);
  assert(watch->fd >= 0);
  assert(names);
  assert(names_cap > 0);
  assert(dst_overflow);
  assert(dst_len);

  *dst_len = 0;
  *dst_overflow = false;

  const isize ret = read(watch->fd, watch->buf.bytes, sizeof(watch->buf.bytes));
  if (-1 == ret) {
    // A signal is no change: wait again.
    return EINTR == errno ? (Error){.kind = ErrKindAgain}
                          : unix_error_from_errno(errno);
  }
  // The kernel never hands back half an event.
  assert(ret > 0);
  const usize len = (usize)ret;
  assert(len >= sizeof(struct inotify_event));

  usize offset = 0;
  const usize events_max = sizeof(watch->buf.bytes) / sizeof(watch->buf.event);
  for (usize i = 0; i < events_max && offset < len; i++) {
    struct inotify_event event = {0};
    assert(offset + sizeof(event) <= len);
    memcpy(&event, watch->buf.bytes + offset, sizeof(event));
    const usize event_len = sizeof(event) + event.len;
    assert(offset + event_len <= len);

    if (event.mask & IN_Q_OVERFLOW) {
      *dst_overflow = true;
    }
    // About the directory itself when there is no name, e.g. `IN_IGNORED`.
    if (event.len > 0) {
      // Padded with zeroes up to `len`.
      const u8 *const name = watch->buf.bytes + offset + sizeof(event);
      usize name_len = 0;
      for (; name_len < event.len && 0 != name[name_len]; name_len++) {
      }
      if (name_len > 0 &&
          !unix_watch_names_add(names, dst_len, names_cap,
                                bytes_make((u8 *)name, name_len))) {
        *dst_overflow = true;
      }
    }
    offset += event_len;
  }
  assert(offset == len);

  if (0 == *dst_len && !*dst_overflow) {
    return (Error){.kind = ErrKindAgain};
  }
  return (Error){.kind = ErrKindNone};
}
#endif // PLATFORM_LINUX

#ifdef PLATFORM_DARWIN
#include <dirent.h>
#include <sys/event.h>

// One file of the directory, by name. Never moved nor removed, so its index is
// what its registration carries, and its name stays valid for the watch's life.
typedef struct {
  Bytes name;
  // `O_EVTONLY`, or -1 when the name is gone.
  i32 fd;
  u64 inode;
  // The last scan that saw the name.
  u64 scan;
} UnixWatchFile;

struct PlatformWatch {
  // The watch's own kqueue.
  i32 fd;
  // `O_EVTONLY` on the directory, which tells of names added, removed or
  // renamed in it.
  i32 dir_fd;
  char *dir_cstr;
  Arena *arena;
  u64 scan;
  UnixWatchFile files[PLATFORM_WATCH_FILES_MAX];
  usize files_len;
};

// What a file reports: written in place, or replaced.
#define UNIX_WATCH_FILE_NOTES                                                  \
  (NOTE_WRITE | NOTE_EXTEND | NOTE_DELETE | NOTE_RENAME)

// `udata` 0 is the directory, and `i + 1` is `files[i]`.
__attribute__((warn_unused_result)) static Error
unix_watch_register(PlatformWatch *watch, i32 fd, u32 notes, uintptr_t udata) {
  assert(watch);
  assert(fd >= 0);

  struct kevent change = {0};
  EV_SET(&change, (uintptr_t)fd, EVFILT_VNODE, EV_ADD | EV_CLEAR, notes, 0,
         (void *)udata);
  if (-1 == kevent(watch->fd, &change, 1, NULL, 0, NULL)) {
    return unix_error_from_errno(errno);
  }
  return (Error){.kind = ErrKindNone};
}

// Follow every file of the directory as it is now. With `names`, those added,
// replaced or removed since the last scan are reported.
__attribute__((warn_unused_result)) static Error
unix_watch_scan(PlatformWatch *watch, Bytes *names, usize *names_len,
                usize names_cap, bool *overflow) {
  assert(watch);
  assert(overflow);

  watch->scan += 1;
  DIR *const dir = opendir(watch->dir_cstr);
  if (!dir) {
    return unix_error_from_errno(errno);
  }

  Error err = {.kind = ErrKindNone};
  // More entries than files: `.`, `..` and subdirectories are skipped.
  for (usize turn = 0; turn < 2 * PLATFORM_WATCH_FILES_MAX; turn++) {
    const struct dirent *const entry = readdir(dir);
    if (!entry) {
      break;
    }
    if (DT_REG != entry->d_type) {
      continue;
    }
    const Bytes name = bytes_from_cstr(entry->d_name);

    usize idx = 0;
    for (; idx < watch->files_len; idx++) {
      if (bytes_eq(watch->files[idx].name, name)) {
        break;
      }
    }
    if (idx < watch->files_len && watch->files[idx].fd >= 0 &&
        watch->files[idx].inode == entry->d_ino) {
      watch->files[idx].scan = watch->scan;
      continue;
    }

    if (idx == watch->files_len) {
      if (watch->files_len == PLATFORM_WATCH_FILES_MAX) {
        *overflow = true;
        continue;
      }
      u8 *const copy = arena_alloc(watch->arena, 1, 1, name.len);
      if (!copy) {
        err = (Error){.kind = ErrKindOOM};
        break;
      }
      memcpy(copy, name.data, name.len);
      watch->files[idx] = (UnixWatchFile){
          .name = bytes_make(copy, name.len),
          .fd = -1,
      };
      watch->files_len += 1;
    }

    // New, or another file under the name: follow the new one.
    UnixWatchFile *const file = &watch->files[idx];
    if (file->fd >= 0) {
      (void)close(file->fd);
    }
    file->fd = openat(watch->dir_fd, entry->d_name, O_EVTONLY | O_CLOEXEC);
    file->inode = entry->d_ino;
    file->scan = watch->scan;
    if (file->fd >= 0) {
      err = unix_watch_register(watch, file->fd, UNIX_WATCH_FILE_NOTES,
                                (uintptr_t)idx + 1);
      if (ErrKindNone != err.kind) {
        break;
      }
    }
    if (names &&
        !unix_watch_names_add(names, names_len, names_cap, file->name)) {
      *overflow = true;
    }
  }
  (void)closedir(dir);
  if (ErrKindNone != err.kind) {
    return err;
  }

  // Gone since the last scan.
  for (usize i = 0; i < watch->files_len; i++) {
    UnixWatchFile *const file = &watch->files[i];
    if (file->scan + 1 != watch->scan) {
      continue;
    }
    if (file->fd >= 0) {
      (void)close(file->fd);
      file->fd = -1;
    }
    if (names &&
        !unix_watch_names_add(names, names_len, names_cap, file->name)) {
      *overflow = true;
    }
  }
  return (Error){.kind = ErrKindNone};
}

static void unix_watch_close(Platform *platform, PlatformWatch *watch) {
  (void)platform;
  assert(watch);
  assert(watch->fd >= 0);

  for (usize i = 0; i < watch->files_len; i++) {
    if (watch->files[i].fd >= 0) {
      (void)close(watch->files[i].fd);
      watch->files[i].fd = -1;
    }
  }
  if (watch->dir_fd >= 0) {
    (void)close(watch->dir_fd);
    watch->dir_fd = -1;
  }
  (void)close(watch->fd);
  watch->fd = -1;
}

__attribute__((warn_unused_result)) static Error
unix_watch_open(Platform *platform, Bytes dir, Arena *arena,
                PlatformWatch **dst) {
  assert(arena);
  assert(dst);

  PlatformWatch *const watch =
      arena_alloc(arena, __alignof__(PlatformWatch), sizeof(PlatformWatch), 1);
  char *const dir_cstr = unix_watch_path_cstr(dir, arena);
  if (!watch || !dir_cstr) {
    return (Error){.kind = ErrKindOOM};
  }
  *watch = (PlatformWatch){
      .fd = -1, .dir_fd = -1, .dir_cstr = dir_cstr, .arena = arena};

  watch->fd = kqueue();
  if (-1 == watch->fd) {
    return unix_error_from_errno(errno);
  }
  watch->dir_fd = open(dir_cstr, O_EVTONLY | O_DIRECTORY | O_CLOEXEC);
  Error err = -1 == watch->dir_fd
                  ? unix_error_from_errno(errno)
                  : unix_watch_register(watch, watch->dir_fd, NOTE_WRITE, 0);
  if (ErrKindNone == err.kind) {
    bool overflow = false;
    err = unix_watch_scan(watch, NULL, NULL, 0, &overflow);
    // The files past the limit are not followed: changes to them go unseen.
    if (overflow && ErrKindNone == err.kind) {
      err = (Error){.kind = ErrKindTooManyFiles};
    }
  }
  if (ErrKindNone != err.kind) {
    unix_watch_close(platform, watch);
    return err;
  }

  *dst = watch;
  return (Error){.kind = ErrKindNone};
}

// How many events one read takes. The rest are there for the next one.
#define UNIX_WATCH_EVENTS_MAX 256

// The changes the kernel has, as names. `ErrKindAgain` when there are none.
__attribute__((warn_unused_result)) static Error
unix_watch_read(PlatformWatch *watch, Bytes *names, usize names_cap,
                bool *dst_overflow, usize *dst_len) {
  assert(watch);
  assert(watch->fd >= 0);
  assert(names);
  assert(names_cap > 0);
  assert(dst_overflow);
  assert(dst_len);

  *dst_len = 0;
  *dst_overflow = false;

  struct kevent events[UNIX_WATCH_EVENTS_MAX] = {0};
  const struct timespec no_wait = {0};
  const i32 ret =
      kevent(watch->fd, NULL, 0, events, UNIX_WATCH_EVENTS_MAX, &no_wait);
  if (-1 == ret) {
    return EINTR == errno ? (Error){.kind = ErrKindAgain}
                          : unix_error_from_errno(errno);
  }
  assert(ret <= UNIX_WATCH_EVENTS_MAX);

  bool scan = false;
  for (i32 i = 0; i < ret; i++) {
    const uintptr_t udata = (uintptr_t)events[i].udata;
    if (0 == udata) {
      scan = true;
      continue;
    }
    assert(udata <= watch->files_len);
    UnixWatchFile *const file = &watch->files[udata - 1];
    // Closing a descriptor drops its events, but not one taken in this read.
    if (file->fd != (i32)events[i].ident) {
      continue;
    }
    if (!unix_watch_names_add(names, dst_len, names_cap, file->name)) {
      *dst_overflow = true;
    }
    // Replaced or removed: what has the name now is found by a scan.
    if (events[i].fflags & (NOTE_DELETE | NOTE_RENAME)) {
      (void)close(file->fd);
      file->fd = -1;
      scan = true;
    }
  }
  if (scan) {
    const Error err =
        unix_watch_scan(watch, names, dst_len, names_cap, dst_overflow);
    if (ErrKindNone != err.kind) {
      return err;
    }
  }

  if (0 == *dst_len && !*dst_overflow) {
    return (Error){.kind = ErrKindAgain};
  }
  return (Error){.kind = ErrKindNone};
}
#endif // PLATFORM_DARWIN

// Shared by every Unix backend built on readiness -- kqueue on Darwin, epoll on
// Linux -- because once the multiplexer has said a descriptor is ready, what is
// left is the same syscall either way. Only the saying differs, and that is
// what stays in the platform file.
//
// A future io_uring backend uses neither of these: there the kernel makes the
// syscall, so it builds a submission entry out of the same `PlatformAction`
// rather than coming through here.

// Can this operation answer `ErrKindAgain`, and so be worth waiting on? An
// operation on a file answers or fails, and no multiplexer has anything to say
// about it.
__attribute__((warn_unused_result)) static bool
unix_platform_action_can_wait(PlatformActionKind kind) {
  switch (kind) {
  case PlatformActionKindRead:
  case PlatformActionKindWrite:
  case PlatformActionKindAccept:
  case PlatformActionKindConnect:
  case PlatformActionKindSendTo:
  case PlatformActionKindWatch:
    return true;

  case PlatformActionKindNone:
  case PlatformActionKindOpen:
  case PlatformActionKindClose:
  case PlatformActionKindFileSize:
  case PlatformActionKindRemoveFile:
    return false;
  }

  assert(0 && "unreachable");
  return false;
}

// Try the operation once. Whatever it answers is the answer, `ErrKindAgain`
// included: it is the backend above that turns that one into a wait.
__attribute__((warn_unused_result)) static Error
unix_platform_perform(Platform *platform, PlatformCompletion *completion,
                      i32 fd, usize *dst_res) {
  assert(platform);
  assert(completion);
  assert(dst_res);

  Error err = {.kind = ErrKindNone};
  usize res = 0;

  switch (completion->action.kind) {
  // The one operation with no descriptor to act on: it produces one, which is
  // what it reports.
  case PlatformActionKindOpen: {
    assert(-1 == fd);
    i32 opened = -1;
    err = unix_open(platform, completion->action.v.open.path,
                    completion->action.v.open.options, &opened);
    if (ErrKindNone == err.kind) {
      assert(opened >= 0);
      res = (usize)(u32)opened;
    }
  } break;

  case PlatformActionKindClose:
    err = unix_close(platform, fd);
    break;

  case PlatformActionKindRead:
    err = unix_read(platform, fd, completion->action.v.read.data, &res);
    break;

  case PlatformActionKindWrite:
    err = unix_write(platform, fd, completion->action.v.write.data, &res);
    break;

  // `fd` is the listener; what it reports is the connection.
  case PlatformActionKindAccept: {
    i32 accepted = -1;
    err =
        unix_accept(platform, fd, &accepted, &completion->action.v.accept.addr);
    if (ErrKindNone == err.kind) {
      assert(accepted >= 0);
      res = (usize)(u32)accepted;
    }
  } break;

  case PlatformActionKindConnect:
    err = unix_connect(platform, fd, completion->action.v.connect.addr);
    break;

  case PlatformActionKindSendTo:
    err = unix_send_to(platform, fd, completion->action.v.send_to.addr,
                       completion->action.v.send_to.data, &res);
    break;

  case PlatformActionKindFileSize:
    err = unix_file_size(platform, fd, &res);
    break;

  // Works on a name, so it has no descriptor either.
  case PlatformActionKindRemoveFile:
    assert(-1 == fd);
    err = unix_remove_file(platform, completion->action.v.remove_file.path);
    break;

  case PlatformActionKindWatch: {
    PlatformWatch *const watch = completion->action.v.watch.watch;
    assert(watch);
    assert(fd == watch->fd);
    err = unix_watch_read(watch, completion->action.v.watch.names,
                          completion->action.v.watch.names_cap,
                          &completion->action.v.watch.overflow, &res);
  } break;

  // A completion reported without an action is this code having got a slot
  // wrong, not anything the operating system could have said.
  case PlatformActionKindNone:
    assert(0 && "unreachable");
    break;
  }

  *dst_res = res;

  return err;
}

// The clock behind every deadline, shared by both readiness backends: the
// kernel makes no distinction here, so neither does this.
//
// `CLOCK_MONOTONIC` and not `CLOCK_REALTIME`: a deadline has to survive the
// clock being set, and a realtime clock stepping back an hour would hold every
// connection open for an hour. Darwin's is `mach_absolute_time` with the
// timebase already applied, so there is no `mach_timebase_info` to do by hand.
__attribute__((warn_unused_result)) static u64
unix_monotonic_ns(Platform *platform) {
  (void)platform;

  struct timespec ts = {0};
  // Nothing to report: the clock exists and the pointer is this stack frame's,
  // which are the only two things the call can object to.
  assert(0 == clock_gettime(CLOCK_MONOTONIC, &ts));

  return (u64)ts.tv_sec * Second + (u64)ts.tv_nsec;
}

__attribute__((warn_unused_result)) static Error
unix_dns_resolve(Platform *platform, Bytes hostname, u16 port,
                 Ipv4Addr *dst_addrs, usize *dst_addrs_len, usize addrs_cap) {
  assert(platform);
  assert(dst_addrs);
  assert(dst_addrs_len);
  assert(addrs_cap > 0);

  const usize max_hostname_len = 255;
  if (!hostname.data || 0 == hostname.len || hostname.len > max_hostname_len) {
    return (Error){.kind = ErrKindInvalidData};
  }

  *dst_addrs_len = 0;

  struct addrinfo hints = {0};
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_protocol = IPPROTO_TCP;
  hints.ai_family = AF_INET; // FIXME: Only support IPV4 for now.

  struct addrinfo *addr_info = NULL;

  char hostname_cstr[256] = {0};
  assert(sizeof(hostname_cstr) == 1 + max_hostname_len);

  memcpy(hostname_cstr, hostname.data,
         min(hostname.len, sizeof(hostname_cstr) - 1));

  char port_cstr[6] = {0};
  snprintf(port_cstr, sizeof(port_cstr), "%hu", port);

  const i32 res = getaddrinfo(hostname_cstr, port_cstr, &hints, &addr_info);
  if (EAI_SYSTEM == res) {
    return unix_error_from_errno(errno);
  }
  if (0 != res) {
    return (Error){.kind = ErrKindInvalidData};
  }

  Error err = {0};

  struct addrinfo *it = addr_info;
  for (usize _i = 0; _i < 256; _i++) {
    assert(*dst_addrs_len <= addrs_cap);

    if (NULL == it) {
      goto end;
    }

    assert(it->ai_family == AF_INET);

    // Too many?
    if (*dst_addrs_len == addrs_cap) {
      goto end;
    }

    if (NULL == it->ai_addr) {
      err = (Error){.kind = ErrKindInvalidData};
      goto end;
    }

    struct sockaddr_in sockaddr = {0};
    assert(sizeof(sockaddr) >= it->ai_addrlen);
    memcpy(&sockaddr, it->ai_addr, it->ai_addrlen);

    dst_addrs[*dst_addrs_len] = (Ipv4Addr){
        .ip = ntohl(sockaddr.sin_addr.s_addr),
        .port = ntohs(sockaddr.sin_port),
    };
    *dst_addrs_len += 1;

    it = it->ai_next;
  }

end:
  freeaddrinfo(addr_info);

  return err;
}

__attribute__((warn_unused_result)) static Platform *env_platform_make(void) {
  static Platform platform = {
      .get_page_size = unix_get_page_size,
      .valloc = unix_valloc,
      .vreserve = unix_vreserve,
      .vprotect_none = unix_vprotect_none,
      .vprotect_rw = unix_vprotect_rw,
      .get_process_id = unix_get_process_id,

      .socket = unix_socket,
      .listen = unix_listen,
      .tcp_bind_ipv4 = unix_tcp_bind_ipv4,
      .enable_socket_reuse = unix_enable_socket_reuse,
      .udp_multicast_open_ipv4 = unix_udp_multicast_open_ipv4,
      .close_socket = unix_close_socket,
      .map_fd = unix_map_fd,

      .open = unix_open,
      .open_at = unix_open_at,
      .close = unix_close,
      .read = unix_read,
      .write = unix_write,
      .accept = unix_accept,
      .connect = unix_connect,
      .send_to = unix_send_to,
      .file_size = unix_file_size,
      .remove_file = unix_remove_file,
      .dns_resolve = unix_dns_resolve,
      .watch_open = unix_watch_open,
      .watch_close = unix_watch_close,

      .thread_create = unix_thread_create,

      .stdout_silence = unix_stdout_silence,
      .stdout_restore = unix_stdout_restore,
  };

  return &platform;
}

// ---------- The running executable ----------

#ifdef PLATFORM_DARWIN
#include <mach-o/dyld.h>
#endif

// A path to the file of the running program, valid as long as `arena`. Not
// necessarily canonical.
__attribute__((unused, warn_unused_result)) static Error
unix_executable_path(Arena *arena, Bytes *dst) {
  assert(arena);
  assert(dst);
#ifdef PLATFORM_DARWIN
  u32 size = 0;
  // Only gives the size.
  (void)_NSGetExecutablePath(NULL, &size);
  if (0 == size) {
    return (Error){.kind = ErrKindInvalidData};
  }
  char *const path = arena_alloc(arena, 1, 1, size);
  if (!path) {
    return (Error){.kind = ErrKindOOM};
  }
  if (0 != _NSGetExecutablePath(path, &size)) {
    return (Error){.kind = ErrKindInvalidData};
  }
  *dst = bytes_from_cstr(path);
#else
  (void)arena;
  // A link to it, which can be opened as it.
  *dst = S("/proc/self/exe");
#endif
  return (Error){.kind = ErrKindNone};
}
