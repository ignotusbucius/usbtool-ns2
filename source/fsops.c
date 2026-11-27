// usbcopy fsops: the console FsOps (copy.h) over newlib POSIX calls. newlib routes "sdmc:/..." to libounce fsdev (the SD
// card, fsOpenSdCardFileSystem, mounted once by __appInit) and "umsN:/..." to the usbfs2rw devoptab; no other device is
// mounted in this process. Every function re-checks its path with paths.c before the call (a second gate behind
// copy.c's): reads need path_allowed, every create / write / rename / delete needs path_writable.
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include "copy.h"
#include "paths.h"
#include "fsops.h"
#include "usbfs2.h"
#include <switch.h>

static int neg(void) { return errno ? -errno : -EIO; }

static int f_stat_(void* ctx, const char* p, int* is_dir, uint64_t* size) {
    (void)ctx;
    if (!path_allowed(p)) return -EPERM;
    struct stat st;
    errno = 0;
    if (stat(p, &st)) return neg();
    *is_dir = S_ISDIR(st.st_mode) ? 1 : 0;
    *size = *is_dir ? 0 : (uint64_t)st.st_size;
    return 0;
}

static int f_mkdir_(void* ctx, const char* p) {
    (void)ctx;
    if (!path_writable(p)) return -EPERM;
    errno = 0;
    return mkdir(p, 0755) ? neg() : 0;
}

static int f_unlink_(void* ctx, const char* p) {
    (void)ctx;
    if (!path_writable(p)) return -EPERM;
    errno = 0;
    return unlink(p) ? neg() : 0;
}

static int f_rmdir_(void* ctx, const char* p) {
    (void)ctx;
    if (!path_writable(p)) return -EPERM;
    errno = 0;
    return rmdir(p) ? neg() : 0;
}

static int f_rename_(void* ctx, const char* a, const char* b) {
    (void)ctx;
    if (!path_writable(a) || !path_writable(b) || path_root(a) != path_root(b)) return -EPERM;
    errno = 0;
    return rename(a, b) ? neg() : 0;
}

static int f_open_read_(void* ctx, const char* p, void** h) {
    (void)ctx;
    if (!path_allowed(p)) return -EPERM;
    errno = 0;
    const int fd = open(p, O_RDONLY);
    if (fd < 0) return neg();
    *h = (void*)(intptr_t)(fd + 1);
    return 0;
}

