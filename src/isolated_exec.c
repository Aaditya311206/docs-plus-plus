#define _GNU_SOURCE
#include "isolated_exec.h"

static void unavailable(sock_t client, const char *peer, const char *user) {
    Msg reply = failure("EXEC_UNAVAILABLE",
                        "Isolated shell unavailable. Run NM as a regular Linux user with "
                        "bubblewrap, busybox-static and user namespaces available.");
    log_send(client, peer, user, "EXEC", "RESPONSE", &reply);
    msg_free(&reply);
}

#if defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__))
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/magic.h>
#include <linux/sched.h>
#include <sys/vfs.h>
#include <linux/seccomp.h>
#include <poll.h>
#include <stddef.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>

#define OUTPUT_LIMIT (64u * 1024u)
#define WALL_LIMIT_MS 5000
#define MAX_EXEC_WORKERS 4

static pthread_mutex_t worker_mu = PTHREAD_MUTEX_INITIALIZER;
static unsigned int active_workers;
#if defined(__x86_64__)
#define EXEC_ARCH AUDIT_ARCH_X86_64
#else
#define EXEC_ARCH AUDIT_ARCH_AARCH64
#endif

/* The worker can use only native syscalls. Socket creation is denied even
 * within its private network namespace. Normal shell pipes continue to work. */
#define DENY_CALL(n)                                                                               \
    BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (n), 0, 1),                                                \
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM)
static const struct sock_filter no_network[] = {
    BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, arch)),
    BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, EXEC_ARCH, 1, 0),
    BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS),
    BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
    BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, 0x40000000, 0, 1),
    BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS),
    DENY_CALL(__NR_socket),
    DENY_CALL(__NR_socketpair),
#ifdef __NR_io_uring_setup
    DENY_CALL(__NR_io_uring_setup),
#endif
    BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW)};

static int set_ceiling(int resource, rlim_t ceiling) {
    struct rlimit current;
    if (getrlimit(resource, &current) < 0)
        return 0;
    if (current.rlim_max < ceiling)
        ceiling = current.rlim_max;
    struct rlimit limit = {ceiling, ceiling};
    return setrlimit(resource, &limit) == 0;
}

