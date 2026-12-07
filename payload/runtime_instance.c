/* SPDX-License-Identifier: GPL-3.0-or-later */
#if !defined(__PROSPERO__) && !defined(_DEFAULT_SOURCE)
#define _DEFAULT_SOURCE 1
#endif

#include "runtime_instance.h"
#include <string.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

static int pid_failure(storage_status_t *status, storage_stage_t stage,
                       int error) {
    return storage_failure(status, stage, error);
}

static int op_flock(const runtime_instance_ops_t *ops, int fd, int operation) {
    return ops && ops->flock_fn ? ops->flock_fn(fd, operation, ops->context)
                                : flock(fd, operation);
}
static int op_close(const runtime_instance_ops_t *ops, int fd) {
    return ops && ops->close_fn ? ops->close_fn(fd, ops->context) : close(fd);
}
static off_t op_lseek(const runtime_instance_ops_t *ops, int fd, off_t offset,
                      int whence) {
    return ops && ops->lseek_fn
        ? ops->lseek_fn(fd, offset, whence, ops->context)
        : lseek(fd, offset, whence);
}
static ssize_t op_read(const runtime_instance_ops_t *ops, int fd, void *buffer,
                       size_t length) {
    return ops && ops->read_fn
        ? ops->read_fn(fd, buffer, length, ops->context)
        : read(fd, buffer, length);
}

static int read_pid_file(int fd, pid_t *out_pid, storage_status_t *status,
                         const runtime_instance_ops_t *ops) {
    char contents[32];
    if (!out_pid) return pid_failure(status, STORAGE_PID_ARGUMENT, EINVAL);
    if (op_lseek(ops, fd, 0, SEEK_SET) < 0)
        return pid_failure(status, STORAGE_PID_SEEK, errno);
    ssize_t length = op_read(ops, fd, contents, sizeof(contents) - 1);
    if (length < 0) return pid_failure(status, STORAGE_PID_READ, errno);
    if (length == 0) {
        *out_pid = 0;
        return 0;
    }
    if ((size_t)length >= sizeof(contents) - 1)
        return pid_failure(status, STORAGE_PID_READ, EINVAL);
    if (contents[length - 1] == '\n') --length;
    if (length <= 0) return pid_failure(status, STORAGE_PID_READ, EINVAL);
    contents[length] = '\0';
    for (ssize_t i = 0; i < length; ++i) {
        if (contents[i] < '0' || contents[i] > '9')
            return pid_failure(status, STORAGE_PID_READ, EINVAL);
    }
    errno = 0;
    char *end = NULL;
    long parsed = strtol(contents, &end, 10);
    if (errno != 0 || !end || *end != '\0' || parsed <= 0 ||
        parsed > INT_MAX)
        return pid_failure(status, STORAGE_PID_READ, EINVAL);
    *out_pid = (pid_t)parsed;
    return 0;
}

static int close_after_error(int fd, int error,
                             const runtime_instance_ops_t *ops) {
    if (fd >= 0) {
        (void)op_flock(ops, fd, LOCK_UN);
        (void)op_close(ops, fd);
    }
    errno = error;
    return -1;
}

static int close_pid_error(int fd, storage_status_t *status,
                           storage_stage_t stage, int error,
                           const runtime_instance_ops_t *ops) {
    (void)close_after_error(fd, error, ops);
    return pid_failure(status, stage, error);
}

static int write_pid_file(int fd, pid_t pid, storage_status_t *status,
                          const runtime_instance_ops_t *ops) {
    char contents[32];
    int length = snprintf(contents, sizeof(contents), "%ld", (long)pid);
    if (length <= 0 || (size_t)length >= sizeof(contents))
        return pid_failure(status, STORAGE_PID_WRITE, EOVERFLOW);
    int truncate_result = ops && ops->ftruncate_fn
        ? ops->ftruncate_fn(fd, 0, ops->context) : ftruncate(fd, 0);
    if (truncate_result != 0)
        return pid_failure(status, STORAGE_PID_TRUNCATE, errno);
    if (op_lseek(ops, fd, 0, SEEK_SET) < 0)
        return pid_failure(status, STORAGE_PID_SEEK, errno);
    ssize_t written = 0;
    while (written < length) {
        ssize_t result = ops && ops->write_fn
            ? ops->write_fn(fd, contents + written,
                            (size_t)(length - written), ops->context)
            : write(fd, contents + written, (size_t)(length - written));
        if (result < 0) {
            if (errno == EINTR) continue;
            return pid_failure(status, STORAGE_PID_WRITE, errno);
        }
        if (result == 0)
            return pid_failure(status, STORAGE_PID_WRITE, EIO);
        written += result;
    }
    /* On the disk now: a power loss right after start would otherwise leave the file as zeros. */
    if (!(ops && ops->write_fn)) (void)fsync(fd);
    return 0;
}

