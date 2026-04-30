/*
 * main.c – servmand: PID 1 init process.
 *
 * Usage: servmand [--debug]
 *
 * The event loop blocks in select() on:
 *   - the signal self-pipe (wakes on SIGHUP / SIGTERM / SIGCHLD)
 *   - the IPC listening socket (wakes immediately on a client connection)
 * Timeout is set to the time remaining until the next watchman tick (≤ 1 s).
 */

#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <signal.h>
#include <time.h>
#include <sys/select.h>
#include <sys/reboot.h>

#include "servman.h"

static void write_pidfile(void)
{
    FILE *f = fopen(SERVMAN_PID_FILE, "w");
    if (!f) {
        log_warn("main: cannot write pidfile: %s", strerror(errno));
        return;
    }
    fprintf(f, "%d\n", (int)getpid());
    fclose(f);
}

static void start_enabled_services(void)
{
    Service *order[MAX_SERVICES];
    int      count = 0;

    if (deps_resolve_start_order(order, &count) < 0) {
        log_error("main: dependency cycle — starting services individually");
        for (Service *s = registry_first(); s; s = s->next)
            if (s->enabled) service_start(s);
        return;
    }

    log_info("main: starting %d service(s)", count);
    for (int i = 0; i < count; i++)
        service_start(order[i]);
}

static void stop_all_services(void)
{
    /* Collect running services then stop in reverse order */
    Service *running[MAX_SERVICES];
    int      count = 0;
    for (Service *s = registry_first(); s; s = s->next)
        if (s->state == SVC_RUNNING) running[count++] = s;
    for (int i = count - 1; i >= 0; i--)
        service_stop(running[i]);
}

static void main_loop(void)
{
    time_t last_watchman = time(NULL);

    while (!signals_pending_shutdown()) {
        int sig_fd = signals_pipe_fd();
        int ipc_fd = ipc_server_fd();

        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(sig_fd, &rfds);
        if (ipc_fd >= 0) FD_SET(ipc_fd, &rfds);
        int max_fd = ipc_fd > sig_fd ? ipc_fd : sig_fd;

        /* Sleep until the next watchman tick is due */
        long remain = 1L - (long)(time(NULL) - last_watchman);
        if (remain < 0) remain = 0;
        struct timeval tv = { .tv_sec = remain, .tv_usec = 0 };

        int ret = select(max_fd + 1, &rfds, NULL, NULL, &tv);
        if (ret < 0 && errno != EINTR) {
            log_warn("main: select: %s", strerror(errno));
            continue;
        }

        /* Drain signal pipe */
        if (ret > 0 && FD_ISSET(sig_fd, &rfds)) {
            char buf[64];
            while (read(sig_fd, buf, sizeof(buf)) > 0)
                ;
        }

        if (signals_pending_reload()) {
            log_info("main: SIGHUP — reloading configuration");
            registry_reload();
            signals_clear_reload();
        }

        if (signals_pending_shutdown()) break;

        /* Handle one IPC command if a client is waiting */
        if (ipc_fd >= 0 && ret > 0 && FD_ISSET(ipc_fd, &rfds))
            ipc_server_handle();

        /* Watchman runs once per second */
        if (time(NULL) - last_watchman >= 1) {
            watchman_tick();
            last_watchman = time(NULL);
        }
    }
}

static void perform_shutdown_action(void)
{
    ShutdownAction action = ipc_get_shutdown_action();
    if (action == SHUTDOWN_ACTION_EXIT) return;

    sync();

    int cmd = -1; const char *name = "exit";
    switch (action) {
    case SHUTDOWN_ACTION_REBOOT:   cmd = RB_AUTOBOOT;    name = "reboot";   break;
    case SHUTDOWN_ACTION_POWEROFF: cmd = RB_POWER_OFF;   name = "poweroff"; break;
    case SHUTDOWN_ACTION_HALT:     cmd = RB_HALT_SYSTEM; name = "halt";     break;
    default: return;
    }

    log_info("main: %s", name);
    if (reboot(cmd) < 0)
        log_error("main: reboot failed: %s", strerror(errno));
}

int main(int argc, char *argv[])
{
    LogLevel level = LOG_LEVEL_INFO;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--debug") == 0) level = LOG_LEVEL_DEBUG;
        else if (strcmp(argv[i], "--help") == 0) {
            fprintf(stderr, "Usage: servmand [--debug]\n");
            return 0;
        }
    }

    if (geteuid() != 0) { fprintf(stderr, "servmand: must run as root\n");  return 1; }
    if (getpid()  != 1) { fprintf(stderr, "servmand: must run as PID 1\n"); return 1; }

    log_init(SERVMAN_DAEMON_LOG, level);
    log_info("servmand starting (pid=%d)", (int)getpid());

    boot_mount_early_fs();
    boot_set_hostname();
    boot_mount_fstab();

    signals_init();
    write_pidfile();

    if (registry_init() < 0)    { log_error("main: registry_init failed"); return 1; }
    cgroup_init();               /* non-fatal if unavailable               */
    if (ipc_server_init() < 0)  { log_error("main: ipc_server_init failed"); return 1; }

    registry_load_all();
    start_enabled_services();

    log_info("main: entering event loop");
    main_loop();

    log_info("main: shutting down");
    stop_all_services();
    ipc_server_close();
    log_close_all();
    unlink(SERVMAN_PID_FILE);
    perform_shutdown_action();
    return 0;
}
