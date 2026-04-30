/*
 * boot.c – Early PID 1 boot responsibilities.
 */

#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/mount.h>
#include <mntent.h>

#include "servman.h"

static int ensure_dir(const char *path, mode_t mode)
{
    if (!path || path[0] == '\0') return -1;
    if (mkdir(path, mode) < 0 && errno != EEXIST) {
        log_warn("boot: mkdir %s: %s", path, strerror(errno));
        return -1;
    }
    return 0;
}

static int is_mounted(const char *target)
{
    FILE *f = setmntent("/proc/self/mounts", "r");
    if (!f) return 0;

    struct mntent *ent;
    int found = 0;
    while ((ent = getmntent(f)) != NULL) {
        if (strcmp(ent->mnt_dir, target) == 0) {
            found = 1;
            break;
        }
    }
    endmntent(f);
    return found;
}

static void mount_one(const char *src, const char *target, const char *type,
                      unsigned long flags, const char *data)
{
    if (is_mounted(target)) return;
    if (mount(src, target, type, flags, data) < 0) {
        if (errno != EBUSY) {
            log_warn("boot: mount %s on %s (%s): %s",
                     src ? src : "none", target, type, strerror(errno));
        }
    } else {
        log_info("boot: mounted %s on %s type %s",
                 src ? src : "none", target, type);
    }
}

static int parse_mount_flags(const char *opts, unsigned long *flags_out)
{
    unsigned long f = 0;
    char buf[1024];
    if (!opts) opts = "";
    snprintf(buf, sizeof(buf), "%s", opts);

    char *tok = strtok(buf, ",");
    while (tok) {
        if (strcmp(tok, "ro") == 0) f |= MS_RDONLY;
        else if (strcmp(tok, "rw") == 0) f &= ~MS_RDONLY;
        else if (strcmp(tok, "nosuid") == 0) f |= MS_NOSUID;
        else if (strcmp(tok, "suid") == 0) f &= ~MS_NOSUID;
        else if (strcmp(tok, "nodev") == 0) f |= MS_NODEV;
        else if (strcmp(tok, "dev") == 0) f &= ~MS_NODEV;
        else if (strcmp(tok, "noexec") == 0) f |= MS_NOEXEC;
        else if (strcmp(tok, "exec") == 0) f &= ~MS_NOEXEC;
        else if (strcmp(tok, "sync") == 0) f |= MS_SYNCHRONOUS;
        else if (strcmp(tok, "dirsync") == 0) f |= MS_DIRSYNC;
        else if (strcmp(tok, "remount") == 0) f |= MS_REMOUNT;
        else if (strcmp(tok, "mand") == 0) f |= MS_MANDLOCK;
        else if (strcmp(tok, "relatime") == 0) f |= MS_RELATIME;
        else if (strcmp(tok, "strictatime") == 0) f |= MS_STRICTATIME;
        else if (strcmp(tok, "lazytime") == 0) f |= MS_LAZYTIME;
        tok = strtok(NULL, ",");
    }
    *flags_out = f;
    return 0;
}

static void ensure_kernel_modprobe_path(void)
{
    const char *sysctl_path = "/proc/sys/kernel/modprobe";
    FILE *f = fopen(sysctl_path, "r");
    char current[256] = {0};

    if (f) {
        if (fgets(current, sizeof(current), f)) {
            current[strcspn(current, "\r\n")] = '\0';
        }
        fclose(f);
    }

    if (current[0] != '\0' && access(current, X_OK) == 0) {
        return;
    }

    const char *candidate = NULL;
    if (access("/sbin/modprobe", X_OK) == 0) candidate = "/sbin/modprobe";
    else if (access("/usr/bin/modprobe", X_OK) == 0) candidate = "/usr/bin/modprobe";
    if (!candidate) {
        log_warn("boot: no executable modprobe binary found");
        return;
    }

    f = fopen(sysctl_path, "w");
    if (!f) {
        log_warn("boot: cannot write %s: %s", sysctl_path, strerror(errno));
        return;
    }
    fprintf(f, "%s\n", candidate);
    fclose(f);
    log_info("boot: kernel modprobe helper set to %s", candidate);
}

