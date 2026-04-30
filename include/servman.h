#ifndef SERVMAN_H
#define SERVMAN_H

#include <sys/types.h>
#include <stdint.h>

// Paths
#define SERVMAN_SERVICE_DIR  "/etc/servman"
#define SERVMAN_ENABLED_DIR  "/etc/servman/enabled"
#define SERVMAN_LOG_DIR      "/var/log/servman"
#define SERVMAN_RUN_DIR      "/run/servman"
#define SERVMAN_CGROUP_ROOT  "/sys/fs/cgroup/servman"
#define SERVMAN_PID_FILE     "/run/servman/servman.pid"
#define SERVMAN_SOCKET_PATH  "/run/servman/control.sock"
#define SERVMAN_DAEMON_LOG   "/var/log/servman/servman.log"

// Limits
#define MAX_SERVICES         256
#define MAX_NAME_LEN         128
#define MAX_PATH_LEN         512
#define MAX_CMD_LEN          1024
#define MAX_DEPS             16
#define MAX_LINE_LEN         2048
#define MAX_LOG_SIZE_DEFAULT (10 * 1024 * 1024)  /* 10 MB */

// Enums
typedef enum {
    SVC_STOPPED = 0,
    SVC_STARTING,
    SVC_RUNNING,
    SVC_STOPPING,
    SVC_FAILED,
    SVC_RELOADING,
} ServiceState;

typedef enum {
    RESTART_NO = 0,      /* no auto-restart                         */
    RESTART_ALWAYS,      /* always restart, unlimited               */
    RESTART_ON_FAILURE,  /* restart up to restart_max_attempts      */
} RestartPolicy;

typedef enum {
    SVC_TYPE_SIMPLE = 0, /* long-running foreground process         */
    SVC_TYPE_FORKING,    /* process double-forks; parent exits      */
    SVC_TYPE_ONESHOT,    /* run once and exit                       */
} ServiceType;

typedef enum {
    LOG_LEVEL_DEBUG = 0,
    LOG_LEVEL_INFO,
    LOG_LEVEL_WARN,
    LOG_LEVEL_ERROR,
} LogLevel;

// Cgroups resouces control

typedef struct {
    int64_t cpu_shares;          /* cpu.weight (converted from legacy) */
    int64_t cpu_quota_us;        /* cpu.max quota  (-1 = unlimited)    */
    int64_t cpu_period_us;       /* cpu.max period                     */
    int64_t memory_limit_bytes;  /* memory.max     (-1 = unlimited)    */
    int64_t memory_swap_bytes;   /* memory.swap.max                    */
    int     pids_max;            /* pids.max       (-1 = unlimited)    */
} CgroupLimits;

// Service descriptor
typedef struct Service {
    /* Identity */
    char name[MAX_NAME_LEN];
    char description[MAX_CMD_LEN];
    char service_file[MAX_PATH_LEN];

    /* Commands */
    char exec_start[MAX_CMD_LEN];   /* required                        */
    char exec_stop[MAX_CMD_LEN];    /* optional; SIGTERM if absent     */
    char exec_reload[MAX_CMD_LEN];  /* optional; SIGHUP  if absent     */

    /* Type and state */
    ServiceType  type;
    ServiceState state;

    /* Runtime */
    pid_t    pid;
    int      exit_code;
    int      exit_signal;
    time_t   start_time;
    uint64_t restart_count;

    /* Restart policy */
    RestartPolicy restart;
    int           restart_delay_sec;
    int           restart_max_attempts;  /* 0 = unlimited              */
    time_t        restart_due;           /* wall-clock time for next restart;
                                            0 = no pending restart      */

    /* Dependencies (After=) */
    char depends_on[MAX_DEPS][MAX_NAME_LEN];
    int  dep_count;

    /* Timeouts (single Timeout= sets both) */
    int timeout_start_sec;
    int timeout_stop_sec;

    /* cgroup */
    int          cgroup_enabled;
    CgroupLimits cgroup;

    /* Logging */
    char    log_file[MAX_PATH_LEN];
    int64_t log_max_size;
    int     fd_log_stdout;
    int     fd_log_stderr;

    /* Linked list */
    int             enabled;
    struct Service *next;
} Service;

