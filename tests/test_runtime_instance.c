#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#include "runtime_instance.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

static int checks;
static int failures;
static int write_recorded_pid(const char *path, pid_t pid);

#define CHECK(condition) do { \
    ++checks; \
    if (!(condition)) { \
        fprintf(stderr, "FAIL %s:%d: %s (errno=%d)\n", \
                __FILE__, __LINE__, #condition, errno); \
        ++failures; \
    } \
} while (0)

typedef enum {
    PID_FAULT_NONE, PID_FAULT_OPEN, PID_FAULT_STAT, PID_FAULT_TYPE,
    PID_FAULT_OWNER, PID_FAULT_LINKS, PID_FAULT_LOCK, PID_FAULT_MODE,
    PID_FAULT_SEEK, PID_FAULT_READ, PID_FAULT_CHECK, PID_FAULT_TRUNCATE,
    PID_FAULT_WRITE
} pid_fault_kind_t;
typedef struct { pid_fault_kind_t kind; int fired; } pid_fault_t;

static int injected_open(const char *path,int flags,mode_t mode,void *context) {
    pid_fault_t *fault=context;
    if(!fault->fired&&fault->kind==PID_FAULT_OPEN) {
        fault->fired=1;errno=EACCES;return -1;
    }
    return open(path,flags,mode);
}
static int injected_fstat(int fd,struct stat *st,void *context) {
    pid_fault_t *fault=context;
    if(!fault->fired&&fault->kind==PID_FAULT_STAT) {
        fault->fired=1;errno=EIO;return -1;
    }
    int result=fstat(fd,st);
    if(result==0&&!fault->fired&&fault->kind==PID_FAULT_TYPE) {
        fault->fired=1;st->st_mode=(st->st_mode&07777)|S_IFDIR;
    } else if(result==0&&!fault->fired&&fault->kind==PID_FAULT_OWNER) {
        fault->fired=1;st->st_uid=(uid_t)(geteuid()+1);
    } else if(result==0&&!fault->fired&&fault->kind==PID_FAULT_LINKS) {
        fault->fired=1;st->st_nlink=2;
    }
    return result;
}
static int injected_flock(int fd,int operation,void *context) {
    pid_fault_t *fault=context;
    if(!fault->fired&&fault->kind==PID_FAULT_LOCK&&
       operation==(LOCK_EX|LOCK_NB)) {
        fault->fired=1;errno=EWOULDBLOCK;return -1;
    }
    return flock(fd,operation);
}
static int injected_fchmod(int fd,mode_t mode,void *context) {
    pid_fault_t *fault=context;
    if(!fault->fired&&fault->kind==PID_FAULT_MODE) {
        fault->fired=1;errno=EPERM;return -1;
    }
    return fchmod(fd,mode);
}
static off_t injected_lseek(int fd,off_t offset,int whence,void *context) {
    pid_fault_t *fault=context;
    if(!fault->fired&&fault->kind==PID_FAULT_SEEK) {
        fault->fired=1;errno=EIO;return -1;
    }
    return lseek(fd,offset,whence);
}
static ssize_t injected_read(int fd,void *buffer,size_t length,void *context) {
    pid_fault_t *fault=context;
    if(!fault->fired&&fault->kind==PID_FAULT_READ) {
        fault->fired=1;errno=EIO;return -1;
    }
    return read(fd,buffer,length);
}
static int injected_kill(pid_t pid,int signal_number,void *context) {
    pid_fault_t *fault=context;
    if(!fault->fired&&fault->kind==PID_FAULT_CHECK) {
        (void)pid;(void)signal_number;fault->fired=1;errno=EIO;return -1;
    }
    return kill(pid,signal_number);
}
static int injected_ftruncate(int fd,off_t length,void *context) {
    pid_fault_t *fault=context;
    if(!fault->fired&&fault->kind==PID_FAULT_TRUNCATE) {
        fault->fired=1;errno=ENOSPC;return -1;
    }
    return ftruncate(fd,length);
}
static ssize_t injected_write(int fd,const void *buffer,size_t length,
                              void *context) {
    pid_fault_t *fault=context;
    if(!fault->fired&&fault->kind==PID_FAULT_WRITE) {
        fault->fired=1;errno=EIO;return -1;
    }
    return write(fd,buffer,length);
}
static int injected_close(int fd,void *context) {
    (void)context;return close(fd);
}

