/*
 * servmanctl.c – Command-line client for servmand (PID 1 init)
 *
 * Usage: servmanctl <command> [service]
 *   Commands: start stop restart reload enable disable status list
 *             reload-config shutdown reboot poweroff halt
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>

#include "servman.h"

static void usage(void)
{
    fprintf(stderr,
        "Usage: servmanctl <command> [service]\n\n"
        "Service commands:\n"
        "  start   <service>   Start a service\n"
        "  stop    <service>   Stop a service\n"
        "  restart <service>   Restart a service\n"
        "  reload  <service>   Reload a service (SIGHUP)\n"
        "  enable  <service>   Enable a service (symlink)\n"
        "  disable <service>   Disable a service (remove symlink)\n"
        "  status  <service>   Show service status\n\n"
        "Global commands:\n"
        "  list                List all services\n"
        "  reload-config       Reload service configuration\n"
        "  shutdown            Shut down the init process\n"
        "  reboot              Reboot the system\n"
        "  poweroff            Power off the system\n"
        "  halt                Halt the system\n"
    );
}

static int send_request(IpcCmd cmd, const char *svc_name)
{
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        perror("socket");
        return 1;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, SERVMAN_SOCKET_PATH, sizeof(addr.sun_path) - 1);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        fprintf(stderr, "servmanctl: cannot connect to servmand (%s): %s\n"
                        "Is servmand running?\n",
                SERVMAN_SOCKET_PATH, strerror(errno));
        close(fd);
        return 1;
    }

    IpcRequest req;
    memset(&req, 0, sizeof(req));
    req.cmd = cmd;
    if (svc_name)
        strncpy(req.service_name, svc_name, MAX_NAME_LEN - 1);

    ssize_t n = send(fd, &req, sizeof(req), MSG_NOSIGNAL);
    if (n != (ssize_t)sizeof(req)) {
        fprintf(stderr, "servmanctl: send failed: %s\n", strerror(errno));
        close(fd);
        return 1;
    }

    IpcResponse resp;
    memset(&resp, 0, sizeof(resp));
    n = recv(fd, &resp, sizeof(resp), MSG_WAITALL);
    close(fd);

    if (n <= 0) {
        fprintf(stderr, "servmanctl: no response from init process\n");
        return 1;
    }

    printf("%s\n", resp.message);
    return resp.result;
}

int main(int argc, char *argv[])
{
    if (argc < 2) { usage(); return 1; }

    const char *cmd_str  = argv[1];
    const char *svc_name = (argc >= 3) ? argv[2] : NULL;

    struct {
        const char *name;
        IpcCmd      cmd;
        int         needs_svc;
    } cmds[] = {
        { "start",         CMD_START,         1 },
        { "stop",          CMD_STOP,          1 },
        { "restart",       CMD_RESTART,       1 },
        { "reload",        CMD_RELOAD,        1 },
        { "enable",        CMD_ENABLE,        1 },
        { "disable",       CMD_DISABLE,       1 },
        { "status",        CMD_STATUS,        1 },
        { "list",          CMD_LIST,          0 },
        { "reload-config", CMD_RELOAD_CONFIG,  0 },
        { "shutdown",      CMD_SHUTDOWN,      0 },
        { "reboot",        CMD_REBOOT,        0 },
        { "poweroff",      CMD_POWEROFF,      0 },
        { "halt",          CMD_HALT,          0 },
        { NULL, 0, 0 }
    };

    for (int i = 0; cmds[i].name; i++) {
        if (strcmp(cmd_str, cmds[i].name) == 0) {
            if (cmds[i].needs_svc && !svc_name) {
                fprintf(stderr, "servmanctl: '%s' requires a service name\n", cmd_str);
                usage();
                return 1;
            }
            return send_request(cmds[i].cmd, svc_name);
        }
    }

    fprintf(stderr, "servmanctl: unknown command '%s'\n", cmd_str);
    usage();
    return 1;
}
