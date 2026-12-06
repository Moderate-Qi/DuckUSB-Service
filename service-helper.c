// DuckUSB service-side prototype. No app injection, kernel patches or code-page changes.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define BASE "/data/adb/duckusb-service"
#define AUTH "/dev/socket/adbd"
struct record { int pid, listener, poller; uint64_t inode, event_data; unsigned event_flags; bool has_event; };
static volatile sig_atomic_t stop_requested;
static void stopped(int signal_number) { (void)signal_number; stop_requested = 1; }

// Keep this root service outside the UI/ADB shell process group that launched it.
static int detach_launcher(void) {
    if (setsid() < 0 && errno != EPERM) return -1;
    FILE* file = fopen("/proc/self/cgroup", "r");
    if (!file) return -1;
    char line[512];
    bool unified = false, root = false;
    while (fgets(line, sizeof(line), file))
        if (strncmp(line, "0::", 3) == 0) { unified = true; root = strcmp(line, "0::/\n") == 0; }
    fclose(file);
    if (!unified || root) return 0;
    file = fopen("/sys/fs/cgroup/cgroup.procs", "w");
    if (!file) return -1;
    int result = fprintf(file, "%d\n", getpid()) > 0 ? 0 : -1;
    if (fclose(file) != 0) result = -1;
    return result;
}