static int64_t milliseconds(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* The server is threaded. The clone child does no allocation or I/O using
 * stdio before execve, and never inherits the server's open sockets at exec. */
static void launch_worker(int input, int output, int errors, int filter, long max_fd) {
    /* This alarm survives execve in the outer bwrap monitor. Even a client
     * that stops reading cannot keep a worker or its PID namespace alive. */
    struct sigaction normal = {0};
    normal.sa_handler = SIG_DFL;
    sigemptyset(&normal.sa_mask);
    sigset_t unblock;
    sigemptyset(&unblock);
    sigaddset(&unblock, SIGALRM);
    if (sigaction(SIGALRM, &normal, NULL) || sigaction(SIGPIPE, &normal, NULL) ||
        sigprocmask(SIG_UNBLOCK, &unblock, NULL))
        _exit(126);
    alarm(WALL_LIMIT_MS / 1000);
    if (dup2(input, STDIN_FILENO) < 0 || dup2(output, STDOUT_FILENO) < 0 ||
        dup2(errors, STDERR_FILENO) < 0 || dup2(filter, 3) < 0)
        _exit(126);
    if (fcntl(3, F_SETFD, 0) < 0)
        _exit(126);
#ifdef __NR_close_range
    if (syscall(__NR_close_range, 4, ~0u, 0u) < 0)
#endif
        for (long fd = 4; fd < max_fd; fd++)
            close((int)fd);
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) < 0 ||
        !set_ceiling(RLIMIT_AS, 128u * 1024u * 1024u) || !set_ceiling(RLIMIT_CPU, 4) ||
        !set_ceiling(RLIMIT_FSIZE, 8u * 1024u * 1024u) ||
        !set_ceiling(RLIMIT_CORE, 0) || !set_ceiling(RLIMIT_NOFILE, 128))
        _exit(126);

    /* Only a static executable is bound from the host. No host dirs, procfs,
     * device tree or parent namespace handles appear in the sandbox. */
    char *const args[] = {"/usr/bin/bwrap",
                          "--unshare-user",
                          "--unshare-pid",
                          "--unshare-net",
                          "--unshare-uts",
                          "--unshare-ipc",
                          "--disable-userns",
                          "--die-with-parent",
                          "--new-session",
                          "--uid",
                          "65534",
                          "--gid",
                          "65534",
                          "--cap-drop",
                          "ALL",
                          "--clearenv",
                          "--setenv",
                          "PATH",
                          "/bin",
                          "--setenv",
                          "HOME",
                          "/work",
                          "--dir",
                          "/bin",
                          "--ro-bind",
                          "/bin/busybox",
                          "/bin/busybox",
                          "--symlink",
                          "busybox",
                          "/bin/sh",
                          "--symlink",
                          "busybox",
                          "/bin/ls",
                          "--symlink",
                          "busybox",
                          "/bin/cat",
                          "--symlink",
                          "busybox",
                          "/bin/sleep",
                          "--size",
                          "8388608",
                          "--perms",
                          "0777",
                          "--tmpfs",
                          "/work",
                          "--remount-ro",
                          "/",
                          "--chdir",
                          "/work",
                          "--seccomp",
                          "3",
                          "--",
                          "/bin/sh",
                          "-c",
                          "printf 'DOCSPP_READY\\n'; exec /bin/sh -s",
                          NULL};
    char *const env[] = {"PATH=/usr/bin:/bin", NULL};
    execve(args[0], args, env);
    _exit(126);
}

static int send_pair(sock_t client, const char *peer, const char *user,
                     const char *kind, const char *data, const char *phase) {
    Msg reply = message(2, kind, data);
    int ok = log_send(client, peer, user, "EXEC", phase, &reply);
    msg_free(&reply);
    return ok;
}

static int send_bytes(sock_t client, const char *peer, const char *user,
                      const char *stream, const unsigned char *data, size_t length) {
    static const char digits[] = "0123456789abcdef";
    char encoded[4096 * 2 + 1];
    for (size_t i = 0; i < length; i++) {
        encoded[2 * i] = digits[data[i] >> 4];
        encoded[2 * i + 1] = digits[data[i] & 15];
    }
    encoded[2 * length] = 0;
    return send_pair(client, peer, user, stream, encoded, "FRAME");
}

static void close_pair(int pair[2]) {
    if (pair[0] >= 0)
        close(pair[0]);
    if (pair[1] >= 0)
        close(pair[1]);
}

/* All slots share one kernel task budget. A migration after fork could
 * exceed pids.max. Create the monitor in the limited group atomically. */
