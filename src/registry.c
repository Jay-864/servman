/*
 * registry.c – In-memory linked list of all known Service descriptors.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <errno.h>
#include <sys/stat.h>
#include <unistd.h>

#include "servman.h"

static Service *g_head  = NULL;
static int      g_count = 0;

/* A service is enabled when a symlink to it exists in SERVMAN_ENABLED_DIR */
static int is_enabled(const char *name)
{
    char path[MAX_PATH_LEN];
    snprintf(path, sizeof(path), "%s/%s.service", SERVMAN_ENABLED_DIR, name);
    struct stat st;
    return lstat(path, &st) == 0;
}

int registry_init(void)
{
    const char *dirs[] = {
        SERVMAN_ENABLED_DIR,
        SERVMAN_LOG_DIR,
        SERVMAN_RUN_DIR,
        NULL
    };
    for (int i = 0; dirs[i]; i++) {
        if (mkdir(dirs[i], 0755) < 0 && errno != EEXIST)
            log_warn("registry: mkdir %s: %s", dirs[i], strerror(errno));
    }
    return 0;
}


int registry_load_all(void)
{
    DIR *d = opendir(SERVMAN_SERVICE_DIR);
    if (!d) {
        log_error("registry: opendir %s: %s",
                  SERVMAN_SERVICE_DIR, strerror(errno));
        return -1;
    }

    int loaded = 0;
    struct dirent *ent;

    while ((ent = readdir(d)) != NULL) {
        const char *dot = strrchr(ent->d_name, '.');
        if (!dot || strcmp(dot, ".service") != 0) continue;

        /* Derive the name without extension for duplicate check */
        char name[MAX_NAME_LEN];
        strncpy(name, ent->d_name, MAX_NAME_LEN - 1);
        name[MAX_NAME_LEN - 1] = '\0';
        char *suf = strstr(name, ".service");
        if (suf) *suf = '\0';

        if (registry_find(name)) continue;   /* already loaded */

        char path[MAX_PATH_LEN];
        snprintf(path, sizeof(path), "%s/%s",
                 SERVMAN_SERVICE_DIR, ent->d_name);

        Service *svc = config_parse_file(path);
        if (!svc) continue;

        svc->enabled = is_enabled(svc->name);

        if (registry_add(svc) < 0) { config_free(svc); continue; }

        loaded++;
        log_info("registry: loaded %s (enabled=%d)", svc->name, svc->enabled);
    }

    closedir(d);
    log_info("registry: %d service(s) loaded", loaded);
    return loaded;
}

Service *registry_find(const char *name)
{
    for (Service *s = g_head; s; s = s->next)
        if (strcmp(s->name, name) == 0) return s;
    return NULL;
}

int registry_add(Service *svc)
{
    if (g_count >= MAX_SERVICES) {
        log_error("registry: limit of %d services reached", MAX_SERVICES);
        return -1;
    }
    svc->next = g_head;
    g_head    = svc;
    g_count++;
    return 0;
}

int      registry_count(void)  { return g_count; }
Service *registry_first(void)  { return g_head;  }

/* ─── Reload: re-parse all files, preserve runtime state ─────────────────── */

int registry_reload(void)
{
    log_info("registry: reloading configuration");

    DIR *d = opendir(SERVMAN_SERVICE_DIR);
    if (!d) return -1;

    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        const char *dot = strrchr(ent->d_name, '.');
        if (!dot || strcmp(dot, ".service") != 0) continue;

        char path[MAX_PATH_LEN];
        snprintf(path, sizeof(path), "%s/%s",
                 SERVMAN_SERVICE_DIR, ent->d_name);

        Service *fresh = config_parse_file(path);
        if (!fresh) continue;

        Service *existing = registry_find(fresh->name);
        if (existing) {
            /* Preserve runtime fields, apply new config */
            Service *nxt         = existing->next;
            ServiceState st      = existing->state;
            pid_t        pid     = existing->pid;
            int          fdo     = existing->fd_log_stdout;
            int          fde     = existing->fd_log_stderr;
            uint64_t     rc      = existing->restart_count;
            time_t       due     = existing->restart_due;

            *existing             = *fresh;
            existing->next        = nxt;
            existing->state       = st;
            existing->pid         = pid;
            existing->fd_log_stdout = fdo;
            existing->fd_log_stderr = fde;
            existing->restart_count = rc;
            existing->restart_due   = due;
            existing->enabled     = is_enabled(existing->name);

            config_free(fresh);
        } else {
            fresh->enabled = is_enabled(fresh->name);
            registry_add(fresh);
            log_info("registry: new service: %s", fresh->name);
        }
    }

    closedir(d);
    return 0;
}
