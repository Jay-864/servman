/*
 * ipc.c – Unix-domain socket control channel.
 *
 * Protocol: client sends IpcRequest, daemon replies with IpcResponse.
 * The socket is SOCK_STREAM; clients block until the response arrives.
 *
 * Changes from original:
 *  - Added ipc_server_fd() accessor so main_loop() can include the
 *    listening socket in its select() call.  This eliminates the old
 *    500 ms polling loop: the daemon now wakes immediately when a
 *    client connects instead of waiting up to half a second.
 *  - ipc_server_handle() retains the non-blocking accept4() so it is
 *    still safe to call speculatively (returns 0 if no client ready).
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <inttypes.h>
#include <signal.h>

#include "servman.h"

static int            g_server_fd      = -1;
static ShutdownAction g_shutdown_action = SHUTDOWN_ACTION_EXIT;

// Internal Helpers

static void set_nonblock(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static void send_response(int fd, int result, const char *msg)
{
    IpcResponse resp;
    memset(&resp, 0, sizeof(resp));
    resp.result = result;
    if (msg) snprintf(resp.message, sizeof(resp.message), "%s", msg);
    ssize_t w = write(fd, &resp, sizeof(resp));
    (void)w;
}

//Command Dispatch

static void dispatch(int client_fd, const IpcRequest *req)
{
    char msg[4096] = {0};
    int  rc        = 0;

    Service *svc = NULL;

    /* Commands that do not target a specific service */
    int global_cmd = (req->cmd == CMD_LIST          ||
                      req->cmd == CMD_RELOAD_CONFIG  ||
                      req->cmd == CMD_SHUTDOWN       ||
                      req->cmd == CMD_REBOOT         ||
                      req->cmd == CMD_POWEROFF       ||
                      req->cmd == CMD_HALT);

    if (!global_cmd) {
        svc = registry_find(req->service_name);
        if (!svc) {
            snprintf(msg, sizeof(msg),
                     "service '%s' not found", req->service_name);
            send_response(client_fd, 1, msg);
            return;
        }
    }

    switch (req->cmd) {

    case CMD_START:
        rc = service_start(svc);
        snprintf(msg, sizeof(msg),
                 rc == 0 ? "started %s" : "failed to start %s", svc->name);
        break;

    case CMD_STOP:
        rc = service_stop(svc);
        snprintf(msg, sizeof(msg),
                 rc == 0 ? "stopped %s" : "failed to stop %s", svc->name);
        break;

    case CMD_RESTART:
        rc = service_restart(svc);
        snprintf(msg, sizeof(msg),
                 rc == 0 ? "restarted %s" : "failed to restart %s", svc->name);
        break;

    case CMD_RELOAD:
        rc = service_reload(svc);
        snprintf(msg, sizeof(msg),
                 rc == 0 ? "reloaded %s" : "failed to reload %s", svc->name);
        break;

    case CMD_ENABLE:
        rc = service_enable(svc);
        snprintf(msg, sizeof(msg),
                 rc == 0 ? "enabled %s" : "failed to enable %s", svc->name);
        break;

    case CMD_DISABLE:
        rc = service_disable(svc);
        snprintf(msg, sizeof(msg),
                 rc == 0 ? "disabled %s" : "failed to disable %s", svc->name);
        break;

    case CMD_STATUS: {
        const char *state = service_state_str(svc->state);
        if (svc->state == SVC_RUNNING)
            snprintf(msg, sizeof(msg),
                     "* %s - %s\n"
                     "  State  : %s\n"
                     "  PID    : %d\n"
                     "  Enabled: %s\n"
                     "  Restart: %" PRIu64 " time(s)\n"
                     "  Log    : %s\n",
                     svc->name, svc->description,
                     state, svc->pid,
                     svc->enabled ? "yes" : "no",
                     svc->restart_count,
                     svc->log_file);
        else
            snprintf(msg, sizeof(msg),
                     "o %s - %s\n"
                     "  State   : %s\n"
                     "  Enabled : %s\n"
                     "  ExitCode: %d\n",
                     svc->name, svc->description,
                     state,
                     svc->enabled ? "yes" : "no",
                     svc->exit_code);
        rc = 0;
        break;
    }

    case CMD_LIST: {
        int offset = 0;
        for (Service *s = registry_first(); s; s = s->next) {
            offset += snprintf(msg + offset, sizeof(msg) - offset,
                               "%-32s %-10s %s\n",
                               s->name,
                               service_state_str(s->state),
                               s->enabled ? "[enabled]" : "[disabled]");
            if (offset >= (int)sizeof(msg) - 64) break;
        }
        rc = 0;
        break;
    }

    case CMD_RELOAD_CONFIG:
        registry_reload();
        snprintf(msg, sizeof(msg), "configuration reloaded");
        rc = 0;
        break;

    case CMD_SHUTDOWN:
        snprintf(msg, sizeof(msg), "shutdown initiated");
        g_shutdown_action = SHUTDOWN_ACTION_EXIT;
        send_response(client_fd, 0, msg);
        raise(SIGTERM);
        return;

    case CMD_REBOOT:
        snprintf(msg, sizeof(msg), "reboot initiated");
        g_shutdown_action = SHUTDOWN_ACTION_REBOOT;
        send_response(client_fd, 0, msg);
        raise(SIGTERM);
        return;

    case CMD_POWEROFF:
        snprintf(msg, sizeof(msg), "poweroff initiated");
        g_shutdown_action = SHUTDOWN_ACTION_POWEROFF;
        send_response(client_fd, 0, msg);
        raise(SIGTERM);
        return;

    case CMD_HALT:
        snprintf(msg, sizeof(msg), "halt initiated");
        g_shutdown_action = SHUTDOWN_ACTION_HALT;
        send_response(client_fd, 0, msg);
        raise(SIGTERM);
        return;

    default:
        snprintf(msg, sizeof(msg), "unknown command %d", req->cmd);
        rc = 1;
        break;
    }

    send_response(client_fd, rc, msg);
}

