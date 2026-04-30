/*
 * config.c – Parse flat .service files from /etc/servman/
 *
 * Supported keys:
 *   Name, Description, Type, Exec, ExecStop, ExecReload,
 *   After, LogPath, Restart, RestartSec, Timeout,
 *   MemoryLimit, MemorySwapLimit, CPUShares, CPUQuotaUs,
 *   CPUPeriodUs, PidsLimit
 *
 * Format:
 *   Key=Value   or   Key = Value
 *   # and // begin comments (rest of line ignored)
 *   Values may be double-quoted
 *   ${VAR} in values is expanded from the environment
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>

#include "servman.h"

// Helping functions

/* Trim leading and trailing whitespace in-place, return start pointer. */
static char *trim(char *s)
{
    while (isspace((unsigned char)*s)) s++;
    if (*s == '\0') return s;
    char *e = s + strlen(s) - 1;
    while (e > s && isspace((unsigned char)*e)) e--;
    e[1] = '\0';
    return s;
}

/* Strip an optional surrounding pair of double-quotes. */
static void strip_quotes(char *s)
{
    size_t n = strlen(s);
    if (n >= 2 && s[0] == '"' && s[n - 1] == '"') {
        memmove(s, s + 1, n - 2);
        s[n - 2] = '\0';
    }
}

/* Remove inline comments: anything after an unquoted '#' or '//'. */
static void strip_comment(char *s)
{
    int in_quotes = 0;
    for (int i = 0; s[i]; i++) {
        if (s[i] == '"')  { in_quotes = !in_quotes; continue; }
        if (in_quotes)    continue;
        if (s[i] == '#')  { s[i] = '\0'; break; }
        if (s[i] == '/' && s[i + 1] == '/') { s[i] = '\0'; break; }
    }
}

/*
 * Expand ${VAR} references from the environment.
 * Unknown variables expand to an empty string.
 */
static void expand_env(const char *in, char *out, size_t out_sz)
{
    size_t oi = 0;
    for (size_t i = 0; in[i] && oi < out_sz - 1;) {
        if (in[i] == '$' && in[i + 1] == '{') {
            i += 2;
            char var[128] = {0};
            size_t vi = 0;
            while (in[i] && in[i] != '}' && vi < sizeof(var) - 1)
                var[vi++] = in[i++];
            if (in[i] == '}') i++;
            const char *val = getenv(var);
            if (val)
                for (size_t k = 0; val[k] && oi < out_sz - 1; k++)
                    out[oi++] = val[k];
        } else {
            out[oi++] = in[i++];
        }
    }
    out[oi] = '\0';
}

/* Split "Key = Value" on the first '='. Returns pointer to value or NULL. */
static char *split_kv(char *line, char **key_out)
{
    char *eq = strchr(line, '=');
    if (!eq) return NULL;
    *eq      = '\0';
    *key_out = trim(line);
    return trim(eq + 1);
}

/* Parse a memory size string: plain integer, or integer + K/M/G suffix. */
static int64_t parse_bytes(const char *v)
{
    char   *end;
    int64_t n = strtoll(v, &end, 10);
    if      (*end == 'K' || *end == 'k') n *= 1024LL;
    else if (*end == 'M' || *end == 'm') n *= 1024LL * 1024;
    else if (*end == 'G' || *end == 'g') n *= 1024LL * 1024 * 1024;
    return n;
}

static ServiceType parse_type(const char *v)
{
    if (strcasecmp(v, "forking") == 0) return SVC_TYPE_FORKING;
    if (strcasecmp(v, "oneshot") == 0) return SVC_TYPE_ONESHOT;
    return SVC_TYPE_SIMPLE;
}

/*
 * Parse the Restart= value:
 *   Always        -> RESTART_ALWAYS (unlimited)
 *   <number> > 0  -> RESTART_ON_FAILURE with that many max attempts
 *   0 / other     -> RESTART_NO
 */
static void parse_restart(Service *svc, const char *val)
{
    if (strcasecmp(val, "Always") == 0) {
        svc->restart              = RESTART_ALWAYS;
        svc->restart_max_attempts = 0;
        return;
    }
    int n = atoi(val);
    if (n > 0) {
        svc->restart              = RESTART_ON_FAILURE;
        svc->restart_max_attempts = n;
    } else {
        svc->restart              = RESTART_NO;
        svc->restart_max_attempts = 0;
    }
}