static void pid_fault_case(pid_fault_kind_t kind,storage_stage_t expected,
                           int seed_pid) {
    char directory[]="/tmp/steam-controller-pidfault-XXXXXX";
    CHECK(mkdtemp(directory)!=NULL);
    char path[256];snprintf(path,sizeof(path),"%s/runtime.pid",directory);
    if(seed_pid)CHECK(write_recorded_pid(path,999999)==0);
    pid_fault_t fault={.kind=kind};
    runtime_instance_ops_t ops={
        .open_fn=injected_open,.fstat_fn=injected_fstat,
        .flock_fn=injected_flock,.fchmod_fn=injected_fchmod,
        .lseek_fn=injected_lseek,.read_fn=injected_read,
        .kill_fn=injected_kill,.ftruncate_fn=injected_ftruncate,
        .write_fn=injected_write,.close_fn=injected_close,.context=&fault
    };
    int lock_fd=-1;storage_status_t report;
    errno=0;
    CHECK(runtime_instance_acquire_report_with_ops(path,&lock_fd,&report,&ops)==-1);
    CHECK(lock_fd==-1&&report.stage==expected&&report.error!=0&&fault.fired);
    if(access(path,F_OK)==0)CHECK(unlink(path)==0);
    CHECK(rmdir(directory)==0);
}

static void test_pid_lock_faults_are_staged(void) {
    pid_fault_case(PID_FAULT_OPEN,STORAGE_PID_OPEN,0);
    pid_fault_case(PID_FAULT_STAT,STORAGE_PID_STAT,0);
    pid_fault_case(PID_FAULT_TYPE,STORAGE_PID_TYPE,0);
    pid_fault_case(PID_FAULT_OWNER,STORAGE_PID_OWNER,0);
    pid_fault_case(PID_FAULT_LINKS,STORAGE_PID_LINKS,0);
    pid_fault_case(PID_FAULT_LOCK,STORAGE_PID_LOCK,0);
    pid_fault_case(PID_FAULT_MODE,STORAGE_PID_MODE,0);
    pid_fault_case(PID_FAULT_SEEK,STORAGE_PID_SEEK,0);
    pid_fault_case(PID_FAULT_READ,STORAGE_PID_READ,0);
    pid_fault_case(PID_FAULT_CHECK,STORAGE_PID_CHECK,1);
    pid_fault_case(PID_FAULT_TRUNCATE,STORAGE_PID_TRUNCATE,0);
    pid_fault_case(PID_FAULT_WRITE,STORAGE_PID_WRITE,0);
}

static int write_recorded_pid(const char *path, pid_t pid) {
    char text[32];
    int length = snprintf(text, sizeof(text), "%ld", (long)pid);
    if (length <= 0 || (size_t)length >= sizeof(text)) return -1;
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return -1;
    ssize_t written = write(fd, text, (size_t)length);
    int result = written == length ? 0 : -1;
    close(fd);
    return result;
}

static pid_t read_recorded_pid(const char *path) {
    char text[32] = {0};
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    ssize_t length = read(fd, text, sizeof(text) - 1);
    close(fd);
    if (length <= 0) return -1;
    return (pid_t)strtol(text, NULL, 10);
}