static int f_create_excl_(void* ctx, const char* p, void** h) {
    (void)ctx;
    if (!path_writable(p)) return -EPERM;
    errno = 0;
    const int fd = open(p, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (fd < 0) return neg();
    *h = (void*)(intptr_t)(fd + 1);
    return 0;
}

static int fd_of(void* h) { return (int)(intptr_t)h - 1; }

static long long f_read_(void* ctx, void* h, void* buf, size_t n) {
    (void)ctx;
    errno = 0;
    const ssize_t r = read(fd_of(h), buf, n);
    return r < 0 ? neg() : (long long)r;
}

static long long f_write_(void* ctx, void* h, const void* buf, size_t n) {
    (void)ctx;
    errno = 0;
    const ssize_t r = write(fd_of(h), buf, n);
    return r < 0 ? neg() : (long long)r;
}

static int f_fsync_(void* ctx, void* h) {
    (void)ctx;
    errno = 0;
    return fsync(fd_of(h)) ? neg() : 0;
}

static int f_close_(void* ctx, void* h) {
    (void)ctx;
    errno = 0;
    return close(fd_of(h)) ? neg() : 0;
}

static int f_opendir_(void* ctx, const char* p, void** d) {
    (void)ctx;
    if (!path_allowed(p)) return -EPERM;
    errno = 0;
    DIR* dir = opendir(p);
    if (!dir) return neg();
    *d = dir;
    return 0;
}

static int f_readdir_(void* ctx, void* d, char* name, size_t n) {
    (void)ctx;
    for (;;) {
        errno = 0;
        struct dirent* e = readdir((DIR*)d);
        if (!e) return (errno && errno != ENOENT) ? -errno : 1;
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        if (strlen(e->d_name) + 1 > n) return -ENAMETOOLONG;
        snprintf(name, n, "%s", e->d_name);
        return 0;
    }
}

static int f_closedir_(void* ctx, void* d) {
    (void)ctx;
    return closedir((DIR*)d) ? neg() : 0;
}

static int f_space_(void* ctx, const char* p, uint64_t* free_bytes, uint32_t* cluster) {
    (void)ctx;
    if (!path_allowed(p)) return -EPERM;
    char root[8];
    snprintf(root, sizeof(root), "%.6s", p);    // "sdmc:/" or "umsN:/"
    struct statvfs sv;
    errno = 0;
    if (statvfs(root, &sv)) return neg();
    const uint64_t unit = sv.f_frsize ? sv.f_frsize : sv.f_bsize;
    *free_bytes = (uint64_t)sv.f_bavail * unit;
    *cluster = copy_alloc_unit(path_root(p), unit);    // SD: 0x20000 (fsdev reports a unit of 1)
    return 0;
}

static uint64_t f_max_file_(void* ctx, const char* p) {
    (void)ctx;
    const int r = path_root(p);
    if (r < 0 || r > 7) return UINT64_MAX;    // the SD card: its own filesystem refuses what it cannot hold
    for (int i = 0; i < usbfs2_volume_count(); i++) {
        Usbfs2Volume v;
        if (usbfs2_volume(i, &v) == 0 && v.device[3] == (char)('0' + r))
            return v.fstype == USBFS2_FS_EXFAT ? UINT64_MAX : 0xFFFFFFFFull;
    }
    return 0;    // the volume is gone: nothing fits
}

static int f_drive_ok_(void* ctx, const char* p) {
    (void)ctx;
    const int r = path_root(p);
    if (r == ROOT_SD) return 0;
    if (r < 0 || r > 7) return -EPERM;
    Usbfs2Drive d;
    usbfs2_drive(&d);
    if (!d.attached || d.dead || usbfs2_volume_count() == 0) return -ENODEV;
    return d.write_failed ? -EIO : 0;
}

static int f_same_data_(void* ctx, const char* a, const char* b) {
    (void)ctx;
    const int ra = path_root(a);
    if (ra < 0 || ra > 7 || path_root(b) != ra || !path_allowed(a) || !path_allowed(b)) return 0;    // USB only
    uint64_t ca = 0, cb = 0;
    if (usbfs2_first_cluster(a, &ca) || usbfs2_first_cluster(b, &cb)) return 0;
    return ca != 0 && ca == cb;
}

static int f_resolve_twin_(void* ctx, const char* keep, const char* part) {
    (void)ctx;
    if (!path_writable(keep) || !path_writable(part) || path_root(keep) != path_root(part)) return -EPERM;
    const int r = path_root(keep);
    if (r < 0 || r > 7) return -EPERM;    // USB only
    return usbfs2_resolve_twin(keep, part) ? -EIO : 0;
}

// USB: SYNCHRONIZE CACHE(10); a drive that rejected it (ILLEGAL REQUEST) cannot confirm its writes: -EOPNOTSUPP.
static int f_flush_(void* ctx, const char* p) {
    (void)ctx;
    const int r = path_root(p);
    if (r == ROOT_SD) return 0;
    if (r < 0 || r > 7) return -EPERM;
    if (usbfs2_sync()) return -EIO;
    Usbfs2Drive d;
    usbfs2_drive(&d);
    if (d.dead || d.write_failed) return -EIO;
    return d.sync_unsupported ? -EOPNOTSUPP : 0;
}

static void f_defer_sync_(void* ctx, const char* p, int on) {
    (void)ctx;
    const int r = path_root(p);
    if (r >= 0 && r <= 7) usbfs2_defer_sync(on);
}

static uint64_t f_now_ns_(void* ctx) {
    (void)ctx;
    return armTicksToNs(armGetSystemTick());
}

static void f_drop_cache_(void* ctx, const char* p) {
    (void)ctx;
    const int r = path_root(p);
    if (r >= 0 && r <= 7) usbfs2_drop_cache();
}

const FsOps g_console_fs = {
    .stat = f_stat_, .mkdir = f_mkdir_, .unlink = f_unlink_, .rmdir = f_rmdir_, .rename = f_rename_,
    .open_read = f_open_read_, .create_excl = f_create_excl_, .read = f_read_, .write = f_write_, .fsync = f_fsync_,
    .close = f_close_, .opendir = f_opendir_, .readdir = f_readdir_, .closedir = f_closedir_, .space = f_space_,
    .max_file = f_max_file_, .drive_ok = f_drive_ok_, .drop_cache = f_drop_cache_, .same_data = f_same_data_,
    .resolve_twin = f_resolve_twin_, .flush = f_flush_, .defer_sync = f_defer_sync_, .now_ns = f_now_ns_, .ctx = NULL,
};
