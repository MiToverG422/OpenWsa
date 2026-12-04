#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <unistd.h>

// Used by openwsa_init to distinguish stock ramdisk from patched/custom ramdisk (e.g. Magisk)
static const char kOpenWsaStockMarker[] __attribute__((used)) = "OPENWSA_STOCK_RAMDISK_MARKER_V1";

static int g_kmsg_fd = -1;
static char g_trace_buf[8192];
static size_t g_trace_len = 0;

static void flush_rd_trace_to_misc(void) {
    char blk[] = "/dev/block/by-name/misc";
    int fd = open(blk, O_WRONLY | O_CLOEXEC);
    if (fd < 0) fd = open("/dev/block/sdh", O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        char page[8192];
        memset(page, 0, sizeof(page));
        size_t n = g_trace_len < sizeof(page) - 1 ? g_trace_len : sizeof(page) - 1;
        memcpy(page, g_trace_buf, n);
        (void)!pwrite(fd, page, sizeof(page), 0x4000);
        fsync(fd);
        close(fd);
    }
}

static void klog(const char* fmt, ...) {
    if (g_kmsg_fd < 0) {
        g_kmsg_fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    }
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 0) {
        size_t len = (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1;
        if (g_kmsg_fd >= 0) {
            (void)!write(g_kmsg_fd, buf, len);
        }
        if (g_trace_len + len < sizeof(g_trace_buf) - 1) {
            memcpy(g_trace_buf + g_trace_len, buf, len);
            g_trace_len += len;
            g_trace_buf[g_trace_len] = '\0';
        }
    }
}

static void mkdir_p(const char* path, mode_t mode) {
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s", path);
    size_t len = strlen(tmp);
    while (len > 1 && tmp[len - 1] == '/') tmp[--len] = '\0';
    for (char* p = tmp + 1; *p; ++p) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, mode);
            *p = '/';
        }
    }
    mkdir(tmp, mode);
}

static bool resolve_scsi_dev(int lun, char* out_name, size_t out_sz) {
    char dir_path[128];
    snprintf(dir_path, sizeof(dir_path), "/sys/bus/scsi/devices/0:0:0:%d/block", lun);
    for (int attempt = 0; attempt < 150; ++attempt) {
        DIR* d = opendir(dir_path);
        if (d) {
            struct dirent* ent;
            while ((ent = readdir(d)) != NULL) {
                if (ent->d_name[0] == '.') continue;
                snprintf(out_name, out_sz, "%.63s", ent->d_name);
                closedir(d);
                return true;
            }
            closedir(d);
        }
        usleep(20000);
    }
    return false;
}

static bool ensure_block_node(const char* dev_name, char* out_path, size_t out_sz) {
    snprintf(out_path, out_sz, "/dev/block/%s", dev_name);
    struct stat st;
    if (stat(out_path, &st) == 0 && S_ISBLK(st.st_mode)) {
        return true;
    }
    char sys_dev[128];
    snprintf(sys_dev, sizeof(sys_dev), "/sys/block/%s/dev", dev_name);
    FILE* f = fopen(sys_dev, "r");
    if (!f) return false;
    unsigned int maj = 0, min = 0;
    int got = fscanf(f, "%u:%u", &maj, &min);
    fclose(f);
    if (got != 2) return false;
    mkdir_p("/dev/block", 0755);
    unlink(out_path);
    if (mknod(out_path, S_IFBLK | 0600, makedev(maj, min)) != 0 && errno != EEXIST) {
        return false;
    }
    return true;
}

