// SPDX-License-Identifier: Apache-2.0
// Minimal, deterministic Android 17 first-stage init for OPPO PCHM30 (SM6125)
// on mainline Linux 6.12 (Stage 5B/5C RAM-only bring-up).
//
// Mounts /system (EROFS RO), /vendor (ext4 RO), /odm (loop RO), copies /hal612/*
// from initramfs into an exec-enabled tmpfs at /system/debug_ramdisk/hal612,
// performs all RAM-only bind-mounts BEFORE second_stage_init runs, moves
// /dev, /proc, /sys into /system, chroots, and execs /system/bin/init selinux_setup.

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/loop.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <unistd.h>

static int kmsg_fd = -1;

static void klog(const char *fmt, ...) {
    char buf[512];
    int off = snprintf(buf, sizeof(buf), "<6>pchm30_init: ");
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + off, sizeof(buf) - off - 1, fmt, ap);
    va_end(ap);
    int len = off + (n > 0 ? n : 0);
    if (len >= (int)sizeof(buf) - 1) len = (int)sizeof(buf) - 2;
    buf[len++] = '\n';
    if (kmsg_fd >= 0) {
        (void)write(kmsg_fd, buf, (size_t)len);
    }
}

static int find_part_dev(const char *partname, int *out_maj, int *out_min, char *out_name, size_t out_sz) {
    DIR *d = opendir("/sys/class/block");
    if (!d) return -1;
    struct dirent *de;
    char path[256], line[256];
    int found = -1;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        snprintf(path, sizeof(path), "/sys/class/block/%s/uevent", de->d_name);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        int maj = -1, min = -1, match = 0;
        while (fgets(line, sizeof(line), f)) {
            if (strncmp(line, "MAJOR=", 6) == 0) maj = atoi(line + 6);
            else if (strncmp(line, "MINOR=", 6) == 0) min = atoi(line + 6);
            else if (strncmp(line, "PARTNAME=", 9) == 0) {
                size_t l = strlen(line + 9);
                while (l > 0 && (line[9 + l - 1] == '\n' || line[9 + l - 1] == '\r')) l--;
                if (l == strlen(partname) && strncmp(line + 9, partname, l) == 0) match = 1;
            }
        }
        fclose(f);
        if (match && maj >= 0 && min >= 0) {
            *out_maj = maj;
            *out_min = min;
            snprintf(out_name, out_sz, "%s", de->d_name);
            found = 0;
            break;
        }
    }
    closedir(d);
    return found;
}

static int wait_and_mknod(const char *partname, const char *devpath) {
    int maj = -1, min = -1;
    char bname[64];
    for (int i = 0; i < 150; i++) {
        if (find_part_dev(partname, &maj, &min, bname, sizeof(bname)) == 0) {
            unlink(devpath);
            if (mknod(devpath, S_IFBLK | 0600, makedev((unsigned)maj, (unsigned)min)) != 0) {
                klog("mknod %s (%d:%d) failed: %d", devpath, maj, min, errno);
                return -1;
            }
            klog("found %s -> /dev/block/%s (%d:%d)", partname, bname, maj, min);
            return 0;
        }
        usleep(100000);
    }
    klog("TIMEOUT waiting for partition %s", partname);
    return -1;
}

static int copy_file(const char *src, const char *dst, mode_t mode) {
    int in = open(src, O_RDONLY);
    if (in < 0) return -1;
    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (out < 0) { close(in); return -1; }
    char buf[16384];
    ssize_t r;
    while ((r = read(in, buf, sizeof(buf))) > 0) {
        ssize_t w = 0;
        while (w < r) {
            ssize_t n = write(out, buf + w, (size_t)(r - w));
            if (n <= 0) { close(in); close(out); return -1; }
            w += n;
        }
    }
    fchmod(out, mode);
    close(in);
    close(out);
    return (r < 0) ? -1 : 0;
}

static void copy_dir_recursive(const char *src_dir, const char *dst_dir) {
    mkdir(dst_dir, 0755);
    DIR *d = opendir(src_dir);
    if (!d) {
        klog("opendir %s failed: %d", src_dir, errno);
        return;
    }
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        char sp[512], dp[512];
        snprintf(sp, sizeof(sp), "%s/%s", src_dir, de->d_name);
        snprintf(dp, sizeof(dp), "%s/%s", dst_dir, de->d_name);
        struct stat st;
        if (lstat(sp, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            copy_dir_recursive(sp, dp);
        } else if (S_ISREG(st.st_mode)) {
            if (copy_file(sp, dp, st.st_mode & 0777) == 0) {
                klog("staged %s (mode %04o, %lld B)", dp, st.st_mode & 0777, (long long)st.st_size);
            } else {
                klog("FAILED copy %s -> %s: %d", sp, dp, errno);
            }
        }
    }
    closedir(d);
}