int boot_mount_early_fs(void)
{
    ensure_dir("/proc", 0555);
    ensure_dir("/sys", 0555);
    ensure_dir("/dev", 0755);
    ensure_dir("/run", 0755);
    ensure_dir("/run/lock", 0755);
    ensure_dir("/sys/fs/cgroup", 0755);
    ensure_dir("/dev/pts", 0755);
    ensure_dir("/dev/shm", 01777);

    mount_one("proc", "/proc", "proc", MS_NOSUID | MS_NOEXEC | MS_NODEV, "");
    mount_one("sysfs", "/sys", "sysfs", MS_NOSUID | MS_NOEXEC | MS_NODEV, "");
    mount_one("cgroup2", "/sys/fs/cgroup", "cgroup2", MS_NOSUID | MS_NOEXEC | MS_NODEV, "");
    mount_one("devtmpfs", "/dev", "devtmpfs", MS_NOSUID, "mode=0755");
    mount_one("tmpfs", "/run", "tmpfs", MS_NOSUID | MS_NODEV, "mode=0755,size=20%");
    mount_one("devpts", "/dev/pts", "devpts", MS_NOSUID | MS_NOEXEC, "mode=0620,ptmxmode=0666");
    mount_one("tmpfs", "/dev/shm", "tmpfs", MS_NOSUID | MS_NODEV, "mode=1777");
    /* /tmp is distro policy; keep fstab/rootfs behavior unless explicitly configured. */
    ensure_kernel_modprobe_path();
    return 0;
}

int boot_set_hostname(void)
{
    FILE *f = fopen("/etc/hostname", "r");
    if (!f) {
        log_warn("boot: cannot read /etc/hostname: %s", strerror(errno));
        return -1;
    }

    char line[256];
    if (!fgets(line, sizeof(line), f)) {
        fclose(f);
        return -1;
    }
    fclose(f);

    line[strcspn(line, "\r\n")] = '\0';
    if (line[0] == '\0') return -1;

    if (sethostname(line, strlen(line)) < 0) {
        log_warn("boot: sethostname(%s): %s", line, strerror(errno));
        return -1;
    }
    log_info("boot: hostname set to %s", line);
    return 0;
}

int boot_mount_fstab(void)
{
    FILE *f = setmntent("/etc/fstab", "r");
    if (!f) {
        log_warn("boot: cannot open /etc/fstab: %s", strerror(errno));
        return -1;
    }

    struct mntent *ent;
    while ((ent = getmntent(f)) != NULL) {
        if (!ent->mnt_fsname || !ent->mnt_dir || !ent->mnt_type) continue;
        if (strcmp(ent->mnt_type, "swap") == 0) continue;
        if (hasmntopt(ent, "noauto")) continue;
        if (strcmp(ent->mnt_type, "proc") == 0 ||
            strcmp(ent->mnt_type, "sysfs") == 0 ||
            strcmp(ent->mnt_type, "cgroup2") == 0 ||
            strcmp(ent->mnt_type, "devtmpfs") == 0 ||
            strcmp(ent->mnt_type, "devpts") == 0 ||
            strcmp(ent->mnt_type, "tmpfs") == 0) {
            continue;
        }

        ensure_dir(ent->mnt_dir, 0755);
        if (is_mounted(ent->mnt_dir)) continue;

        unsigned long flags = 0;
        parse_mount_flags(ent->mnt_opts, &flags);
        if (mount(ent->mnt_fsname, ent->mnt_dir, ent->mnt_type, flags, ent->mnt_opts) < 0) {
            log_warn("boot: fstab mount %s on %s (%s) failed: %s",
                     ent->mnt_fsname, ent->mnt_dir, ent->mnt_type, strerror(errno));
        } else {
            log_info("boot: fstab mounted %s on %s", ent->mnt_fsname, ent->mnt_dir);
        }
    }
    endmntent(f);
    return 0;
}