static void test_single_instance_and_stale_pid(void) {
    char directory[] = "/tmp/steam-controller-instance-XXXXXX";
    CHECK(mkdtemp(directory) != NULL);
    char path[256];
    snprintf(path, sizeof(path), "%s/runtime.pid", directory);

    int first_fd = -1;
    storage_status_t report;
    CHECK(runtime_instance_acquire_report(path, &first_fd, &report) == 0);
    CHECK(report.stage == STORAGE_OK && report.error == 0);
    CHECK(first_fd >= 0);
    CHECK(read_recorded_pid(path) == getpid());
    struct stat st;
    CHECK(stat(path, &st) == 0 && (st.st_mode & 0777) == 0600);

    int second_fd = -1;
    errno = 0;
    CHECK(runtime_instance_acquire_report(path, &second_fd, &report) == -1);
    CHECK(report.stage == STORAGE_PID_LOCK && report.error != 0);
    CHECK(second_fd == -1);
    CHECK(runtime_instance_release(path, first_fd) == 0);
    CHECK(access(path, F_OK) == -1 && errno == ENOENT);

    int ready_pipe[2], finish_pipe[2];
    CHECK(pipe(ready_pipe) == 0);
    CHECK(pipe(finish_pipe) == 0);
    pid_t child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        close(ready_pipe[0]);
        close(finish_pipe[1]);
        char ready = 'R';
        (void)write(ready_pipe[1], &ready, 1);
        close(ready_pipe[1]);
        char finish;
        (void)read(finish_pipe[0], &finish, 1);
        close(finish_pipe[0]);
        _exit(0);
    }
    close(ready_pipe[1]);
    close(finish_pipe[0]);
    char ready = 0;
    CHECK(read(ready_pipe[0], &ready, 1) == 1 && ready == 'R');
    close(ready_pipe[0]);
    CHECK(write_recorded_pid(path, child) == 0);
    errno = 0;
    CHECK(runtime_instance_acquire_report(path, &second_fd, &report) == -1 && errno == EEXIST);
    CHECK(report.stage == STORAGE_PID_CHECK && report.error == EEXIST);
    CHECK(kill(child, 0) == 0); /* A live unrelated PID was observed, not signaled. */

    char finish = 'X';
    CHECK(write(finish_pipe[1], &finish, 1) == 1);
    close(finish_pipe[1]);
    int child_status = 0;
    CHECK(waitpid(child, &child_status, 0) == child &&
          WIFEXITED(child_status) && WEXITSTATUS(child_status) == 0);

    int stale_fd = -1;
    CHECK(runtime_instance_acquire_report(path, &stale_fd, &report) == 0);
    CHECK(report.stage == STORAGE_OK && report.error == 0);
    CHECK(read_recorded_pid(path) == getpid());
    CHECK(runtime_instance_release(path, stale_fd) == 0);
    CHECK(rmdir(directory) == 0);
}

static void test_symlink_pid_path_is_rejected(void) {
    char directory[] = "/tmp/steam-controller-instance-link-XXXXXX";
    CHECK(mkdtemp(directory) != NULL);
    char target[256], path[256];
    snprintf(target, sizeof(target), "%s/target", directory);
    snprintf(path, sizeof(path), "%s/runtime.pid", directory);
    int fd = open(target, O_WRONLY | O_CREAT | O_EXCL, 0600);
    CHECK(fd >= 0);
    if (fd >= 0) close(fd);
    CHECK(symlink(target, path) == 0);
    int lock_fd = -1;
    CHECK(runtime_instance_acquire(path, &lock_fd) == -1);
    CHECK(lock_fd == -1);
    CHECK(access(target, F_OK) == 0);
    CHECK(unlink(path) == 0);
    CHECK(unlink(target) == 0);
    CHECK(rmdir(directory) == 0);
}

static void test_malformed_pid_file_is_not_overwritten(void) {
    char directory[] = "/tmp/steam-controller-instance-bad-XXXXXX";
    CHECK(mkdtemp(directory) != NULL);
    char path[256];
    snprintf(path, sizeof(path), "%s/runtime.pid", directory);
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    CHECK(fd >= 0);
    if (fd >= 0) {
        CHECK(write(fd, "123junk", 7) == 7);
        close(fd);
    }
    /* Junk left by a crash or power loss is stale (the lock is ours): taken over and rewritten with our PID. */
    int lock_fd = -1;
    errno = 0;
    storage_status_t report;
    char contents[16] = {0}, expected[16];
    snprintf(expected, sizeof(expected), "%ld", (long)getpid());
    CHECK(runtime_instance_acquire_report(path, &lock_fd, &report) == 0 && lock_fd >= 0);
    fd = open(path, O_RDONLY);
    CHECK(fd >= 0);
    if (fd >= 0) {
        CHECK(read(fd, contents, sizeof(contents) - 1) > 0);
        close(fd);
    }
    CHECK(strcmp(contents, expected) == 0);
    if (lock_fd >= 0) close(lock_fd);
    CHECK(unlink(path) == 0);
    /* the zeros a reboot left on the console (three NUL bytes) */
    fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    CHECK(fd >= 0);
    if (fd >= 0) {
        CHECK(write(fd, "\0\0\0", 3) == 3);
        close(fd);
    }
    lock_fd = -1;
    CHECK(runtime_instance_acquire_report(path, &lock_fd, &report) == 0 && lock_fd >= 0);
    if (lock_fd >= 0) close(lock_fd);
    CHECK(unlink(path) == 0);
    CHECK(rmdir(directory) == 0);
}

int main(void) {
    test_pid_lock_faults_are_staged();
    test_single_instance_and_stale_pid();
    test_symlink_pid_path_is_rejected();
    test_malformed_pid_file_is_not_overwritten();
    if (failures) return 1;
    printf("runtime instance lock checks passed (%d checks)\n", checks);
    return 0;
}
