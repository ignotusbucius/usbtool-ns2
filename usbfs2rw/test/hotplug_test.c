// usbfs2rw + usbcopy host hot-plug test (ASan + UBSan): the REAL usbhs2.c / usbfs2.c / blk / vfs / FatFs and usbcopy's
// copy.c / paths.c, with libounce replaced by test/hs/switch.h and a fake usb:hs server (below) that models what
// HOTPLUG.md decodes from the usb sysmodule: domain objects; generation-tagged interface ids that never repeat; the
// client state event signalled when an interface is assigned (plug) or an acquired one is released, NOT at unplug;
// BatchBufferAsync 0x525 once the device is gone; Close after unplug skips the hardware step; a second BindBuffer on one
// endpoint object, a bind over pages another live endpoint maps, a dispatch to a closed object, closing the client or
// root session before exit, an interface closed before its endpoints, or a transfer memory closed while its endpoint is
// open are VIOLATIONS (the server would abort, or a usbfs2rw rule is broken). The device behind the port is
// test/sim.h's BOT simulator over a disk image. Unplugs are injected at chosen BatchBufferAsync calls in three forms:
// refused (0x525), accepted and never completed, accepted and completed with an error report.
//   idle     unplug while idle (only the TEST UNIT READY probe notices), re-plug another drive: mounted again
//   rate     a re-plug within 1 s of the last attempt waits for the gap; the state latch is kept
//   sameid   a drive that fails while still plugged in is released and NOT re-acquired (same interface id)
//   stale    a file opened before the unplug cannot write to the next drive (EBADF, 0 WRITE(10))
//   copy     unplug inside copies SD -> USB and USB -> SD at many points, all three forms: the job stops, no transfer
//            after the death, re-plug, the re-run finishes, round trip identical, fsck clean / cut-benign / torn
//   move     the same inside moves both ways: no file lost or damaged at any point
//   fuzz     random jobs, random unplug points and forms, random drive swaps (seeded)
//   bound    32 interfaces per run; the 33rd plug is not attached
// After every case: no violation, every endpoint object bound once, client-side handles and server objects balanced
// (only the client session, its state event and the root stay open between drives), every buffer freed after its Close
// or kept because its transfer never finished. Usage: hotplug_test <usbfs2rw/test/images> <scratch dir>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <switch.h>
#include "usbfs2.h"
#include "usbhs2.h"
#include "usbfs2_dev.h"
#include "bot.h"
#include "blk.h"
#include "vfs.h"
#include "ulog.h"
#include "copy.h"
#include "paths.h"
#include "part.h"
#include "sim.h"
#include "fsck.h"

