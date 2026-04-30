/*
 * service.c – Service lifecycle: start, stop, restart, reload.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <signal.h>
#include <time.h>
#include <sys/stat.h>

#include "servman.h"

//state helper

const char *service_state_str(ServiceState s)
{
    switch (s) {
    case SVC_STOPPED:   return "stopped";
    case SVC_STARTING:  return "starting";
    case SVC_RUNNING:   return "running";
    case SVC_STOPPING:  return "stopping";
    case SVC_FAILED:    return "failed";
    case SVC_RELOADING: return "reloading";
    default:            return "unknown";
    }
}

void service_set_state(Service *svc, ServiceState state)
{
    if (svc->state != state) {
        log_info("service: [%s] %s -> %s",
                 svc->name,
                 service_state_str(svc->state),
                 service_state_str(state));
        svc->state = state;
    }
}

// Dependency checking

static int deps_satisfied(Service *svc)
{
    for (int i = 0; i < svc->dep_count; i++) {
        Service *dep = registry_find(svc->depends_on[i]);
        if (!dep) {
            log_warn("service: [%s] dependency '%s' not found",
                     svc->name, svc->depends_on[i]);
            return 0;
        }

        /* Running, or a oneshot that completed successfully */
        int ok = (dep->state == SVC_RUNNING) ||
                 (dep->type  == SVC_TYPE_ONESHOT &&
                  dep->state == SVC_STOPPED      &&
                  dep->start_time > 0            &&
                  dep->exit_code == 0);

        if (!ok) {
            log_warn("service: [%s] dependency '%s' not ready (state=%s)",
                     svc->name, dep->name, service_state_str(dep->state));
            return 0;
        }
    }
    return 1;
}

//Start

int service_start(Service *svc)
{
    if (svc->state == SVC_RUNNING || svc->state == SVC_STARTING) {
        log_info("service: [%s] already running (pid=%d)", svc->name, svc->pid);
        return 0;
    }

    if (!deps_satisfied(svc)) {
        log_error("service: [%s] cannot start: unmet dependencies", svc->name);
        return -1;
    }

    service_set_state(svc, SVC_STARTING);
    cgroup_create(svc);

    pid_t pid = process_spawn(svc);
    if (pid < 0) {
        service_set_state(svc, SVC_FAILED);
        return -1;
    }

    cgroup_move_pid(svc, pid);

    if (svc->type == SVC_TYPE_ONESHOT) {
        int tms = svc->timeout_start_sec * 1000;
        if (process_wait(svc, tms) < 0) {
            log_warn("service: [%s] oneshot timed out", svc->name);
            process_send_signal(svc, SIGKILL);
            service_set_state(svc, SVC_FAILED);
            return -1;
        }
        if (svc->exit_code != 0) {
            log_error("service: [%s] oneshot exited with %d",
                      svc->name, svc->exit_code);
            service_set_state(svc, SVC_FAILED);
            return -1;
        }
        service_set_state(svc, SVC_STOPPED);
        return 0;
    }

    /* Give the process 100 ms to fail immediately */
    struct timespec nap = { .tv_sec = 0, .tv_nsec = 100000000L };
    nanosleep(&nap, NULL);

    if (!process_is_running(pid)) {
        log_error("service: [%s] exited immediately after start", svc->name);
        service_set_state(svc, SVC_FAILED);
        return -1;
    }

    service_set_state(svc, SVC_RUNNING);
    return 0;
}

// Stop
int service_stop(Service *svc)
{
    if (svc->state == SVC_STOPPED) {
        log_info("service: [%s] already stopped", svc->name);
        return 0;
    }

    service_set_state(svc, SVC_STOPPING);

    int tms = svc->timeout_stop_sec * 1000;

    if (svc->exec_stop[0] != '\0') {
        /* Run the custom stop command, then wait for the main process */
        process_run_cmd(svc, svc->exec_stop, tms);
    } else {
        process_send_signal(svc, SIGTERM);
    }

    if (process_wait(svc, tms) < 0) {
        log_warn("service: [%s] did not stop in %ds, sending SIGKILL",
                 svc->name, svc->timeout_stop_sec);
        process_send_signal(svc, SIGKILL);
        process_wait(svc, 2000);
    }

    cgroup_destroy(svc);
    log_close_service(svc);
    service_set_state(svc, SVC_STOPPED);
    svc->pid = -1;
    return 0;
}

// Restart
int service_restart(Service *svc)
{
    log_info("service: [%s] restarting", svc->name);
    service_stop(svc);
    /* Brief pause so the OS reclaims ports/resources */
    struct timespec nap = { .tv_sec = 0, .tv_nsec = 200000000L }; /* 200 ms */
    nanosleep(&nap, NULL);
    return service_start(svc);
}

// Reload
int service_reload(Service *svc)
{
    if (svc->state != SVC_RUNNING) {
        log_warn("service: [%s] cannot reload: not running", svc->name);
        return -1;
    }

    service_set_state(svc, SVC_RELOADING);

    if (svc->exec_reload[0] != '\0')
        process_run_cmd(svc, svc->exec_reload, 10000);
    else
        process_send_signal(svc, SIGHUP);

    service_set_state(svc, SVC_RUNNING);
    return 0;
}

// Check for enable/disable
int service_enable(Service *svc)
{
    char target[MAX_PATH_LEN];
    char link[MAX_PATH_LEN];
    snprintf(target, sizeof(target), "%s/%s.service",
             SERVMAN_SERVICE_DIR, svc->name);
    snprintf(link,   sizeof(link),   "%s/%s.service",
             SERVMAN_ENABLED_DIR, svc->name);

    struct stat st;
    if (lstat(link, &st) == 0) {
        svc->enabled = 1;
        log_info("service: [%s] already enabled", svc->name);
        return 0;
    }
    if (symlink(target, link) < 0) {
        log_error("service: enable [%s]: %s", svc->name, strerror(errno));
        return -1;
    }
    svc->enabled = 1;
    log_info("service: [%s] enabled", svc->name);
    return 0;
}

int service_disable(Service *svc)
{
    char link[MAX_PATH_LEN];
    snprintf(link, sizeof(link), "%s/%s.service",
             SERVMAN_ENABLED_DIR, svc->name);
    if (unlink(link) < 0 && errno != ENOENT) {
        log_error("service: disable [%s]: %s", svc->name, strerror(errno));
        return -1;
    }
    svc->enabled = 0;
    log_info("service: [%s] disabled", svc->name);
    return 0;
}
