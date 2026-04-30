/*
 * cgroup.c – cgroup v2 lifecycle management per service
 *
 * Hierarchy: /sys/fs/cgroup/servman/<service_name>/
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

#include "servman.h"

static int g_cgroup_available = 0;

/* Write a string to a cgroup file, ignoring ENOENT (file may not exist on
 * older kernels) and returning 0 on success / -1 on real error. */
static int cg_write(const char *path, const char *val)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ENOENT || errno == ENODEV) return 0;
        log_warn("cgroup: open %s: %s", path, strerror(errno));
        return -1;
    }
    ssize_t n = write(fd, val, strlen(val));
    int err = (n < 0) ? errno : 0;
    close(fd);
    if (n < 0) {
        /* EINVAL on unsupported controller is non-fatal */
        if (err == EINVAL || err == ENOTSUP) return 0;
        log_warn("cgroup: write %s <- \"%s\": %s", path, val, strerror(err));
        return -1;
    }
    return 0;
}

static void cg_path(char *buf, size_t len, const Service *svc, const char *file)
{
    if (file)
        snprintf(buf, len, "%s/%s/%s", SERVMAN_CGROUP_ROOT, svc->name, file);
    else
        snprintf(buf, len, "%s/%s", SERVMAN_CGROUP_ROOT, svc->name);
}

// Public API

int cgroup_init(void)
{
    struct stat st;
    if (stat("/sys/fs/cgroup/cgroup.controllers", &st) == 0) {
        g_cgroup_available = 1;
        /* Create the top-level servman cgroup */
        if (mkdir(SERVMAN_CGROUP_ROOT, 0755) < 0 && errno != EEXIST) {
            log_warn("cgroup: mkdir %s: %s", SERVMAN_CGROUP_ROOT, strerror(errno));
            g_cgroup_available = 0;
            return -1;
        }
        /* Enable desired controllers at root level */
        cg_write("/sys/fs/cgroup/cgroup.subtree_control", "+cpu +memory +pids");
        cg_write(SERVMAN_CGROUP_ROOT "/cgroup.subtree_control",
                 "+cpu +memory +pids");
        log_info("cgroup: v2 available, root=%s", SERVMAN_CGROUP_ROOT);
    } else {
        log_info("cgroup: v2 not available, cgroup support disabled");
    }
    return 0;
}

int cgroup_is_available(void)
{
    return g_cgroup_available;
}

int cgroup_create(Service *svc)
{
    if (!g_cgroup_available || !svc->cgroup_enabled) return 0;

    char path[MAX_PATH_LEN];
    cg_path(path, sizeof(path), svc, NULL);

    if (mkdir(path, 0755) < 0 && errno != EEXIST) {
        log_error("cgroup: mkdir %s: %s", path, strerror(errno));
        return -1;
    }
    log_debug("cgroup: created %s", path);
    return cgroup_apply_limits(svc);
}

int cgroup_apply_limits(Service *svc)
{
    if (!g_cgroup_available || !svc->cgroup_enabled) return 0;

    char path[MAX_PATH_LEN];
    char val[128];

    /* CPU shares (cgroup v1 compat knob is "cpu.weight" in v2) */
    if (svc->cgroup.cpu_shares > 0) {
        /* Convert legacy shares (1-1024) to weight (1-10000) */
        long weight = svc->cgroup.cpu_shares * 10000 / 1024;
        if (weight < 1) weight = 1;
        snprintf(val, sizeof(val), "%ld", weight);
        cg_path(path, sizeof(path), svc, "cpu.weight");
        cg_write(path, val);
    }

    /* CPU quota: "max period\n" */
    if (svc->cgroup.cpu_quota_us > 0) {
        snprintf(val, sizeof(val), "%lld %lld",
                 (long long)svc->cgroup.cpu_quota_us,
                 (long long)svc->cgroup.cpu_period_us);
        cg_path(path, sizeof(path), svc, "cpu.max");
        cg_write(path, val);
    }

    /* Memory limit */
    if (svc->cgroup.memory_limit_bytes > 0) {
        snprintf(val, sizeof(val), "%lld",
                 (long long)svc->cgroup.memory_limit_bytes);
        cg_path(path, sizeof(path), svc, "memory.max");
        cg_write(path, val);
    }

    /* Memory+swap limit */
    if (svc->cgroup.memory_swap_bytes > 0) {
        snprintf(val, sizeof(val), "%lld",
                 (long long)svc->cgroup.memory_swap_bytes);
        cg_path(path, sizeof(path), svc, "memory.swap.max");
        cg_write(path, val);
    }

    /* PID limit */
    if (svc->cgroup.pids_max > 0) {
        snprintf(val, sizeof(val), "%d", svc->cgroup.pids_max);
        cg_path(path, sizeof(path), svc, "pids.max");
        cg_write(path, val);
    }

    return 0;
}

int cgroup_move_pid(Service *svc, pid_t pid)
{
    if (!g_cgroup_available || !svc->cgroup_enabled) return 0;

    char path[MAX_PATH_LEN];
    cg_path(path, sizeof(path), svc, "cgroup.procs");

    char pidstr[32];
    snprintf(pidstr, sizeof(pidstr), "%d", (int)pid);
    if (cg_write(path, pidstr) < 0) {
        log_warn("cgroup: cannot move pid %d into %s", pid, path);
        return -1;
    }
    log_debug("cgroup: moved pid %d -> %s", pid, path);
    return 0;
}

int cgroup_destroy(Service *svc)
{
    if (!g_cgroup_available || !svc->cgroup_enabled) return 0;

    char path[MAX_PATH_LEN];
    cg_path(path, sizeof(path), svc, NULL);

    /* Kill all remaining tasks first */
    cg_path(path, sizeof(path), svc, "cgroup.kill");
    cg_write(path, "1");

    cg_path(path, sizeof(path), svc, NULL);
    if (rmdir(path) < 0 && errno != ENOENT) {
        log_warn("cgroup: rmdir %s: %s", path, strerror(errno));
        return -1;
    }
    log_debug("cgroup: destroyed %s", path);
    return 0;
}