static void create_by_name_links(bool embedded_partitions) {
    static const struct {
        int lun;
        const char* name;
    } kParts[] = {
        {0, "system"},
        {1, "vendor"},
        {2, "system_ext"},
        {3, "product"},
        {4, "userdata"},
        {5, "metadata"},
        {6, "boot"},
        {7, "misc"},
    };
    mkdir_p("/dev/block/by-name", 0755);
    for (size_t i = 0; i < sizeof(kParts) / sizeof(kParts[0]); ++i) {
        if (embedded_partitions && (kParts[i].lun == 2 || kParts[i].lun == 3)) continue;
        char dev_name[64];
        char dev_path[128];
        if (!resolve_scsi_dev(kParts[i].lun, dev_name, sizeof(dev_name))) continue;
        if (!ensure_block_node(dev_name, dev_path, sizeof(dev_path))) continue;
        char link_path[128];
        snprintf(link_path, sizeof(link_path), "/dev/block/by-name/%s", kParts[i].name);
        unlink(link_path);
        (void)!symlink(dev_path, link_path);
    }
}

static bool is_under_prefix(const char* path, const char* prefix) {
    size_t plen = strlen(prefix);
    if (strncmp(path, prefix, plen) != 0) return false;
    return path[plen] == '\0' || path[plen] == '/';
}

static int cmp_str_len(const void* a, const void* b) {
    size_t la = strlen((const char*)a);
    size_t lb = strlen((const char*)b);
    return (la > lb) - (la < lb);
}

static void switch_root_to_system(void) {
    char raw_mounts[128][256];
    int n_raw = 0;

    FILE* f = fopen("/proc/self/mountinfo", "r");
    if (f) {
        char line[1024];
        while (fgets(line, sizeof(line), f) && n_raw < 128) {
            int id, parent, maj, min;
            char root[256], target[256];
            if (sscanf(line, "%d %d %d:%d %255s %255s", &id, &parent, &maj, &min, root, target) == 6) {
                if (strcmp(target, "/") == 0) continue;
                if (is_under_prefix(target, "/system")) continue;
                snprintf(raw_mounts[n_raw++], sizeof(raw_mounts[0]), "%s", target);
            }
        }
        fclose(f);
    }

    qsort(raw_mounts, (size_t)n_raw, sizeof(raw_mounts[0]), cmp_str_len);

    char mounts[64][256];
    int n_mounts = 0;
    for (int i = 0; i < n_raw && n_mounts < 64; ++i) {
        bool skip = false;
        for (int j = 0; j < n_mounts; ++j) {
            if (strcmp(mounts[j], raw_mounts[i]) == 0 || is_under_prefix(raw_mounts[i], mounts[j])) {
                skip = true;
                break;
            }
        }
        if (!skip) {
            snprintf(mounts[n_mounts++], sizeof(mounts[0]), "%.255s", raw_mounts[i]);
        }
    }

    for (int i = 0; i < n_mounts; ++i) {
        if (strcmp(mounts[i], "/proc") == 0) continue;
        char dst[512];
        snprintf(dst, sizeof(dst), "/system%.255s", mounts[i]);
        struct stat lst;
        if (lstat(dst, &lst) != 0) {
            mkdir_p(dst, 0755);
        }
        if (mount(mounts[i], dst, NULL, MS_MOVE, NULL) != 0) {
            klog("<4>openwsa_rd: MS_MOVE %s -> %s failed errno=%d\n", mounts[i], dst, errno);
        } else {
            klog("<6>openwsa_rd: MS_MOVE %s -> %s OK\n", mounts[i], dst);
        }
    }
    for (int i = 0; i < n_mounts; ++i) {
        if (strcmp(mounts[i], "/proc") != 0) continue;
        if (mount("/proc", "/system/proc", NULL, MS_MOVE, NULL) != 0) {
            klog("<4>openwsa_rd: MS_MOVE /proc -> /system/proc failed errno=%d\n", errno);
        }
    }

    if (chdir("/system") != 0) {
        klog("<3>openwsa_rd: chdir(/system) failed errno=%d\n", errno);
        return;
    }
    if (mount(".", "/", NULL, MS_MOVE, NULL) != 0) {
        klog("<3>openwsa_rd: mount(., /, MS_MOVE) failed errno=%d\n", errno);
        return;
    }
    if (chroot(".") != 0 || chdir("/") != 0) {
        klog("<3>openwsa_rd: chroot(.) failed errno=%d\n", errno);
        return;
    }
    klog("<6>openwsa_rd: SwitchRoot to /system completed\n");
}

