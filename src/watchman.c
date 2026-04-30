/*
 * watchman.c – Service health monitoring and auto-restart.
 *
 * Called from main_loop() every second via watchman_tick().
 *
 * Restart delays are non-blocking: when a restart is needed we record
 * svc->restart_due (a wall-clock timestamp) and return immediately.
 * On subsequent ticks we check whether the time has arrived and only
 * then call service_start(). The main event loop stays responsive.
 */

#include <stdio.h>
#include <string.h>
#include <time.h>
#include <sys/wait.h>
#include <inttypes.h>

#include "servman.h"

static void check_service(Service *svc)
{
    /* ── Deferred restart pending ── */
    if (svc->state == SVC_FAILED && svc->restart_due > 0) {
        if (time(NULL) >= svc->restart_due) {
            svc->restart_due = 0;
            log_info("watchman: [%s] restarting (attempt #%" PRIu64 ")",
                     svc->name, svc->restart_count);
            service_start(svc);
        }
        return;
    }

    if (svc->state != SVC_RUNNING || svc->pid <= 0) return;

    /* ── Liveness check ── */
    if (process_is_running(svc->pid)) {
        log_rotate(svc);
        return;
    }

    /* Process has exited — reap it */
    int status;
    waitpid(svc->pid, &status, WNOHANG);
    svc->exit_code   = WIFEXITED(status)  ? WEXITSTATUS(status) : -1;
    svc->exit_signal = WIFSIGNALED(status) ? WTERMSIG(status)   :  0;
    svc->pid         = -1;

    log_warn("watchman: [%s] exited (code=%d signal=%d)",
             svc->name, svc->exit_code, svc->exit_signal);

    log_close_service(svc);
    cgroup_destroy(svc);
    service_set_state(svc, SVC_FAILED);

    /* ── Restart policy ── */
    int should_restart = 0;
    if (svc->restart == RESTART_ALWAYS)
        should_restart = 1;
    else if (svc->restart == RESTART_ON_FAILURE)
        should_restart = (svc->exit_code != 0 || svc->exit_signal != 0);

    if (!should_restart) return;

    if (svc->restart_max_attempts > 0 &&
        (int)svc->restart_count >= svc->restart_max_attempts) {
        log_error("watchman: [%s] max restarts (%d) reached",
                  svc->name, svc->restart_max_attempts);
        return;
    }

    svc->restart_count++;
    int delay = svc->restart_delay_sec > 0 ? svc->restart_delay_sec : 1;
    svc->restart_due = time(NULL) + (time_t)delay;

    log_info("watchman: [%s] restart #%" PRIu64 " in %ds",
             svc->name, svc->restart_count, delay);
}

void watchman_tick(void)
{
    process_reap_zombies();
    for (Service *s = registry_first(); s; s = s->next)
        check_service(s);
}
