#pragma once

#include "lib.c"
#include "unix.c"

#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>

extern char **environ;

// A child process whose stdout is a pipe to us. Its stdin and stderr are ours.
typedef struct {
  pid_t pid;
  // The read end of the child's stdout.
  i32 stdout_fd;
} UnixProcess;

// Start `argv[0]`, looked up in `PATH`. `argv` ends with a NULL.
__attribute__((unused, warn_unused_result)) static Error
unix_process_spawn(char *const argv[], UnixProcess *dst) {
  assert(argv);
  assert(argv[0]);
  assert(dst);

  i32 fds[2] = {-1, -1};
  if (-1 == pipe(fds)) {
    return unix_error_from_errno(errno);
  }
  assert(fds[0] >= 0);
  assert(fds[1] >= 0);

  posix_spawn_file_actions_t actions;
  i32 ret = posix_spawn_file_actions_init(&actions);
  if (0 != ret) {
    (void)close(fds[0]);
    (void)close(fds[1]);
    return unix_error_from_errno(ret);
  }
  // The child keeps neither end of the pipe, only its stdout onto the write
  // end. The read end staying open in the child would keep the pipe alive.
  ret = posix_spawn_file_actions_adddup2(&actions, fds[1], STDOUT_FILENO);
  if (0 == ret) {
    ret = posix_spawn_file_actions_addclose(&actions, fds[0]);
  }
  if (0 == ret) {
    ret = posix_spawn_file_actions_addclose(&actions, fds[1]);
  }

  pid_t pid = 0;
  if (0 == ret) {
    ret = posix_spawnp(&pid, argv[0], &actions, NULL, argv, environ);
  }
  (void)posix_spawn_file_actions_destroy(&actions);
  // Ours to drop either way: only the child writes.
  (void)close(fds[1]);

  if (0 != ret) {
    (void)close(fds[0]);
    return unix_error_from_errno(ret);
  }
  assert(pid > 0);

  *dst = (UnixProcess){.pid = pid, .stdout_fd = fds[0]};
  return (Error){.kind = ErrKindNone};
}

// Read the child's stdout to the end into `arena`, then reap it. `*dst_status`
// is the exit code, or -1 if a signal killed it. `max_len` bounds the output.
__attribute__((unused, warn_unused_result)) static Error
unix_process_wait_output(UnixProcess *process, Arena *arena, usize max_len,
                         Bytes *dst_output, i32 *dst_status) {
  assert(process);
  assert(process->pid > 0);
  assert(process->stdout_fd >= 0);
  assert(arena);
  assert(max_len > 0);
  assert(dst_output);
  assert(dst_status);

  // Grown in place at the end of the arena, so nothing is copied.
  usize cap = min(max_len, (usize)64 * KiB);
  u8 *const data = arena_alloc(arena, 1, 1, cap);
  usize len = 0;
  Error err = {.kind = data ? ErrKindNone : ErrKindOOM};

  // Each turn reads at least one byte, or ends.
  for (usize turn = 0; turn <= max_len && ErrKindNone == err.kind; turn++) {
    if (len == cap) {
      if (cap == max_len) {
        err = (Error){.kind = ErrKindRange};
        break;
      }
      const usize new_cap = min(max_len, cap * 2);
      if (!arena_extend_last(arena, data, cap, new_cap)) {
        err = (Error){.kind = ErrKindOOM};
        break;
      }
      cap = new_cap;
    }
    assert(len < cap);

    const isize n = read(process->stdout_fd, data + len, cap - len);
    if (-1 == n && EINTR == errno) {
      continue;
    }
    if (-1 == n) {
      err = unix_error_from_errno(errno);
      break;
    }
    if (0 == n) {
      break;
    }
    assert((usize)n <= cap - len);
    len += (usize)n;
  }
  (void)close(process->stdout_fd);
  process->stdout_fd = -1;

  // Reaped even on error, so that no zombie is left.
  i32 status = 0;
  pid_t waited = 0;
  for (usize turn = 0; turn < 1000; turn++) {
    waited = waitpid(process->pid, &status, 0);
    if (!(-1 == waited && EINTR == errno)) {
      break;
    }
  }
  if (-1 == waited) {
    return ErrKindNone == err.kind ? unix_error_from_errno(errno) : err;
  }
  assert(waited == process->pid);
  process->pid = 0;

  if (ErrKindNone != err.kind) {
    return err;
  }

  *dst_output = bytes_make(data, len);
  *dst_status = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
  return (Error){.kind = ErrKindNone};
}

// Stop a child whose output is not wanted, and reap it. Nothing happens if it
// was already reaped, so it can run on every path out.
__attribute__((unused)) static void unix_process_abandon(UnixProcess *process) {
  assert(process);
  if (process->stdout_fd >= 0) {
    (void)close(process->stdout_fd);
    process->stdout_fd = -1;
  }
  if (process->pid <= 0) {
    return;
  }
  (void)kill(process->pid, SIGKILL);
  for (usize turn = 0; turn < 1000; turn++) {
    const pid_t waited = waitpid(process->pid, NULL, 0);
    if (!(-1 == waited && EINTR == errno)) {
      break;
    }
  }
  process->pid = 0;
}