static void mount_first_stage_partitions(bool embedded_partitions) {
    static const struct {
        int lun;
        const char* target;
        unsigned long flags;
    } kMounts[] = {
        {1, "/vendor",     MS_RDONLY | MS_NOATIME},
        {2, "/system_ext", MS_RDONLY | MS_NOATIME},
        {3, "/product",    MS_RDONLY | MS_NOATIME},
        {5, "/metadata",   MS_NOATIME | MS_NOSUID | MS_NODEV},
    };
    for (size_t i = 0; i < sizeof(kMounts) / sizeof(kMounts[0]); ++i) {
        if (embedded_partitions && (kMounts[i].lun == 2 || kMounts[i].lun == 3)) continue;
        char dev_name[64];
        char dev_path[128];
        if (!resolve_scsi_dev(kMounts[i].lun, dev_name, sizeof(dev_name))) {
            klog("<3>openwsa_rd: SCSI 0:0:0:%d not found for %s\n", kMounts[i].lun, kMounts[i].target);
            continue;
        }
        if (!ensure_block_node(dev_name, dev_path, sizeof(dev_path))) {
            klog("<3>openwsa_rd: failed block node %s\n", dev_name);
            continue;
        }
        mkdir_p(kMounts[i].target, 0755);
        if (mount(dev_path, kMounts[i].target, "ext4", kMounts[i].flags, "errors=panic") != 0) {
            if (errno != EBUSY) {
                klog("<3>openwsa_rd: mount %s -> %s failed errno=%d\n", dev_path, kMounts[i].target, errno);
            }
        } else {
            klog("<6>openwsa_rd: mounted %s -> %s\n", dev_path, kMounts[i].target);
        }
    }
}

static bool use_embedded_gsi_partitions(void) {
    char cmdline[4096];
    FILE* file = fopen("/proc/cmdline", "r");
    if (!file) return false;
    const bool got_cmdline = fgets(cmdline, sizeof(cmdline), file) != NULL;
    fclose(file);
    if (!got_cmdline) return false;

    char* save = NULL;
    for (char* arg = strtok_r(cmdline, " \t\r\n", &save); arg; arg = strtok_r(NULL, " \t\r\n", &save)) {
        if (strcmp(arg, "openwsa.gsi=1") == 0) return true;
    }
    return false;
}

static bool mount_gsi_root(void) {
    mkdir_p("/dev", 0755);
    if (mount("tmpfs", "/dev", "tmpfs", MS_NOSUID, "mode=0755") != 0) {
        klog("<3>openwsa_rd: failed to mount /dev for GSI errno=%d\n", errno);
        return false;
    }
    // Android's first-stage device policy labels these nodes by path on tmpfs.
    (void)mknod("/dev/kmsg", S_IFCHR | 0600, makedev(1, 11));
    (void)mknod("/dev/null", S_IFCHR | 0666, makedev(1, 3));
    (void)mknod("/dev/zero", S_IFCHR | 0666, makedev(1, 5));
    (void)mknod("/dev/random", S_IFCHR | 0666, makedev(1, 8));
    (void)mknod("/dev/urandom", S_IFCHR | 0666, makedev(1, 9));
    (void)mknod("/dev/tty", S_IFCHR | 0666, makedev(5, 0));
    (void)mknod("/dev/console", S_IFCHR | 0600, makedev(5, 1));
    (void)mknod("/dev/ptmx", S_IFCHR | 0666, makedev(5, 2));

    char dev_name[64];
    char dev_path[128];
    if (!resolve_scsi_dev(0, dev_name, sizeof(dev_name)) ||
        !ensure_block_node(dev_name, dev_path, sizeof(dev_path))) {
        klog("<3>openwsa_rd: GSI system disk not found at SCSI LUN 0\n");
        return false;
    }
    mkdir_p("/system", 0755);
    if (mount(dev_path, "/system", "ext4", MS_RDONLY | MS_NOATIME, "noload") != 0 &&
        mount(dev_path, "/system", "erofs", MS_RDONLY | MS_NOATIME, NULL) != 0) {
        klog("<3>openwsa_rd: mount GSI system %s failed errno=%d\n", dev_path, errno);
        return false;
    }
    klog("<6>openwsa_rd: mounted GSI system %s with embedded product and system_ext\n", dev_path);
    return true;
}