static pid_t start_limited_worker(int input, int output, int errors, int filter, long max_fd) {
#if defined(__NR_clone3) && defined(CLONE_INTO_CGROUP)
    const char *path = getenv("DOCSPP_EXEC_CGROUP");
    if (!path || path[0] != '/') {
        errno = ENOENT;
        return -1;
    }
    int group = open(path, O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (group < 0)
        return -1;
    struct statfs fs;
    if (fstatfs(group, &fs) || fs.f_type != CGROUP2_SUPER_MAGIC) {
        close(group);
        errno = ENODEV;
        return -1;
    }
    int limit = openat(group, "pids.max", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    char value[32] = {0};
    ssize_t n = limit < 0 ? -1 : read(limit, value, sizeof(value) - 1);
    if (limit >= 0)
        close(limit);
    char *end;
    unsigned long tasks = strtoul(value, &end, 10);
    if (n <= 0 || !tasks || tasks > 256 || strcmp(end, "\n")) {
        close(group);
        errno = ERANGE;
        return -1;
    }
    struct clone_args args = {.flags = CLONE_INTO_CGROUP,
                              .exit_signal = SIGCHLD,
                              .cgroup = (uint64_t)group};
    pid_t child = syscall(__NR_clone3, &args, sizeof(args));
    if (child == 0)
        launch_worker(input, output, errors, filter, max_fd);
    int saved = errno;
    close(group);
    errno = saved;
    return child;
#else
    (void)input;
    (void)output;
    (void)errors;
    (void)filter;
    (void)max_fd;
    errno = ENOSYS;
    return -1;
#endif
}

static void run_worker(sock_t client, const char *script, const char *peer, const char *user) {
    long max_fd = sysconf(_SC_OPEN_MAX);
    int out[2] = {-1, -1}, err[2] = {-1, -1};
    int script_fd = memfd_create("docspp-script", MFD_ALLOW_SEALING | MFD_CLOEXEC);
    FILE *input = script_fd < 0 ? NULL : fdopen(script_fd, "w+");
    if (!input && script_fd >= 0)
        close(script_fd);
    FILE *filter = tmpfile();
    pid_t child = -1;
    int containment_error = 0;
    if (input && filter && max_fd > 0 && fputs(script, input) >= 0 && !fseek(input, 0, SEEK_SET) &&
        fcntl(script_fd, F_ADD_SEALS, F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL) ==
            0 &&
        fwrite(no_network, sizeof(no_network), 1, filter) == 1 && !fseek(filter, 0, SEEK_SET) &&
        !pipe2(out, O_CLOEXEC) && !pipe2(err, O_CLOEXEC)) {
        int input_fd = fileno(input), filter_fd = fileno(filter);
        child = start_limited_worker(input_fd, out[1], err[1], filter_fd, max_fd);
        if (child < 0)
            containment_error = errno;
    }
    if (input)
        fclose(input);
    if (filter)
        fclose(filter);
    if (child < 0) {
        close_pair(out);
        close_pair(err);
        if (containment_error) {
            fprintf(stderr, "EXEC task containment failed (errno %d)\n", containment_error);
            Msg reply = failure("EXEC_UNAVAILABLE",
                                "Requires a delegated cgroup v2 DOCSPP_EXEC_CGROUP with "
                                "pids.max 1..256 and permitted clone3 placement");
            log_send(client, peer, user, "EXEC", "RESPONSE", &reply);
            msg_free(&reply);
        } else {
            unavailable(client, peer, user);
        }
        return;
    }
    close(out[1]);
    close(err[1]);
    struct pollfd streams[] = {{out[0], POLLIN, 0}, {err[0], POLLIN, 0}};
    const char ready_marker[] = "DOCSPP_READY\n";
    const char *reason = "EXITED";
    size_t marker_bytes = 0, output_bytes = 0;
    int ready = 0, stop = 0, exit_status = 0, reaped = 0, connected = 1;
    int64_t deadline = milliseconds() + WALL_LIMIT_MS;
    net_timeout(client, 1);
    while (!stop && (streams[0].fd >= 0 || streams[1].fd >= 0 || !reaped)) {
        if (!reaped)
            reaped = waitpid(child, &exit_status, WNOHANG) == child;
        if (reaped && streams[0].fd < 0 && streams[1].fd < 0)
            break;
        int remaining = (int)(deadline - milliseconds());
        if (remaining <= 0) {
            reason = "TIME_LIMIT";
            break;
        }
        /* Until the wrapper acknowledges setup, leave stderr in its pipe.
         * A fast script may produce stderr before our first poll returns. */
        nfds_t active = ready ? 2u : 1u;
        int events = poll(streams, active, remaining < 50 ? remaining : 50);
        if (events < 0 && errno == EINTR)
            continue;
        if (events < 0) {
            reason = "WORKER_ERROR";
            break;
        }
        for (unsigned int i = 0; i < active && !stop; i++) {
            if (!streams[i].revents)
                continue;
            unsigned char bytes[4096];
            ssize_t count = read(streams[i].fd, bytes, sizeof(bytes));
            if (count < 0 && errno == EINTR)
                continue;
            if (count <= 0) {
                close(streams[i].fd);
                streams[i].fd = -1;
                if (!ready)
                    stop = 1;
                continue;
            }
            size_t start = 0;
            /* Only the trusted wrapper can write this prefix before user text
             * is read. Setup failures return one error before any OK frame. */
            if (!ready && i == 0) {
                while (start < (size_t)count && marker_bytes < sizeof(ready_marker) - 1) {
                    if (bytes[start++] != (unsigned char)ready_marker[marker_bytes++]) {
                        stop = 1;
                        break;
                    }
                }
                if (!stop && marker_bytes == sizeof(ready_marker) - 1) {
                    ready = 1;
                    connected = send_pair(client, peer, user, "OK",
                                          "Isolated worker started", "ACK");
                    stop = !connected;
                }
            }
            if (!ready || stop)
                continue;
            size_t available = (size_t)count - start;
            size_t length =
                available < OUTPUT_LIMIT - output_bytes ? available : OUTPUT_LIMIT - output_bytes;
            if (length) {
                const char *channel = i == 0 ? "STDOUT" : "STDERR";
                connected = send_bytes(client, peer, user, channel, bytes + start, length);
                stop = !connected;
            }
            output_bytes += length;
            if (available > length) {
                reason = "OUTPUT_LIMIT";
                stop = 1;
            }
        }
    }
    if (!reaped) {
        kill(child, SIGKILL);
        while (waitpid(child, &exit_status, 0) < 0 && errno == EINTR) {
        }
    }
    for (int i = 0; i < 2; i++)
        if (streams[i].fd >= 0)
            close(streams[i].fd);
    if (!ready)
        unavailable(client, peer, user);
    else if (connected) {
        if (WIFSIGNALED(exit_status) && WTERMSIG(exit_status) == SIGALRM)
            reason = "TIME_LIMIT";
        int code = WIFEXITED(exit_status) ? WEXITSTATUS(exit_status) : 128 + WTERMSIG(exit_status);
        if (!strcmp(reason, "TIME_LIMIT"))
            code = 124;
        if (!strcmp(reason, "OUTPUT_LIMIT"))
            code = 125;
        char number[32];
        snprintf(number, sizeof(number), "%d", code);
        Msg done = message(3, "STOP", number, reason);
        log_send(client, peer, user, "EXEC", "RESPONSE", &done);
        msg_free(&done);
    }
    net_timeout(client, 3600);
}

void isolated_exec(sock_t client, const char *script, const char *peer, const char *user) {
    if (getuid() == 0 || geteuid() == 0 || access("/usr/bin/bwrap", X_OK) ||
        access("/bin/busybox", X_OK)) {
        unavailable(client, peer, user);
        return;
    }
    /* Apply admission before creating any sandbox descriptors or subprocesses.
     * Every completion path in run_worker returns to the same slot release. */
    pthread_mutex_lock(&worker_mu);
    int admitted = active_workers < MAX_EXEC_WORKERS;
    if (admitted)
        ++active_workers;
    pthread_mutex_unlock(&worker_mu);
    if (!admitted) {
        Msg reply = failure("SERVER_BUSY", "All isolated execution workers are in use");
        log_send(client, peer, user, "EXEC", "RESPONSE", &reply);
        msg_free(&reply);
        return;
    }
    run_worker(client, script, peer, user);
    pthread_mutex_lock(&worker_mu);
    --active_workers;
    pthread_mutex_unlock(&worker_mu);
}

#else
void isolated_exec(sock_t client, const char *script, const char *peer, const char *user) {
    (void)script;
    unavailable(client, peer, user);
}
#endif