/* Parse a space-separated dependency list into svc->depends_on[]. */
static void parse_dep_list(char dst[MAX_DEPS][MAX_NAME_LEN],
                           int *count, const char *val)
{
    char buf[MAX_CMD_LEN];
    strncpy(buf, val, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = '\0';

    char *tok = strtok(buf, " \t,");
    while (tok && *count < MAX_DEPS) {
        strncpy(dst[*count], tok, MAX_NAME_LEN - 1);
        dst[*count][MAX_NAME_LEN - 1] = '\0';
        (*count)++;
        tok = strtok(NULL, " \t,");
    }
}

// Public API

Service *config_parse_file(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) {
        log_error("config: cannot open %s: %s", path, strerror(errno));
        return NULL;
    }

    Service *svc = calloc(1, sizeof(Service));
    if (!svc) { fclose(f); return NULL; }

    /* ── Defaults ── */
    svc->state             = SVC_STOPPED;
    svc->pid               = -1;
    svc->fd_log_stdout     = -1;
    svc->fd_log_stderr     = -1;
    svc->log_max_size      = MAX_LOG_SIZE_DEFAULT;
    svc->timeout_start_sec = 30;
    svc->timeout_stop_sec  = 30;
    svc->restart_delay_sec = 1;

    svc->cgroup.cpu_shares         = -1;
    svc->cgroup.cpu_quota_us       = -1;
    svc->cgroup.cpu_period_us      = 100000; /* 100 ms default */
    svc->cgroup.memory_limit_bytes = -1;
    svc->cgroup.memory_swap_bytes  = -1;
    svc->cgroup.pids_max           = -1;

    /* Derive service name from filename (strip path and .service suffix) */
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    strncpy(svc->name, base, MAX_NAME_LEN - 1);
    char *dot = strstr(svc->name, ".service");
    if (dot) *dot = '\0';

    strncpy(svc->service_file, path, MAX_PATH_LEN - 1);

    /* Default log path */
    snprintf(svc->log_file, sizeof(svc->log_file),
             "%s/%s.log", SERVMAN_LOG_DIR, svc->name);

    /* ── Parse lines ── */
    char line[MAX_LINE_LEN];
    while (fgets(line, sizeof(line), f)) {
        /* Strip newline */
        line[strcspn(line, "\r\n")] = '\0';

        /* Strip inline comments before splitting */
        strip_comment(line);

        char *p = trim(line);
        if (*p == '#' || *p == '\0') continue;  /* blank or full-line comment */

        char *key;
        char *raw = split_kv(p, &key);
        if (!raw || key[0] == '\0') continue;

        strip_quotes(raw);

        /* Expand ${VAR} */
        char val[MAX_CMD_LEN];
        expand_env(raw, val, sizeof(val));

        /* ── Dispatch ── */
        if (strcmp(key, "Name") == 0) {
            /* val is MAX_CMD_LEN; truncate explicitly to MAX_NAME_LEN */
            val[MAX_NAME_LEN - 1] = '\0';
            memcpy(svc->name, val, MAX_NAME_LEN);
        }
        else if (strcmp(key, "Description") == 0)
            snprintf(svc->description, MAX_CMD_LEN, "%s", val);

        else if (strcmp(key, "Type") == 0)
            svc->type = parse_type(val);

        else if (strcmp(key, "Exec") == 0 || strcmp(key, "ExecStart") == 0)
            snprintf(svc->exec_start, MAX_CMD_LEN, "%s", val);

        else if (strcmp(key, "ExecStop") == 0)
            snprintf(svc->exec_stop, MAX_CMD_LEN, "%s", val);

        else if (strcmp(key, "ExecReload") == 0)
            snprintf(svc->exec_reload, MAX_CMD_LEN, "%s", val);

        else if (strcmp(key, "After") == 0)
            parse_dep_list(svc->depends_on, &svc->dep_count, val);

        else if (strcmp(key, "LogPath") == 0) {
            /* val is MAX_CMD_LEN; truncate explicitly to MAX_PATH_LEN */
            val[MAX_PATH_LEN - 1] = '\0';
            memcpy(svc->log_file, val, MAX_PATH_LEN);
        }

        else if (strcmp(key, "Restart") == 0)
            parse_restart(svc, val);

        else if (strcmp(key, "RestartSec") == 0)
            svc->restart_delay_sec = atoi(val);

        else if (strcmp(key, "Timeout") == 0) {
            int t = atoi(val);
            svc->timeout_start_sec = t;
            svc->timeout_stop_sec  = t;
        }

        else if (strcmp(key, "MemoryLimit") == 0) {
            svc->cgroup_enabled = 1;
            svc->cgroup.memory_limit_bytes = parse_bytes(val);
        }
        else if (strcmp(key, "MemorySwapLimit") == 0) {
            svc->cgroup_enabled = 1;
            svc->cgroup.memory_swap_bytes = parse_bytes(val);
        }
        else if (strcmp(key, "CPUShares") == 0) {
            svc->cgroup_enabled = 1;
            svc->cgroup.cpu_shares = atoll(val);
        }
        else if (strcmp(key, "CPUQuotaUs") == 0) {
            svc->cgroup_enabled = 1;
            svc->cgroup.cpu_quota_us = atoll(val);
        }
        else if (strcmp(key, "CPUPeriodUs") == 0) {
            svc->cgroup_enabled = 1;
            svc->cgroup.cpu_period_us = atoll(val);
        }
        else if (strcmp(key, "PidsLimit") == 0) {
            svc->cgroup_enabled = 1;
            svc->cgroup.pids_max = atoi(val);
        }
        /* Unknown keys are silently ignored */
    }

    fclose(f);

    if (svc->exec_start[0] == '\0') {
        log_error("config: %s: missing required Exec key", path);
        free(svc);
        return NULL;
    }

    return svc;
}

void config_free(Service *svc)
{
    free(svc);
}