static void bind_override(const char *src, const char *dst) {
    struct stat st;
    if (stat(src, &st) != 0) {
        klog("skip bind %s -> %s (src missing)", src, dst);
        return;
    }
    if (stat(dst, &st) != 0) {
        klog("skip bind %s -> %s (dst missing)", src, dst);
        return;
    }
    if (mount(src, dst, NULL, MS_BIND, NULL) != 0) {
        klog("BIND FAILED %s -> %s: errno=%d", src, dst, errno);
    } else {
        klog("BIND OK %s -> %s", src, dst);
    }
}

static void mount_odm_loop(void) {
    const char *img = "/system/vendor/euclid/odm.img";
    int img_fd = open(img, O_RDONLY);
    if (img_fd < 0) {
        klog("odm.img not found (%d), skipping", errno);
        return;
    }
    mknod("/dev/loop-control", S_IFCHR | 0660, makedev(10, 237));
    mknod("/dev/loop0", S_IFBLK | 0660, makedev(7, 0));
    int loop_fd = open("/dev/loop0", O_RDONLY);
    if (loop_fd < 0) {
        klog("open /dev/loop0 failed: %d", errno);
        close(img_fd);
        return;
    }
    if (ioctl(loop_fd, LOOP_SET_FD, img_fd) < 0) {
        klog("LOOP_SET_FD failed: %d", errno);
        close(loop_fd);
        close(img_fd);
        return;
    }
    struct loop_info64 li;
    memset(&li, 0, sizeof(li));
    li.lo_flags = LO_FLAGS_READ_ONLY;
    (void)ioctl(loop_fd, LOOP_SET_STATUS64, &li);
    if (mount("/dev/loop0", "/system/odm", "ext4", MS_RDONLY, NULL) != 0) {
        klog("mount /system/odm failed: %d", errno);
    } else {
        klog("mounted /system/odm (loop RO)");
    }
    close(loop_fd);
    close(img_fd);
}

static void fix_odm_vintf_manifest(void) {
    const char *src_dir = "/system/odm/etc/vintf/manifest";
    const char *dsds_xml = "/system/odm/etc/vintf/telephony_manifest_dsds.xml";
    const char *dst_dir = "/dev/odm_vintf_manifest";
    struct stat st;
    if (stat(src_dir, &st) != 0) {
        klog("skip fix_odm_vintf_manifest (odm manifest missing)");
        return;
    }
    copy_dir_recursive(src_dir, dst_dir);
    if (stat(dsds_xml, &st) == 0) {
        char dst_tel[512];
        snprintf(dst_tel, sizeof(dst_tel), "%s/telephony_manifest.xml", dst_dir);
        if (copy_file(dsds_xml, dst_tel, 0644) == 0) {
            klog("replaced broken telephony_manifest.xml symlink with telephony_manifest_dsds.xml");
        }
    }
    if (mount(dst_dir, src_dir, NULL, MS_BIND, NULL) != 0) {
        klog("BIND FAILED %s -> %s: errno=%d", dst_dir, src_dir, errno);
    } else {
        klog("BIND OK %s -> %s (fixed VINTF)", dst_dir, src_dir);
    }
}

static void mount_overlay_hw(const char *target, const char *tag,
                             const char *mapper_src, const char *vulkan_src) {
    struct stat st;
    if (stat(target, &st) != 0) {
        klog("skip overlay %s (target missing)", target);
        return;
    }
    int has_mapper = (mapper_src && stat(mapper_src, &st) == 0);
    int has_vulkan = (vulkan_src && stat(vulkan_src, &st) == 0);
    if (!has_mapper && !has_vulkan) {
        return;
    }

    char base[256], upper[256], work[256], opts[768], dst[512];
    snprintf(base, sizeof(base), "/system/debug_ramdisk/ovl_%s", tag);
    snprintf(upper, sizeof(upper), "%s/upper", base);
    snprintf(work, sizeof(work), "%s/work", base);
    mkdir(base, 0755);
    mkdir(upper, 0755);
    mkdir(work, 0755);

    if (has_mapper) {
        snprintf(dst, sizeof(dst), "%s/mapper.pchm30.so", upper);
        if (copy_file(mapper_src, dst, 0755) == 0) {
            klog("staged %s -> %s", mapper_src, dst);
        }
    }
    if (has_vulkan) {
        snprintf(dst, sizeof(dst), "%s/vulkan.adreno.so", upper);
        if (copy_file(vulkan_src, dst, 0755) == 0) {
            klog("staged %s -> %s", vulkan_src, dst);
        }
    }

    snprintf(opts, sizeof(opts), "lowerdir=%s,upperdir=%s,workdir=%s", target, upper, work);
    if (mount("overlay", target, "overlay", 0, opts) != 0) {
        klog("OVERLAY FAILED %s: errno=%d", target, errno);
    } else {
        klog("OVERLAY OK %s (mapper=%d vulkan=%d)", target, has_mapper, has_vulkan);
    }
}