static int g_cases, g_fail;
#define CHECK(c, ...)                                                                \
    do {                                                                             \
        g_cases++;                                                                   \
        if (!(c)) {                                                                  \
            g_fail++;                                                                \
            printf("FAIL %s:%d: %s: ", __FILE__, __LINE__, #c);                     \
            printf(__VA_ARGS__);                                                     \
            printf("\n");                                                            \
        }                                                                            \
    } while (0)

static int g_cut_child;    // a child that cut writes: lost clusters (fsck class 1) may remain at its end

#include "hs/fake.h"

static char g_log0[8192];    // every level-0 line of this process, appended (truncated when full)
static void logfn(int level, const char* line) {
    if (level == 0 && getenv("USBCOPY_VERBOSE")) printf("    | %s\n", line);
    const size_t n = strlen(g_log0);
    if (level == 0 && n + 2 < sizeof(g_log0)) snprintf(g_log0 + n, sizeof(g_log0) - n, "%s\n", line);
}
static void elog(void* ctx, const char* line) {
    (void)ctx;
    if (getenv("USBCOPY_VERBOSE")) printf("    | engine: %s\n", line);
}

// ================================================================== the FsOps mux (as app_test.c) over usbfs2's volumes
static char g_sd[1024];
static const char* g_images;
static const char* g_work;

typedef struct { int usb, fd; VfsFile* vf; } FH;
typedef struct { int usb; DIR* d; VfsDir* vd; } DH;
static int hpath(const char* p, char* out, size_t n) {
    if (path_root(p) != ROOT_SD) return -EPERM;
    snprintf(out, n, "%s/%s", g_sd, p + 6);
    return 0;
}
static int uvol(const char* p) {
    const int r = path_root(p);
    return (r >= 0 && r <= 7) ? r : -1;
}
static int nerr(void) { return errno ? -errno : -EIO; }
static int m_stat(void* c, const char* p, int* is_dir, uint64_t* size) {
    (void)c;
    struct stat st;
    char hp[2048];
    if (uvol(p) >= 0) {
        const int rc = vfs_stat(uvol(p), p, &st);
        if (rc) return rc;
    } else if (hpath(p, hp, sizeof(hp)) || stat(hp, &st)) return path_root(p) == ROOT_SD ? nerr() : -EPERM;
    *is_dir = S_ISDIR(st.st_mode) ? 1 : 0;
    *size = *is_dir ? 0 : (uint64_t)st.st_size;
    return 0;
}
static int m_mkdir(void* c, const char* p) {
    (void)c;
    char hp[2048];
    if (uvol(p) >= 0) return vfs_mkdir(uvol(p), p);
    if (hpath(p, hp, sizeof(hp))) return -EPERM;
    return mkdir(hp, 0755) ? nerr() : 0;
}
static int m_unlink(void* c, const char* p) {
    (void)c;
    char hp[2048];
    if (uvol(p) >= 0) return vfs_unlink(uvol(p), p);
    if (hpath(p, hp, sizeof(hp))) return -EPERM;
    return unlink(hp) ? nerr() : 0;
}
static int m_rmdir(void* c, const char* p) {
    (void)c;
    char hp[2048];
    if (uvol(p) >= 0) return vfs_rmdir(uvol(p), p);
    if (hpath(p, hp, sizeof(hp))) return -EPERM;
    return rmdir(hp) ? nerr() : 0;
}
static int m_rename(void* c, const char* a, const char* b) {
    (void)c;
    char ha[2048], hb[2048];
    if (uvol(a) >= 0) return vfs_rename(uvol(a), a, uvol(b), b);
    if (hpath(a, ha, sizeof(ha)) || hpath(b, hb, sizeof(hb))) return -EPERM;
    if (!access(hb, F_OK)) return -EEXIST;
    return rename(ha, hb) ? nerr() : 0;
}
static int m_open(const char* p, void** h, int flags) {
    FH* x = calloc(1, sizeof(FH));
    char hp[2048];
    if (uvol(p) >= 0) {
        x->usb = 1;
        x->vf = calloc(1, vfs_file_size());
        const int rc = vfs_open(x->vf, uvol(p), p, flags);
        if (rc) return free(x->vf), free(x), rc;
    } else {
        if (hpath(p, hp, sizeof(hp))) return free(x), -EPERM;
        x->fd = open(hp, flags, 0644);
        if (x->fd < 0) return free(x), nerr();
    }
    *h = x;
    return 0;
}
static int m_open_read(void* c, const char* p, void** h) { (void)c; return m_open(p, h, O_RDONLY); }
static int m_create(void* c, const char* p, void** h) { (void)c; return m_open(p, h, O_WRONLY | O_CREAT | O_EXCL); }
static long long m_read(void* c, void* h, void* buf, size_t n) {
    (void)c;
    FH* x = h;
    if (x->usb) return vfs_read(x->vf, buf, n);
    const ssize_t r = read(x->fd, buf, n);
    return r < 0 ? nerr() : r;
}
static long long m_write(void* c, void* h, const void* buf, size_t n) {
    (void)c;
    FH* x = h;
    if (x->usb) return vfs_write(x->vf, buf, n);
    const ssize_t r = write(x->fd, buf, n);
    return r < 0 ? nerr() : r;
}
static int m_fsync(void* c, void* h) {
    (void)c;
    FH* x = h;
    return x->usb ? vfs_fsync(x->vf) : (fsync(x->fd) ? nerr() : 0);
}
static int m_close(void* c, void* h) {
    (void)c;
    FH* x = h;
    int rc;
    if (x->usb) rc = vfs_close(x->vf), free(x->vf);
    else rc = close(x->fd) ? nerr() : 0;
    free(x);
    return rc;
}
static int m_opendir(void* c, const char* p, void** d) {
    (void)c;
    DH* x = calloc(1, sizeof(DH));
    char hp[2048];
    if (uvol(p) >= 0) {
        x->usb = 1;
        x->vd = calloc(1, vfs_dir_size());
        const int rc = vfs_opendir(x->vd, uvol(p), p);
        if (rc) return free(x->vd), free(x), rc;
    } else {
        if (hpath(p, hp, sizeof(hp))) return free(x), -EPERM;
        if (!(x->d = opendir(hp))) return free(x), nerr();
    }
    *d = x;
    return 0;
}
static int m_readdir(void* c, void* d, char* name, size_t n) {
    (void)c;
    DH* x = d;
    if (x->usb) {
        struct stat st;
        return vfs_readdir(x->vd, name, n, &st);
    }
    for (;;) {
        errno = 0;
        struct dirent* e = readdir(x->d);
        if (!e) return errno ? -errno : 1;
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        if (strlen(e->d_name) + 1 > n) return -ENAMETOOLONG;
        snprintf(name, n, "%s", e->d_name);
        return 0;
    }
}
static int m_closedir(void* c, void* d) {
    (void)c;
    DH* x = d;
    if (x->usb) vfs_closedir(x->vd), free(x->vd);
    else closedir(x->d);
    free(x);
    return 0;
}
static int m_space(void* c, const char* p, uint64_t* fb, uint32_t* cl) {
    (void)c;
    struct statvfs sv;
    if (uvol(p) >= 0) {
        const int rc = vfs_statvfs(uvol(p), &sv);
        if (rc) return rc;
        *fb = (uint64_t)sv.f_bavail * sv.f_frsize;
        *cl = copy_alloc_unit(uvol(p), sv.f_frsize);
        return 0;
    }
    if (statvfs(g_sd, &sv)) return nerr();
    *fb = (uint64_t)sv.f_bavail * sv.f_frsize;
    *cl = copy_alloc_unit(ROOT_SD, 1);
    return 0;
}
static uint64_t m_max_file(void* c, const char* p) {
    (void)c;
    VfsInfo vi;
    if (uvol(p) < 0) return UINT64_MAX;
    if (vfs_info(uvol(p), &vi)) return 0;
    return vi.fstype == VFS_FS_EXFAT ? UINT64_MAX : 0xFFFFFFFFull;
}
// as fsops.c: usbfs2_drive() decides
static int m_drive_ok(void* c, const char* p) {
    (void)c;
    if (uvol(p) < 0) return 0;
    Usbfs2Drive d;
    usbfs2_drive(&d);
    if (!d.attached || d.dead || usbfs2_volume_count() == 0) return -ENODEV;
    return d.write_failed ? -EIO : 0;
}
static void m_defer(void* c, const char* p, int on) {
    (void)c;
    if (uvol(p) >= 0) usbfs2_defer_sync(on);
}
// as fsops.c
static int m_flush(void* c, const char* p) {
    (void)c;
    if (uvol(p) < 0) return 0;
    if (usbfs2_sync()) return -EIO;
    Usbfs2Drive d;
    usbfs2_drive(&d);
    if (d.dead || d.write_failed) return -EIO;
    return d.sync_unsupported ? -EOPNOTSUPP : 0;
}
static void m_drop(void* c, const char* p) {
    (void)c;
    if (uvol(p) >= 0) usbfs2_drop_cache();
}
static int m_same(void* c, const char* a, const char* b) {
    (void)c;
    uint64_t x = 0, y = 0;
    if (uvol(a) < 0 || uvol(a) != uvol(b)) return 0;
    if (usbfs2_first_cluster(a, &x) || usbfs2_first_cluster(b, &y)) return 0;
    return x && x == y;
}
static int m_resolve(void* c, const char* keep, const char* part) {
    (void)c;
    if (uvol(keep) < 0) return -EPERM;
    return usbfs2_resolve_twin(keep, part) ? -EIO : 0;
}
static const FsOps g_fs = {.stat = m_stat, .mkdir = m_mkdir, .unlink = m_unlink, .rmdir = m_rmdir, .rename = m_rename,
                           .open_read = m_open_read, .create_excl = m_create, .read = m_read, .write = m_write,
                           .fsync = m_fsync, .close = m_close, .opendir = m_opendir, .readdir = m_readdir,
                           .closedir = m_closedir, .space = m_space, .max_file = m_max_file, .drive_ok = m_drive_ok,
                           .drop_cache = m_drop, .same_data = m_same, .resolve_twin = m_resolve, .flush = m_flush, .defer_sync = m_defer, .ctx = NULL};

// ================================================================== helpers
static int sh(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static int sh(const char* fmt, ...) {
    char cmd[4096];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(cmd, sizeof(cmd), fmt, ap);
    va_end(ap);
    return system(cmd);
}
static void wfile(const char* path, size_t n, uint32_t seed) {
    FILE* f = fopen(path, "wb");
    uint64_t x = 0x9e3779b97f4a7c15ull * (seed + 1);
    for (size_t i = 0; i < n; i++) x ^= x << 13, x ^= x >> 7, x ^= x << 17, fputc((int)(x >> 24) & 0xff, f);
    fclose(f);
}
// the reference tree ref/T (6 files, 3 folders, one 1.2 MiB file)
static int make_ref(void) {
    char p[2048];
    sh("rm -rf '%s/ref' && mkdir -p '%s/ref/T/A/B' '%s/ref/T/E'", g_sd, g_sd, g_sd);
    static const size_t sz[] = {0, 5, 4096, 9001, 70000, (1200u << 10) + 3};
    for (size_t i = 0; i < 6; i++) {
        snprintf(p, sizeof(p), "%s/ref/T/%s/h%zu.bin", g_sd, i % 3 == 0 ? "." : i % 3 == 1 ? "A" : "A/B", i);
        wfile(p, sz[i], (uint32_t)(70 + i));
    }
    return 6;
}
static int rd_usb(const char* p, uint8_t** out, size_t* n) {
    VfsFile* f = calloc(1, vfs_file_size());
    if (vfs_open(f, uvol(p), p, O_RDONLY)) return free(f), -1;
    size_t cap = 1 << 16, k = 0;
    uint8_t* b = malloc(cap);
    long long r;
    while ((r = vfs_read(f, b + k, cap - k)) > 0)
        if ((k += (size_t)r) == cap) b = realloc(b, cap *= 2);
    vfs_close(f);
    free(f);
    if (r < 0) return free(b), -1;
    *out = b, *n = k;
    return 0;
}
static int eq_ref(const char* rel, const uint8_t* d, size_t n) {
    char hp[2400];
    snprintf(hp, sizeof(hp), "%s/ref/%s", g_sd, rel);
    FILE* f = fopen(hp, "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    const size_t m = (size_t)ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t* b = malloc(m + 1);
    const int ok = fread(b, 1, m, f) == m && m == n && !memcmp(b, d, n);
    fclose(f);
    free(b);
    return ok;
}
// every reference file at sdmc:/<pre>T/... with its bytes, or at ums0:/T/... with its bytes. Returns lost / damaged.
static int no_loss(const char* pre, int* on_sd, int* on_usb) {
    char cmd[2400], rel[700];
    snprintf(cmd, sizeof(cmd), "cd '%s/ref' && find T -type f", g_sd);
    FILE* fl = popen(cmd, "r");
    int bad = 0;
    *on_sd = *on_usb = 0;
    while (fl && fgets(rel, sizeof(rel), fl)) {
        rel[strcspn(rel, "\n")] = 0;
        char hp[2400], up[PATH_LIMIT];
        snprintf(hp, sizeof(hp), "%s/%s%s", g_sd, pre, rel);
        snprintf(up, sizeof(up), "ums0:/%s", rel);
        int s = 0, u = 0;
        FILE* f = fopen(hp, "rb");
        if (f) {
            fseek(f, 0, SEEK_END);
            const size_t n = (size_t)ftell(f);
            fseek(f, 0, SEEK_SET);
            uint8_t* b = malloc(n + 1);
            s = fread(b, 1, n, f) == n && eq_ref(rel, b, n) ? 1 : -1;
            fclose(f);
            free(b);
        }
        uint8_t* b = NULL;
        size_t n = 0;
        struct stat st;
        if (usbfs2_volume_count() > 0 && vfs_stat(0, up, &st) == 0) u = rd_usb(up, &b, &n) == 0 && eq_ref(rel, b, n) ? 1 : -1;
        free(b);
        *on_sd += s == 1, *on_usb += u == 1;
        if (s != 1 && u != 1) bad++, printf("    LOST: %s (sd %d usb %d)\n", rel, s, u);
        else if (s == -1) bad++, printf("    DAMAGED on SD: %s\n", rel);
    }
    if (fl) pclose(fl);
    return bad;
}

// a work copy of a test image
static void work_img(char* out, size_t n, const char* name, const char* tag) {
    snprintf(out, n, "%s/hp-%s-%s", g_work, tag, name);
    sh("rm -f '%s' && cp --sparse=always '%s/%s' '%s' && chmod u+w '%s'", out, g_images, name, out, out);
}

// fsck of the image's first partition (read from its own table, straight from the file)
static int rd_img(void* ctx, uint64_t lba, uint32_t count, void* buf) {
    const int fd = *(const int*)ctx;
    return pread(fd, buf, (size_t)count * 512, (off_t)(lba * 512)) == (ssize_t)count * 512 ? 0 : -1;
}
static int img_fsck(const char* img, char* out, size_t n) {
    int fd = open(img, O_RDONLY);
    if (fd < 0) return -1;
    PartEntry parts[PART_MAX];
    int scheme = 0, r = -1;
    const int np = part_scan(rd_img, &fd, 512, (uint64_t)lseek(fd, 0, SEEK_END) / 512, parts, PART_MAX, &scheme);
    uint8_t boot[512];
    if (np >= 1 && rd_img(&fd, parts[0].start, 1, boot) == 0) {
        char scratch[1300];
        snprintf(scratch, sizeof(scratch), "%s.fsck", img);
        r = fsck_part(img, parts[0].start, parts[0].count, 512, !memcmp(boot + 3, "EXFAT   ", 8), 0, scratch, out, n);
        unlink(scratch);
    }
    close(fd);
    return r;
}

static void advance(u64 ms) { g_tick += ms * 1000000ull; }

// poll the way usbcopy does (once a second); returns usbfs2_poll()'s result
static int poll1(void) {
    advance(1000);
    return usbfs2_poll();
}

static int mounted(void) { return usbfs2_volume_count() > 0; }

static void unplug_now(void) {
    port_unplug(1);
    port_close_sim();
}
static const char* g_whole_img;    // 4.3.0: the whole-disk 256 KiB-cluster exFAT drive (writes from LBA 0 allowed)
static void plug(const char* img, u16 vid) {
    port_plug(img, vid);
    if (g_whole_img && !strcmp(img, g_whole_img)) g_port.sim.wlo = 0;    // no partition table to protect
}
static int mkfs_whole(const char* img) {
    return sh("rm -f '%s' && truncate -s 256M '%s' && mkfs.exfat -q -c 256K '%s' > /dev/null", img, img, img);
}
// run polls until the drive is mounted (at most n)
static int poll_until_mounted(int n) {
    for (int i = 0; i < n && !mounted(); i++) poll1();
    return mounted();
}
static int poll_until_unmounted(int n) {
    for (int i = 0; i < n && mounted(); i++) poll1();
    return !mounted();
}

// ================================================================== cases
static char g_imgA[1300], g_imgB[1300], g_imgC[1300];
static uint64_t g_binds0;

static void case_idle(void) {
    char err[1024], out[16384];
    CopyResult r;
    const char* src[] = {"sdmc:/T"};
    sh("rm -rf '%s/T' && cp -r '%s/ref/T' '%s/T'", g_sd, g_sd, g_sd);
    CHECK(mounted(), "idle: drive A mounted at start");
    CHECK(copy_run(&g_fs, src, 1, "ums0:/", NULL, NULL, elog, NULL, &r, err, sizeof(err)) == 0, "idle: copy to A: %s", err);
    CHECK(poll1() == 0 && mounted(), "idle: a poll with the drive present changes nothing (TEST UNIT READY passes)");
    const uint64_t ev_before = g_st.batches;
    unplug_now();
    CHECK(poll1() == 1 && !mounted(), "idle: the next poll notices the unplug (probe 0x525) and unmounts");
    CHECK(g_gone_batches_since_unplug <= 1, "idle: %llu transfers sent to the unplugged drive (want <= 1)",
          (unsigned long long)g_gone_batches_since_unplug);
    CHECK(balanced("after idle unplug"), "idle: interface + endpoints closed, client session + state event + root kept");
    CHECK(poll1() == 0 && g_st.batches - ev_before <= 2, "idle: nothing is sent while no drive is attached");
    plug(g_imgB, 0x2222);
    CHECK(poll1() == 1 && mounted(), "idle: drive B plugged in: mounted at the next poll");
    Usbfs2Drive d;
    usbfs2_drive(&d);
    CHECK(d.vid == 0x2222 && d.mounts == 2 && d.attaches == 2, "idle: drive B identity (vid %04x mounts %u attaches %u)", d.vid,
          d.mounts, d.attaches);
    CHECK(copy_run(&g_fs, src, 1, "ums0:/", NULL, NULL, elog, NULL, &r, err, sizeof(err)) == 0 && r.files == 6, "idle: copy to B: %s", err);
    unplug_now();
    CHECK(poll_until_unmounted(2), "idle: B unplugged");
    plug(g_imgA, 0x1111);
    CHECK(poll_until_mounted(2), "idle: A again");
    int s, u;
    CHECK(no_loss("", &s, &u) == 0 && u == 6, "idle: A still holds the tree");
    CHECK(g_st.binds - g_binds0 == 6, "idle: 3 attaches, 6 binds (%llu)", (unsigned long long)(g_st.binds - g_binds0));
    CHECK(g_port.sim.calls_after_dead == 0, "idle: no device call after an unplug");
    printf("hotplug idle: unplug noticed by the idle TEST UNIT READY (<= 1 transfer to the gone drive), interface + "
           "endpoints closed, client session kept; drive B mounted at the next poll after its plug, then A again; one "
           "bind per new endpoint object\n");
    (void)out;
}

static void case_rate(void) {
    unplug_now();
    CHECK(poll_until_unmounted(2) && balanced("rate"), "rate: unmounted");
    // the attach that just failed? none: the drive was unplugged; plug and poll WITHOUT advancing past the gap
    const uint64_t q0 = g_st.queries;
    plug(g_imgB, 0x2222);
    // force "an attempt right now": usbfs2_mount() attempts once, then an immediate poll must wait for the gap
    CHECK(usbfs2_mount() > 0, "rate: an explicit mount attaches");
    unplug_now();
    CHECK(usbfs2_poll() == 1 && !mounted(), "rate: unplug noticed");
    plug(g_imgA, 0x1111);
    CHECK(usbfs2_poll() == 0 && !mounted(), "rate: a poll within 1 s of the last attempt does not attach");
    advance(300);
    CHECK(usbfs2_poll() == 0 && !mounted(), "rate: still within the gap");
    advance(800);
    CHECK(usbfs2_poll() == 1 && mounted(), "rate: after the gap the latched plug is attached");
    CHECK(g_st.queries - q0 == 2, "rate: one QueryAvailableInterface per attempt (%llu)", (unsigned long long)(g_st.queries - q0));
    printf("hotplug rate: an attach within 1 s of the previous attempt waits; the plug stays latched and is attached once "
           "the gap has passed\n");
}

static void case_sameid(void) {
    // the drive stops answering while still plugged in (a STALL / transport error on a CBW)
    CHECK(mounted(), "sameid: mounted");
    const uint64_t a0 = g_st.acquires;
    g_port.sim.fail_cbw_at = g_port.sim.cbws + 1;
    CHECK(poll1() == 1 && !mounted(), "sameid: the failed probe unmounts");
    CHECK(balanced("sameid"), "sameid: released");
    for (int i = 0; i < 4; i++) poll1();
    CHECK(!mounted() && g_st.acquires == a0, "sameid: the same interface (same id) is not acquired again (%llu)",
          (unsigned long long)(g_st.acquires - a0));
    unplug_now();
    poll1();
    plug(g_imgA, 0x1111);
    CHECK(poll_until_mounted(2) && g_st.acquires == a0 + 1, "sameid: after unplug + re-plug the drive is attached again");
    printf("hotplug sameid: a drive failing while plugged in is released and not re-acquired (same interface id, the "
           "server re-offers it); after an unplug + re-plug it is attached (new id)\n");
}

// A fast swap: the old drive pulled and a new one plugged in before the next poll. The state event (the new drive's
// assignment) is consumed by the mounted path (TEST UNIT READY: fails -> unmount) and must stay latched for re-attach.
static void case_swap(void) {
    CHECK(mounted(), "swap: mounted");
    unplug_now();
    plug(g_imgB, 0x2222);
    CHECK(poll1() == 1 && !mounted(), "swap: the state change -> TEST UNIT READY fails -> unmounted");
    CHECK(poll_until_mounted(3), "swap: the new drive, offered before the unplug was noticed, is attached");
    Usbfs2Drive d;
    usbfs2_drive(&d);
    CHECK(d.vid == 0x2222 && live(OT_IFACE) == 1 && live(OT_EP) == 2, "swap: drive B (vid %04x)", d.vid);
    printf("hotplug swap: a drive swapped between two polls: the old one unmounted at the next poll, the new one (its "
           "state event latched for re-attach) mounted at the following one\n");
}

// A malformed object reply (the reply names object c, the out object says otherwise): usbhs2 refuses the object, but
// the server created it: it must be closed (not leaked), the attach given up, nothing else sent to it.
static void case_badreply(void) {
    if (g_port.present) unplug_now();
    poll_until_unmounted(2);
    plug(g_imgA, 0x1111);
    g_bad_out_object = 1;
    for (int i = 0; i < 3; i++) poll1();
    CHECK(!mounted() && balanced("badreply"), "badreply: the refused endpoint object was closed, nothing leaked");
    unplug_now();
    poll1();
    plug(g_imgA, 0x1111);
    CHECK(poll_until_mounted(3), "badreply: the next plug attaches normally");
    printf("hotplug badreply: a malformed OpenEndpoint reply: the object is refused AND closed (server objects balanced), "
           "the attach given up; the next plug attaches\n");
}

static void case_stale(void) {
    CHECK(mounted(), "stale: mounted");
    VfsFile* f = calloc(1, vfs_file_size());
    CHECK(vfs_open(f, 0, "ums0:/stale.bin", O_WRONLY | O_CREAT | O_TRUNC) == 0, "stale: open");
    CHECK(vfs_write(f, "abc", 3) == 3, "stale: write");
    unplug_now();
    CHECK(poll_until_unmounted(2), "stale: unplugged");
    plug(g_imgB, 0x2222);
    CHECK(poll_until_mounted(3), "stale: B mounted");
    const uint64_t w0 = g_port.sim.writes;
    CHECK(vfs_write(f, "def", 3) == -EBADF && vfs_close(f) == -EBADF && g_port.sim.writes == w0,
          "stale: a handle from the old drive writes nothing to the new one (%llu WRITE(10))",
          (unsigned long long)(g_port.sim.writes - w0));
    free(f);
    printf("hotplug stale: a file opened on the unplugged drive gets EBADF on the next drive, 0 WRITE(10)\n");
}

// one job with an unplug at batch `at` (form), then re-plug the same image and finish. kind: 0 copy SD->USB,
// 1 copy USB->SD, 2 move SD->USB, 3 move USB->SD. Returns the fsck class after the cut.
static int g_cut_multi;    // 4.3.0: cut_job's `at` counts 4-URB batches only (1: OUT, 2: IN)
static int cut_job(int kind, uint64_t at, int form, const char* img, int* lost, uint64_t* job_batches) {
    char err[1024], out[16384];
    CopyResult r;
    const char* s_sd[] = {"sdmc:/T"};
    const char* s_usb[] = {"ums0:/T"};
    const int move = kind >= 2, to_usb = kind == 0 || kind == 2;
    copy_forget_parts();
    // set up: the tree on its source side
    if (to_usb) sh("rm -rf '%s/T' && cp -r '%s/ref/T' '%s/T'", g_sd, g_sd, g_sd);
    else {
        sh("rm -rf '%s/T' '%s/back' && mkdir -p '%s/back'", g_sd, g_sd, g_sd);
        sh("cp -r '%s/ref/T' '%s/T'", g_sd, g_sd);
        CHECK(copy_run(&g_fs, s_sd, 1, "ums0:/", NULL, NULL, elog, NULL, &r, err, sizeof(err)) == 0, "cut setup: %s", err);
        sh("rm -rf '%s/T'", g_sd);
    }
    // the job, with the unplug
    const uint64_t b0 = g_batch_no;
    if (g_cut_multi) g_multi_no = 0, g_unplug_multi_at = at, g_unplug_multi_out = g_cut_multi == 1;    // 4.3.0: the at-th 4-URB batch
    else g_unplug_at = g_batch_no + at;
    g_unplug_form = form;
    const char* const* src = to_usb ? s_sd : s_usb;
    const char* dst = to_usb ? "ums0:/" : "sdmc:/back";
    int rc = move ? move_run(&g_fs, src, 1, dst, NULL, NULL, elog, NULL, &r, err, sizeof(err))
                  : copy_run(&g_fs, src, 1, dst, NULL, NULL, elog, NULL, &r, err, sizeof(err));
    const int cut = g_cut_multi ? g_unplug_multi_at == 0 : g_unplug_at == 0;    // the unplug point was reached
    g_unplug_at = g_unplug_multi_at = 0;
    if (job_batches) *job_batches = g_cut_multi ? g_multi_no : g_batch_no - b0;
    if (!cut) CHECK(rc == 0, "uncut kind %d: %d %s", kind, rc, err);
    if (cut) {
        CHECK(rc < 0, "cut kind %d at %llu form %d: the job stopped (rc %d)", kind, (unsigned long long)at, form, rc);
        CHECK(poll_until_unmounted(2), "cut: unmounted");
        // a refused (0x525) 4-URB batch is a server refusal: its single-URB fallback sends one more, refused too
        CHECK(g_gone_batches_since_unplug <= 1u + (unsigned)g_unplug_multi_refused, "cut kind %d at %llu form %d: %llu "
              "transfers to the gone drive", kind, (unsigned long long)at, form, (unsigned long long)g_gone_batches_since_unplug);
        CHECK(g_port.sim.calls_after_dead == 0, "cut: no device call after the unplug");
        CHECK(balanced("after cut"), "cut kind %d at %llu form %d: balanced", kind, (unsigned long long)at, form);
        port_close_sim();
    }
    if (!to_usb) CHECK(sh("test -z \"$(find '%s/back' -name '*.ucpart')\"", g_sd) == 0, "cut: no .ucpart on SD");
    const int fr = cut ? img_fsck(img, out, sizeof(out)) : 0;
    CHECK(fr == 0 || fr == 1 || fr == 3, "cut kind %d at %llu form %d: fsck class %d\n%s", kind, (unsigned long long)at, form,
          fr, out);
    if (cut) {
        plug(img, 0x1111);
        CHECK(poll_until_mounted(3), "cut: re-plugged and mounted");
    }
    int s, u;
    const int b = no_loss(to_usb ? "" : "back/", &s, &u);
    if (move) {
        *lost += b;
        CHECK(b == 0, "cut kind %d at %llu form %d: %d files lost / damaged", kind, (unsigned long long)at, form, b);
    }
    // run the job again: it finishes (unless a torn entry made FatFs refuse the folder)
    if (cut) {
        rc = move ? move_run(&g_fs, src, 1, dst, NULL, NULL, elog, NULL, &r, err, sizeof(err))
                  : copy_run(&g_fs, src, 1, dst, NULL, NULL, elog, NULL, &r, err, sizeof(err));
        // a move cut in its very last step (the emptied source folder removed, the reply lost): nothing left to move
        if (move && rc == -ENOENT && no_loss(to_usb ? "" : "back/", &s, &u) == 0 && (to_usb ? u : s) == 6) rc = 0;
        CHECK(rc == 0 || fr == 3, "cut kind %d at %llu form %d: re-run %d %s", kind, (unsigned long long)at, form, rc, err);
    }
    if (rc == 0) {
        const int b2 = no_loss(to_usb ? "" : "back/", &s, &u);
        CHECK(b2 == 0 && (to_usb ? u : s) == 6, "cut kind %d at %llu: after the re-run all 6 files at the destination", kind,
              (unsigned long long)at);
        if (move) CHECK((to_usb ? s : u) == 0, "cut move kind %d at %llu: and none left at the source (%d)", kind,
                        (unsigned long long)at, to_usb ? s : u);
    }
    // clean the USB side for the next case
    const char* d1[] = {"ums0:/T"};
    struct stat st;
    if (vfs_stat(0, "ums0:/T", &st) == 0) (void)delete_tree(&g_fs, d1, 1, elog, NULL, err, sizeof(err));
    sh("rm -rf '%s/T' '%s/back'", g_sd, g_sd);
    if (fr == 3) {    // a torn directory: the user runs chkdsk; here: a fresh image
        unplug_now();
        poll_until_unmounted(2);
        char tmp[1400];
        snprintf(tmp, sizeof(tmp), "%s", img);
        if (g_whole_img && !strcmp(img, g_whole_img)) (void)mkfs_whole(tmp);
        else sh("cp --sparse=always '%s/%s' '%s'", g_images, strstr(img, "fat32") ? "fat32-mbr.img" : "mbr-exfat.img", tmp);
        plug(img, 0x1111);
        poll_until_mounted(3);
    }
    return fr;
}

// One child process per (job kind, unplug form): at most 24 cut points (32 interfaces per process).
static void case_cuts(int kind, int form, const char* name, const char* img) {
    int lost = 0, points = 0, torn = 0;
    uint64_t total = 0;
    (void)cut_job(kind, 1u << 30, 0, img, &lost, &total);    // the uncut job: its number of transfers
    const uint64_t step = total / 24 + 1;
    for (uint64_t at = 1 + (uint64_t)form * step / 3; at <= total && points < 24 && g_st.acquires < USBHS2_MAX_ATTACHES - 2;
         at += step) {
        if (!mounted()) break;
        torn += cut_job(kind, at, form, img, &lost, NULL) == 3;
        points++;
    }
    CHECK(points >= 10, "%s: only %d cut points", name, points);
    CHECK(lost == 0, "%s: %d files lost", name, lost);
    static const char* const fn[] = {"refused 0x525", "accepted, never completed", "accepted, error report"};
    printf("hotplug %s, unplug form '%s': %d points over the job's %llu transfers: job stopped, <= 1 transfer to the "
           "gone drive, 0 device calls after it, client session kept, balanced; re-plug, re-run finished; %s; fsck clean / "
           "cut-benign, torn %d\n", name, fn[form], points, (unsigned long long)total,
           kind >= 2 ? "no file lost or damaged at any point" : "all files at the destination", torn);
}

static unsigned g_seed = 12345;
static unsigned rnd(unsigned n) {
    g_seed = g_seed * 1103515245u + 12345u;
    return (g_seed >> 8) % n;
}

static void case_fuzz(int iters) {
    int lost = 0, unplugs = 0, swaps = 0;
    for (int i = 0; i < iters && g_st.acquires < USBHS2_MAX_ATTACHES - 3; i++) {
        if (!mounted()) {
            plug(rnd(2) ? g_imgA : g_imgB, 0x1111);
            poll_until_mounted(3);
            if (!mounted()) break;
        }
        const int kind = (int)rnd(4);
        const unsigned at = 1 + rnd(400);
        const int form = (int)rnd(3);
        const char* img = g_port.img;
        char imgc[1300];
        snprintf(imgc, sizeof(imgc), "%s", img);
        (void)cut_job(kind, at, form, imgc, &lost, NULL);
        unplugs++;
        if (rnd(3) == 0 && mounted()) {    // swap drives while idle
            unplug_now();
            poll_until_unmounted(2);
            swaps++;
        }
        CHECK(g_violations == 0, "fuzz iteration %d: violation %s", i, g_last_violation);
    }
    CHECK(lost == 0, "fuzz: %d files lost", lost);
    printf("hotplug fuzz: %d random jobs (copy / move, both ways) with a random unplug point and form, %d idle swaps: 0 "
           "violations, 0 files lost\n", unplugs, swaps);
}

// The bound is the documented limit (README: 32 per run), written out here and NOT taken from usbhs2.h, so a
// changed USBHS2_MAX_ATTACHES fails this test.
#define V4_ATTACH_BOUND 32
static void case_bound(void) {
    while (g_st.acquires < V4_ATTACH_BOUND) {
        if (mounted()) unplug_now(), poll_until_unmounted(2);
        if (g_port.present) unplug_now(), poll1();
        plug(g_imgA, 0x1111);
        if (!poll_until_mounted(3)) break;
    }
    CHECK(g_st.acquires == V4_ATTACH_BOUND && mounted(), "bound: %llu interfaces acquired", (unsigned long long)g_st.acquires);
    unplug_now();
    poll_until_unmounted(2);
    plug(g_imgB, 0x2222);
    for (int i = 0; i < 4; i++) poll1();
    CHECK(!mounted() && g_st.acquires == V4_ATTACH_BOUND, "bound: the %dth drive is not attached", V4_ATTACH_BOUND + 1);
    CHECK(g_st.binds == 2ull * V4_ATTACH_BOUND, "bound: %llu BindBuffers = 2 per interface", (unsigned long long)g_st.binds);
    CHECK(balanced("bound"), "bound: balanced");
    printf("hotplug bound: %d interfaces per run (%llu BindBuffers, one per endpoint object), the next drive is not "
           "attached\n", V4_ATTACH_BOUND, (unsigned long long)g_st.binds);
}

// ================================================================== one process per case group
static int g_setup_empty;    // the child starts with NO drive plugged in
static void child_setup(void) {
    work_img(g_imgA, sizeof(g_imgA), "fat32-mbr.img", "A");
    work_img(g_imgB, sizeof(g_imgB), "mbr-exfat.img", "B");
    if (!g_setup_empty) plug(g_imgA, 0x1111);
    CHECK(usbfs2_init(logfn, 0) == 0, "init");
    if (g_setup_empty) CHECK(usbfs2_mount() < 0 && !mounted(), "empty start: the first mount finds no drive");
    else CHECK(usbfs2_mount() > 0, "first mount");
}

static void child_finish(const char* what) {
    // exit: unmount + close the session; only now may the client session, its event and the root close
    g_exiting = 1;
    usbfs2_exit();
    CHECK(live(OT_CLIENT) == 0 && !g_root_open && live_h(H_STATE) == 0 && live(OT_IFACE) == 0 && live(OT_EP) == 0 &&
              live_h(H_TMEM) == 0 && live_h(H_EPEVT) == 0, "%s exit: everything closed", what);
    CHECK(g_dev_adds == g_dev_removes, "%s devoptab: %d adds, %d removes", what, g_dev_adds, g_dev_removes);
    CHECK(g_st.opens == 1, "%s: one usb:hs session per process (%llu)", what, (unsigned long long)g_st.opens);
    CHECK(g_st.acquires <= V4_ATTACH_BOUND, "%s: %llu interfaces", what, (unsigned long long)g_st.acquires);
    CHECK(g_violations == 0, "%s: %d violations (last: %s)", what, g_violations, g_last_violation);
    if (g_port.present) port_close_sim();
    char out[16384];
    const int fa = img_fsck(g_imgA, out, sizeof(out));
    CHECK(fa == 0 || (g_cut_child && fa == 1), "%s: fsck drive A at the end: %d\n%s", what, fa, out);
    const int fb = img_fsck(g_imgB, out, sizeof(out));
    CHECK(fb == 0 || (g_cut_child && fb == 1), "%s: fsck drive B at the end: %d\n%s", what, fb, out);
    printf("    %s: %llu unplugs, %llu interfaces, %llu BindBuffers, %llu transfers (%llu to a gone drive; 4-URB IN %llu, "
           "OUT %llu), %llu Close, violations %d, fsck A %d B %d\n", what, (unsigned long long)g_unplugs,
           (unsigned long long)g_st.acquires, (unsigned long long)g_st.binds, (unsigned long long)g_st.batches,
           (unsigned long long)g_st.batches_gone, (unsigned long long)g_multi_batches,
           (unsigned long long)g_out_multi_batches, (unsigned long long)g_st.closes, g_violations, fa, fb);
    unlink(g_imgA);
    unlink(g_imgB);
    if (g_imgC[0]) unlink(g_imgC);
}

static void swap_to(const char* img, u16 vid) {
    if (g_port.present) unplug_now();
    poll_until_unmounted(2);
    plug(img, vid);
    poll_until_mounted(3);
}

static int g_total_cases, g_total_fail, g_children;
static void child(const char* what, void (*fn)(int), int arg) {
    int pfd[2];
    if (pipe(pfd)) return;
    fflush(stdout);
    const pid_t pid = fork();
    if (pid == 0) {
        close(pfd[0]);
        child_setup();
        fn(arg);
        child_finish(what);
        const int v[2] = {g_cases, g_fail};
        if (write(pfd[1], v, sizeof(v)) != (ssize_t)sizeof(v)) _exit(3);
        close(pfd[1]);
        _exit(0);
    }
    close(pfd[1]);
    int v[2] = {0, 1}, st = 0;
    const ssize_t k = read(pfd[0], v, sizeof(v));
    close(pfd[0]);
    waitpid(pid, &st, 0);
    g_children++;
    if (k != (ssize_t)sizeof(v) || !WIFEXITED(st) || WEXITSTATUS(st)) {
        printf("FAIL child %s: exit status %d (read %zd)\n", what, st, k);
        g_total_fail++;
        return;
    }
    g_total_cases += v[0];
    g_total_fail += v[1];
}

static void grp_basic(int a) {
    (void)a;
    case_idle();
    case_rate();
    case_sameid();
    case_swap();
    case_badreply();
    case_stale();
}
static void grp_cut(int k) {
    g_cut_child = 1;
    const int kind = k / 3, form = k % 3;
    static const char* const names[] = {"copy SD->USB", "copy USB->SD", "move SD->USB", "move USB->SD"};
    const int exfat = (k & 1) != 0;
    char nm[64];
    snprintf(nm, sizeof(nm), "%s (%s)", names[kind], exfat ? "exFAT" : "FAT32");
    if (exfat) swap_to(g_imgB, 0x2222);
    case_cuts(kind, form, nm, exfat ? g_imgB : g_imgA);
}
// 4.3.0: an unplug AT a 4-URB batch (the 256 KiB-cluster drive; kind 2: move SD -> USB, the OUT batches; kind 3: move
// USB -> SD, the IN batches), in each form, at 6 points spread over the job's 4-URB batches. One process per point: the
// first bad batch switches 4-URB transfers off for the rest of the run (the re-run after the re-plug is single-URB).
#define WCUT_POINTS 6
static void big_cluster_drive(void);
static void grp_wcut(int k) {
    g_cut_child = 1;
    const int p = k % WCUT_POINTS, form = k / WCUT_POINTS % 3, kind = k / WCUT_POINTS / 3 ? 3 : 2, out = kind == 2;
    big_cluster_drive();
    int lost = 0;
    uint64_t total = 0;
    g_cut_multi = out ? 1 : 2;
    (void)cut_job(kind, 1u << 30, 0, g_imgC, &lost, &total);    // the uncut job: its number of 4-URB batches
    CHECK(total > 0, "wcut: the uncut job used 4-URB %s batches (%llu)", out ? "OUT" : "IN", (unsigned long long)total);
    const uint64_t h0 = g_unplug_multi_hits;
    const int torn = total ? cut_job(kind, 1 + (uint64_t)p * total / WCUT_POINTS, form, g_imgC, &lost, NULL) == 3 : 0;
    g_cut_multi = 0;
    CHECK(g_unplug_multi_hits == h0 + 1, "wcut: the unplug came at a 4-URB batch");
    CHECK(lost == 0, "wcut: %d files lost", lost);
    static const char* const fn[] = {"refused 0x525", "accepted, never completed", "accepted, error report"};
    printf("hotplug wcut move %s (exFAT 256 KiB clusters), unplug form '%s' at 4-URB %s batch %llu of %llu: job stopped, 0 "
           "device calls after it, balanced; re-plug, re-run finished (single-URB); no file lost or damaged%s\n",
           out ? "SD->USB" : "USB->SD", fn[form], out ? "OUT" : "IN", (unsigned long long)(1 + (uint64_t)p * total / WCUT_POINTS),
           (unsigned long long)total, torn ? "; torn entry" : "");
}
static void grp_fuzz(int seed) {
    g_cut_child = 1;
    g_seed = (unsigned)seed;
    case_fuzz(40);
}
// Start with no drive (4.0.2 bug: the unsignalled state event was "cleared", the reset failed 0xfa01 and
// the event was CLOSED, so no later plug was ever seen). The session and its state event must stay armed and idle.
static void grp_empty(int a) {
    (void)a;
    CHECK(live(OT_CLIENT) == 1 && g_root_open && live_h(H_STATE) == 1 && g_violations == 0,
          "empty start: root + client session open, the state event kept (%d open)", live_h(H_STATE));
    // the event never fires: idle, no busy loop (no Query, no transfer without an event)
    const uint64_t d0 = g_st.dispatches, q0 = g_st.queries;
    for (int i = 0; i < 20; i++) CHECK(poll1() == 0, "empty idle poll %d", i);
    CHECK(!mounted() && g_st.dispatches == d0 && g_st.queries == q0, "empty idle: 20 polls sent %llu IPC requests",
          (unsigned long long)(g_st.dispatches - d0));
    // plug -> attach at the next poll
    plug(g_imgA, 0x1111);
    CHECK(poll1() == 1 && mounted(), "empty start -> plug A: attached and mounted at the next poll");
    Usbfs2Drive d;
    usbfs2_drive(&d);
    CHECK(d.vid == 0x1111 && d.mounts == 1 && d.attaches == 1, "empty start: drive A (vid %04x mounts %u)", d.vid, d.mounts);
    // unplug -> plug B
    unplug_now();
    CHECK(poll1() == 1 && !mounted() && balanced("empty unplug"), "empty start -> plug -> unplug: unmounted, balanced");
    plug(g_imgB, 0x2222);
    CHECK(poll_until_mounted(2), "empty start -> plug -> unplug -> plug B: mounted");
    usbfs2_drive(&d);
    CHECK(d.vid == 0x2222 && d.mounts == 2, "empty start: drive B");
    printf("hotplug empty: start with no drive: session + state event armed, 20 idle polls send 0 IPC requests; plug -> "
           "mounted at the next poll; unplug -> plug another -> mounted\n");
}

// 4.2.0 reads: USB reads of 16 KiB units go through one 4-URB batch; a refused batch -> single-URB reads for the rest
// of the run (the job still succeeds); a bad batch (a short URB) -> the drive is marked dead, the job stops, after a
// re-plug the reads are single-URB only. Every copy is verified, so a wrong mapping would fail the job.
// a whole-disk exFAT drive with 256 KiB clusters (the KingSpec layout): FatFs reads whole clusters, so blk sees 16 KiB
// runs (the 512 B / 4 KiB clusters of the stock test images never give one)
static void big_cluster_drive(void) {
    snprintf(g_imgC, sizeof(g_imgC), "%s/hp-C-exfat256k.img", g_work);
    CHECK(mkfs_whole(g_imgC) == 0, "mkfs exFAT 256 KiB");
    g_whole_img = g_imgC;    // a whole-disk volume: its boot region starts at LBA 0 (no partition table to protect)
    swap_to(g_imgC, 0x3333);
    CHECK(mounted(), "the 256 KiB-cluster exFAT drive mounted");
}

static void grp_multi(int a) {
    (void)a;
    big_cluster_drive();
    char err[1024];
    CopyResult r;
    const char* s_sd[] = {"sdmc:/T"};
    const char* s_usb[] = {"ums0:/T"};
    sh("rm -rf '%s/T' '%s/back' && cp -r '%s/ref/T' '%s/T' && mkdir -p '%s/back'", g_sd, g_sd, g_sd, g_sd, g_sd);
    CHECK(copy_run(&g_fs, s_sd, 1, "ums0:/", NULL, NULL, elog, NULL, &r, err, sizeof(err)) == 0, "multi: setup %s", err);
    const uint64_t m0 = g_multi_batches;
    CHECK(copy_run(&g_fs, s_usb, 1, "sdmc:/back", NULL, NULL, elog, NULL, &r, err, sizeof(err)) == 0 &&
              sh("diff -r '%s/ref/T' '%s/back/T' > /dev/null", g_sd, g_sd) == 0, "multi: USB -> SD through 4-URB reads: %s", err);
    const uint64_t used = g_multi_batches - m0;
    CHECK(used > 0, "multi: 4-URB batches used (%llu)", (unsigned long long)used);
    // a refused batch: fallback for that read and the rest of the run, the job succeeds
    g_fake_refuse_multi = 1;
    sh("rm -rf '%s/back' && mkdir -p '%s/back'", g_sd, g_sd);
    CHECK(copy_run(&g_fs, s_usb, 1, "sdmc:/back", NULL, NULL, elog, NULL, &r, err, sizeof(err)) == 0 &&
              sh("diff -r '%s/ref/T' '%s/back/T' > /dev/null", g_sd, g_sd) == 0, "multi refused: the job finishes single-URB: %s", err);
    CHECK(g_multi_refused == 1, "multi refused: one refused batch, then no further 4-URB attempt (%llu)", (unsigned long long)g_multi_refused);
    g_fake_refuse_multi = 0;
    const uint64_t m1 = g_multi_batches;
    sh("rm -rf '%s/back' && mkdir -p '%s/back'", g_sd, g_sd);
    CHECK(copy_run(&g_fs, s_usb, 1, "sdmc:/back", NULL, NULL, elog, NULL, &r, err, sizeof(err)) == 0 && g_multi_batches == m1,
          "multi refused: the rest of the run stays single-URB");
    printf("hotplug multi: USB -> SD read through %llu 4-URB batches, tree identical; a refused batch -> single-URB for the "
           "rest of the run, job finished, no further 4-URB attempt\n", (unsigned long long)used);
}
static void grp_multibad(int a) {
    (void)a;
    big_cluster_drive();
    char err[1024];
    CopyResult r;
    const char* s_sd[] = {"sdmc:/T"};
    const char* s_usb[] = {"ums0:/T"};
    sh("rm -rf '%s/T' '%s/back' && cp -r '%s/ref/T' '%s/T' && mkdir -p '%s/back'", g_sd, g_sd, g_sd, g_sd, g_sd);
    CHECK(copy_run(&g_fs, s_sd, 1, "ums0:/", NULL, NULL, elog, NULL, &r, err, sizeof(err)) == 0, "multibad: setup %s", err);
    g_fake_short_urb = 2;    // URB 2 of every batch transfers 2048 bytes
    const int rc = copy_run(&g_fs, s_usb, 1, "sdmc:/back", NULL, NULL, elog, NULL, &r, err, sizeof(err));
    CHECK(rc < 0, "multibad: a bad 4-URB batch stops the job (%d)", rc);
    CHECK(poll_until_unmounted(2), "multibad: the drive is marked dead and unmounted");
    CHECK(sh("test -z \"$(find '%s/back' -name '*.ucpart')\"", g_sd) == 0, "multibad: no .ucpart left on SD");
    g_fake_short_urb = -1;
    const uint64_t m = g_multi_batches;
    unplug_now();
    poll1();
    plug(g_imgC, 0x3333);
    g_port.sim.wlo = 0;
    CHECK(poll_until_mounted(3), "multibad: re-plugged");
    sh("rm -rf '%s/back' && mkdir -p '%s/back'", g_sd, g_sd);
    CHECK(copy_run(&g_fs, s_usb, 1, "sdmc:/back", NULL, NULL, elog, NULL, &r, err, sizeof(err)) == 0 &&
              sh("diff -r '%s/ref/T' '%s/back/T' > /dev/null", g_sd, g_sd) == 0 && g_multi_batches == m,
          "multibad: after the re-plug the copy finishes with single-URB reads only: %s", err);
    printf("hotplug multibad: a short URB in a 4-URB batch -> job stopped, drive dead + unmounted, no partial file; after a "
           "re-plug the reads are single-URB only and the copy finishes\n");
}

// 4.2.2: the 4-URB send itself refuses a data phase whose CBW does not announce exactly 16 KiB (as usbmprobe's
// probe_check_read16). A READ(10) CBW of 8 KiB sent through the transport, then recv_data16: no 4-URB batch and no
// single-URB fallback reaches the server (0 IN transfers), the refusal is logged, 4-URB reads are off for the rest of
// the run and the read is a transport failure.
static void grp_multilen(int a) {
    (void)a;
    big_cluster_drive();
    BlkTransport t;
    uhs2_transport(&t);
    const uint32_t block = g_port.sim.block;
    uint8_t cbw[BOT_CBW_LEN];
    CHECK(block >= 512 && bot_build_read10(cbw, 0x4242, 0, (uint16_t)(0x2000 / block), block) == BOT_OK,
          "multilen: an 8 KiB READ(10) CBW built (block %u)", block);
    CHECK(t.multi_ok(t.ctx) == 1 && t.send_cbw(t.ctx, cbw, block) == 0, "multilen: 4-URB reads on, the 8 KiB CBW sent");
    const uint64_t m0 = g_multi_batches, r0 = g_multi_refused, b0 = g_st.batches;
    g_log0[0] = 0;
    const uint8_t* d = NULL;
    uint32_t got = 0;
    const int rc = t.recv_data16(t.ctx, BOT_MAX_READ, &d, &got);
    CHECK(g_multi_batches == m0 && g_multi_refused == r0 && g_st.batches == b0, "multilen: nothing sent for an 8 KiB CBW (%llu "
          "4-URB batches, %llu refused, %llu transfers)", (unsigned long long)(g_multi_batches - m0),
          (unsigned long long)(g_multi_refused - r0), (unsigned long long)(g_st.batches - b0));
    CHECK(strstr(g_log0, "4-URB batch refused: the CBW announces 8192 bytes, not 16384") != NULL, "multilen: the refusal logged:\n%s",
          g_log0);
    CHECK(t.multi_ok(t.ctx) == 0, "multilen: 4-URB reads off for the rest of the run");
    CHECK(rc != 0 && got == 0, "multilen: the read is a transport failure (rc %d, got %u)", rc, got);
    printf("hotplug multilen: an 8 KiB READ(10) CBW -> recv_data16 sends nothing (4-URB batch refused + logged, no "
           "single-URB fallback), 4-URB reads off, transport failure (rc %d)\n", rc);
}

// 4.3.0 writes: SD -> USB writes of whole 16 KiB units go through one 4-URB OUT batch (every copy is verified, and the
// USB copy is read back and compared: a wrong mapping or a lost URB would show); a batch the server refuses ->
// that unit's data-out as four 4 KiB pieces and single-URB writes for the rest of the run, the job finishes.
static void grp_wmulti(int a) {
    (void)a;
    big_cluster_drive();
    char err[1024];
    CopyResult r;
    const char* s_sd[] = {"sdmc:/T"};
    const char* s_usb[] = {"ums0:/T"};
    sh("rm -rf '%s/T' '%s/back' && cp -r '%s/ref/T' '%s/T' && mkdir -p '%s/back'", g_sd, g_sd, g_sd, g_sd, g_sd);
    const uint64_t m0 = g_out_multi_batches;
    CHECK(copy_run(&g_fs, s_sd, 1, "ums0:/", NULL, NULL, elog, NULL, &r, err, sizeof(err)) == 0, "wmulti: SD -> USB: %s", err);
    const uint64_t used = g_out_multi_batches - m0;
    CHECK(used > 0 && g_out_multi_refused == 0, "wmulti: 4-URB OUT batches used (%llu)", (unsigned long long)used);
    CHECK(copy_run(&g_fs, s_usb, 1, "sdmc:/back", NULL, NULL, elog, NULL, &r, err, sizeof(err)) == 0 &&
              sh("diff -r '%s/ref/T' '%s/back/T' > /dev/null", g_sd, g_sd) == 0, "wmulti: the USB copy reads back identical: %s", err);
    // a refused batch: that unit as four pieces, the rest of the run single-URB, the job succeeds
    g_fake_refuse_wmulti = 1;
    (void)delete_tree(&g_fs, s_usb, 1, elog, NULL, err, sizeof(err));
    CHECK(copy_run(&g_fs, s_sd, 1, "ums0:/", NULL, NULL, elog, NULL, &r, err, sizeof(err)) == 0, "wmulti refused: the job "
          "finishes single-URB: %s", err);
    CHECK(g_out_multi_refused == 1, "wmulti refused: one refused batch, then no further 4-URB write attempt (%llu)",
          (unsigned long long)g_out_multi_refused);
    g_fake_refuse_wmulti = 0;
    const uint64_t m1 = g_out_multi_batches;
    (void)delete_tree(&g_fs, s_usb, 1, elog, NULL, err, sizeof(err));
    sh("rm -rf '%s/back' && mkdir -p '%s/back'", g_sd, g_sd);
    CHECK(copy_run(&g_fs, s_sd, 1, "ums0:/", NULL, NULL, elog, NULL, &r, err, sizeof(err)) == 0 && g_out_multi_batches == m1 &&
              copy_run(&g_fs, s_usb, 1, "sdmc:/back", NULL, NULL, elog, NULL, &r, err, sizeof(err)) == 0 &&
              sh("diff -r '%s/ref/T' '%s/back/T' > /dev/null", g_sd, g_sd) == 0,
          "wmulti refused: the rest of the run stays single-URB, the copy reads back identical: %s", err);
    printf("hotplug wmulti: SD -> USB written through %llu 4-URB OUT batches, read back identical; a refused batch -> its "
           "four pieces + single-URB writes for the rest of the run, job finished, no further 4-URB write\n",
           (unsigned long long)used);
}
// A bad 4-URB OUT batch (a = 0: URB 2 reports 2048 bytes, 1: two reports name one address, 2: URB 3 reports a failed
// result) inside a MOVE SD -> USB: the job stops, the drive is marked dead and unmounted, every source is kept (each
// non-empty folder but the top one holds a file of 16 KiB or more, and the top one is flushed last: no folder was
// committed); after a re-plug the move finishes with single-URB writes only and the USB copy reads back identical.
static void grp_wmultibad(int a) {
    big_cluster_drive();
    char err[1024];
    CopyResult r;
    const char* s_sd[] = {"sdmc:/T"};
    const char* s_usb[] = {"ums0:/T"};
    sh("rm -rf '%s/T' '%s/back' && cp -r '%s/ref/T' '%s/T' && mkdir -p '%s/back'", g_sd, g_sd, g_sd, g_sd, g_sd);
    static const char* const kind[] = {"a short OUT URB", "a duplicated report address", "a failed URB result"};
    if (a == 0) g_fake_short_out_urb = 2;
    if (a == 1) g_fake_dup_out_addr = 1;
    if (a == 2) g_fake_bad_out_result = 1;
    const int rc = move_run(&g_fs, s_sd, 1, "ums0:/", NULL, NULL, elog, NULL, &r, err, sizeof(err));
    g_fake_short_out_urb = -1, g_fake_dup_out_addr = 0, g_fake_bad_out_result = 0;
    CHECK(rc < 0 && g_out_multi_batches >= 1, "wmultibad %s: the move stops (%d, %llu batches)", kind[a], rc,
          (unsigned long long)g_out_multi_batches);
    CHECK(poll_until_unmounted(2), "wmultibad %s: the drive is marked dead and unmounted", kind[a]);
    CHECK(r.moved == 0 && sh("diff -r '%s/ref/T' '%s/T' > /dev/null", g_sd, g_sd) == 0, "wmultibad %s: every source kept "
          "(moved %llu)", kind[a], (unsigned long long)r.moved);
    const uint64_t m = g_out_multi_batches;
    unplug_now();
    poll1();
    plug(g_imgC, 0x3333);
    g_port.sim.wlo = 0;
    CHECK(poll_until_mounted(3), "wmultibad: re-plugged");
    CHECK(move_run(&g_fs, s_sd, 1, "ums0:/", NULL, NULL, elog, NULL, &r, err, sizeof(err)) == 0 && g_out_multi_batches == m &&
              sh("test ! -e '%s/T'", g_sd) == 0 &&
              copy_run(&g_fs, s_usb, 1, "sdmc:/back", NULL, NULL, elog, NULL, &r, err, sizeof(err)) == 0 &&
              sh("diff -r '%s/ref/T' '%s/back/T' > /dev/null", g_sd, g_sd) == 0,
          "wmultibad %s: after the re-plug the move finishes with single-URB writes only, read back identical: %s", kind[a], err);
    printf("hotplug wmultibad: %s in a 4-URB OUT batch -> move stopped, drive dead + unmounted, every source kept; after a "
           "re-plug the move finishes single-URB, read back identical\n", kind[a]);
}
// The 4-URB data-out is sent only right after a 16 KiB WRITE(10) CBW: after a WRITE(10) CBW of 8 KiB, send_data16
// sends nothing (0 transfers) and is a transport failure.
static void grp_wmultilen(int a) {
    (void)a;
    big_cluster_drive();
    BlkTransport t;
    uhs2_transport(&t);
    const uint32_t block = g_port.sim.block;
    uint8_t cbw[BOT_CBW_LEN];
    static uint8_t buf[BOT_MAX_WRITE];
    CHECK(block >= 512 && bot_build_write10(cbw, 0x4243, 4096, (uint16_t)(0x2000 / block), block) == BOT_OK,
          "wmultilen: an 8 KiB WRITE(10) CBW built (block %u)", block);
    CHECK(t.wmulti_ok(t.ctx) == 1 && t.send_cbw(t.ctx, cbw, block) == 0, "wmultilen: 4-URB writes on, the 8 KiB CBW sent");
    const uint64_t b0 = g_st.batches, m0 = g_out_multi_batches;
    const int rc = t.send_data16(t.ctx, buf, BOT_MAX_WRITE);
    CHECK(rc != 0 && g_st.batches == b0 && g_out_multi_batches == m0, "wmultilen: nothing sent for an 8 KiB CBW (rc %d, %llu "
          "transfers)", rc, (unsigned long long)(g_st.batches - b0));
    printf("hotplug wmultilen: an 8 KiB WRITE(10) CBW -> send_data16 sends nothing, transport failure (rc %d)\n", rc);
}

static void grp_bound(int a) {
    (void)a;
    case_bound();
}

int main(int argc, char** argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    g_images = argc > 1 ? argv[1] : "usbfs2rw/test/images";
    g_work = argc > 2 ? argv[2] : "build/host/work";
    if (sh("mkdir -p '%s' && rm -rf '%s/hsd' && mkdir -p '%s/hsd'", g_work, g_work, g_work)) return 2;
    char abs[900];
    if (!realpath(g_work, abs)) return 2;
    snprintf(g_sd, sizeof(g_sd), "%s/hsd", abs);
    make_ref();
    (void)sim_transport;
    child("basic", grp_basic, 0);
    for (int k = 0; k < 12; k++) child("cut", grp_cut, k);
    for (int i = 0; i < 4; i++) child("fuzz", grp_fuzz, 1000 + 77 * i);
    child("bound", grp_bound, 0);
    child("multi", grp_multi, 0);
    child("multibad", grp_multibad, 0);
    child("multilen", grp_multilen, 0);
    child("wmulti", grp_wmulti, 0);
    for (int k = 0; k < 3; k++) child("wmultibad", grp_wmultibad, k);
    child("wmultilen", grp_wmultilen, 0);
    for (int k = 0; k < 2 * 3 * WCUT_POINTS; k++) child("wcut", grp_wcut, k);
    g_setup_empty = 1;
    child("empty", grp_empty, 0);
    g_setup_empty = 0;
    sh("rm -rf '%s'", g_sd);
    if (g_total_fail) {
        printf("hotplug_test: FAILED %d of %d cases (%d processes)\n", g_total_fail, g_total_cases, g_children);
        return 1;
    }
    printf("hotplug_test: PASS %d cases in %d processes, every fsck at the end clean (cut children: clean or only lost "
           "clusters)\n", g_total_cases, g_children);
    return 0;
}
