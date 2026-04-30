/*
 * signal_handler.c – Async-safe signal handling via self-pipe trick
 */

#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>

#include "servman.h"

static int g_pipe_rd = -1;
static int g_pipe_wr = -1;

static volatile int g_reload   = 0;
static volatile int g_shutdown = 0;

static void sig_handler(int signo)
{
    /* write() return is intentionally ignored in async-signal context */
    char b = (char)signo;
    ssize_t ignored __attribute__((unused)) = write(g_pipe_wr, &b, 1);

    switch (signo) {
    case SIGHUP:  g_reload   = 1; break;
    case SIGTERM:
    case SIGINT:  g_shutdown = 1; break;
    case SIGCHLD: break; /* reap handled in main loop */
    default: break;
    }
}

void signals_init(void)
{
    int pfd[2];
    if (pipe2(pfd, O_CLOEXEC | O_NONBLOCK) < 0) {
        log_warn("signals: pipe2: %s", strerror(errno));
        return;
    }
    g_pipe_rd = pfd[0];
    g_pipe_wr = pfd[1];

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = sig_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART | SA_NOCLDSTOP;

    sigaction(SIGHUP,  &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT,  &sa, NULL);
    sigaction(SIGCHLD, &sa, NULL);

    /* Ignore SIGPIPE so broken IPC clients don't kill init */
    signal(SIGPIPE, SIG_IGN);

    log_debug("signals: installed handlers (pipe rd=%d wr=%d)", g_pipe_rd, g_pipe_wr);
}

int signals_pending_reload(void)   { return g_reload;   }
int signals_pending_shutdown(void) { return g_shutdown;  }

void signals_clear_reload(void)
{
    g_reload = 0;
}

void signals_clear(void)
{
    g_reload   = 0;
    g_shutdown = 0;
    /* Drain self-pipe */
    char buf[64];
    while (read(g_pipe_rd, buf, sizeof(buf)) > 0)
        ;
}

/* Return the read-end fd so the main loop can select() on it */
int signals_pipe_fd(void) { return g_pipe_rd; }