int runtime_instance_acquire_report_with_ops(
    const char *path, int *out_fd, storage_status_t *status,
    const runtime_instance_ops_t *ops) {
    storage_status_clear(status);
    if (!path || !out_fd)
        return pid_failure(status, STORAGE_PID_ARGUMENT, EINVAL);
    *out_fd = -1;
    int fd = ops && ops->open_fn
        ? ops->open_fn(path, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC,
                       0600, ops->context)
        : open(path, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return pid_failure(status, STORAGE_PID_OPEN, errno);

    struct stat file_status;
    int stat_result = ops && ops->fstat_fn
        ? ops->fstat_fn(fd, &file_status, ops->context)
        : fstat(fd, &file_status);
    if (stat_result != 0)
        return close_pid_error(fd, status, STORAGE_PID_STAT, errno, ops);
    if (!S_ISREG(file_status.st_mode))
        return close_pid_error(fd, status, STORAGE_PID_TYPE, EINVAL, ops);
    if (file_status.st_uid != geteuid())
        return close_pid_error(fd, status, STORAGE_PID_OWNER, EACCES, ops);
    if (file_status.st_nlink != 1)
        return close_pid_error(fd, status, STORAGE_PID_LINKS, EMLINK, ops);
    int lock_result = ops && ops->flock_fn
        ? ops->flock_fn(fd, LOCK_EX | LOCK_NB, ops->context)
        : flock(fd, LOCK_EX | LOCK_NB);
    if (lock_result != 0)
        return close_pid_error(fd, status, STORAGE_PID_LOCK, errno, ops);
    int chmod_result = ops && ops->fchmod_fn
        ? ops->fchmod_fn(fd, 0600, ops->context) : fchmod(fd, 0600);
    if (chmod_result != 0)
        return close_pid_error(fd, status, STORAGE_PID_MODE, errno, ops);

    pid_t existing_pid = 0;
    if (read_pid_file(fd, &existing_pid, status, ops) != 0) {
        int error = errno;
        /* Contents that are not a PID were left by a power loss or a crash mid-write (a reboot can leave the PID's
         * bytes as zeros). We hold the exclusive lock, so no running instance owns the file: it is stale, and is
         * rewritten below. Read and seek failures still refuse. */
        if (error != EINVAL) {
            (void)close_after_error(fd, error, ops);
            return -1;
        }
        existing_pid = 0;
        if (status) memset(status, 0, sizeof(*status));
    }
    if (existing_pid > 0 && existing_pid != getpid()) {
        errno = 0;
        int check_result = ops && ops->kill_fn
            ? ops->kill_fn(existing_pid, 0, ops->context)
            : kill(existing_pid, 0);
        if (check_result == 0 || errno != ESRCH)
            return close_pid_error(fd, status, STORAGE_PID_CHECK, EEXIST,
                                   ops);
    }
    if (write_pid_file(fd, getpid(), status, ops) != 0) {
        int error = errno;
        (void)close_after_error(fd, error, ops);
        return -1;
    }

    *out_fd = fd;
    storage_status_clear(status);
    return 0;
}

int runtime_instance_acquire_report(const char *path, int *out_fd,
                                    storage_status_t *status) {
    return runtime_instance_acquire_report_with_ops(path, out_fd, status,
                                                    NULL);
}

int runtime_instance_acquire(const char *path, int *out_fd) {
    return runtime_instance_acquire_report(path, out_fd, NULL);
}

int runtime_instance_release(const char *path, int fd) {
    int result = 0;
    int saved_error = 0;
    if (!path || fd < 0) {
        errno = EINVAL;
        return -1;
    }

    pid_t recorded_pid = 0;
    struct stat locked_status, path_status;
    if (read_pid_file(fd, &recorded_pid, NULL, NULL) != 0) {
        result = -1;
        saved_error = errno;
    } else if (recorded_pid == getpid()) {
        if (fstat(fd, &locked_status) != 0) {
            result = -1;
            saved_error = errno;
        } else if (lstat(path, &path_status) != 0) {
            if (errno != ENOENT) {
                result = -1;
                saved_error = errno;
            }
        } else if (locked_status.st_dev == path_status.st_dev &&
                   locked_status.st_ino == path_status.st_ino &&
                   unlink(path) != 0 && errno != ENOENT) {
            result = -1;
            saved_error = errno;
        }
    }
    if (op_flock(NULL, fd, LOCK_UN) != 0 && result == 0) {
        result = -1;
        saved_error = errno;
    }
    if (op_close(NULL, fd) != 0 && result == 0) {
        result = -1;
        saved_error = errno;
    }
    if (result != 0) errno = saved_error;
    return result;
}
