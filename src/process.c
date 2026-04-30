/*
 * process.c – Spawn, monitor, and reap child processes.
 *
 * Simplified: no privilege dropping, no chroot, no custom env building.
 * The service process inherits the daemon's environment, which is the
 * correct behaviour for a minimal init system. ${VAR} expansion in Exec=
 * is already handled at parse time by config.c.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <poll.h>
#include <time.h>

#include "servman.h"

// For splitting commands
/*
 * Split a command string into an argv[] array.
 * Handles single and double quoting for arguments that contain spaces.
 * Uses a static buffer — only call this immediately before exec().
 */
static int split_cmd(const char *cmd, char **argv, int max_args)
{
    static char buf[MAX_CMD_LEN];
    strncpy(buf, cmd, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = '\0';

    int   argc = 0;
    char *p    = buf;

    while (*p && argc < max_args - 1) {
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '\0') break;

        char delim = 0;
        if (*p == '\'' || *p == '"') delim = *p++;
        argv[argc++] = p;

        while (*p) {
            if (delim) {
                if (*p == delim) { *p++ = '\0'; break; }
            } else {
                if (*p == ' ' || *p == '\t') { *p++ = '\0'; break; }
            }
            p++;
        }
    }
    argv[argc] = NULL;
    return argc;
}

/*
 * Prepare the child process environment before exec():
 *   - new session (detach from controlling terminal)
 *   - redirect stdin to /dev/null
 *   - redirect stdout/stderr to the service log fd (or /dev/null)
 *   - close all other file descriptors
 */
static void setup_child(int log_fd)
{
    setsid();

    int devnull = open("/dev/null", O_RDWR);
    if (devnull >= 0) {
        dup2(devnull, STDIN_FILENO);
        close(devnull);
    }

    if (log_fd >= 0) {
        dup2(log_fd, STDOUT_FILENO);
        dup2(log_fd, STDERR_FILENO);
    }

    /* Close every fd above stderr */
    int maxfd = (int)sysconf(_SC_OPEN_MAX);
    for (int fd = 3; fd < maxfd; fd++) close(fd);
}

pid_t process_spawn(Service *svc)
{
    if (log_open_service(svc) < 0)
        log_warn("process: [%s] cannot open log, output goes to /dev/null",
                 svc->name);

    pid_t pid = fork();
    if (pid < 0) {
        log_error("process: fork [%s]: %s", svc->name, strerror(errno));
        return -1;
    }

    if (pid == 0) {
        /* Use whichever log fd is available */
        int log_fd = (svc->fd_log_stdout >= 0) ? svc->fd_log_stdout
                   : (svc->fd_log_stderr >= 0) ? svc->fd_log_stderr
                   : -1;
        setup_child(log_fd);

        char *argv[256];
        split_cmd(svc->exec_start, argv, 256);
        execvp(argv[0], argv);

        /* exec failed — print to stderr (already redirected to log) */
        fprintf(stderr, "process: execvp %s: %s\n", argv[0], strerror(errno));
        _exit(127);
    }

    svc->pid        = pid;
    svc->start_time = time(NULL);
    log_info("process: [%s] started pid=%d", svc->name, pid);
    return pid;
}

/* ─── Run an auxiliary command (ExecStop / ExecReload) ───────────────────── */

/*
 * Fork, exec cmd, and wait up to timeout_ms for it to finish.
 * The command runs with its stdout/stderr directed to the service log.
 * Returns 0 on clean exit, -1 on failure or timeout.
 */
int process_run_cmd(Service *svc, const char *cmd, int timeout_ms)
{
    if (!cmd || cmd[0] == '\0') return 0;

    log_info("process: [%s] running: %s", svc->name, cmd);

    pid_t pid = fork();
    if (pid < 0) {
        log_error("process: fork for cmd: %s", strerror(errno));
        return -1;
    }

    if (pid == 0) {
        int log_fd = (svc->fd_log_stderr >= 0) ? svc->fd_log_stderr
                   : (svc->fd_log_stdout >= 0) ? svc->fd_log_stdout
                   : -1;
        setup_child(log_fd);

        char *argv[256];
        split_cmd(cmd, argv, 256);
        execvp(argv[0], argv);

        fprintf(stderr, "process: execvp %s: %s\n", argv[0], strerror(errno));
        _exit(127);
    }

    /* Wait with timeout using ppoll() so we don't spin */
    struct timespec deadline;
    clock_gettime(CLOCK_MONOTONIC, &deadline);
    deadline.tv_sec  += timeout_ms / 1000;
    deadline.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (deadline.tv_nsec >= 1000000000L) {
        deadline.tv_sec++;
        deadline.tv_nsec -= 1000000000L;
    }

    while (1) {
        int   status;
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) {
            int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
            if (code != 0)
                log_warn("process: [%s] cmd exited %d: %s",
                         svc->name, code, cmd);
            return (code == 0) ? 0 : -1;
        }

        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        long rem = (deadline.tv_sec  - now.tv_sec)  * 1000000000L
                 + (deadline.tv_nsec - now.tv_nsec);
        if (rem <= 0) {
            log_warn("process: [%s] cmd timed out: %s", svc->name, cmd);
            kill(pid, SIGKILL);
            waitpid(pid, NULL, 0);
            return -1;
        }

        struct timespec nap = {
            .tv_sec  = 0,
            .tv_nsec = rem > 50000000L ? 50000000L : rem,
        };
        ppoll(NULL, 0, &nap, NULL);
    }
}

/*
 * Blocks (with ppoll sleeping) until svc->pid exits or timeout_ms elapses.
 * Stores exit_code and exit_signal on the Service; sets pid = -1 on exit.
 * Returns 0 on exit, -1 on timeout.
 */
int process_wait(Service *svc, int timeout_ms)
{
    if (svc->pid <= 0) return 0;

    struct timespec deadline;
    clock_gettime(CLOCK_MONOTONIC, &deadline);
    deadline.tv_sec  += timeout_ms / 1000;
    deadline.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (deadline.tv_nsec >= 1000000000L) {
        deadline.tv_sec++;
        deadline.tv_nsec -= 1000000000L;
    }

    while (1) {
        int   status;
        pid_t r = waitpid(svc->pid, &status, WNOHANG);
        if (r == svc->pid) {
            svc->exit_code   = WIFEXITED(status)  ? WEXITSTATUS(status) : -1;
            svc->exit_signal = WIFSIGNALED(status) ? WTERMSIG(status)   :  0;
            svc->pid = -1;
            return 0;
        }

        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        long rem = (deadline.tv_sec  - now.tv_sec)  * 1000000000L
                 + (deadline.tv_nsec - now.tv_nsec);
        if (rem <= 0) return -1;

        struct timespec nap = {
            .tv_sec  = 0,
            .tv_nsec = rem > 50000000L ? 50000000L : rem,
        };
        ppoll(NULL, 0, &nap, NULL);
    }
}

int process_send_signal(Service *svc, int sig)
{
    if (svc->pid <= 0) return -1;
    if (kill(svc->pid, sig) < 0) {
        log_warn("process: kill(%d, %d): %s", svc->pid, sig, strerror(errno));
        return -1;
    }
    return 0;
}

int process_is_running(pid_t pid)
{
    return pid > 0 && kill(pid, 0) == 0;
}

void process_reap_zombies(void)
{
    int status;
    while (waitpid(-1, &status, WNOHANG) > 0)
        ;
}
