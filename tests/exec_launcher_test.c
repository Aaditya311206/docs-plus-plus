/* Test launcher limits without creating namespaces or executing a document. */
#define _GNU_SOURCE
#include "../src/isolated_exec.h"
#include <sys/resource.h>
#include <unistd.h>
#include <string.h>
static struct rlimit inherited;

static int inspect_launcher(const char *path, char *const argv[], char *const env[]) {
    (void)argv;
    (void)env;
    struct rlimit current;
    if (strcmp(path, "/usr/bin/bwrap") || getrlimit(RLIMIT_NPROC, &current))
        _exit(2);
    _exit(current.rlim_cur == inherited.rlim_cur && current.rlim_max == inherited.rlim_max ? 0 : 1);
}

#define execve inspect_launcher
#include "../src/isolated_exec.c"
#undef execve

int main(void) {
    if (getrlimit(RLIMIT_NPROC, &inherited))
        return 2;
    int fd = open("/dev/null", O_RDWR);
    if (fd < 0)
        return 2;
    /* A directory outside cgroup v2 must fail closed. */
    if (setenv("DOCSPP_EXEC_CGROUP", "/tmp", 1) ||
        start_limited_worker(fd, fd, fd, fd, 128) != -1 || errno != ENODEV)
        return 3;
    pid_t pid = fork();
    if (pid == 0)
        launch_worker(fd, fd, fd, fd, sysconf(_SC_OPEN_MAX));
    int status;
    if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status))
        return 2;
    if (WEXITSTATUS(status) == 1)
        fprintf(stderr, "launcher changed the inherited real-UID task limit before bwrap\n");
    return WEXITSTATUS(status);
}