// Public API

int ipc_server_init(void)
{
    unlink(SERVMAN_SOCKET_PATH);

    g_server_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (g_server_fd < 0) {
        log_error("ipc: socket: %s", strerror(errno));
        return -1;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, SERVMAN_SOCKET_PATH, sizeof(addr.sun_path) - 1);

    if (bind(g_server_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        log_error("ipc: bind %s: %s", SERVMAN_SOCKET_PATH, strerror(errno));
        close(g_server_fd);
        g_server_fd = -1;
        return -1;
    }

    chmod(SERVMAN_SOCKET_PATH, 0600);

    if (listen(g_server_fd, 16) < 0) {
        log_error("ipc: listen: %s", strerror(errno));
        close(g_server_fd);
        g_server_fd = -1;
        return -1;
    }

    /* Non-blocking so ipc_server_handle() never stalls the main loop */
    set_nonblock(g_server_fd);

    log_info("ipc: listening on %s", SERVMAN_SOCKET_PATH);
    return 0;
}

/*
 * ipc_server_fd: returns the listening socket fd.
 * main_loop() adds this to its select() read-set so a connecting client
 * wakes the event loop immediately rather than waiting for the next poll.
 */
int ipc_server_fd(void)
{
    return g_server_fd;
}

/*
 * ipc_server_handle: accept and dispatch one pending client connection.
 * Non-blocking: returns 0 immediately if no client is waiting.
 */
int ipc_server_handle(void)
{
    if (g_server_fd < 0) return -1;

    struct sockaddr_un peer;
    socklen_t plen = sizeof(peer);
    int cfd = accept4(g_server_fd, (struct sockaddr *)&peer, &plen,
                      SOCK_CLOEXEC);
    if (cfd < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) return 0; /* none ready */
        log_warn("ipc: accept: %s", strerror(errno));
        return -1;
    }

    /* Short receive timeout so a stalled client can't block the daemon */
    struct timeval tv = { .tv_sec = 5, .tv_usec = 0 };
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    IpcRequest req;
    ssize_t n = recv(cfd, &req, sizeof(req), MSG_WAITALL);
    if (n != (ssize_t)sizeof(req)) {
        log_warn("ipc: short read (%zd/%zu)", n, sizeof(req));
        close(cfd);
        return 0;
    }

    dispatch(cfd, &req);
    close(cfd);
    return 1;
}

void ipc_server_close(void)
{
    if (g_server_fd >= 0) {
        close(g_server_fd);
        g_server_fd = -1;
    }
    unlink(SERVMAN_SOCKET_PATH);
}

ShutdownAction ipc_get_shutdown_action(void)
{
    return g_shutdown_action;
}
