/*
 * log.c – Daemon + per-service logging with rotation
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <time.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

#include "servman.h"

static FILE    *g_log_fp    = NULL;
static LogLevel g_log_level = LOG_LEVEL_INFO;
static char     g_log_path[MAX_PATH_LEN] = {0};

static const char *level_str(LogLevel l)
{
    switch (l) {
    case LOG_LEVEL_DEBUG: return "DEBUG";
    case LOG_LEVEL_INFO:  return "INFO ";
    case LOG_LEVEL_WARN:  return "WARN ";
    case LOG_LEVEL_ERROR: return "ERROR";
    default:              return "?????";
    }
}

static void timestamp(char *buf, size_t n)
{
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(buf, n, "%Y-%m-%dT%H:%M:%S", &tm);
}

void log_init(const char *path, LogLevel level)
{
    g_log_level = level;
    if (path) {
        strncpy(g_log_path, path, MAX_PATH_LEN - 1);
        g_log_fp = fopen(path, "a");
        if (!g_log_fp) {
            fprintf(stderr, "servman: cannot open log %s: %s\n",
                    path, strerror(errno));
            g_log_fp = stderr;
        }
    } else {
        g_log_fp = stderr;
    }
}

void log_msg(LogLevel level, const char *fmt, ...)
{
    if (level < g_log_level) return;
    if (!g_log_fp) g_log_fp = stderr;

    char ts[32];
    timestamp(ts, sizeof(ts));

    va_list ap;
    va_start(ap, fmt);

    flockfile(g_log_fp);
    fprintf(g_log_fp, "[%s] [%s] ", ts, level_str(level));
    vfprintf(g_log_fp, fmt, ap);
    fputc('\n', g_log_fp);
    fflush(g_log_fp);
    funlockfile(g_log_fp);

    va_end(ap);
}

// To generate per-service log files

int log_open_service(Service *svc)
{
    /* Ensure log directory exists */
    char dir[MAX_PATH_LEN];
    snprintf(dir, MAX_PATH_LEN, "%s", svc->log_file);
    char *sl = strrchr(dir, '/');
    if (sl) {
        *sl = '\0';
        if (mkdir(dir, 0755) < 0 && errno != EEXIST) {
            log_error("log: mkdir %s: %s", dir, strerror(errno));
            return -1;
        }
    }

    int fd = open(svc->log_file,
                  O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0640);
    if (fd < 0) {
        log_error("log: open %s: %s", svc->log_file, strerror(errno));
        return -1;
    }

    /* Both stdout and stderr go to the same log file */
    svc->fd_log_stdout = fd;
    svc->fd_log_stderr = dup(fd);

    log_info("log: service %s -> %s", svc->name, svc->log_file);
    return 0;
}

void log_close_service(Service *svc)
{
    if (svc->fd_log_stdout >= 0) {
        close(svc->fd_log_stdout);
        svc->fd_log_stdout = -1;
    }
    if (svc->fd_log_stderr >= 0 &&
        svc->fd_log_stderr != svc->fd_log_stdout) {
        close(svc->fd_log_stderr);
        svc->fd_log_stderr = -1;
    }
}

int log_rotate(Service *svc)
{
    struct stat st;
    if (stat(svc->log_file, &st) < 0) return 0;
    if (st.st_size < svc->log_max_size) return 0;

    log_info("log: rotating %s (size=%lld)", svc->log_file, (long long)st.st_size);

    log_close_service(svc);

    /* Keep up to 5 rotated files */
    for (int i = 4; i >= 1; i--) {
        char old_name[MAX_PATH_LEN + 4];
        char new_name[MAX_PATH_LEN + 4];
        snprintf(old_name, sizeof(old_name), "%s.%d", svc->log_file, i);
        snprintf(new_name, sizeof(new_name), "%s.%d", svc->log_file, i + 1);
        rename(old_name, new_name);
    }
    char rotated[MAX_PATH_LEN + 4];
    snprintf(rotated, sizeof(rotated), "%s.1", svc->log_file);
    rename(svc->log_file, rotated);

    return log_open_service(svc);
}

void log_close_all(void)
{
    if (g_log_fp && g_log_fp != stderr) {
        fclose(g_log_fp);
        g_log_fp = NULL;
    }
}