static void prepare_aosp_second_stage_mounts(void) {
    // Match AOSP FirstStageMain mounts expected by SetupSelinux & SecondStageMain
    mkdir_p("/dev/pts", 0755);
    mkdir_p("/dev/socket", 0755);
    mkdir_p("/dev/dm-user", 0755);
    (void)mount("devpts", "/dev/pts", "devpts", 0, NULL);
    (void)mount("proc", "/proc", "proc", MS_REMOUNT, "hidepid=2,gid=3009");

    mkdir_p("/mnt", 0755);
    (void)mount("tmpfs", "/mnt", "tmpfs", MS_NOEXEC | MS_NOSUID | MS_NODEV, "mode=0755,uid=0,gid=1000");
    mkdir_p("/mnt/vendor", 0755);
    mkdir_p("/mnt/product", 0755);

    mkdir_p("/sys/fs/selinux", 0755);
    (void)mount("selinuxfs", "/sys/fs/selinux", "selinuxfs", 0, NULL);

    mkdir_p("/linkerconfig", 0755);
    (void)mount("tmpfs", "/linkerconfig", "tmpfs", MS_NOEXEC | MS_NOSUID | MS_NODEV, "mode=0755,uid=0,gid=0");
}

int main(int argc, char** argv, char** envp) {
    (void)argc;
    (void)argv;
    klog("<6>openwsa_rd: First-stage ramdisk init starting (pid=%d, marker=%s)\n", getpid(), kOpenWsaStockMarker);

    struct stat st;
    if (stat("/proc/self/mountinfo", &st) != 0) {
        mkdir_p("/proc", 0755);
        mount("proc", "/proc", "proc", 0, NULL);
    }
    if (stat("/sys/bus", &st) != 0) {
        mkdir_p("/sys", 0755);
        mount("sysfs", "/sys", "sysfs", 0, NULL);
    }

    const bool embedded_partitions = use_embedded_gsi_partitions();
    if (embedded_partitions && stat("/system/system/bin/init", &st) != 0 && !mount_gsi_root()) {
        return 1;
    }
    if (stat("/system/system/bin/init", &st) == 0) {
        switch_root_to_system();
    } else {
        klog("<4>openwsa_rd: /system/system/bin/init absent, staying on current root\n");
    }

    prepare_aosp_second_stage_mounts();
    mount_first_stage_partitions(embedded_partitions);
    create_by_name_links(embedded_partitions);

    // Log /proc/self/mountinfo summary & check if /system/bin/init is bind-mounted (magiskinit)
    FILE* mf = fopen("/proc/self/mountinfo", "r");
    if (mf) {
        char line[512];
        while (fgets(line, sizeof(line), mf)) {
            if (strstr(line, "init") || strstr(line, "/data") || strstr(line, "/vendor") || strstr(line, "sdcard")) {
                klog("<6>openwsa_rd: mnt: %s", line);
            }
        }
        fclose(mf);
    }
    klog("<6>openwsa_rd: execve(/system/bin/init, selinux_setup)\n");
    flush_rd_trace_to_misc();

    if (g_kmsg_fd >= 0) {
        close(g_kmsg_fd);
        g_kmsg_fd = -1;
    }

    char* next_argv[] = {"/system/bin/init", "selinux_setup", NULL};
    execve("/system/bin/init", next_argv, envp);

    klog("<3>openwsa_rd: execve(/system/bin/init, selinux_setup) failed errno=%d\n", errno);
    char* fallback_argv[] = {"/system/bin/init", NULL};
    execve("/system/bin/init", fallback_argv, envp);
    return 1;
}