// IPC

typedef enum {
    CMD_START = 1,
    CMD_STOP,
    CMD_RESTART,
    CMD_RELOAD,
    CMD_ENABLE,
    CMD_DISABLE,
    CMD_STATUS,
    CMD_LIST,
    CMD_RELOAD_CONFIG,
    CMD_SHUTDOWN,
    CMD_REBOOT,
    CMD_POWEROFF,
    CMD_HALT,
} IpcCmd;

typedef enum {
    SHUTDOWN_ACTION_EXIT = 0,
    SHUTDOWN_ACTION_REBOOT,
    SHUTDOWN_ACTION_POWEROFF,
    SHUTDOWN_ACTION_HALT,
} ShutdownAction;

typedef struct {
    IpcCmd cmd;
    char   service_name[MAX_NAME_LEN];
} IpcRequest;

typedef struct {
    int  result;
    char message[4096];
} IpcResponse;

// Module APIs
/* config.c */
Service *config_parse_file(const char *path);
void     config_free(Service *svc);

/* service.c */
int         service_start(Service *svc);
int         service_stop(Service *svc);
int         service_restart(Service *svc);
int         service_reload(Service *svc);
int         service_enable(Service *svc);
int         service_disable(Service *svc);
void        service_set_state(Service *svc, ServiceState state);
const char *service_state_str(ServiceState s);

/* registry.c */
int      registry_init(void);
int      registry_load_all(void);
Service *registry_find(const char *name);
int      registry_add(Service *svc);
int      registry_count(void);
Service *registry_first(void);
int      registry_reload(void);

/* process.c */
pid_t process_spawn(Service *svc);
int   process_run_cmd(Service *svc, const char *cmd, int timeout_ms);
int   process_wait(Service *svc, int timeout_ms);
int   process_send_signal(Service *svc, int sig);
int   process_is_running(pid_t pid);
void  process_reap_zombies(void);

/* cgroup.c */
int cgroup_init(void);
int cgroup_create(Service *svc);
int cgroup_apply_limits(Service *svc);
int cgroup_move_pid(Service *svc, pid_t pid);
int cgroup_destroy(Service *svc);

/* log.c */
void log_init(const char *path, LogLevel level);
void log_msg(LogLevel level, const char *fmt, ...);
int  log_open_service(Service *svc);
void log_close_service(Service *svc);
int  log_rotate(Service *svc);
void log_close_all(void);

/* ipc.c */
int            ipc_server_init(void);
int            ipc_server_fd(void);
int            ipc_server_handle(void);
void           ipc_server_close(void);
ShutdownAction ipc_get_shutdown_action(void);

/* watchman.c */
void watchman_tick(void);

/* signal_handler.c */
void signals_init(void);
int  signals_pipe_fd(void);
int  signals_pending_reload(void);
int  signals_pending_shutdown(void);
void signals_clear_reload(void);

/* deps.c */
int deps_resolve_start_order(Service **out, int *out_count);

/* boot.c */
int boot_mount_early_fs(void);
int boot_set_hostname(void);
int boot_mount_fstab(void);

// Macros for logging
#define log_debug(...) log_msg(LOG_LEVEL_DEBUG, __VA_ARGS__)
#define log_info(...)  log_msg(LOG_LEVEL_INFO,  __VA_ARGS__)
#define log_warn(...)  log_msg(LOG_LEVEL_WARN,  __VA_ARGS__)
#define log_error(...) log_msg(LOG_LEVEL_ERROR,  __VA_ARGS__)

#endif /* SERVMAN_H */