static bool is_adbd_pid(int pid) {
    if (pid <= 0) return false;
    char path[64], name[16];
    snprintf(path, sizeof(path), "/proc/%d/comm", pid);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    ssize_t length = read(fd, name, sizeof(name));
    close(fd);
    return length == 5 && memcmp(name, "adbd\n", 5) == 0;
}
static int daemon_pid(void) {
    DIR* directory = opendir("/proc");
    if (!directory) return -1;
    struct dirent* entry;
    int result = -1;
    while ((entry = readdir(directory))) {
        if (entry->d_name[0] < '1' || entry->d_name[0] > '9') continue;
        int pid = atoi(entry->d_name);
        if (is_adbd_pid(pid)) { result = pid; break; }
    }
    closedir(directory);
    return result;
}
static int open_adbd_pidfd(int pid) {
    if (pid <= 0) return -1;
    int fd = (int)syscall(__NR_pidfd_open, pid, 0);
    if (fd < 0) return -1;
    // Re-verify after opening so a recycled PID is never pinned as adbd.
    if (!is_adbd_pid(pid)) { close(fd); return -1; }
    return fd;
}
static void drain_fd(int fd) {
    char buffer[512];
    for (;;) {
        ssize_t count = read(fd, buffer, sizeof(buffer));
        if (count > 0) continue;
        if (count < 0 && errno == EINTR) continue;
        break;
    }
}
static bool is_enabled(void) {
    FILE* file = fopen(BASE "/enabled", "r");
    if (!file) return false;
    int value = fgetc(file);
    fclose(file);
    return value == '1';
}
static void report(const char* state, int pid, int error) {
    FILE* file = fopen(BASE "/status", "w");
    if (file) { fprintf(file, "%s pid=%d errno=%d\n", state, pid, error); fclose(file); }
    printf("%s pid=%d errno=%d\n", state, pid, error);
    fflush(stdout);
}
static bool save_record(const struct record* record) {
    FILE* file = fopen(BASE "/receipt", "w");
    if (!file) return false;
    bool ok = fprintf(file, "%d %d %d %" PRIu64 " %x %" PRIx64 "\n",
                      record->pid, record->listener, record->poller, record->inode,
                      record->event_flags, record->event_data) > 0;
    return fclose(file) == 0 && ok;
}
static bool read_record(struct record* record) {
    FILE* file = fopen(BASE "/receipt", "r");
    if (!file) return false;
    int count = fscanf(file, "%d %d %d %" SCNu64 " %x %" SCNx64,
                       &record->pid, &record->listener, &record->poller, &record->inode,
                       &record->event_flags, &record->event_data);
    fclose(file);
    record->has_event = count == 6;
    return count == 4 || count == 6;
}
static uint64_t fd_inode(int pid, int fd) {
    char path[128], target[128];
    snprintf(path, sizeof(path), "/proc/%d/fd/%d", pid, fd);
    ssize_t length = readlink(path, target, sizeof(target)-1);
    if (length <= 0) return 0;
    target[length] = 0;
    uint64_t inode = 0;
    return sscanf(target, "socket:[%" SCNu64 "]", &inode) == 1 ? inode : 0;
}
static bool find_listener(int pid, struct record* record) {
    char path[128], line[512], name[128];
    snprintf(path, sizeof(path), "/proc/%d/net/unix", pid);
    FILE* file = fopen(path, "r");
    if (!file) return false;
    uint64_t inode = 0, candidate;
    unsigned long flags;
    unsigned kind, state;
    while (fgets(line, sizeof(line), file))
        if (sscanf(line, "%*s %*s %*s %lx %x %x %" SCNu64 " %127s", &flags, &kind, &state, &candidate, name) == 5 &&
            kind == SOCK_SEQPACKET && (flags & 0x10000) && strcmp(name, "@jdwp-control") == 0) { inode = candidate; break; }
    fclose(file);
    if (!inode) return false;
    snprintf(path, sizeof(path), "/proc/%d/fd", pid);
    DIR* directory = opendir(path);
    if (!directory) return false;
    int listener = -1, poller = -1;
    unsigned event_flags = 0; uint64_t event_data = 0;
    struct dirent* entry;
    while ((entry = readdir(directory))) {
        int fd = atoi(entry->d_name);
        if (fd_inode(pid, fd) == inode) { listener = fd; break; }
    }
    closedir(directory);
    if (listener < 0) return false;
    snprintf(path, sizeof(path), "/proc/%d/fdinfo", pid);
    directory = opendir(path);
    if (!directory) return false;
    while ((entry = readdir(directory))) {
        int fd = atoi(entry->d_name), watched;
        snprintf(path, sizeof(path), "/proc/%d/fdinfo/%d", pid, fd);
        file = fopen(path, "r");
        if (!file) continue;
        while (fgets(line, sizeof(line), file))
            if (sscanf(line, "tfd: %d events: %x data: %" SCNx64, &watched, &event_flags, &event_data) == 3 && watched == listener) { poller = fd; break; }
        fclose(file);
        if (poller >= 0) break;
    }
    closedir(directory);
    if (poller < 0) return false;
    *record = (struct record){pid, listener, poller, inode, event_data, event_flags, true};
    return true;
}
static int change_listener(const struct record* record, bool restore) {
    if (record->listener < 6 || !is_adbd_pid(record->pid) || fd_inode(record->pid, record->listener) != record->inode) { errno = ESRCH; return -1; }
    int process = syscall(__NR_pidfd_open, record->pid, 0);
    if (process < 0) return -1;
    int listener = syscall(__NR_pidfd_getfd, process, record->listener, 0);
    int poller = syscall(__NR_pidfd_getfd, process, record->poller, 0);
    int result = -1, error = errno, saved_fd = -1, saved_flags = 0;
    bool borrowed = false;
    if (listener < 0 || poller < 0) goto done;
    // The epoll key includes the original descriptor number. That number may already be
    // occupied in this process (often by pidfd or epoll itself): save and restore it.
    if (listener != record->listener) {
        errno = 0;
        saved_flags = fcntl(record->listener, F_GETFD);
        if (saved_flags >= 0) {
            saved_fd = fcntl(record->listener, F_DUPFD_CLOEXEC, record->listener + 1);
            if (saved_fd < 0) { error = errno; goto done; }
        } else if (errno != EBADF) { error = errno; goto done; }
        if (dup3(listener, record->listener, O_CLOEXEC) < 0) { error = errno; goto done; }
        if (poller == record->listener) poller = saved_fd;
        if (process == record->listener) process = saved_fd;
        close(listener);
        listener = record->listener;
        borrowed = true;
    }
    struct sockaddr_un address;
    socklen_t length = sizeof(address);
    if (getsockname(listener, (struct sockaddr*)&address, &length) != 0 ||
        length != offsetof(struct sockaddr_un, sun_path) + 13 || address.sun_family != AF_UNIX ||
        memcmp(address.sun_path, "\0jdwp-control", 13) != 0) { error = EINVAL; goto done; }
    struct epoll_event event = {.events = record->event_flags};
    event.data.u64 = record->event_data;
    if (restore && !record->has_event) { error = ENODATA; goto done; }
    if (restore) {
        if (listen(listener, 4) != 0) { error = errno; goto done; }
        if (epoll_ctl(poller, EPOLL_CTL_ADD, listener, &event) != 0 && errno != EEXIST) { error = errno; goto done; }
    } else {
        if (epoll_ctl(poller, EPOLL_CTL_DEL, listener, NULL) != 0) { error = errno; goto done; }
        if (shutdown(listener, SHUT_RDWR) != 0) {
            error = errno;
            epoll_ctl(poller, EPOLL_CTL_ADD, listener, &event);
            goto done;
        }
    }
    result = 0; error = 0;
done:
    if (listener >= 0) close(listener);
    if (borrowed && saved_fd >= 0) {
        if (dup3(saved_fd, record->listener, (saved_flags & FD_CLOEXEC) ? O_CLOEXEC : 0) < 0) {
            error = errno; result = -1;
        } else {
            if (poller == saved_fd) poller = record->listener;
            if (process == saved_fd) process = record->listener;
        }
    }
    if (saved_fd >= 0 && saved_fd != poller && saved_fd != process) close(saved_fd);
    if (poller >= 0) close(poller);
    if (process >= 0 && process != poller) close(process);
    errno = error;
    return result;
}
static bool socket_exists(const char* path) { struct stat info; return lstat(path, &info) == 0 && S_ISSOCK(info.st_mode); }
static int prepare_auth(const char* endpoint) {
    char directory[108];
    snprintf(directory, sizeof(directory), "%s", endpoint);
    char* slash = strrchr(directory, '/');
    if (!slash) { errno = EINVAL; return -1; }
    *slash = 0;
    if (mkdir(directory, 0750) != 0 && errno != EEXIST) return -1;
    if (chown(directory, 0, 1000) != 0 || chmod(directory, 0750) != 0) return -1;
    if (!socket_exists(AUTH)) return socket_exists(endpoint) ? 0 : -1;
    if (socket_exists(endpoint)) {
        char archive[192];
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        snprintf(archive, sizeof(archive), "%s.previous-%ld-%ld", endpoint, now.tv_sec, now.tv_nsec);
        if (rename(endpoint, archive) != 0) return -1;
    }
    return rename(AUTH, endpoint);
}
static int restore_auth(const char* endpoint, int expected_pid) {
    if (!is_adbd_pid(expected_pid)) return 0;
    if (socket_exists(AUTH)) return 0;
    if (!socket_exists(endpoint)) return 0;
    return rename(endpoint, AUTH);
}
// A shutdown UNIX listener cannot reliably be revived with listen().
// Ask init to restart adbd when a disabled listener must be recovered.
static int restart_adbd(int old_pid) {
    pid_t child = fork();
    if (child < 0) return -1;
    if (child == 0) {
        sigset_t empty;
        sigemptyset(&empty);
        sigprocmask(SIG_SETMASK, &empty, NULL);
        execl("/system/bin/setprop", "setprop", "ctl.restart", "adbd", (char*)NULL);
        _exit(127);
    }
    int status_code = 0;
    if (waitpid(child, &status_code, 0) != child || !WIFEXITED(status_code) || WEXITSTATUS(status_code) != 0) {
        errno = EIO; return -1;
    }
    for (int i = 0; i < 25; ++i) {
        int pid = daemon_pid();
        if (pid > 0 && pid != old_pid) return 0;
        sleep(1);
    }
    errno = ETIMEDOUT;
    return -1;
}
static int restore_runtime(const char* endpoint, const struct record* record) {
    if (!is_adbd_pid(record->pid)) return 0;
    if (restore_auth(endpoint, record->pid) != 0) return -1;
    struct record live;
    if (find_listener(record->pid, &live) && live.inode == record->inode) return 0;
    return restart_adbd(record->pid);
}
int main(int argc, char** argv) {
    if (getuid() != 0 || argc != 3) return 2;
    const char* operation = argv[1], *endpoint = argv[2];
    if (strncmp(endpoint, "/dev/socket/.dusb-", 18) != 0 || strlen(endpoint) >= 100 ||
        strstr(endpoint, "..") || strcmp(endpoint + strlen(endpoint) - 5, "/adbd") != 0) return 3;
    int lock = open(BASE "/lock", O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (lock < 0 || flock(lock, LOCK_EX | LOCK_NB) != 0) return 4;
    struct sigaction action = {0};
    action.sa_handler = stopped;
    sigaction(SIGTERM, &action, NULL);
    sigaction(SIGINT, &action, NULL);
    struct record record = {0};
    if (strcmp(operation, "restore") == 0) {
        bool receipt = read_record(&record);
        int error = receipt && restore_runtime(endpoint, &record) != 0 ? errno : 0;
        report(error == 0 ? "STOPPED" : "RESTORE_FAILED", daemon_pid(), error);
        return error == 0 ? 0 : 5;
    }
    if (strcmp(operation, "watch") != 0) return 6;
    if (detach_launcher() != 0) { report("DETACH_FAILED", daemon_pid(), errno); return 8; }
    // Use signalfd + inotify + pidfd in poll() to stay idle instead of scanning /proc every second.
    sigset_t sigmask;
    sigemptyset(&sigmask);
    sigaddset(&sigmask, SIGTERM);
    sigaddset(&sigmask, SIGINT);
    int sigfd = -1;
    if (sigprocmask(SIG_BLOCK, &sigmask, NULL) == 0) {
        sigfd = signalfd(-1, &sigmask, SFD_NONBLOCK | SFD_CLOEXEC);
        if (sigfd < 0) sigprocmask(SIG_UNBLOCK, &sigmask, NULL);
    }
    int ifd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    int wd_base = (ifd >= 0) ? inotify_add_watch(ifd, BASE, IN_CLOSE_WRITE | IN_MOVED_TO | IN_DELETE | IN_CREATE) : -1;
    int wd_sock = (ifd >= 0) ? inotify_add_watch(ifd, "/dev/socket", IN_CREATE | IN_MOVED_TO) : -1;
    int handled_pid = -1, error_pid = -1, pending_pid = -1;
    int pidfd = -1, retry_ms = 200;
    while (!stop_requested && is_enabled()) {
        int pid = -1;
        if (pidfd >= 0) {
            pid = handled_pid > 0 ? handled_pid : error_pid;
            if (handled_pid > 0 && socket_exists(AUTH)) prepare_auth(endpoint);
        } else if (pending_pid > 0 && is_adbd_pid(pending_pid)) {
            pid = pending_pid;
        } else {
            pending_pid = -1; retry_ms = 200;
            pid = daemon_pid();
        }
        if (pid > 0 && pid != handled_pid && pid != error_pid) {
            struct record next;
            if (find_listener(pid, &next)) {
                pending_pid = -1; retry_ms = 200;
                // Save enough information to restore even after an abnormal helper exit.
                if (!save_record(&next)) {
                    error_pid = pid; report("RECEIPT_FAILED", pid, errno);
                } else if (change_listener(&next, false) == 0) {
                    record = next;
                    if (prepare_auth(endpoint) == 0) { handled_pid = pid; report("ACTIVE", pid, 0); }
                    else {
                        int error = errno;
                        int recovery_error = restore_runtime(endpoint, &record) == 0 ? 0 : errno;
                        record.pid = 0; error_pid = pid;
                        report(recovery_error ? "RESTORE_FAILED" : "AUTH_MOVE_FAILED", pid,
                               recovery_error ? recovery_error : error);
                    }
                } else if (error_pid != pid) { error_pid = pid; report("JDWP_ACCESS_FAILED", pid, errno); }
                int target = handled_pid > 0 ? handled_pid : error_pid;
                if (target > 0) {
                    pidfd = open_adbd_pidfd(target);
                    if (pidfd < 0 && !is_adbd_pid(target)) { handled_pid = -1; error_pid = -1; continue; }
                }
            } else {
                pending_pid = pid;
            }
        }
        struct pollfd pfds[3];
        nfds_t nfds = 0;
        int idx_sig = -1, idx_ino = -1, idx_pid = -1;
        if (sigfd >= 0) { idx_sig = (int)nfds; pfds[nfds++] = (struct pollfd){.fd = sigfd, .events = POLLIN, .revents = 0}; }
        if (ifd >= 0 && (wd_base >= 0 || wd_sock >= 0)) { idx_ino = (int)nfds; pfds[nfds++] = (struct pollfd){.fd = ifd, .events = POLLIN, .revents = 0}; }
        if (pidfd >= 0) { idx_pid = (int)nfds; pfds[nfds++] = (struct pollfd){.fd = pidfd, .events = POLLIN, .revents = 0}; }
        int timeout_ms;
        if (pending_pid > 0) {
            // Back off while a newly started adbd finishes binding @jdwp-control.
            timeout_ms = retry_ms;
            if (retry_ms < 5000) retry_ms = retry_ms * 2 > 5000 ? 5000 : retry_ms * 2;
        } else if (pidfd >= 0 && wd_base >= 0) {
            // Steady state: wait without periodic wakeups until adbd exits, enabled changes, or a signal arrives.
            timeout_ms = -1;
        } else if (wd_sock >= 0 && wd_base >= 0) {
            // No live adbd yet: /dev/socket inotify wakes immediately when init recreates the socket.
            timeout_ms = 10000;
        } else {
            timeout_ms = 5000;
        }
        int ready = poll(pfds, nfds, timeout_ms);
        if (ready < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (idx_sig >= 0 && (pfds[idx_sig].revents & POLLIN)) { drain_fd(sigfd); stop_requested = 1; break; }
        if (idx_ino >= 0 && (pfds[idx_ino].revents & POLLIN)) drain_fd(ifd);
        if (idx_pid >= 0 && (pfds[idx_pid].revents & (POLLIN | POLLHUP | POLLERR))) {
            close(pidfd); pidfd = -1; handled_pid = -1; error_pid = -1;
        }
        if (pidfd < 0 && handled_pid > 0 && !is_adbd_pid(handled_pid)) handled_pid = -1;
        if (pidfd < 0 && error_pid > 0 && !is_adbd_pid(error_pid)) error_pid = -1;
    }
    if (pidfd >= 0) close(pidfd);
    if (ifd >= 0) close(ifd);
    if (sigfd >= 0) close(sigfd);
    int error = restore_runtime(endpoint, &record) == 0 ? 0 : errno;
    report(error == 0 ? "STOPPED" : "RESTORE_FAILED", daemon_pid(), error);
    close(lock);
    return error == 0 ? 0 : 7;
}