static void apply_bind_manifest(const char *manifest_path) {
    FILE *f = fopen(manifest_path, "r");
    if (!f) {
        klog("no bind manifest at %s", manifest_path);
        return;
    }
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || *p == '\n' || *p == '\0') continue;
        char src[256], dst[256];
        if (sscanf(p, "%255s %255s", src, dst) == 2) {
            bind_override(src, dst);
        }
    }
    fclose(f);
}

int main(void) {
    umask(0);
    mount("tmpfs", "/dev", "tmpfs", MS_NOSUID, "mode=0755");
    mkdir("/dev/pts", 0755);
    mkdir("/dev/socket", 0755);
    mkdir("/dev/block", 0755);
    mount("devpts", "/dev/pts", "devpts", 0, NULL);
    mount("proc", "/proc", "proc", 0, "hidepid=2,gid=3009");
    mount("sysfs", "/sys", "sysfs", 0, NULL);
    mount("selinuxfs", "/sys/fs/selinux", "selinuxfs", 0, NULL);

    mknod("/dev/kmsg", S_IFCHR | 0600, makedev(1, 11));
    mknod("/dev/null", S_IFCHR | 0666, makedev(1, 3));
    mknod("/dev/zero", S_IFCHR | 0666, makedev(1, 5));
    mknod("/dev/random", S_IFCHR | 0666, makedev(1, 8));
    mknod("/dev/urandom", S_IFCHR | 0666, makedev(1, 9));
    mknod("/dev/tty", S_IFCHR | 0666, makedev(5, 0));
    mknod("/dev/ptmx", S_IFCHR | 0666, makedev(5, 2));
    kmsg_fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);

    klog("=== PCHM30 Linux 6.12 Stage 5B custom first-stage init started ===");

    mkdir("/system", 0755);
    if (wait_and_mknod("system", "/dev/block/system") != 0 ||
        wait_and_mknod("vendor", "/dev/block/vendor") != 0) {
        klog("FATAL: missing system/vendor block devices");
        sleep(2);
        reboot(RB_AUTOBOOT);
        return 1;
    }

    if (mount("/dev/block/system", "/system", "erofs", MS_RDONLY, NULL) != 0) {
        klog("FATAL: mount /system (erofs) failed: %d", errno);
        sleep(2);
        reboot(RB_AUTOBOOT);
        return 1;
    }
    klog("mounted /system (erofs RO)");

    if (mount("/dev/block/vendor", "/system/vendor", "ext4", MS_RDONLY, "barrier=1") != 0) {
        klog("FATAL: mount /system/vendor (ext4) failed: %d", errno);
        sleep(2);
        reboot(RB_AUTOBOOT);
        return 1;
    }
    klog("mounted /system/vendor (ext4 RO)");

    mount_odm_loop();

    // Standard Android first-stage writable tmpfs mountpoints required by
    // second_stage_init (SetupMountNamespaces, linkerconfig, apexd).
    // IMPORTANT: Never set MS_NOEXEC on /apex or /bootstrap-apex (APEX binaries/libs execute from them!).
    if (mount("tmpfs", "/system/mnt", "tmpfs", MS_NOSUID | MS_NODEV, "mode=0755,uid=0,gid=1000") != 0)
        klog("WARN: mount /system/mnt tmpfs failed: %d", errno);
    if (mount("tmpfs", "/system/linkerconfig", "tmpfs", MS_NOSUID | MS_NODEV, "mode=0755") != 0)
        klog("WARN: mount /system/linkerconfig tmpfs failed: %d", errno);
    if (mount("tmpfs", "/system/apex", "tmpfs", MS_NOSUID | MS_NODEV, "mode=0755") != 0)
        klog("WARN: mount /system/apex tmpfs failed: %d", errno);
    if (mount("tmpfs", "/system/bootstrap-apex", "tmpfs", MS_NOSUID | MS_NODEV, "mode=0755") != 0)
        klog("WARN: mount /system/bootstrap-apex tmpfs failed: %d", errno);

    mkdir("/system/mnt/vendor", 0755);
    mkdir("/system/mnt/vendor/persist", 0771);
    mkdir("/system/mnt/vendor/opporeserve", 0771);

    int daily_real_data = (access("/hal612/daily_real_data", F_OK) == 0);
    if (daily_real_data) {
        klog("MODE: Daily-driver REAL persistent /data, /metadata, /cache, /persist, /opporeserve2");
        if (wait_and_mknod("metadata", "/dev/block/metadata") == 0) {
            if (mount("/dev/block/metadata", "/system/metadata", "ext4", MS_NOSUID | MS_NODEV | MS_NOATIME, "barrier=1") != 0) {
                klog("WARN: mount real /system/metadata failed: %d (fallback tmpfs)", errno);
                mount("tmpfs", "/system/metadata", "tmpfs", MS_NOSUID | MS_NODEV, "mode=0755,size=32M");
            } else {
                klog("mounted real /system/metadata (ext4 RW)");
            }
        }
        // Leave /system/data, /system/cache, /system/mnt/vendor/{persist,opporeserve} unmounted
        // so Android second_stage_init mount_all --early/--late mounts the real partitions!
    } else {
        klog("MODE: Plan-1 SAFE RAM-only /data (zero physical writable mounts)");
        if (mount("tmpfs", "/system/metadata", "tmpfs", MS_NOSUID | MS_NODEV, "mode=0755,size=32M") != 0)
            klog("WARN: mount /system/metadata tmpfs failed: %d", errno);
        if (mount("tmpfs", "/system/data", "tmpfs", MS_NOSUID | MS_NODEV, "mode=0771,uid=1000,gid=1000,size=1024M") != 0)
            klog("WARN: mount /system/data tmpfs failed: %d", errno);
        mkdir("/system/data/cache", 0770);
        chown("/system/data/cache", 1000, 2001);
        if (mount("tmpfs", "/system/mnt/vendor/persist", "tmpfs", MS_NOSUID | MS_NODEV, "mode=0771,uid=1000,gid=1000,size=16M") != 0)
            klog("WARN: mount /system/mnt/vendor/persist tmpfs failed: %d", errno);
        if (mount("tmpfs", "/system/mnt/vendor/opporeserve", "tmpfs", MS_NOSUID | MS_NODEV, "mode=0771,uid=1000,gid=1000,size=16M") != 0)
            klog("WARN: mount /system/mnt/vendor/opporeserve tmpfs failed: %d", errno);
    }

    // Stage RAM-only HAL overlay into /dev/hal612 (which is MS_MOVEd to /system/dev and
    // NEVER wiped or hidden by Android second_stage_init, unlike /debug_ramdisk!).
    copy_dir_recursive("/hal612", "/dev/hal612");
    klog("staged /hal612 -> /dev/hal612");
    if (mount("tmpfs", "/system/debug_ramdisk", "tmpfs", MS_NOSUID | MS_NODEV, "mode=0755,size=32M") != 0) {
        klog("WARN: mount /system/debug_ramdisk tmpfs failed: %d", errno);
    }
    fix_odm_vintf_manifest();
    apply_bind_manifest("/dev/hal612/bind_mounts.txt");

    // Move pseudo-filesystems into /system and switch root
    if (mount("/dev", "/system/dev", NULL, MS_MOVE, NULL) != 0)
        klog("WARN: move /dev failed: %d", errno);
    if (mount("/proc", "/system/proc", NULL, MS_MOVE, NULL) != 0)
        klog("WARN: move /proc failed: %d", errno);
    if (mount("/sys", "/system/sys", NULL, MS_MOVE, NULL) != 0)
        klog("WARN: move /sys failed: %d", errno);

    if (chdir("/system") != 0 || mount(".", "/", NULL, MS_MOVE, NULL) != 0 || chroot(".") != 0 || chdir("/") != 0) {
        klog("FATAL: switch_root failed: %d", errno);
        sleep(2);
        reboot(RB_AUTOBOOT);
        return 1;
    }

    klog("switch_root complete -> exec /system/bin/init selinux_setup");
    if (kmsg_fd >= 0) { close(kmsg_fd); kmsg_fd = -1; }

    setenv("FIRST_STAGE_STARTED_AT", "1000", 1);
    char *argv[] = { "/system/bin/init", "selinux_setup", NULL };
    execv("/system/bin/init", argv);

    // Should never return
    kmsg_fd = open("/dev/kmsg", O_WRONLY);
    klog("FATAL: execv(/system/bin/init selinux_setup) failed: %d", errno);
    sleep(2);
    reboot(RB_AUTOBOOT);
    return 1;
}
