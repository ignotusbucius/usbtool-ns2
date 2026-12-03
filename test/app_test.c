// usbcopy host test (ASan + UBSan): source/copy.c + source/paths.c (the console build's engine and path policy, unchanged)
// over an FsOps mux: "sdmc:/" = a scratch directory of the build machine, "umsN:/" = usbfs2rw's vfs over the simulated
// USB drive of usbfs2rw/test/sim.h (work copies of the usbfs2rw/test/mkimages.sh images). Cases:
//   paths   the path policy (allowed roots, components, protected SD folders, join/parent/base, FAT names)
//   tree    copy a tree SD -> USB and back USB -> SD on FAT32 / exFAT, 512 B and 4 KiB sectors, MBR and GPT; byte
//           equality (diff -r of the round trip), a second copy skips everything and sends no WRITE(10), fsck clean,
//           remount, delete the tree, fsck clean
//   refuse  same folder, folder into itself, protected destination, paths outside sdmc:/ + umsN:/, names FAT cannot
//           hold, FAT 4 GiB limit, not enough free space: refused before anything is written (no WRITE(10))
//   cut     the drive dies mid-copy (at several WRITE(10)s): the job stops, nothing more is sent, the partial file is a
//           ".ucpart" and never gets the final name; fsck clean or only cut-benign; the original files intact; after a
//           re-plug the same job finishes (the stale .ucpart is replaced) and verifies
//   faults  medium error on a WRITE(10) (job stops, no further WRITE(10), the .ucpart left alone), a lying drive (read
//           back differs: VERIFY FAILED, the .ucpart removed), a read error on the USB source (the SD .ucpart removed),
//           cancel (the .ucpart removed)
//   delete  delete_tree / make_folder, protected and root refusals
//   defer   4.2.1: a failed job-buffer malloc leaves per-file flushing on; a cancelled deferred move deletes no source
//           and flushes the copied files once
// Usage: build/host/app_test <usbfs2rw/test/images> <scratch directory>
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
#include "copy.h"
#include "paths.h"
#include "bot.h"
#include "blk.h"
#include "vfs.h"
#include "mountset.h"
#include "ulog.h"
#include "sim.h"
#include "shatest.h"
#include "sha256.h"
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

static const char* g_images;
static const char* g_work;
static void logfn(int level, const char* line) {
    if (level == 0 && getenv("USBCOPY_VERBOSE")) printf("    | %s\n", line);
}
static void elog(void* ctx, const char* line) {
    (void)ctx;
    if (getenv("USBCOPY_VERBOSE")) printf("    | engine: %s\n", line);
}

// ------------------------------------------------------------------ the mux
typedef struct {
    char sd[1024];       // host directory standing for sdmc:/
    Blk* blk;            // the USB drive
    uint64_t sd_free;    // 0 = the host's own free space
} Mux;

typedef struct {
    int usb;
    int fd;
    VfsFile* vf;
} H;
typedef struct {
    int usb;
    DIR* d;
    VfsDir* vd;
} D;

static int host_path(Mux* m, const char* p, char* out, size_t n) {
    if (path_root(p) != ROOT_SD) return -EPERM;
    snprintf(out, n, "%s/%s", m->sd, p + 6);
    return 0;
}
static int usb_vol(const char* p) {
    const int r = path_root(p);
    return (r >= 0 && r <= 7) ? r : -1;
}
static int nerr(void) { return errno ? -errno : -EIO; }

static int m_stat(void* c, const char* p, int* is_dir, uint64_t* size) {
    Mux* m = c;
    struct stat st;
    char hp[2048];
    if (usb_vol(p) >= 0) {
        const int rc = vfs_stat(usb_vol(p), p, &st);
        if (rc) return rc;
    } else {
        if (host_path(m, p, hp, sizeof(hp))) return -EPERM;
        if (stat(hp, &st)) return nerr();
    }
    *is_dir = S_ISDIR(st.st_mode) ? 1 : 0;
    *size = *is_dir ? 0 : (uint64_t)st.st_size;
    return 0;
}
static int m_mkdir(void* c, const char* p) {
    char hp[2048];
    if (usb_vol(p) >= 0) return vfs_mkdir(usb_vol(p), p);
    if (host_path(c, p, hp, sizeof(hp))) return -EPERM;
    return mkdir(hp, 0755) ? nerr() : 0;
}
static int m_unlink(void* c, const char* p) {
    char hp[2048];
    if (usb_vol(p) >= 0) return vfs_unlink(usb_vol(p), p);
    if (host_path(c, p, hp, sizeof(hp))) return -EPERM;
    return unlink(hp) ? nerr() : 0;
}
static int m_rmdir(void* c, const char* p) {
    char hp[2048];
    if (usb_vol(p) >= 0) return vfs_rmdir(usb_vol(p), p);
    if (host_path(c, p, hp, sizeof(hp))) return -EPERM;
    return rmdir(hp) ? nerr() : 0;
}
static int m_rename(void* c, const char* a, const char* b) {
    char ha[2048], hb[2048];
    if (usb_vol(a) >= 0) return vfs_rename(usb_vol(a), a, usb_vol(b), b);
    if (host_path(c, a, ha, sizeof(ha)) || host_path(c, b, hb, sizeof(hb))) return -EPERM;
    if (!access(hb, F_OK)) return -EEXIST;    // fsdev: rename never replaces
    return rename(ha, hb) ? nerr() : 0;
}
static int m_open(void* c, const char* p, void** h, int flags) {
    H* x = calloc(1, sizeof(H));
    char hp[2048];
    if (usb_vol(p) >= 0) {
        x->usb = 1;
        x->vf = calloc(1, vfs_file_size());
        const int rc = vfs_open(x->vf, usb_vol(p), p, flags);
        if (rc) return free(x->vf), free(x), rc;
    } else {
        if (host_path(c, p, hp, sizeof(hp))) return free(x), -EPERM;
        x->fd = open(hp, flags, 0644);
        if (x->fd < 0) return free(x), nerr();
    }
    *h = x;
    return 0;
}
static int m_open_read(void* c, const char* p, void** h) { return m_open(c, p, h, O_RDONLY); }
static int m_create(void* c, const char* p, void** h) { return m_open(c, p, h, O_WRONLY | O_CREAT | O_EXCL); }
static long long m_read(void* c, void* h, void* buf, size_t n) {
    (void)c;
    H* x = h;
    if (x->usb) return vfs_read(x->vf, buf, n);
    const ssize_t r = read(x->fd, buf, n);
    return r < 0 ? nerr() : r;
}
static long long m_write(void* c, void* h, const void* buf, size_t n) {
    (void)c;
    H* x = h;
    if (x->usb) return vfs_write(x->vf, buf, n);
    const ssize_t r = write(x->fd, buf, n);
    return r < 0 ? nerr() : r;
}
static int m_fsync(void* c, void* h) {
    (void)c;
    H* x = h;
    return x->usb ? vfs_fsync(x->vf) : (fsync(x->fd) ? nerr() : 0);
}
static int m_close(void* c, void* h) {
    (void)c;
    H* x = h;
    int rc;
    if (x->usb) rc = vfs_close(x->vf), free(x->vf);
    else rc = close(x->fd) ? nerr() : 0;
    free(x);
    return rc;
}
static int m_opendir(void* c, const char* p, void** d) {
    D* x = calloc(1, sizeof(D));
    char hp[2048];
    if (usb_vol(p) >= 0) {
        x->usb = 1;
        x->vd = calloc(1, vfs_dir_size());
        const int rc = vfs_opendir(x->vd, usb_vol(p), p);
        if (rc) return free(x->vd), free(x), rc;
    } else {
        if (host_path(c, p, hp, sizeof(hp))) return free(x), -EPERM;
        if (!(x->d = opendir(hp))) return free(x), nerr();
    }
    *d = x;
    return 0;
}
static int m_readdir(void* c, void* d, char* name, size_t n) {
    (void)c;
    D* x = d;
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
    D* x = d;
    if (x->usb) vfs_closedir(x->vd), free(x->vd);
    else closedir(x->d);
    free(x);
    return 0;
}
static int m_space(void* c, const char* p, uint64_t* fb, uint32_t* cl) {
    Mux* m = c;
    struct statvfs sv;
    if (usb_vol(p) >= 0) {
        const int rc = vfs_statvfs(usb_vol(p), &sv);
        if (rc) return rc;
        *fb = (uint64_t)sv.f_bavail * sv.f_frsize;
        *cl = copy_alloc_unit(usb_vol(p), sv.f_frsize);
        return 0;
    }
    char hp[2048];
    host_path(m, "sdmc:/", hp, sizeof(hp));
    if (statvfs(hp, &sv)) return nerr();
    *fb = m->sd_free ? m->sd_free : (uint64_t)sv.f_bavail * sv.f_frsize;
    *cl = copy_alloc_unit(ROOT_SD, 1);    // as libounce fsdev: f_bsize = f_frsize = 1 on the SD card
    return 0;
}
static uint64_t m_max_file(void* c, const char* p) {
    (void)c;
    VfsInfo vi;
    if (usb_vol(p) < 0) return UINT64_MAX;
    if (vfs_info(usb_vol(p), &vi)) return 0;
    return vi.fstype == VFS_FS_EXFAT ? UINT64_MAX : 0xFFFFFFFFull;
}
static int m_drive_ok(void* c, const char* p) {
    Mux* m = c;
    if (usb_vol(p) < 0) return 0;
    if (!m->blk || m->blk->dead) return -ENODEV;
    return m->blk->write_failed ? -EIO : 0;
}
static int g_drops;
static void m_drop(void* c, const char* p) {
    Mux* m = c;
    if (usb_vol(p) >= 0 && m->blk) blk_drop_cache(m->blk), g_drops++;
}

static int m_same(void* c, const char* a, const char* b) {
    (void)c;
    uint64_t x = 0, y = 0;
    if (usb_vol(a) < 0 || usb_vol(a) != usb_vol(b)) return 0;
    if (vfs_first_cluster(usb_vol(a), a, &x) || vfs_first_cluster(usb_vol(b), b, &y)) return 0;
    return x && x == y;
}

static int m_resolve(void* c, const char* keep, const char* part) {
    (void)c;
    if (usb_vol(keep) < 0 || usb_vol(keep) != usb_vol(part)) return -EPERM;
    return vfs_detach_twin(usb_vol(keep), keep, part);
}

static int g_flush_calls;    // 4.2.1 test: every fs->flush of a USB path
static int m_flush(void* c, const char* p) {
    Mux* m = c;
    if (usb_vol(p) < 0) return 0;
    g_flush_calls++;
    if (!m->blk || m->blk->dead) return -ENODEV;
    if (blk_sync(m->blk) != BLK_OK || m->blk->write_failed) return -EIO;
    return m->blk->sync_unsupported ? -EOPNOTSUPP : 0;
}

#include <time.h>
static uint64_t m_now(void* c) {
    (void)c;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static int g_defer_on;       // 4.2.1 test: the deferral state the job left behind
static void m_defer(void* c, const char* p, int on) {
    (void)c;
    if (usb_vol(p) >= 0) diskio_defer_sync(on), g_defer_on = on;
}

static Mux g_mux;
static const FsOps g_fs = {.stat = m_stat, .mkdir = m_mkdir, .unlink = m_unlink, .rmdir = m_rmdir, .rename = m_rename,
                           .open_read = m_open_read, .create_excl = m_create, .read = m_read, .write = m_write,
                           .fsync = m_fsync, .close = m_close, .opendir = m_opendir, .readdir = m_readdir,
                           .closedir = m_closedir, .space = m_space, .max_file = m_max_file, .drive_ok = m_drive_ok,
                           .drop_cache = m_drop, .same_data = m_same,
                           .resolve_twin = m_resolve, .flush = m_flush, .defer_sync = m_defer, .now_ns = m_now, .ctx = &g_mux};

// ------------------------------------------------------------------ helpers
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

// The source tree on the "SD card": nested folders, edge sizes, a 1.5 MiB and (big) a 5 MiB file, UTF-8 and long names,
// a folder with 60 entries. Returns the number of files.
static int make_tree(const char* root, int big) {
    char p[2048];
    sh("rm -rf '%s' && mkdir -p '%s/Sub A/Deeper/Deepest' '%s/Many' '%s/Empty dir'", root, root, root, root);
    static const size_t sizes[] = {0, 1, 511, 512, 4095, 4096, 4097, 65536, 65537, 1572864 + 5};
    int n = 0;
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        snprintf(p, sizeof(p), "%s/%s/file %zu.bin", root, i % 3 == 0 ? "Sub A" : i % 3 == 1 ? "Sub A/Deeper" : ".", i);
        wfile(p, sizes[i], (uint32_t)i), n++;
    }
    snprintf(p, sizeof(p), "%s/Sub A/Deeper/Deepest/Ünïcødé ñame – long file name with spaces.txt", root);
    wfile(p, 777, 99), n++;
    for (int i = 0; i < 60; i++) {
        snprintf(p, sizeof(p), "%s/Many/entry %02d with a reasonably long name.dat", root, i);
        wfile(p, (size_t)(i * 53), (uint32_t)(200 + i)), n++;
    }
    if (big) {
        snprintf(p, sizeof(p), "%s/big video.mkv", root);
        wfile(p, (5u << 20) + 4097, 7), n++;
    }
    return n;
}

static uint8_t g_cache[BLK_LINES * BLK_LINE_BYTES];

typedef struct {
    const char* name;
    uint32_t block;
    int vol;
} Img;

typedef struct {
    char img[1024];
    Sim s;
    Blk b;
    MountSet m;
    BlkTransport t;
    PartEntry pe;
    int exfat;
} Drive;

static int g_write16;    // 4.3.0: the simulated transport offers 16 KiB WRITE(10)s (the second pass of the cut tests)
static uint64_t g_w16, g_w16_unaligned, g_w16_violations;
static char g_bigdir[1100];    // 4.3.0: the big-cluster images ("big-*") this test makes (16 KiB WRITE(10)s need clusters >= 16 KiB)
static int drive_up(Drive* d, const Img* im, int fresh) {
    if (fresh) {
        snprintf(d->img, sizeof(d->img), "%s/%s", g_work, im->name);
        if (sh("rm -f '%s' && cp --sparse=always '%s/%s' '%s' && chmod u+w '%s'", d->img,
               strncmp(im->name, "big-", 4) ? g_images : g_bigdir, im->name, d->img, d->img))
            return -1;
    }
    if (sim_open(&d->s, d->img, im->block, 1)) return -1;
    d->s.write16 = g_write16;
    if (g_write16) d->s.max_data = 0x4000;    // the device takes a 16 KiB data phase
    d->t = sim_transport(&d->s);
    if (blk_init(&d->b, &d->t, g_cache) != BLK_OK || ms_mount(&d->m, &d->b) <= im->vol) return -1;
    d->pe = d->m.parts[d->m.vol[im->vol].part];
    d->exfat = d->m.vol[im->vol].fstype == VFS_FS_EXFAT;
    d->s.wlo = d->pe.start, d->s.whi = d->pe.start + d->pe.count;
    g_mux.blk = &d->b;
    return 0;
}

static void drive_down(Drive* d) {
    g_w16 += d->s.w16, g_w16_unaligned += d->s.w16_unaligned;
    if (g_write16) g_w16_violations += (uint64_t)d->s.violations;
    d->s.w16 = d->s.w16_unaligned = 0;
    ms_unmount(&d->m);
    if (!d->b.dead) blk_sync(&d->b);
    g_mux.blk = NULL;
    sim_close(&d->s);
}

static int drive_fsck(Drive* d, const Img* im, char* out, size_t n) {
    char scratch[1200];
    snprintf(scratch, sizeof(scratch), "%s.fsck", d->img);
    const int r = fsck_part(d->img, d->pe.start, d->pe.count, im->block, d->exfat, 0, scratch, out, n);
    unlink(scratch);
    return r;
}

static int usb_exists(int vol, const char* p) {
    struct stat st;
    char q[PATH_LIMIT];
    snprintf(q, sizeof(q), "ums%d:%s", vol, p);
    return vfs_stat(vol, q, &st) == 0;
}

// Number of "*.ucpart" files under a USB folder (recursive).
static int usb_parts(int vol, const char* dir) {
    VfsDir* vd = calloc(1, vfs_dir_size());
    int n = 0;
    if (vfs_opendir(vd, vol, dir) == 0) {
        char name[256];
        struct stat st;
        while (vfs_readdir(vd, name, sizeof(name), &st) == 0) {
            char p[PATH_LIMIT];
            if (path_join(p, sizeof(p), dir, name)) continue;
            if (S_ISDIR(st.st_mode)) n += usb_parts(vol, p);
            else n += strstr(name, COPY_PART_SUFFIX) != NULL;
        }
        vfs_closedir(vd);
    }
    free(vd);
    return n;
}

static int vwrite_usb(const char* p, const char* data, size_t n) {
    VfsFile* f = calloc(1, vfs_file_size());
    int rc = vfs_open(f, usb_vol(p), p, O_WRONLY | O_CREAT | O_EXCL);
    if (!rc) rc = vfs_write(f, data, n) == (long long)n ? 0 : -EIO, rc = vfs_close(f) ? -EIO : rc;
    free(f);
    return rc;
}

static long long usb_size(int vol, const char* p) {
    struct stat st;
    return vfs_stat(vol, p, &st) ? -1 : (long long)st.st_size;
}

// ------------------------------------------------------------------ sha256 self-test (4.1.1)
static void sw_init(void* c) { sha256_soft_init((Sha256Soft*)c); }
static void sw_update(void* c, const void* d, size_t n) { sha256_soft_update((Sha256Soft*)c, d, n); }
static void sw_hex(void* c, char out[65]) { sha256_soft_hex((Sha256Soft*)c, out); }
static int g_fault;    // 1: drop the last byte of every update of 64+ bytes; 2: flip one input bit; 3: constant digest
static void bad_update(void* c, const void* d, size_t n) {
    uint8_t tmp[8192];
    if (g_fault == 1 && n >= 64) n--;
    if (g_fault == 2 && n > 0 && n <= sizeof(tmp)) {
        memcpy(tmp, d, n), tmp[n / 2] ^= 0x10;
        d = tmp;
    }
    sha256_soft_update((Sha256Soft*)c, d, n);
}
static void bad_hex(void* c, char out[65]) {
    sha256_soft_hex((Sha256Soft*)c, out);
    if (g_fault == 3) snprintf(out, 65, "%064d", 0);
}
static void test_shatest(void) {
    const ShaImpl sw = {sizeof(Sha256Soft), sw_init, sw_update, sw_hex};
    const ShaImpl bad = {sizeof(Sha256Soft), sw_init, bad_update, bad_hex};
    CHECK(sha_selftest(&sw) == 0, "the software SHA-256 passes the self-test");
    int caught = 0;
    for (g_fault = 1; g_fault <= 3; g_fault++) {
        const int r = sha_selftest(&bad);
        caught += r != 0;
        CHECK(r != 0, "a faulty SHA-256 (fault %d) fails the self-test", g_fault);
    }
    g_fault = 0;
    CHECK(sha_selftest(NULL) != 0, "no implementation: failed");
    printf("shatest: the software SHA-256 passes; %d of 3 injected faults (byte dropped, bit flipped, constant digest) caught\n", caught);
}

// ------------------------------------------------------------------ paths
static void test_paths(void) {
    CHECK(path_allowed("sdmc:/") && path_allowed("ums0:/") && path_allowed("ums7:/a b/c.txt"), "allowed roots");
    static const char* bad[] = {"", "sdmc:", "sdmc:x", "ums8:/", "umsA:/", "bis:/x", "save:/x", "/etc/passwd", "user:/",
                                "sdmc:/a//b", "sdmc:/a/", "sdmc:/../x", "sdmc:/a/../b", "sdmc:/./x", "sdmc:/a:b",
                                "sdmc:/a\\b", "sdmc:/a\nb", "SDMC:/x", "ums0:/x/..", "sdmc://x", NULL};
    for (int i = 0; bad[i]; i++) CHECK(!path_allowed(bad[i]), "allowed: %s", bad[i]);
    char longp[PATH_LIMIT + 10];
    memset(longp, 'a', sizeof(longp));
    memcpy(longp, "sdmc:/", 6), longp[PATH_LIMIT] = 0;
    CHECK(!path_allowed(longp), "too long");
    CHECK(!path_writable("sdmc:/") && !path_writable("ums0:/"), "roots not writable");
    static const char* prot[] = {"sdmc:/Nintendo", "sdmc:/nintendo/Contents/x", "sdmc:/NINTENDO", "sdmc:/kaihen",
                                 "sdmc:/kaihen/plugins/ftpd.nso", "sdmc:/KaiHen/x", "sdmc:/switch/usbcopy",
                                 "sdmc:/switch/usbcopy/usbcopy.log", "sdmc:/switch/usbtool", "sdmc:/switch/usbtool/usbtool.log",
                                 "sdmc:/switch/USBTool/x", NULL};
    for (int i = 0; prot[i]; i++) CHECK(!path_writable(prot[i]) && path_allowed(prot[i]), "protected: %s", prot[i]);
    CHECK(!path_writable("sdmc:/hbmenu.nro") && !path_writable("sdmc:/HBMENU.NRO") && !path_writable("sdmc:/switch/ounceshell.nro") &&
              !path_writable("sdmc:/switch/ftpd-allow.nro") && !path_writable("sdmc:/switch/usbcopy.nro") &&
              !path_writable("sdmc:/switch/usbtool.nro") && !path_writable("sdmc:/switch/UsbTool.NRO") && path_writable("sdmc:/switch/other.nro") && path_writable("sdmc:/hbmenu.nro.bak"), "launcher NROs protected");
    CHECK(path_writable("sdmc:/Nintendo2") && path_writable("sdmc:/kaihenx") && path_writable("sdmc:/switch/x") &&
              path_writable("ums0:/Nintendo"), "only the protected folders themselves");
    char o[PATH_LIMIT];
    CHECK(path_join(o, sizeof(o), "sdmc:/", "a") == 0 && !strcmp(o, "sdmc:/a"), "join root");
    CHECK(path_join(o, sizeof(o), "ums1:/a", "b c") == 0 && !strcmp(o, "ums1:/a/b c"), "join");
    CHECK(path_join(o, sizeof(o), "ums1:/a", "..") != 0 && path_join(o, sizeof(o), "ums1:/a", "x/y") != 0 &&
              path_join(o, sizeof(o), "bis:/a", "x") != 0, "join refusals");
    CHECK(path_parent(o, sizeof(o), "ums1:/a/b") == 0 && !strcmp(o, "ums1:/a"), "parent");
    CHECK(path_parent(o, sizeof(o), "ums1:/a") == 0 && !strcmp(o, "ums1:/"), "parent to root");
    CHECK(path_parent(o, sizeof(o), "ums1:/") == 0 && !strcmp(o, "ums1:/"), "parent of root");
    CHECK(!strcmp(path_base("sdmc:/a/b.txt"), "b.txt") && !strcmp(path_base("sdmc:/"), ""), "base");
    CHECK(path_within("ums0:/a", "ums0:/a/b") && path_within("ums0:/a", "ums0:/a") && !path_within("ums0:/a", "ums0:/ab") &&
              path_within("ums0:/", "ums0:/x") && !path_within("ums0:/a/b", "ums0:/a"), "within");
    CHECK(name_ok("a.txt") && name_ok("Ünïcødé ñame") && !name_ok("a?b") && !name_ok("a:b") && !name_ok("a*") &&
              !name_ok("x.") && !name_ok("x ") && !name_ok("..") && !name_ok("") && !name_ok("a\"b") && !name_ok("a|b"),
          "names");
    // FAT 8.3 short-name aliases on the SD card (NINTEN~1 can name sdmc:/Nintendo): never writable there
    CHECK(!path_writable("sdmc:/NINTEN~1") && !path_writable("sdmc:/ninten~1/x") && !path_writable("sdmc:/switch/USBCOP~1.NRO") &&
              !path_writable("sdmc:/a~1") && !path_writable("sdmc:/x/KAIHEN~2/y") && !path_deletable("sdmc:/SWITCH~1") &&
              path_writable("sdmc:/abcdefg~1") && path_writable("sdmc:/a~b") && path_writable("sdmc:/~1") &&
              path_writable("sdmc:/a.b~1") && path_writable("ums0:/NINTEN~1") && path_allowed("sdmc:/NINTEN~1"),
          "8.3 short-name aliases on SD");
    printf("paths: policy cases ok (incl. SD 8.3 short-name aliases refused)\n");
}

// ------------------------------------------------------------------ copy trees both ways
static void test_tree(const Img* im) {
    Drive d;
    memset(&d, 0, sizeof(d));
    CHECK(drive_up(&d, im, 1) == 0, "drive up %s", im->name);
    char root[1200], err[1024], out[16384], dst[16];
    snprintf(root, sizeof(root), "%s/Tree", g_mux.sd);
    struct statvfs sv;
    vfs_statvfs(im->vol, &sv);
    const int nfiles = make_tree(root, (uint64_t)sv.f_bavail * sv.f_frsize > (24u << 20));
    snprintf(dst, sizeof(dst), "ums%d:/", im->vol);
    const char* src[] = {"sdmc:/Tree"};
    CopyResult r;
    const uint64_t w0 = d.s.writes, y0 = d.s.syncs;
    int rc = copy_run(&g_fs, src, 1, dst, NULL, NULL, elog, NULL, &r, err, sizeof(err));
    // 4.2.0: one SYNCHRONIZE CACHE per folder + one at the end (not ~2 per file)
    CHECK(r.flushes == r.dirs + 1 && d.s.syncs - y0 == r.flushes, "%s: %llu flushes, %llu SYNCs for %llu files in %llu folders",
          im->name, (unsigned long long)r.flushes, (unsigned long long)(d.s.syncs - y0), (unsigned long long)r.files,
          (unsigned long long)r.dirs);
    CHECK(rc == 0 && (int)r.files == nfiles && r.verified == r.files && r.dirs == 6, "%s SD->USB: rc %d %s (%llu files of %d, %llu dirs)",
          im->name, rc, err, (unsigned long long)r.files, nfiles, (unsigned long long)r.dirs);
    // the per-job breakdown (4.1.0): every byte counted once per phase, the phases add up to at most the job's time
    char bd[700];
    copy_breakdown_text(&r, bd, sizeof(bd));
    CHECK(r.b_src_read == r.bytes && r.b_dst_write == r.bytes && r.b_verify_read == r.bytes && r.b_hash == 2 * r.bytes &&
              r.ns_total > 0 && r.ns_src_read + r.ns_dst_write + r.ns_commit + r.ns_verify_read + r.ns_hash <= r.ns_total &&
              strstr(bd, "breakdown: total"), "%s breakdown: %s", im->name, bd);
    // a second run: everything exists, everything skipped, nothing written
    const uint64_t w1 = d.s.writes;
    rc = copy_run(&g_fs, src, 1, dst, NULL, NULL, elog, NULL, &r, err, sizeof(err));
    CHECK(rc == 0 && r.files == 0 && (int)r.skip_files == nfiles && d.s.writes == w1, "second copy: %d %llu skipped, %llu writes",
          rc, (unsigned long long)r.skip_files, (unsigned long long)(d.s.writes - w1));
    // USB -> SD, then the round trip must be byte-identical
    sh("rm -rf '%s/back' && mkdir -p '%s/back'", g_mux.sd, g_mux.sd);
    char usrc[32];
    snprintf(usrc, sizeof(usrc), "ums%d:/Tree", im->vol);
    const char* src2[] = {usrc};
    rc = copy_run(&g_fs, src2, 1, "sdmc:/back", NULL, NULL, elog, NULL, &r, err, sizeof(err));
    CHECK(rc == 0 && (int)r.files == nfiles, "%s USB->SD: rc %d %s", im->name, rc, err);
    CHECK(sh("diff -r '%s/Tree' '%s/back/Tree' > /dev/null", g_mux.sd, g_mux.sd) == 0, "%s: round trip differs", im->name);
    CHECK(sh("test -z \"$(find '%s' -name '*.ucpart')\"", g_mux.sd) == 0, "no .ucpart left on SD");
    CHECK(d.s.violations == 0 && d.s.recheck_refusals == 0, "device: %d violations %d refused", d.s.violations, d.s.recheck_refusals);
    const uint64_t writes = d.s.writes - w0;
    drive_down(&d);
    int fr = drive_fsck(&d, im, out, sizeof(out));
    CHECK(fr == 0, "fsck after the copy (%s): %d\n%s", im->name, fr, out);
    // remount ("re-plug"), delete the tree, fsck again
    CHECK(drive_up(&d, im, 0) == 0, "remount");
    CHECK(usb_exists(im->vol, "/Tree/Many/entry 59 with a reasonably long name.dat"), "copied file after remount");
    uint64_t nf = 0, nd = 0, nb = 0;
    CHECK(delete_plan(&g_fs, src2, 1, &nf, &nd, &nb, err, sizeof(err)) == 0 && (int)nf == nfiles && nd == 6, "delete plan");
    CHECK(delete_tree(&g_fs, src2, 1, elog, NULL, err, sizeof(err)) == 0 && !usb_exists(im->vol, "/Tree"), "delete tree: %s", err);
    drive_down(&d);
    fr = drive_fsck(&d, im, out, sizeof(out));
    CHECK(fr == 0, "fsck after delete (%s): %d\n%s", im->name, fr, out);
    printf("tree %s vol %d (%s, %u B sectors): %d files + 6 folders SD->USB->SD byte-identical, second run skipped all "
           "with 0 writes, delete ok, fsck clean x2 (%llu WRITE(10))\n", im->name, im->vol, d.exfat ? "exFAT" : "FAT32",
           im->block, nfiles, (unsigned long long)writes);
    unlink(d.img);
}

// ------------------------------------------------------------------ refusals
static void test_refuse(void) {
    const Img im = {"fat32-mbr.img", 512, 0};
    Drive d;
    memset(&d, 0, sizeof(d));
    CHECK(drive_up(&d, &im, 1) == 0, "drive up");
    char root[1200], err[1024], p[2048];
    snprintf(root, sizeof(root), "%s/Tree", g_mux.sd);
    make_tree(root, 0);
    sh("mkdir -p '%s/Nintendo' '%s/kaihen'", g_mux.sd, g_mux.sd);
    CopyPlan plan;
    CopyResult r;
    const uint64_t w0 = d.s.writes;
    struct { const char* src; const char* dst; int want; const char* why; } c[] = {
        {"sdmc:/Tree", "sdmc:/", -EINVAL, "same folder"},
        {"sdmc:/Tree", "sdmc:/Tree/Sub A", -EINVAL, "into itself"},
        {"sdmc:/Tree", "sdmc:/Tree", -EINVAL, "onto itself"},
        {"ums0:/README.TXT", "sdmc:/Nintendo", -EPERM, "protected destination"},
        {"ums0:/README.TXT", "sdmc:/kaihen", -EPERM, "protected destination kaihen"},
        {"ums0:/README.TXT", "sdmc:/switch/usbcopy", -EPERM, "protected destination log"},
        {"bis:/x", "ums0:/", -EPERM, "source outside"},
        {"sdmc:/../etc", "ums0:/", -EPERM, "dotdot source"},
        {"sdmc:/Tree", "save:/", -EPERM, "destination outside"},
        {"sdmc:/", "ums0:/", -EPERM, "root as source"},
        {"sdmc:/nonexistent", "ums0:/", -ENOENT, "missing source"},
    };
    for (size_t i = 0; i < sizeof(c) / sizeof(c[0]); i++) {
        const char* s1[] = {c[i].src};
        const int rc = copy_plan(&g_fs, s1, 1, c[i].dst, &plan, err, sizeof(err));
        CHECK(rc == c[i].want, "%s: rc %d (want %d) %s", c[i].why, rc, c[i].want, err);
        const int rr = copy_run(&g_fs, s1, 1, c[i].dst, NULL, NULL, elog, NULL, &r, err, sizeof(err));
        CHECK(rr == c[i].want && r.files == 0, "%s run", c[i].why);
    }
    // a name FAT cannot hold
    snprintf(p, sizeof(p), "%s/Tree/bad?name.txt", g_mux.sd);
    wfile(p, 10, 1);
    const char* s2[] = {"sdmc:/Tree"};
    CHECK(copy_plan(&g_fs, s2, 1, "ums0:/", &plan, err, sizeof(err)) == -EINVAL && strstr(err, "bad?name"), "FAT name: %s", err);
    unlink(p);
    // the FAT 4 GiB limit (a sparse 4 GiB file)
    sh("mkdir -p '%s/Huge' && truncate -s 4294967296 '%s/Huge/4g.bin'", g_mux.sd, g_mux.sd);
    const char* s3[] = {"sdmc:/Huge"};
    CHECK(copy_plan(&g_fs, s3, 1, "ums0:/", &plan, err, sizeof(err)) == -EFBIG, "4 GiB to FAT32: %s", err);
    // not enough free space: the SD pretends 1 MiB free
    g_mux.sd_free = 1u << 20;
    sh("mkdir -p '%s/dst'", g_mux.sd);
    const char* s4[] = {"ums0:/Movies"};
    CHECK(copy_plan(&g_fs, s4, 1, "sdmc:/dst", &plan, err, sizeof(err)) == -ENOSPC && strstr(err, "not enough"), "ENOSPC: %s", err);
    g_mux.sd_free = 0;
    CHECK(d.s.writes == w0, "refused jobs wrote nothing (%llu WRITE(10))", (unsigned long long)(d.s.writes - w0));
    // a partial file of an interrupted copy is never a source
    sh("mkdir -p '%s/Parts' && echo a > '%s/Parts/a.bin' && echo b > '%s/Parts/b.bin.ucpart'", g_mux.sd, g_mux.sd, g_mux.sd);
    const char* s5[] = {"sdmc:/Parts"};
    CHECK(copy_run(&g_fs, s5, 1, "ums0:/", NULL, NULL, elog, NULL, &r, err, sizeof(err)) == 0 && r.files == 1 &&
              usb_exists(0, "/Parts/a.bin") && !usb_exists(0, "/Parts/b.bin.ucpart"), ".ucpart sources are not copied: %s", err);
    const char* s6[] = {"ums0:/Parts"};
    CHECK(delete_tree(&g_fs, s6, 1, elog, NULL, err, sizeof(err)) == 0, "delete Parts");
    sh("rm -rf '%s/Parts'", g_mux.sd);
    // delete / mkdir refusals and mkdir
    const char* dp[] = {"sdmc:/Nintendo"};
    uint64_t a, b2, cc;
    CHECK(delete_plan(&g_fs, dp, 1, &a, &b2, &cc, err, sizeof(err)) == -EPERM, "delete protected");
    const char* dr[] = {"ums0:/"};
    CHECK(delete_tree(&g_fs, dr, 1, elog, NULL, err, sizeof(err)) == -EPERM, "delete root");
    char made[PATH_LIMIT];
    CHECK(make_folder(&g_fs, "ums0:/", made, sizeof(made), err, sizeof(err)) == 0 && !strcmp(made, "ums0:/New folder"), "mkdir");
    CHECK(make_folder(&g_fs, "ums0:/", made, sizeof(made), err, sizeof(err)) == 0 && !strcmp(made, "ums0:/New folder (2)"), "mkdir 2");
    CHECK(make_folder(&g_fs, "sdmc:/kaihen", made, sizeof(made), err, sizeof(err)) == -EPERM, "mkdir protected");
    const char* dm[] = {"ums0:/New folder", "ums0:/New folder (2)"};
    CHECK(delete_tree(&g_fs, dm, 2, elog, NULL, err, sizeof(err)) == 0 && !usb_exists(0, "/New folder"), "delete 2");
    drive_down(&d);
    char out[16384];
    CHECK(drive_fsck(&d, &im, out, sizeof(out)) == 0, "fsck after refusals\n%s", out);
    unlink(d.img);
    sh("rm -rf '%s/Huge' '%s/Nintendo' '%s/kaihen' '%s/dst'", g_mux.sd, g_mux.sd, g_mux.sd, g_mux.sd);
    printf("refuse: same folder / into itself / protected (Nintendo, kaihen, log) / outside / root / missing / FAT name / "
           "FAT 4 GiB / no space: all refused, 0 WRITE(10); delete + mkdir refusals ok\n");
}

// ------------------------------------------------------------------ 5.4.0: named folders and rename
// 1 when dir lists an entry spelled exactly `name` (FAT and exFAT keep the letter case they were given).
static int usb_listed(int vol, const char* dir, const char* name) {
    VfsDir* vd = calloc(1, vfs_dir_size());
    int found = 0;
    if (vfs_opendir(vd, vol, dir) == 0) {
        char n[256];
        struct stat st;
        while (vfs_readdir(vd, n, sizeof(n), &st) == 0) found |= !strcmp(n, name);
        vfs_closedir(vd);
    }
    free(vd);
    return found;
}

// 5.4.0: move_within: items into another folder of the same volume by renaming. Everything is checked before anything
// moves; never onto an existing entry, never into itself, never to the other drive.
static void test_move_within(const Img* im) {
    Drive d;
    memset(&d, 0, sizeof(d));
    CHECK(drive_up(&d, im, 1) == 0, "movein %s: drive up", im->name);
    const int v = im->vol;
    char root[16], made[PATH_LIMIT], err[1024], a[PATH_LIMIT], b[PATH_LIMIT], f[PATH_LIMIT], dl[PATH_LIMIT], sub[PATH_LIMIT];
    int moved = -1;
    snprintf(root, sizeof(root), "ums%d:/", v);
    snprintf(dl, sizeof(dl), "ums%d:/RetroArch/downloads", v);
    snprintf(f, sizeof(f), "ums%d:/RetroArch", v);
    CHECK(make_folder_named(&g_fs, root, "RetroArch", made, sizeof(made), err, sizeof(err)) == 0 &&
              make_folder_named(&g_fs, f, "downloads", made, sizeof(made), err, sizeof(err)) == 0 &&
              make_folder_named(&g_fs, f, "roms", made, sizeof(made), err, sizeof(err)) == 0, "movein %s: folders: %s", im->name, err);
    snprintf(a, sizeof(a), "ums%d:/RetroArch/a.bin", v);
    snprintf(b, sizeof(b), "ums%d:/RetroArch/b.bin", v);
    snprintf(sub, sizeof(sub), "ums%d:/RetroArch/roms/r.bin", v);
    CHECK(vwrite_usb(a, "aaaaa", 5) == 0 && vwrite_usb(b, "bb", 2) == 0 && vwrite_usb(sub, "rrr", 3) == 0, "movein %s: files", im->name);
    // two files and a folder (with its contents) into downloads
    snprintf(f, sizeof(f), "ums%d:/RetroArch/roms", v);
    const char* s3[] = {a, b, f};
    CHECK(move_within(&g_fs, s3, 3, dl, &moved, err, sizeof(err)) == 0 && moved == 3 &&
              usb_size(v, "/RetroArch/downloads/a.bin") == 5 && usb_size(v, "/RetroArch/downloads/b.bin") == 2 &&
              usb_size(v, "/RetroArch/downloads/roms/r.bin") == 3 && !usb_exists(v, "/RetroArch/a.bin") &&
              !usb_exists(v, "/RetroArch/roms"), "movein %s: 3 items into downloads: %s", im->name, err);
    // refused, and nothing moves: the same folder, into itself, onto an existing entry (case ignored), two of one name
    snprintf(a, sizeof(a), "ums%d:/RetroArch/downloads/a.bin", v);
    const char* s1[] = {a};
    CHECK(move_within(&g_fs, s1, 1, dl, &moved, err, sizeof(err)) == -EINVAL && moved == 0 && strstr(err, "same folder"),
          "movein %s: same folder refused: %s", im->name, err);
    snprintf(f, sizeof(f), "ums%d:/RetroArch/downloads/roms", v);
    const char* sd2[] = {dl};
    CHECK(move_within(&g_fs, sd2, 1, f, &moved, err, sizeof(err)) == -EINVAL && moved == 0 && strstr(err, "folder into itself") &&
              usb_size(v, "/RetroArch/downloads/roms/r.bin") == 3, "movein %s: into itself refused: %s", im->name, err);
    snprintf(b, sizeof(b), "ums%d:/RetroArch/downloads/roms/A.BIN", v);
    CHECK(vwrite_usb(b, "x", 1) == 0, "movein %s: A.BIN", im->name);
    snprintf(sub, sizeof(sub), "ums%d:/RetroArch/downloads/b.bin", v);
    const char* s2[] = {sub, a};
    CHECK(move_within(&g_fs, s2, 2, f, &moved, err, sizeof(err)) == -EEXIST && moved == 0 && strstr(err, "already exists as a file") &&
              usb_size(v, "/RetroArch/downloads/b.bin") == 2 && usb_size(v, "/RetroArch/downloads/roms/A.BIN") == 1,
          "movein %s: onto an existing name refused, nothing moved (b.bin was checked first): %s", im->name, err);
    snprintf(f, sizeof(f), "ums%d:/RetroArch", v);
    const char* sdup[] = {a, b};
    CHECK(move_within(&g_fs, sdup, 2, f, &moved, err, sizeof(err)) == -EEXIST && moved == 0 && strstr(err, "another selected item") &&
              usb_exists(v, "/RetroArch/downloads/a.bin"), "movein %s: two of one name refused: %s", im->name, err);
    // the other drive, protected places, a .ucpart, a missing source, a file as the target
    const char* sx[] = {a};
    CHECK(move_within(&g_fs, sx, 1, "sdmc:/", &moved, err, sizeof(err)) == -EXDEV && moved == 0 && strstr(err, "on another drive"),
          "movein %s: other drive refused: %s", im->name, err);
    {    // an SD item: never into a protected folder, never onto a protected name (sdmc:/switch itself is an ordinary folder)
        char hp[1200], hs[1200];
        snprintf(hp, sizeof(hp), "%s/p.txt", g_mux.sd), wfile(hp, 4, 1);
        snprintf(hs, sizeof(hs), "%s/switch", g_mux.sd);
        const int made_sw = mkdir(hs, 0755) == 0;
        snprintf(hs, sizeof(hs), "%s/usbtool.nro", g_mux.sd), wfile(hs, 4, 2);
        const char* sp[] = {"sdmc:/p.txt"};
        const char* sn[] = {"sdmc:/usbtool.nro"};
        CHECK(move_within(&g_fs, sp, 1, "sdmc:/kaihen", &moved, err, sizeof(err)) == -EPERM &&
                  move_within(&g_fs, sp, 1, "sdmc:/Nintendo", &moved, err, sizeof(err)) == -EPERM &&
                  move_within(&g_fs, sn, 1, "sdmc:/switch", &moved, err, sizeof(err)) == -EPERM && moved == 0 &&
                  access(hp, F_OK) == 0 && access(hs, F_OK) == 0, "movein %s: protected targets refused: %s", im->name, err);
        unlink(hp), unlink(hs);
        snprintf(hs, sizeof(hs), "%s/switch", g_mux.sd);
        if (made_sw) rmdir(hs);
    }
    const char* sk[] = {"sdmc:/switch/usbtool.nro"};
    CHECK(move_within(&g_fs, sk, 1, "sdmc:/", &moved, err, sizeof(err)) == -EPERM, "movein %s: protected source", im->name);
    snprintf(b, sizeof(b), "ums%d:/RetroArch/c.bin.ucpart", v);
    const char* su[] = {b};
    CHECK(vwrite_usb(b, "x", 1) == 0 && move_within(&g_fs, su, 1, dl, &moved, err, sizeof(err)) == -EPERM && strstr(err, "half-finished"),
          "movein %s: .ucpart refused: %s", im->name, err);
    snprintf(b, sizeof(b), "ums%d:/RetroArch/gone.bin", v);
    const char* sg[] = {b};
    CHECK(move_within(&g_fs, sg, 1, dl, &moved, err, sizeof(err)) == -ENOENT && moved == 0, "movein %s: missing source: %s", im->name, err);
    CHECK(move_within(&g_fs, sx, 1, sub, &moved, err, sizeof(err)) == -ENOTDIR, "movein %s: a file as target: %s", im->name, err);
    // up to the drive root, and back
    CHECK(move_within(&g_fs, sx, 1, root, &moved, err, sizeof(err)) == 0 && moved == 1 && usb_size(v, "/a.bin") == 5,
          "movein %s: to the root: %s", im->name, err);
    // the SD card side (the host directory)
    char h[1200], h2[1200];
    snprintf(h, sizeof(h), "%s/retroarch", g_mux.sd), mkdir(h, 0755);
    snprintf(h, sizeof(h), "%s/retroarch/downloads", g_mux.sd), mkdir(h, 0755);
    snprintf(h, sizeof(h), "%s/retroarch/core.zip", g_mux.sd), wfile(h, 7000, 9);
    const char* ss[] = {"sdmc:/retroarch/core.zip"};
    snprintf(h2, sizeof(h2), "%s/retroarch/downloads/core.zip", g_mux.sd);
    struct stat st;
    CHECK(move_within(&g_fs, ss, 1, "sdmc:/retroarch/downloads", &moved, err, sizeof(err)) == 0 && access(h, F_OK) != 0 &&
              stat(h2, &st) == 0 && st.st_size == 7000, "movein %s: SD move: %s", im->name, err);
    unlink(h2);
    snprintf(h, sizeof(h), "%s/retroarch/downloads", g_mux.sd), rmdir(h);
    snprintf(h, sizeof(h), "%s/retroarch", g_mux.sd), rmdir(h);
    snprintf(a, sizeof(a), "ums%d:/a.bin", v);
    snprintf(b, sizeof(b), "ums%d:/RetroArch", v);
    const char* del[] = {a, b};
    CHECK(delete_tree(&g_fs, del, 2, elog, NULL, err, sizeof(err)) == 0, "movein %s: clean up: %s", im->name, err);
    drive_down(&d);
    char fo[16384];
    CHECK(drive_fsck(&d, im, fo, sizeof(fo)) == 0, "movein %s: fsck\n%s", im->name, fo);
    unlink(d.img);
    printf("movein %s: files and a folder moved within the drive; same folder, into itself, existing names, duplicates, "
           "other drive, protected, .ucpart and missing refused with nothing moved; SD side; fsck clean\n", im->name);
}

static void test_names(const Img* im) {
    Drive d;
    memset(&d, 0, sizeof(d));
    CHECK(drive_up(&d, im, 1) == 0, "names %s: drive up", im->name);
    const int v = im->vol;
    char root[16], made[PATH_LIMIT], out[PATH_LIMIT], err[1024], p[PATH_LIMIT], q[PATH_LIMIT], sug[64];
    snprintf(root, sizeof(root), "ums%d:/", v);
    // make_folder_named: a typed name; never over an existing entry (letter case ignored, as FAT does); FAT names only
    snprintf(p, sizeof(p), "ums%d:/Photos", v);
    CHECK(make_folder_named(&g_fs, root, "Photos", made, sizeof(made), err, sizeof(err)) == 0 && !strcmp(made, p) &&
              usb_listed(v, root, "Photos"), "names %s: mkdir Photos: %s", im->name, err);
    CHECK(make_folder_named(&g_fs, root, "Photos", made, sizeof(made), err, sizeof(err)) == -EEXIST &&
              strstr(err, "already exists as a folder"), "names %s: mkdir Photos again: %s", im->name, err);
    CHECK(make_folder_named(&g_fs, root, "PHOTOS", made, sizeof(made), err, sizeof(err)) == -EEXIST, "names %s: mkdir PHOTOS", im->name);
    CHECK(make_folder_named(&g_fs, root, "a:b", made, sizeof(made), err, sizeof(err)) == -EINVAL &&
              make_folder_named(&g_fs, root, "x.ucpart", made, sizeof(made), err, sizeof(err)) == -EINVAL &&
              make_folder_named(&g_fs, root, "a/b", made, sizeof(made), err, sizeof(err)) == -EINVAL &&
              make_folder_named(&g_fs, root, "end.", made, sizeof(made), err, sizeof(err)) == -EINVAL &&
              make_folder_named(&g_fs, "sdmc:/kaihen", "x", made, sizeof(made), err, sizeof(err)) == -EPERM &&
              make_folder_named(&g_fs, "sdmc:/", "Nintendo", made, sizeof(made), err, sizeof(err)) == -EPERM,
          "names %s: bad names and protected places refused", im->name);
    // folder_suggest: the first free "New folder" name
    CHECK(folder_suggest(&g_fs, root, sug, sizeof(sug)) == 0 && !strcmp(sug, "New folder"), "names %s: suggest 1", im->name);
    CHECK(make_folder(&g_fs, root, made, sizeof(made), err, sizeof(err)) == 0, "names %s: New folder", im->name);
    CHECK(folder_suggest(&g_fs, root, sug, sizeof(sug)) == 0 && !strcmp(sug, "New folder (2)"), "names %s: suggest 2: %s", im->name, sug);
    // rename_entry: a file, a letter-case change, a folder with its contents
    snprintf(p, sizeof(p), "ums%d:/Photos/a.bin", v);
    CHECK(vwrite_usb(p, "hello", 5) == 0, "names %s: a.bin", im->name);
    snprintf(q, sizeof(q), "ums%d:/Photos/b.bin", v);
    CHECK(rename_entry(&g_fs, p, "b.bin", out, sizeof(out), err, sizeof(err)) == 0 && !strcmp(out, q) &&
              usb_exists(v, "/Photos/b.bin") && !usb_exists(v, "/Photos/a.bin"), "names %s: a.bin -> b.bin: %s", im->name, err);
    snprintf(p, sizeof(p), "ums%d:/Photos", v);
    CHECK(rename_entry(&g_fs, q, "B.BIN", out, sizeof(out), err, sizeof(err)) == 0 && usb_listed(v, p, "B.BIN") &&
              !usb_listed(v, p, "b.bin"), "names %s: b.bin -> B.BIN (case only): %s", im->name, err);
    snprintf(q, sizeof(q), "ums%d:/Pictures", v);
    CHECK(rename_entry(&g_fs, p, "Pictures", out, sizeof(out), err, sizeof(err)) == 0 && !strcmp(out, q) &&
              usb_size(v, "/Pictures/B.BIN") == 5 && !usb_exists(v, "/Photos"), "names %s: Photos -> Pictures: %s", im->name, err);
    CHECK(rename_entry(&g_fs, q, "Pictures", out, sizeof(out), err, sizeof(err)) == 0 && !strcmp(out, q), "names %s: same name", im->name);
    // never over an existing entry, never a bad name, never a .ucpart, never a protected path
    snprintf(p, sizeof(p), "ums%d:/New folder", v);
    CHECK(rename_entry(&g_fs, q, "new FOLDER", out, sizeof(out), err, sizeof(err)) == -EEXIST && strstr(err, "already exists as a folder") &&
              usb_exists(v, "/Pictures/B.BIN"), "names %s: onto New folder refused: %s", im->name, err);
    CHECK(rename_entry(&g_fs, q, "a?b", out, sizeof(out), err, sizeof(err)) == -EINVAL &&
              rename_entry(&g_fs, q, "x/y", out, sizeof(out), err, sizeof(err)) == -EINVAL &&
              rename_entry(&g_fs, q, "Pictures.ucpart", out, sizeof(out), err, sizeof(err)) == -EINVAL &&
              rename_entry(&g_fs, q, "..", out, sizeof(out), err, sizeof(err)) == -EINVAL, "names %s: bad names refused", im->name);
    snprintf(p, sizeof(p), "ums%d:/Pictures/c.bin.ucpart", v);
    CHECK(vwrite_usb(p, "x", 1) == 0 && rename_entry(&g_fs, p, "c.bin", out, sizeof(out), err, sizeof(err)) == -EPERM &&
              strstr(err, "half-finished copy") && !usb_exists(v, "/Pictures/c.bin"), "names %s: a .ucpart is not renamed: %s", im->name, err);
    CHECK(rename_entry(&g_fs, "sdmc:/kaihen", "k", out, sizeof(out), err, sizeof(err)) == -EPERM &&
              rename_entry(&g_fs, "sdmc:/switch", "s", out, sizeof(out), err, sizeof(err)) == -EPERM &&
              rename_entry(&g_fs, "sdmc:/switch/usbtool.nro", "u.nro", out, sizeof(out), err, sizeof(err)) == -EPERM &&
              rename_entry(&g_fs, root, "r", out, sizeof(out), err, sizeof(err)) == -EPERM, "names %s: protected and roots refused", im->name);
    // the SD card side (the host directory)
    char h[1200];
    snprintf(h, sizeof(h), "%s/Doc.txt", g_mux.sd);
    wfile(h, 10, 3);
    CHECK(rename_entry(&g_fs, "sdmc:/Doc.txt", "Notes.txt", out, sizeof(out), err, sizeof(err)) == 0 && !strcmp(out, "sdmc:/Notes.txt") &&
              access(h, F_OK) != 0, "names %s: SD rename: %s", im->name, err);
    snprintf(h, sizeof(h), "%s/Notes.txt", g_mux.sd);
    unlink(h);
    const char* dl[] = {"ums0:/Pictures", "ums0:/New folder"};
    char dl0[PATH_LIMIT], dl1[PATH_LIMIT];
    snprintf(dl0, sizeof(dl0), "ums%d:/Pictures", v), snprintf(dl1, sizeof(dl1), "ums%d:/New folder", v);
    dl[0] = dl0, dl[1] = dl1;
    CHECK(delete_tree(&g_fs, dl, 2, elog, NULL, err, sizeof(err)) == 0, "names %s: clean up: %s", im->name, err);
    drive_down(&d);
    char fo[16384];
    CHECK(drive_fsck(&d, im, fo, sizeof(fo)) == 0, "names %s: fsck\n%s", im->name, fo);
    unlink(d.img);
    printf("names %s: typed folder names, suggestions, file / case-only / folder renames; existing, bad, .ucpart and "
           "protected names refused; fsck clean\n", im->name);
}

// ------------------------------------------------------------------ review b1 / b2 / c2
static void test_review(void) {
    const Img im = {"fat32-mbr.img", 512, 0};
    Drive d;
    memset(&d, 0, sizeof(d));
    CHECK(drive_up(&d, &im, 1) == 0, "drive up");
    char err[1024], p[1200], out[16384];
    CopyPlan plan;
    CopyResult r;
    // b1: 200 files of 1 KiB to an SD card with 10 MiB free: 200 x 128 KiB clusters do not fit -> refused at plan time
    sh("rm -rf '%s/Small' && mkdir -p '%s/Small'", g_mux.sd, g_mux.sd);
    for (int i = 0; i < 200; i++) snprintf(p, sizeof(p), "%s/Small/s%03d.txt", g_mux.sd, i), wfile(p, 1024, (uint32_t)i);
    const char* s1[] = {"sdmc:/Small"};
    CHECK(copy_run(&g_fs, s1, 1, "ums0:/", NULL, NULL, elog, NULL, &r, err, sizeof(err)) == 0 && r.files == 200, "Small -> USB");
    sh("mkdir -p '%s/dst'", g_mux.sd);
    g_mux.sd_free = 10u << 20;
    const char* s2[] = {"ums0:/Small"};
    const int rc = copy_plan(&g_fs, s2, 1, "sdmc:/dst", &plan, err, sizeof(err));
    CHECK(rc == -ENOSPC && plan.need_bytes >= 200ull * 0x20000, "b1: 200 small files to a nearly full SD refused (rc %d, need %llu): %s",
          rc, (unsigned long long)plan.need_bytes, err);
    g_mux.sd_free = 0;
    CHECK(copy_alloc_unit(ROOT_SD, 1) == 0x20000 && copy_alloc_unit(0, 512) == 512 && copy_alloc_unit(0, 0) == 0x8000, "alloc unit rule");
    // b2: the lane's launchers are never written or deleted
    sh("mkdir -p '%s/Lane' '%s/switch' && echo nro > '%s/Lane/hbmenu.nro' && echo shell > '%s/switch/ounceshell.nro' && "
       "echo other > '%s/switch/other.txt' && echo h > '%s/hbmenu.nro'", g_mux.sd, g_mux.sd, g_mux.sd, g_mux.sd, g_mux.sd, g_mux.sd);
    const char* s3[] = {"sdmc:/Lane/hbmenu.nro"};
    CHECK(copy_run(&g_fs, s3, 1, "ums0:/", NULL, NULL, elog, NULL, &r, err, sizeof(err)) == 0, "hbmenu.nro -> USB");
    const char* s4[] = {"ums0:/hbmenu.nro"};
    CHECK(copy_plan(&g_fs, s4, 1, "sdmc:/", &plan, err, sizeof(err)) == -EPERM, "b2: a copy onto sdmc:/hbmenu.nro refused: %s", err);
    const char* d1[] = {"sdmc:/switch"};
    const char* d2[] = {"sdmc:/hbmenu.nro"};
    CHECK(delete_tree(&g_fs, d1, 1, elog, NULL, err, sizeof(err)) == -EPERM, "b2: deleting sdmc:/switch refused (OunceShell inside)");
    CHECK(sh("test -f '%s/switch/other.txt' && test -f '%s/switch/ounceshell.nro'", g_mux.sd, g_mux.sd) == 0,
          "b2: nothing deleted when the walk meets a protected file");
    // the same whatever order the folder is listed in: the protected file is in the SECOND selected entry (selection
    // order, not listing order), so a delete without the whole walk first would already have removed the first
    sh("mkdir -p '%s/Keep' && echo k > '%s/Keep/k.txt'", g_mux.sd, g_mux.sd);
    const char* d1b[] = {"sdmc:/Keep", "sdmc:/switch"};
    CHECK(delete_tree(&g_fs, d1b, 2, elog, NULL, err, sizeof(err)) == -EPERM &&
              sh("test -f '%s/Keep/k.txt' && test -f '%s/switch/other.txt'", g_mux.sd, g_mux.sd) == 0,
          "b2: a protected file in the 2nd selected entry: the 1st is not deleted either");
    CHECK(delete_tree(&g_fs, d2, 1, elog, NULL, err, sizeof(err)) == -EPERM && sh("test -f '%s/hbmenu.nro'", g_mux.sd) == 0,
          "b2: sdmc:/hbmenu.nro not deleted");
    // c2: someone's own "doc.bin.ucpart" is never deleted by a copy: doc.bin is skipped with a warning
    sh("mkdir -p '%s/Mine' && echo data > '%s/Mine/doc.bin'", g_mux.sd, g_mux.sd);
    CHECK(vfs_mkdir(0, "ums0:/Mine") == 0 && vwrite_usb("ums0:/Mine/doc.bin.ucpart", "users own", 9) == 0, "user .ucpart");
    const char* s5[] = {"sdmc:/Mine"};
    CHECK(copy_run(&g_fs, s5, 1, "ums0:/", NULL, NULL, elog, NULL, &r, err, sizeof(err)) == 0 && r.skip_parts == 1 &&
              r.files == 0 && !usb_exists(0, "/Mine/doc.bin") && usb_size(0, "ums0:/Mine/doc.bin.ucpart") == 9,
          "c2: a foreign .ucpart kept, its file skipped (%llu)", (unsigned long long)r.skip_parts);
    // c2: a cut leftover of an EARLIER session is foreign too; after the user deletes it, the copy goes through
    sh("mkdir -p '%s/Big' && head -c 3000000 /dev/urandom > '%s/Big/b.bin'", g_mux.sd, g_mux.sd);
    const char* s6[] = {"sdmc:/Big"};
    d.s.die_at_write = d.s.writes + 300;
    CHECK(copy_run(&g_fs, s6, 1, "ums0:/", NULL, NULL, elog, NULL, &r, err, sizeof(err)) < 0 && d.b.dead, "cut mid-file");
    drive_down(&d);
    CHECK(drive_up(&d, &im, 0) == 0, "re-plug");
    copy_forget_parts();    // a new USB Copy session
    CHECK(usb_exists(0, "/Big/b.bin.ucpart"), "the cut left b.bin.ucpart");
    CHECK(copy_run(&g_fs, s6, 1, "ums0:/", NULL, NULL, elog, NULL, &r, err, sizeof(err)) == 0 && r.skip_parts == 1 &&
              !usb_exists(0, "/Big/b.bin") && usb_exists(0, "/Big/b.bin.ucpart"), "c2: an earlier session's .ucpart kept");
    const char* d3[] = {"ums0:/Big/b.bin.ucpart"};
    CHECK(delete_tree(&g_fs, d3, 1, elog, NULL, err, sizeof(err)) == 0 &&
              copy_run(&g_fs, s6, 1, "ums0:/", NULL, NULL, elog, NULL, &r, err, sizeof(err)) == 0 && r.files == 1,
          "c2: after deleting it the copy goes through: %s", err);
    drive_down(&d);
    const int fr = drive_fsck(&d, &im, out, sizeof(out));
    CHECK(fr == 0 || fr == 1, "fsck after the review cases: %d\n%s", fr, out);
    unlink(d.img);
    sh("rm -rf '%s/Small' '%s/dst' '%s/Lane' '%s/switch' '%s/hbmenu.nro' '%s/Mine' '%s/Big' '%s/Keep'", g_mux.sd, g_mux.sd,
       g_mux.sd, g_mux.sd, g_mux.sd, g_mux.sd, g_mux.sd, g_mux.sd);
    printf("review: b1 200 small files to a nearly full SD refused at plan (128 KiB SD unit); b2 hbmenu.nro / OunceShell "
           "never written or deleted, a delete meeting one deletes nothing; c2 a foreign or earlier-session .ucpart is kept "
           "and its file skipped; fsck class %d\n", fr);
}

// ------------------------------------------------------------------ cuts mid-copy
// After a cut that tore the in-flight file's directory entry (fsck class 3): the checker's own repair (on a copy of the
// partition) must give a clean volume on which the original files are there and every final-named file under the
// folder `rel` equals its SD source byte for byte (the in-flight file may be gone: it never had its final name).
static int read_usb(int vol, const char* p, uint8_t** out, size_t* n) {
    VfsFile* f = calloc(1, vfs_file_size());
    if (vfs_open(f, vol, p, O_RDONLY)) return free(f), -1;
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

static int repaired_ok(const char* img, const PartEntry* pe, const Img* im, int exfat, const char* rel) {
    char scratch[1200], out[16384], cmd[2400], line[1200];
    snprintf(scratch, sizeof(scratch), "%s.rep", img);
    const int rr = fsck_part(img, pe->start, pe->count, im->block, exfat, 1, scratch, out, sizeof(out));
    if (rr != 0) {
        printf("    repair did not give a clean volume (%d):\n%s\n", rr, out);
        return 0;
    }
    Sim r;
    Blk b;
    MountSet m;
    int bad = 0, seen = 0;
    if (sim_open(&r, scratch, im->block, 0)) return 0;
    BlkTransport t = sim_transport(&r);
    int nv = -9;
    if (blk_init(&b, &t, g_cache) != BLK_OK || (nv = ms_mount(&m, &b)) != 1) bad++, printf("    repaired copy: %d volumes\n", nv);
    if (!bad && !usb_exists(0, "/README.TXT") && !usb_exists(0, "/HELLO.TXT")) bad++, printf("    repaired copy: no README\n");
    snprintf(cmd, sizeof(cmd), "cd '%s' && find '%s' -type f", g_mux.sd, rel);
    FILE* fl = bad ? NULL : popen(cmd, "r");
    while (fl && fgets(line, sizeof(line), fl)) {
        line[strcspn(line, "\n")] = 0;
        char up[PATH_LIMIT], hp[2600];
        snprintf(up, sizeof(up), "ums0:/%.700s", line);
        snprintf(hp, sizeof(hp), "%s/%s", g_mux.sd, line);
        struct stat st;
        if (vfs_stat(0, up, &st)) continue;    // not there: the in-flight file (or not copied yet)
        seen++;
        uint8_t *a = NULL, *h = NULL;
        size_t na = 0, nh = 0;
        FILE* hf = fopen(hp, "rb");
        if (hf) {
            fseek(hf, 0, SEEK_END), nh = (size_t)ftell(hf), fseek(hf, 0, SEEK_SET);
            h = malloc(nh + 1);
            if (fread(h, 1, nh, hf) != nh) nh = (size_t)-1;
            fclose(hf);
        }
        if (read_usb(0, up, &a, &na) || na != nh || memcmp(a, h, na)) bad++, printf("    after repair: %s differs\n", up);
        free(a), free(h);
    }
    if (fl) pclose(fl);
    ms_unmount(&m);
    sim_close(&r);
    unlink(scratch);
    return bad == 0 && seen > 0 ? 1 : seen == 0 && bad == 0;
}

// The move-cancel case (make_mv_cancel's tree): stop inside the 3rd file, after the first folder's 2 files.
static int cancel_files(void* ctx, const CopyProgress* p) {
    (void)ctx;
    return p->files_done >= 2 && p->file_done > 0;
}

static int cancel_after(void* ctx, const CopyProgress* p) {
    int* n = ctx;
    return p->file_size > 1000000 && ++*n >= 2;
}

static void test_cut(const Img* im) {
    char root[1200], err[1024], out[16384], dst[16];
    snprintf(root, sizeof(root), "%s/Tree", g_mux.sd);
    make_tree(root, 1);
    snprintf(dst, sizeof(dst), "ums%d:/", im->vol);
    const char* src[] = {"sdmc:/Tree"};
    // the job's WRITE(10) count, uncut
    Drive d;
    memset(&d, 0, sizeof(d));
    CHECK(drive_up(&d, im, 1) == 0, "drive up");
    CopyResult r;
    uint64_t w0 = d.s.writes;
    CHECK(copy_run(&g_fs, src, 1, dst, NULL, NULL, elog, NULL, &r, err, sizeof(err)) == 0, "uncut: %s", err);
    const uint64_t total = d.s.writes - w0;
    drive_down(&d);
    int clean = 0, benign = 0, torn = 0, finished = 0, points = 0;
    for (int k = 1; k <= 8; k++) {
        CHECK(drive_up(&d, im, 1) == 0, "drive up");
        w0 = d.s.writes;
        d.s.die_at_write = w0 + (k == 1 ? 3 : total * (uint64_t)(k - 1) / 8);
        const int rc = copy_run(&g_fs, src, 1, dst, NULL, NULL, elog, NULL, &r, err, sizeof(err));
        CHECK(rc < 0 && d.b.dead && d.s.calls_after_dead == 0, "cut %d: rc %d dead %d calls after %llu", k, rc, d.b.dead,
              (unsigned long long)d.s.calls_after_dead);
        drive_down(&d);
        points++;
        const int fr = drive_fsck(&d, im, out, sizeof(out));
        const int rep_ok = fr == 3 ? repaired_ok(d.img, &d.pe, im, d.exfat, "Tree") : 1;
        CHECK(fr == 0 || fr == 1 || fr == 3, "cut %d at write %llu of %llu: fsck class %d\n%s", k,
              (unsigned long long)(d.s.die_at_write - w0), (unsigned long long)total, fr, out);
        clean += fr == 0, benign += fr == 1, torn += fr == 3;
        // re-plug: the originals are intact, no file has its final name half-written, and the job completes
        CHECK(drive_up(&d, im, 0) == 0, "re-plug");
        CHECK(!strncmp(im->name, "big-", 4) || usb_exists(im->vol, "/README.TXT") || usb_exists(im->vol, "/HELLO.TXT"),
              "original files still there");    // (the big-cluster images this test makes are empty)
        int partial_named = 0;
        // every final-named file must be complete (verified before its rename): compare all that exist
        char cmd[2400];
        snprintf(cmd, sizeof(cmd), "cd '%s' && find Tree -type f", g_mux.sd);
        FILE* fl = popen(cmd, "r");
        char rel[600];
        while (fl && fgets(rel, sizeof(rel), fl)) {
            rel[strcspn(rel, "\n")] = 0;
            char up[PATH_LIMIT], hp[2400];
            snprintf(up, sizeof(up), "ums%d:/%s", im->vol, rel);
            snprintf(hp, sizeof(hp), "%s/%s", g_mux.sd, rel);
            struct stat su, sh_;
            if (vfs_stat(im->vol, up, &su) == 0 && stat(hp, &sh_) == 0 && su.st_size != sh_.st_size) partial_named++;
        }
        if (fl) pclose(fl);
        CHECK(partial_named == 0, "cut %d: %d final-named files incomplete", k, partial_named);
        const uint64_t wr0 = d.s.writes;
        const int rc2 = copy_run(&g_fs, src, 1, dst, NULL, NULL, elog, NULL, &r, err, sizeof(err));
        // on a torn entry the re-run may stop with an error (FatFs refuses the damaged folder): the drive needs chkdsk
        CHECK(rc2 == 0 || fr == 3, "cut %d: the re-run after re-plug: %d %s", k, rc2, err);
        const int twin = r.shared_twins > 0;
        CHECK(r.shared_twins <= 1, "cut %d: %llu twins", k, (unsigned long long)r.shared_twins);
        // a torn entry: either the checker's repair keeps every other file byte-exact, or it was a rename twin (whose
        // final name fsck.vfat / fsck.exfat would truncate) and the re-run resolved it
        CHECK(fr != 3 || rep_ok || twin, "cut %d: torn entry neither repairable by the checker nor a resolved twin\n%s", k, out);
        finished += rc2 == 0;
        if (rc2) {
            printf("    cut %d (torn entry): the re-run stopped: %.150s (%llu WRITE(10))\n", k, err,
                   (unsigned long long)(d.s.writes - wr0));
            drive_down(&d);
            unlink(d.img);
            continue;
        }
        CHECK(usb_parts(im->vol, dst) == 0, "cut %d: .ucpart files after the re-run (twin %d)", k, twin);
        sh("rm -rf '%s/back' && mkdir -p '%s/back'", g_mux.sd, g_mux.sd);
        char usrc[32];
        snprintf(usrc, sizeof(usrc), "ums%d:/Tree", im->vol);
        const char* s2[] = {usrc};
        CHECK(copy_run(&g_fs, s2, 1, "sdmc:/back", NULL, NULL, elog, NULL, &r, err, sizeof(err)) == 0 &&
                  sh("diff -r '%s/Tree' '%s/back/Tree' > /dev/null", g_mux.sd, g_mux.sd) == 0, "cut %d: round trip after re-run", k);
        drive_down(&d);
        unlink(d.img);
    }
    printf("cut %s (%s, %u B sectors): %d cut points over %llu WRITE(10)s: job stopped, 0 calls after the death, no "
           "final-named partial file; fsck clean %d / only lost clusters or the partial file %d / torn in-flight entry "
           "or rename twin (checker's repair keeps every other file / re-run resolved the twin) %d; re-run after re-plug finished + round trip "
           "identical %d of %d\n", im->name, d.exfat ? "exFAT" : "FAT32", im->block, points, (unsigned long long)total,
           clean, benign, torn, finished, points);
}

// ------------------------------------------------------------------ the rename twin, exhaustively
// A 12-file job (long names: the directory spans several sectors) cut at EVERY one of its WRITE(10)s. Some cut must
// land inside a final rename and leave "<name>.ucpart" and "<name>" on the same clusters (the instrument: the case is
// reached, not hoped for). Such a state is resolved, alternately, by the re-run of the copy and by deleting the
// folder: afterwards no twin and no .ucpart is left, the kept file is the source's bytes, a copy back to the SD card
// never took a .ucpart, and fsck finds no shared clusters. At every cut, every final-named file is complete and fsck
// finds nothing but cut-benign damage, a torn in-flight entry (repair-checked) or that twin.
#define TW_N 12
static void tw_name(char* out, size_t n, int i) {
    snprintf(out, n, "ums0:/One/doc %02d with a long file name for the entry set.bin", i);
}

static int twin_count(char* which, size_t n) {
    int t = 0;
    for (int i = 0; i < TW_N; i++) {
        char a[PATH_LIMIT], b[PATH_LIMIT + 8];
        tw_name(a, sizeof(a), i);
        snprintf(b, sizeof(b), "%s.ucpart", a);
        if (g_fs.same_data(g_fs.ctx, a, b) == 1) t++, snprintf(which, n, "%s", a);
    }
    return t;
}

static int incomplete_final(void) {
    int bad = 0;
    for (int i = 0; i < TW_N; i++) {
        char a[PATH_LIMIT];
        struct stat st;
        tw_name(a, sizeof(a), i);
        if (vfs_stat(0, a, &st) == 0 && st.st_size != 300 + 97 * i) bad++;
    }
    return bad;
}

static void test_twin(const Img* im, int need) {
    char err[1024], out[16384], p[1200], which[PATH_LIMIT] = "";
    sh("rm -rf '%s/One' && mkdir -p '%s/One'", g_mux.sd, g_mux.sd);
    for (int i = 0; i < TW_N; i++) {
        snprintf(p, sizeof(p), "%s/One/doc %02d with a long file name for the entry set.bin", g_mux.sd, i);
        wfile(p, (size_t)(300 + 97 * i), (uint32_t)(50 + i));
    }
    const char* src[] = {"sdmc:/One"};
    Drive d;
    memset(&d, 0, sizeof(d));
    CopyResult r;
    CHECK(drive_up(&d, im, 1) == 0, "drive up");
    uint64_t w0 = d.s.writes;
    CHECK(copy_run(&g_fs, src, 1, "ums0:/", NULL, NULL, elog, NULL, &r, err, sizeof(err)) == 0, "uncut job: %s", err);
    const uint64_t total = d.s.writes - w0;
    drive_down(&d);
    int twins = 0, torn = 0, other = 0, bad_final = 0;
    for (uint64_t k = 1; k <= total; k++) {
        CHECK(drive_up(&d, im, 1) == 0, "drive up");
        d.s.die_at_write = d.s.writes + k;
        (void)copy_run(&g_fs, src, 1, "ums0:/", NULL, NULL, elog, NULL, &r, err, sizeof(err));
        drive_down(&d);
        const int fr = drive_fsck(&d, im, out, sizeof(out));
        const int rep_ok = fr == 3 ? repaired_ok(d.img, &d.pe, im, d.exfat, "One") : 1;    // (drive down: volume 0 free)
        CHECK(drive_up(&d, im, 0) == 0, "re-plug");
        const int twin = twin_count(which, sizeof(which));
        bad_final += incomplete_final();
        if (twin) {
            twins++;
            // (no repair check here: fsck.vfat's own repair truncates the final name of a twin; our resolve is the remedy)
            CHECK(twin == 1 && fr != 2, "twin cut %llu: %d twins, fsck %d:\n%s", (unsigned long long)k, twin, fr, out);
            if (twins % 2) {    // resolved by the re-run of the copy
                const int rc = copy_run(&g_fs, src, 1, "ums0:/", NULL, NULL, elog, NULL, &r, err, sizeof(err));
                CHECK(rc == 0 && r.shared_twins == 1 && twin_count(which, sizeof(which)) == 0 && usb_parts(0, "ums0:/One") == 0,
                      "twin cut %llu: the re-run resolved it (%d, %llu) %s", (unsigned long long)k, rc,
                      (unsigned long long)r.shared_twins, err);
                sh("rm -rf '%s/back' && mkdir -p '%s/back'", g_mux.sd, g_mux.sd);
                const char* d1[] = {"ums0:/One"};
                CHECK(copy_run(&g_fs, d1, 1, "sdmc:/back", NULL, NULL, elog, NULL, &r, err, sizeof(err)) == 0 &&
                          r.files == TW_N && sh("diff -r '%s/One' '%s/back/One' > /dev/null", g_mux.sd, g_mux.sd) == 0,
                      "twin cut %llu: all %d files are the source's bytes after the repair", (unsigned long long)k, TW_N);
            } else {    // resolved by deleting the folder
                const char* d1[] = {"ums0:/One"};
                CHECK(delete_tree(&g_fs, d1, 1, elog, NULL, err, sizeof(err)) == 0 && !usb_exists(0, "/One"),
                      "twin cut %llu: delete resolved + deleted: %s", (unsigned long long)k, err);
            }
            drive_down(&d);
            const int f2 = drive_fsck(&d, im, out, sizeof(out));
            CHECK(f2 == 0 || f2 == 1, "twin cut %llu: after resolving, fsck class %d:\n%s", (unsigned long long)k, f2, out);
            CHECK(drive_up(&d, im, 0) == 0, "re-plug");
        } else if (fr == 3) {
            torn++;
            if (!rep_ok) other++, printf("    twin scan cut %llu: repair check failed\n", (unsigned long long)k);
        } else if (fr != 0 && fr != 1) {
            other++;
            printf("    twin scan cut %llu: fsck class %d\n%s\n", (unsigned long long)k, fr, out);
        }
        drive_down(&d);
    }
    CHECK(other == 0 && bad_final == 0, "%s: %d non-benign states, %d incomplete final-named files", im->name, other, bad_final);
    CHECK(twins >= need, "%s: the rename twin state was reached %d times (need %d)", im->name, twins, need);
    printf("twin %s (%s): a %d-file job cut at each of its %llu WRITE(10)s: rename twin %d (resolved by the re-run or by "
           "delete: no twin / .ucpart left, files byte-exact, fsck no shared clusters), torn in-flight entry %d (checker's "
           "repair clean, every other file byte-exact), other damage 0, no incomplete final-named file\n", im->name,
           d.exfat ? "exFAT" : "FAT32", TW_N, (unsigned long long)total, twins, torn);
    unlink(d.img);
    sh("rm -rf '%s/One' '%s/back'", g_mux.sd, g_mux.sd);
}

// ------------------------------------------------------------------ faults
static void test_faults(void) {
    const Img im = {"mbr-exfat.img", 512, 0};
    char root[1200], err[1024], out[16384];
    snprintf(root, sizeof(root), "%s/Tree", g_mux.sd);
    make_tree(root, 1);
    const char* src[] = {"sdmc:/Tree"};
    CopyResult r;
    Drive d;
    // medium error on a WRITE(10): the job stops, nothing more is written, the .ucpart is left alone
    memset(&d, 0, sizeof(d));
    CHECK(drive_up(&d, &im, 1) == 0, "drive up");
    d.s.medium_err_at_write = d.s.writes + 40;
    int rc = copy_run(&g_fs, src, 1, "ums0:/", NULL, NULL, elog, NULL, &r, err, sizeof(err));
    const uint64_t w1 = d.s.writes;
    CHECK(rc < 0 && d.b.write_failed && g_fs.drive_ok(g_fs.ctx, "ums0:/") == -EIO, "medium error: rc %d %s", rc, err);
    rc = copy_run(&g_fs, src, 1, "ums0:/", NULL, NULL, elog, NULL, &r, err, sizeof(err));
    CHECK(rc < 0 && d.s.writes == w1, "a new job after the failure sends no WRITE(10) (%llu)", (unsigned long long)(d.s.writes - w1));
    CHECK(usb_exists(0, "/README.TXT"), "reads go on");
    drive_down(&d);
    CHECK(d.s.writes == w1, "no WRITE(10) at unmount after the failure");
    const int fr = drive_fsck(&d, &im, out, sizeof(out));
    CHECK(fr == 0 || fr == 1, "fsck after a medium error: %d\n%s", fr, out);
    printf("faults medium-error: job stopped (%s), 0 WRITE(10) after it (new job refused), reads go on, fsck class %d\n",
           strstr(err, "refuses writes") ? "drive refuses writes" : "I/O error", fr);
    // a lying drive: read-back differs -> VERIFY FAILED, the .ucpart removed, nothing gets the final name
    CHECK(drive_up(&d, &im, 1) == 0, "drive up");
    d.s.corrupt_written = 1;
    const int drops0 = g_drops;
    rc = copy_run(&g_fs, src, 1, "ums0:/", NULL, NULL, elog, NULL, &r, err, sizeof(err));
    CHECK(rc < 0 && strstr(err, "VERIFY FAILED") && g_drops > drops0, "lying drive: rc %d %s", rc, err);
    const uint64_t good = r.files;    // files of one sector (FatFs writes them one block at a time) were not corrupted
    d.s.corrupt_written = 0;
    // nothing partial anywhere, the failing file has no final name, and every final-named file is the source's bytes
    char failed[PATH_LIMIT] = "";
    const char* f0 = strstr(err, "ums0:/");
    if (f0) snprintf(failed, sizeof(failed), "%.*s", (int)strcspn(f0, " "), f0);
    CHECK(failed[0] && !usb_exists(0, failed + 5), "lying drive: %s has no final name", failed);
    CHECK(usb_parts(0, "ums0:/Tree") == 0, "lying drive: no .ucpart left");
    sh("rm -rf '%s/back' && mkdir -p '%s/back'", g_mux.sd, g_mux.sd);
    const char* s6[] = {"ums0:/Tree"};
    CHECK(copy_run(&g_fs, s6, 1, "sdmc:/back", NULL, NULL, elog, NULL, &r, err, sizeof(err)) == 0 && r.files == good &&
              sh("cd '%s/back/Tree' && find . -type f -exec cmp -s '{}' '%s/Tree/{}' ';' -print | wc -l | grep -qx %llu",
                 g_mux.sd, g_mux.sd, (unsigned long long)good) == 0,
          "lying drive: the %llu verified files are the source's bytes (back %llu: %s)", (unsigned long long)good,
          (unsigned long long)r.files, err);
    drive_down(&d);
    CHECK(drive_fsck(&d, &im, out, sizeof(out)) == 0, "fsck after verify failure\n%s", out);
    printf("faults verify: a drive returning other bytes than written -> VERIFY FAILED, .ucpart removed, no final name, fsck clean\n");
    // cancel: the .ucpart of the big file removed
    CHECK(drive_up(&d, &im, 1) == 0, "drive up");
    int calls = 0;
    rc = copy_run(&g_fs, src, 1, "ums0:/", cancel_after, &calls, elog, NULL, &r, err, sizeof(err));
    CHECK(rc == 1 && r.cancelled, "cancel rc %d", rc);
    CHECK(usb_parts(0, "ums0:/Tree") == 0, "cancel: no partial file");
    drive_down(&d);
    CHECK(drive_fsck(&d, &im, out, sizeof(out)) == 0, "fsck after cancel\n%s", out);
    // a read error in a USB source file: the SD .ucpart removed, nothing on SD
    CHECK(drive_up(&d, &im, 1) == 0, "drive up");
    sh("rm -rf '%s/back' && mkdir -p '%s/back'", g_mux.sd, g_mux.sd);
    d.s.fail_read_at = d.s.reads + 300;    // inside the 3 MiB film.mkv (768 READ(10)s), after the listing
    const char* s5[] = {"ums0:/Movies"};
    rc = copy_run(&g_fs, s5, 1, "sdmc:/back", NULL, NULL, elog, NULL, &r, err, sizeof(err));
    CHECK(rc < 0 && strstr(err, "read error"), "USB read error: rc %d %s", rc, err);
    CHECK(sh("test -z \"$(find '%s/back' -type f)\"", g_mux.sd) == 0, "nothing left on SD after a source read error");
    drive_down(&d);
    unlink(d.img);
    printf("faults cancel + source read error: partial files removed (USB and SD), fsck clean\n");
}

// ------------------------------------------------------------------ move (v4)
// The move source tree "Mv" (nested folders, edge sizes, an empty folder) is kept as the reference "ref/Mv" on the host.
static void make_mv(int big) {
    char p[2048];
    sh("rm -rf '%s/ref' && mkdir -p '%s/ref/Mv/A/B' '%s/ref/Mv/Empty'", g_mux.sd, g_mux.sd, g_mux.sd);
    static const size_t sz[] = {0, 1, 600, 4097, 9000, 70000, 3, 1500};
    for (size_t i = 0; i < sizeof(sz) / sizeof(sz[0]); i++) {
        snprintf(p, sizeof(p), "%s/ref/Mv/%s/m%zu long name for the entry.bin", g_mux.sd, i % 3 == 0 ? "." : i % 3 == 1 ? "A" : "A/B", i);
        wfile(p, sz[i], (uint32_t)(900 + i));
    }
    if (big) snprintf(p, sizeof(p), "%s/ref/Mv/A/big.bin", g_mux.sd), wfile(p, (3u << 20) + 77, 901);
}

// The move-cancel tree: two leaf folders of 2 files each, nothing else. Whatever order the folders and files are
// listed in, the first folder visited finishes (its flush, then its 2 sources deleted) before the 3rd file starts.
static void make_mv_cancel(void) {
    char p[2048];
    sh("rm -rf '%s/ref' && mkdir -p '%s/ref/Mv/P' '%s/ref/Mv/Q'", g_mux.sd, g_mux.sd, g_mux.sd);
    static const size_t sz[] = {600, 4097, 9000, 1500};
    for (size_t i = 0; i < sizeof(sz) / sizeof(sz[0]); i++) {
        snprintf(p, sizeof(p), "%s/ref/Mv/%s/c%zu long name for the entry.bin", g_mux.sd, i < 2 ? "P" : "Q", i);
        wfile(p, sz[i], (uint32_t)(950 + i));
    }
}

static int file_eq_ref(const char* rel, const uint8_t* d, size_t n) {
    char hp[2400];
    snprintf(hp, sizeof(hp), "%s/ref/%s", g_mux.sd, rel);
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

// The move invariant: every reference file is at the source with its bytes, or (gone from there) at the destination
// under its final name with its bytes. sd_pre: where the files live on the SD side ("" = sdmc:/, "back/" = sdmc:/back/).
// Returns the number of lost or damaged files; *at_src / *at_dst count where they are.
static int no_loss(int vol, const char* sd_pre, int* at_src_sd, int* at_usb) {
    char cmd[2400], rel[700];
    snprintf(cmd, sizeof(cmd), "cd '%s/ref' && find Mv -type f", g_mux.sd);
    FILE* fl = popen(cmd, "r");
    int bad = 0;
    *at_src_sd = *at_usb = 0;
    while (fl && fgets(rel, sizeof(rel), fl)) {
        rel[strcspn(rel, "\n")] = 0;
        char hp[2400], up[PATH_LIMIT];
        snprintf(hp, sizeof(hp), "%s/%s%s", g_mux.sd, sd_pre, rel);
        snprintf(up, sizeof(up), "ums%d:/%s", vol, rel);
        int on_sd = 0, on_usb = 0;
        FILE* f = fopen(hp, "rb");
        if (f) {
            fseek(f, 0, SEEK_END);
            const size_t n = (size_t)ftell(f);
            fseek(f, 0, SEEK_SET);
            uint8_t* b = malloc(n + 1);
            on_sd = fread(b, 1, n, f) == n && file_eq_ref(rel, b, n) ? 1 : -1;
            fclose(f);
            free(b);
        }
        uint8_t* u = NULL;
        size_t un = 0;
        struct stat st;
        if (vfs_stat(vol, up, &st) == 0) on_usb = read_usb(vol, up, &u, &un) == 0 && file_eq_ref(rel, u, un) ? 1 : -1;
        free(u);
        if (on_sd == 1) (*at_src_sd)++;
        if (on_usb == 1) (*at_usb)++;
        if (on_sd != 1 && on_usb != 1) bad++, printf("    LOST: %s (sd %d usb %d)\n", rel, on_sd, on_usb);
        else if (on_sd == -1) bad++, printf("    DAMAGED on the SD side: %s\n", rel);
    }
    if (fl) pclose(fl);
    return bad;
}

static int count_ref(void) {
    char cmd[1400];
    snprintf(cmd, sizeof(cmd), "find '%s/ref/Mv' -type f | wc -l", g_mux.sd);
    FILE* f = popen(cmd, "r");
    int n = 0;
    if (f && fscanf(f, "%d", &n) != 1) n = 0;
    if (f) pclose(f);
    return n;
}

static int drive_up_from(Drive* d, const Img* im, const char* tmpl) {
    snprintf(d->img, sizeof(d->img), "%s/%s", g_work, im->name);
    if (sh("rm -f '%s' && cp --sparse=always '%s' '%s'", d->img, tmpl, d->img)) return -1;
    return drive_up(d, im, 0);
}

static void test_move(const Img* im) {
    char err[1024], out[16384], usrc[32], dst[16];
    snprintf(usrc, sizeof(usrc), "ums%d:/Mv", im->vol);
    snprintf(dst, sizeof(dst), "ums%d:/", im->vol);
    const char* s_sd[] = {"sdmc:/Mv"};
    const char* s_usb[] = {usrc};
    CopyResult r;
    Drive d;
    memset(&d, 0, sizeof(d));
    make_mv(1);
    const int nref = count_ref();
    // SD -> USB, whole tree: every file moved, the SD tree gone (the empty folder too), USB = reference
    sh("rm -rf '%s/Mv' && cp -r '%s/ref/Mv' '%s/Mv'", g_mux.sd, g_mux.sd, g_mux.sd);
    CHECK(drive_up(&d, im, 1) == 0, "drive up");
    CopyPlan plan;
    CHECK(move_plan(&g_fs, s_sd, 1, dst, &plan, err, sizeof(err)) == 0 && (int)plan.files == nref, "move plan: %s", err);
    int rc = move_run(&g_fs, s_sd, 1, dst, NULL, NULL, elog, NULL, &r, err, sizeof(err));
    int at_sd = 0, at_usb = 0;
    CHECK(rc == 0 && (int)r.moved == nref && r.src_kept == 0 && r.src_dirs_removed == 4, "move SD->USB: rc %d %s (%llu moved, %llu dirs)",
          rc, err, (unsigned long long)r.moved, (unsigned long long)r.src_dirs_removed);
    CHECK(sh("test ! -e '%s/Mv'", g_mux.sd) == 0, "move SD->USB: the SD tree is gone");
    CHECK(no_loss(im->vol, "", &at_sd, &at_usb) == 0 && at_usb == nref && at_sd == 0, "move SD->USB: USB = reference");
    CHECK(usb_exists(im->vol, "/Mv/Empty"), "move SD->USB: the empty folder exists at the destination");
    // USB -> SD back: every file moved, the USB tree gone, SD = reference
    sh("rm -rf '%s/back' && mkdir -p '%s/back'", g_mux.sd, g_mux.sd);
    rc = move_run(&g_fs, s_usb, 1, "sdmc:/back", NULL, NULL, elog, NULL, &r, err, sizeof(err));
    CHECK(rc == 0 && (int)r.moved == nref && !usb_exists(im->vol, "/Mv"), "move USB->SD: rc %d %s", rc, err);
    CHECK(no_loss(im->vol, "back/", &at_sd, &at_usb) == 0 && at_sd == nref && at_usb == 0, "move USB->SD: SD = reference");
    CHECK(sh("diff -r '%s/ref/Mv' '%s/back/Mv' > /dev/null", g_mux.sd, g_mux.sd) == 0, "move USB->SD: tree identical");
    // a file already at the destination with OTHER bytes stays at the source (and so does its folder); with the same
    // bytes the source is deleted
    sh("rm -rf '%s/Mv' && cp -r '%s/ref/Mv' '%s/Mv'", g_mux.sd, g_mux.sd, g_mux.sd);
    CHECK(vfs_mkdir(im->vol, usrc) == 0, "mkdir Mv");
    char up[64];
    snprintf(up, sizeof(up), "%s/m0 long name for the entry.bin", usrc);    // 0 bytes in the reference: same bytes
    CHECK(vwrite_usb(up, "", 0) == 0, "an equal file at the destination");
    snprintf(up, sizeof(up), "%s/m6 long name for the entry.bin", usrc);    // 3 bytes in the reference: other bytes
    CHECK(vwrite_usb(up, "xyz", 3) == 0, "a different file at the destination");
    rc = move_run(&g_fs, s_sd, 1, dst, NULL, NULL, elog, NULL, &r, err, sizeof(err));
    CHECK(rc == 0 && r.same_existing == 1 && r.src_kept == 1 && (int)r.moved == nref - 1 && r.src_dirs_kept == 1 &&
              sh("test -f '%s/Mv/m6 long name for the entry.bin' && test ! -e '%s/Mv/m0 long name for the entry.bin' && "
                 "test ! -e '%s/Mv/A'", g_mux.sd, g_mux.sd, g_mux.sd) == 0,
          "move with existing files: rc %d %s (same %llu kept %llu moved %llu)", rc, err, (unsigned long long)r.same_existing,
          (unsigned long long)r.src_kept, (unsigned long long)r.moved);
    // a USB drive that rejects SYNCHRONIZE CACHE cannot confirm the verified bytes are on its medium: SD -> USB move =
    // copy + verify, every SD original kept (the plan says so up front); USB -> SD still moves (the SD flush is the FS)
    {
        sh("rm -rf '%s/Mv' && cp -r '%s/ref/Mv' '%s/Mv'", g_mux.sd, g_mux.sd, g_mux.sd);
        const char* d0[] = {usrc};
        (void)delete_tree(&g_fs, d0, 1, elog, NULL, err, sizeof(err));
        d.s.sync_illegal = 1;
        d.b.sync_unsupported = 0;
        CopyPlan p0;
        CHECK(move_plan(&g_fs, s_sd, 1, dst, &p0, err, sizeof(err)) == 0 && p0.dst_no_flush == 1, "no-SYNC drive: plan says copy only: %s", err);
        rc = move_run(&g_fs, s_sd, 1, dst, NULL, NULL, elog, NULL, &r, err, sizeof(err));
        CHECK(rc == 0 && r.moved == 0 && (int)r.src_no_flush == nref && (int)r.files == nref &&
                  no_loss(im->vol, "", &at_sd, &at_usb) == 0 && at_sd == nref && at_usb == nref,
              "no-SYNC drive: SD -> USB move copied + verified, every original kept (rc %d, moved %llu, kept %llu) %s", rc,
              (unsigned long long)r.moved, (unsigned long long)r.src_no_flush, err);
        // the same through the per-file path (no defer_sync: drop_source's own flush before each delete), as a job to a
        // destination without per-folder flushing runs it
        (void)delete_tree(&g_fs, d0, 1, elog, NULL, err, sizeof(err));
        FsOps nodefer = g_fs;
        nodefer.defer_sync = NULL;
        rc = move_run(&nodefer, s_sd, 1, dst, NULL, NULL, elog, NULL, &r, err, sizeof(err));
        CHECK(rc == 0 && r.moved == 0 && (int)r.src_no_flush == nref && (int)r.files == nref &&
                  no_loss(im->vol, "", &at_sd, &at_usb) == 0 && at_sd == nref && at_usb == nref,
              "no-SYNC drive, per-file path: SD -> USB move copied + verified, every original kept (rc %d, moved %llu, "
              "kept %llu) %s", rc, (unsigned long long)r.moved, (unsigned long long)r.src_no_flush, err);
        sh("rm -rf '%s/Mv' '%s/back' && mkdir -p '%s/back'", g_mux.sd, g_mux.sd, g_mux.sd);
        rc = move_run(&g_fs, s_usb, 1, "sdmc:/back", NULL, NULL, elog, NULL, &r, err, sizeof(err));
        CHECK(rc == 0 && (int)r.moved == nref && !usb_exists(im->vol, "/Mv"), "no-SYNC drive: USB -> SD move still moves: %s", err);
        d.s.sync_illegal = 0;
        d.b.sync_unsupported = 0;
        sh("rm -rf '%s/back'", g_mux.sd);
    }
    // refusals: protected paths and their parents (source side), protected destination; nothing written or deleted
    sh("mkdir -p '%s/switch/usbcopy' '%s/Nintendo' && echo l > '%s/switch/usbcopy/usbcopy.log' && echo o > '%s/switch/other.nro'",
       g_mux.sd, g_mux.sd, g_mux.sd, g_mux.sd);
    const uint64_t w0 = d.s.writes;
    static const char* const prot[] = {"sdmc:/switch", "sdmc:/Nintendo", "sdmc:/switch/usbcopy", "sdmc:/hbmenu.nro"};
    sh("echo h > '%s/hbmenu.nro'", g_mux.sd);
    for (size_t i = 0; i < sizeof(prot) / sizeof(prot[0]); i++) {
        const char* s1[] = {prot[i]};
        CHECK(move_plan(&g_fs, s1, 1, dst, &plan, err, sizeof(err)) == -EPERM &&
                  move_run(&g_fs, s1, 1, dst, NULL, NULL, elog, NULL, &r, err, sizeof(err)) == -EPERM && r.files == 0,
              "move of %s refused: %s", prot[i], err);
    }
    CHECK(path_deletable("sdmc:/switch/other.nro") && !path_deletable("sdmc:/switch") && !path_deletable("sdmc:/SWITCH") &&
              !path_deletable("sdmc:/") && !path_deletable("ums0:/") && path_deletable("ums0:/switch") &&
              !path_deletable("sdmc:/switch/usbcopy.nro") && !path_deletable("sdmc:/switch/usbtool.nro") &&
              !path_deletable("sdmc:/switch/usbtool") && path_deletable("sdmc:/switchx"), "path_deletable rules");
    const char* s2[] = {"sdmc:/switch/other.nro"};
    CHECK(move_run(&g_fs, s2, 1, dst, NULL, NULL, elog, NULL, &r, err, sizeof(err)) == 0 && r.moved == 1 &&
              sh("test ! -e '%s/switch/other.nro' && test -f '%s/switch/usbcopy/usbcopy.log'", g_mux.sd, g_mux.sd) == 0,
          "an unprotected file next to protected ones moves: %s", err);
    CHECK(d.s.writes > w0, "(that move wrote)");
    const char* s3[] = {"ums0:/other.nro"};
    CHECK(move_plan(&g_fs, s3, 1, "sdmc:/Nintendo", &plan, err, sizeof(err)) == -EPERM, "move into sdmc:/Nintendo refused");
    sh("rm -rf '%s/switch' '%s/Nintendo' '%s/hbmenu.nro' '%s/Mv' '%s/back'", g_mux.sd, g_mux.sd, g_mux.sd, g_mux.sd, g_mux.sd);
    drive_down(&d);
    CHECK(drive_fsck(&d, im, out, sizeof(out)) == 0, "fsck after the moves (%s)\n%s", im->name, out);
    unlink(d.img);
    printf("move %s (%s): SD->USB and USB->SD of %d files + 4 folders: sources deleted only after verify, emptied "
           "folders removed, trees identical; equal existing file -> source deleted, different -> kept with its folder; "
           "protected paths / parents / destination refused; a drive without SYNCHRONIZE CACHE: SD -> USB copies and keeps "
           "every original; fsck clean\n", im->name, d.exfat ? "exFAT" : "FAT32", nref);
}

// A move cut (the drive dies) at EVERY WRITE(10) of the job, both directions; at every cut point, after a re-plug: no
// reference file is lost or damaged (each is at its source with its bytes, or at the destination under its final name
// with its bytes), fsck is clean or cut-benign / torn in-flight entry; the same move then run again completes and leaves
// every file at the destination. Also verify failure, a source read error and cancel in the middle of a move.
static void test_move_cut(const Img* im) {
    char err[1024], out[16384], usrc[32], dst[16], tmpl[1200];
    snprintf(usrc, sizeof(usrc), "ums%d:/Mv", im->vol);
    snprintf(dst, sizeof(dst), "ums%d:/", im->vol);
    const char* s_sd[] = {"sdmc:/Mv"};
    const char* s_usb[] = {usrc};
    CopyResult r;
    Drive d;
    memset(&d, 0, sizeof(d));
    make_mv(0);
    const int nref = count_ref();
    int lost = 0, points = 0, torn = 0, redone = 0, at_sd = 0, at_usb = 0, stopped_mid = 0, torn_rerun = 0;
    // SD -> USB: the uncut job's WRITE(10) count
    sh("rm -rf '%s/Mv' && cp -r '%s/ref/Mv' '%s/Mv'", g_mux.sd, g_mux.sd, g_mux.sd);
    CHECK(drive_up(&d, im, 1) == 0, "drive up");
    uint64_t w0 = d.s.writes;
    CHECK(move_run(&g_fs, s_sd, 1, dst, NULL, NULL, elog, NULL, &r, err, sizeof(err)) == 0, "uncut move: %s", err);
    const uint64_t total = d.s.writes - w0;
    drive_down(&d);
    for (uint64_t k = 1; k <= total; k++) {
        copy_forget_parts();
        sh("rm -rf '%s/Mv' && cp -r '%s/ref/Mv' '%s/Mv'", g_mux.sd, g_mux.sd, g_mux.sd);
        CHECK(drive_up(&d, im, 1) == 0, "drive up");
        d.s.die_at_write = d.s.writes + k;
        const int rc = move_run(&g_fs, s_sd, 1, dst, NULL, NULL, elog, NULL, &r, err, sizeof(err));
        CHECK(rc < 0 && d.b.dead && d.s.calls_after_dead == 0, "SD->USB cut %llu: rc %d, %llu calls after the death",
              (unsigned long long)k, rc, (unsigned long long)d.s.calls_after_dead);
        stopped_mid += r.moved > 0 && (int)r.moved < nref;
        drive_down(&d);
        points++;
        const int fr = drive_fsck(&d, im, out, sizeof(out));
        CHECK(fr == 0 || fr == 1 || fr == 3, "SD->USB cut %llu: fsck class %d\n%s", (unsigned long long)k, fr, out);
        torn += fr == 3;
        CHECK(drive_up(&d, im, 0) == 0, "re-plug");
        const int b = no_loss(im->vol, "", &at_sd, &at_usb);
        lost += b;
        CHECK(b == 0, "SD->USB cut %llu: %d files lost or damaged", (unsigned long long)k, b);
        const int rc2 = move_run(&g_fs, s_sd, 1, dst, NULL, NULL, elog, NULL, &r, err, sizeof(err));
        CHECK(rc2 == 0 || fr == 3, "SD->USB cut %llu: the move run again: %d %s", (unsigned long long)k, rc2, err);
        if (rc2 == 0) {
            redone++;
            CHECK(no_loss(im->vol, "", &at_sd, &at_usb) == 0 && at_usb == nref && at_sd == 0 &&
                      sh("test ! -e '%s/Mv'", g_mux.sd) == 0 && usb_parts(im->vol, dst) == 0,
                  "SD->USB cut %llu: after the re-run every file is on USB only (sd %d usb %d)", (unsigned long long)k, at_sd, at_usb);
        } else {
            CHECK(no_loss(im->vol, "", &at_sd, &at_usb) == 0, "SD->USB cut %llu: torn: re-run lost nothing", (unsigned long long)k);
        }
        drive_down(&d);
        const int f2 = drive_fsck(&d, im, out, sizeof(out));
        // after a torn in-flight entry the re-run may reuse its slots ("a new long file name starts within an old
        // one"): then the checker's own repair must give a clean volume (every file was checked byte-exact above)
        int rep2 = 0;
        if (fr == 3 && f2 >= 2) {
            char scratch[1300];
            snprintf(scratch, sizeof(scratch), "%s.rep2", d.img);
            rep2 = fsck_part(d.img, d.pe.start, d.pe.count, im->block, d.exfat, 1, scratch, out, sizeof(out));
            unlink(scratch);
            torn_rerun++;
        }
        CHECK(f2 == 0 || f2 == 1 || (fr == 3 && (f2 == 3 || rep2 == 0)), "SD->USB cut %llu: fsck after the re-run %d (repair %d)\n%s",
              (unsigned long long)k, f2, rep2, out);
    }
    printf("move-cut %s SD->USB: %d files, cut at each of the %llu WRITE(10)s: 0 lost / damaged at every cut (%d cuts "
           "stopped between files), 0 calls after the death, fsck clean / cut-benign (torn in-flight entry %d); the move run "
           "again finished with every file on USB only %d of %d (after a torn entry, %d re-runs left a long-name inconsistency the "
           "checker's repair cleans)\n", im->name, nref, (unsigned long long)total, stopped_mid, torn, redone, points, torn_rerun);
    // USB -> SD: the source tree is on USB (a template image), the cuts hit the deletions
    copy_forget_parts();
    sh("rm -rf '%s/Mv' && cp -r '%s/ref/Mv' '%s/Mv'", g_mux.sd, g_mux.sd, g_mux.sd);
    CHECK(drive_up(&d, im, 1) == 0, "drive up");
    CHECK(copy_run(&g_fs, s_sd, 1, dst, NULL, NULL, elog, NULL, &r, err, sizeof(err)) == 0, "template copy: %s", err);
    drive_down(&d);
    snprintf(tmpl, sizeof(tmpl), "%s/mv-template.img", g_work);
    sh("rm -f '%s' && cp --sparse=always '%s' '%s' && rm -rf '%s/Mv'", tmpl, d.img, tmpl, g_mux.sd);
    CHECK(drive_up_from(&d, im, tmpl) == 0, "drive up");
    sh("rm -rf '%s/back' && mkdir -p '%s/back'", g_mux.sd, g_mux.sd);
    w0 = d.s.writes;
    CHECK(move_run(&g_fs, s_usb, 1, "sdmc:/back", NULL, NULL, elog, NULL, &r, err, sizeof(err)) == 0, "uncut move back: %s", err);
    const uint64_t total2 = d.s.writes - w0;
    drive_down(&d);
    int points2 = 0, torn2 = 0, redone2 = 0, alias2 = 0;
    for (uint64_t k = 1; k <= total2; k++) {
        sh("rm -rf '%s/back' && mkdir -p '%s/back'", g_mux.sd, g_mux.sd);
        CHECK(drive_up_from(&d, im, tmpl) == 0, "drive up");
        d.s.die_at_write = d.s.writes + k;
        const int rc = move_run(&g_fs, s_usb, 1, "sdmc:/back", NULL, NULL, elog, NULL, &r, err, sizeof(err));
        CHECK(rc < 0 && d.b.dead && d.s.calls_after_dead == 0, "USB->SD cut %llu: rc %d", (unsigned long long)k, rc);
        drive_down(&d);
        points2++;
        const int fr = drive_fsck(&d, im, out, sizeof(out));
        CHECK(fr == 0 || fr == 1 || fr == 3, "USB->SD cut %llu: fsck class %d\n%s", (unsigned long long)k, fr, out);
        torn2 += fr == 3;
        CHECK(drive_up(&d, im, 0) == 0, "re-plug");
        const int b = no_loss(im->vol, "back/", &at_sd, &at_usb);
        lost += b;
        CHECK(b == 0, "USB->SD cut %llu: %d files lost or damaged", (unsigned long long)k, b);
        CHECK(sh("test -z \"$(find '%s/back' -name '*.ucpart')\"", g_mux.sd) == 0, "USB->SD cut %llu: no .ucpart on SD", (unsigned long long)k);
        const int rc2 = move_run(&g_fs, s_usb, 1, "sdmc:/back", NULL, NULL, elog, NULL, &r, err, sizeof(err));
        if (rc2 == 0) {
            redone2++;
            CHECK(no_loss(im->vol, "back/", &at_sd, &at_usb) == 0 && at_sd == nref && at_usb == 0 && !usb_exists(im->vol, "/Mv"),
                  "USB->SD cut %llu: after the re-run every file is on SD only", (unsigned long long)k);
        } else if (rc2 == -ENOENT && no_loss(im->vol, "back/", &at_sd, &at_usb) == 0 && at_sd == nref) {
            redone2++;    // cut in the very last step (the emptied source folder removed, the reply lost): all moved
        } else if (rc2 == -EPERM && strstr(err, "~") && no_loss(im->vol, "back/", &at_sd, &at_usb) == 0) {
            alias2++;    // the cut lost a long name on USB: only its 8.3 alias is left, which the SD side refuses
        } else {
            CHECK(fr == 3 && no_loss(im->vol, "back/", &at_sd, &at_usb) == 0, "USB->SD cut %llu: re-run %d %s", (unsigned long long)k, rc2, err);
        }
        drive_down(&d);
    }
    printf("move-cut %s USB->SD: cut at each of the %llu WRITE(10)s (the source deletions): 0 lost / damaged, no .ucpart "
           "on SD, fsck clean / cut-benign (torn %d); re-run finished with every file on SD only %d of %d (refused up front: a "
           "cut left only a file's 8.3 alias, which SD refuses, %d)\n", im->name, (unsigned long long)total2, torn2, redone2,
           points2, alias2);
    // a lying drive (SD -> USB): VERIFY FAILED stops the move; that file and every later one keep their source (the
    // simulator corrupts only multi-block WRITE(10)s: FatFs writes those only with clusters > 1 sector, i.e. on exFAT here)
    sh("rm -rf '%s/Mv' && cp -r '%s/ref/Mv' '%s/Mv'", g_mux.sd, g_mux.sd, g_mux.sd);
    copy_forget_parts();
    CHECK(drive_up(&d, im, 1) == 0, "drive up");
    int rc = 0;
    if (d.exfat) {
        d.s.corrupt_written = 1;
        rc = move_run(&g_fs, s_sd, 1, dst, NULL, NULL, elog, NULL, &r, err, sizeof(err));
        d.s.corrupt_written = 0;
        const int b = no_loss(im->vol, "", &at_sd, &at_usb);
        CHECK(rc < 0 && strstr(err, "VERIFY FAILED") && b == 0 && at_sd + at_usb >= nref && (int)r.moved <= at_usb &&
                  at_sd == nref - (int)r.moved, "move verify failure: rc %d %s (moved %llu, usb %d sd %d)", rc, err,
              (unsigned long long)r.moved, at_usb, at_sd);
    }
    // cancel in the middle (in the 3rd file, after the first folder's 2 sources were deleted): the cancelled file keeps
    // its source. Its own tree (make_mv_cancel), so the outcome does not depend on the order the host lists folders in
    // (the Mv tree's first non-empty folder flush can come after its last file); ref/Mv is restored afterwards.
    drive_down(&d);
    make_mv_cancel();
    const int ncan = count_ref();
    sh("rm -rf '%s/Mv' && cp -r '%s/ref/Mv' '%s/Mv'", g_mux.sd, g_mux.sd, g_mux.sd);
    CHECK(drive_up(&d, im, 1) == 0, "drive up");
    rc = move_run(&g_fs, s_sd, 1, dst, cancel_files, NULL, elog, NULL, &r, err, sizeof(err));
    CHECK(ncan == 4 && rc == 1 && r.moved == 2 && no_loss(im->vol, "", &at_sd, &at_usb) == 0 && at_sd == 2 &&
              usb_parts(im->vol, dst) == 0, "move cancel: rc %d moved %llu (want 2) sd %d (want 2) of %d", rc,
          (unsigned long long)r.moved, at_sd, ncan);
    drive_down(&d);
    CHECK(drive_fsck(&d, im, out, sizeof(out)) == 0, "fsck after the move cancel\n%s", out);
    make_mv(0);
    // a read error in a USB source file (USB -> SD): stops, the file stays on USB, nothing partial on SD
    sh("rm -rf '%s/back' && mkdir -p '%s/back' && rm -rf '%s/Mv'", g_mux.sd, g_mux.sd, g_mux.sd);
    CHECK(drive_up_from(&d, im, tmpl) == 0, "drive up");
    d.s.fail_read_at = d.s.reads + 12;
    rc = move_run(&g_fs, s_usb, 1, "sdmc:/back", NULL, NULL, elog, NULL, &r, err, sizeof(err));
    d.s.fail_read_at = 0;
    CHECK(rc < 0 && no_loss(im->vol, "back/", &at_sd, &at_usb) == 0 &&
              sh("test -z \"$(find '%s/back' -name '*.ucpart')\"", g_mux.sd) == 0, "move USB read error: rc %d %s", rc, err);
    drive_down(&d);
    // a source drive that latched a write failure: the move is refused before anything is copied (its sources could
    // not be deleted)
    sh("rm -rf '%s/back' && mkdir -p '%s/back'", g_mux.sd, g_mux.sd);
    CHECK(drive_up_from(&d, im, tmpl) == 0, "drive up");
    d.s.medium_err_at_write = d.s.writes + 1;
    char wp[64];
    snprintf(wp, sizeof(wp), "ums%d:/wf.bin", im->vol);
    (void)vwrite_usb(wp, "x", 1);
    CopyPlan plan;
    CHECK(d.b.write_failed && move_plan(&g_fs, s_usb, 1, "sdmc:/back", &plan, err, sizeof(err)) < 0 &&
              move_run(&g_fs, s_usb, 1, "sdmc:/back", NULL, NULL, elog, NULL, &r, err, sizeof(err)) < 0 && r.files == 0 &&
              sh("test -z \"$(ls -A '%s/back')\"", g_mux.sd) == 0, "move from a drive that refuses writes: refused up front: %s", err);
    drive_down(&d);
    unlink(d.img);
    unlink(tmpl);
    CHECK(lost == 0, "%s: %d files lost over all cut points", im->name, lost);
    sh("rm -rf '%s/back' '%s/Mv' '%s/ref'", g_mux.sd, g_mux.sd, g_mux.sd);
    printf("move-faults %s: verify failure stops the move (failed + later files keep their source), cancel keeps the "
           "file in flight at its source, a USB read error leaves the file on USB and nothing partial on SD\n", im->name);
}

// ------------------------------------------------------------------ 4.2.1: the two deferred-flush fixes
// (1) the job buffer malloc(COPY_CHUNK) fails: the job returns -ENOMEM and per-file flushing is still on (defer_sync(1)
//     comes after the malloc), so a later USB file close sends its SYNCHRONIZE CACHE again;
// (2) a deferred move cancelled inside its first folder: no source is deleted, and the files already copied get ONE
//     flush (the cancel branch) that reaches the drive. app_test is linked with -Wl,--wrap=malloc for (1).
static int g_fail_chunk;    // 1: the next malloc(COPY_CHUNK) returns NULL
void* __real_malloc(size_t n);
void* __wrap_malloc(size_t n);
void* __wrap_malloc(size_t n) {
    if (g_fail_chunk && n == COPY_CHUNK) {
        g_fail_chunk = 0;
        return NULL;
    }
    return __real_malloc(n);
}

static int cancel_third(void* ctx, const CopyProgress* p) {
    (void)ctx;
    return p->files_done >= 2;
}

static int sd_count(const char* dir) {
    char cmd[1400];
    snprintf(cmd, sizeof(cmd), "find '%s/%s' -type f | wc -l", g_mux.sd, dir);
    FILE* f = popen(cmd, "r");
    int n = -1;
    if (f && fscanf(f, "%d", &n) != 1) n = -1;
    if (f) pclose(f);
    return n;
}

static void test_defer(const Img* im) {
    char err[1024], out[16384], dst[16], p[2048];
    snprintf(dst, sizeof(dst), "ums%d:/", im->vol);
    sh("rm -rf '%s/Df' && mkdir -p '%s/Df'", g_mux.sd, g_mux.sd);
    for (int i = 0; i < 6; i++) snprintf(p, sizeof(p), "%s/Df/d%d.bin", g_mux.sd, i), wfile(p, 3000 + 1000 * (size_t)i, 700u + (uint32_t)i);
    Drive d;
    memset(&d, 0, sizeof(d));
    CHECK(drive_up(&d, im, 1) == 0, "defer: drive up");
    const char* src[] = {"sdmc:/Df"};
    CopyResult r;
    // (1) malloc failure
    g_defer_on = 0;
    g_fail_chunk = 1;
    uint64_t w0 = d.s.writes;
    int rc = copy_run(&g_fs, src, 1, dst, NULL, NULL, elog, NULL, &r, err, sizeof(err));
    CHECK(rc == -ENOMEM && g_fail_chunk == 0 && g_defer_on == 0 && d.s.writes == w0 && !usb_exists(im->vol, "/Df"),
          "defer: malloc failure: rc %d (want %d), buffer malloc hit %d, deferral left %s, %llu writes", rc, -ENOMEM,
          g_fail_chunk == 0, g_defer_on ? "ON" : "off", (unsigned long long)(d.s.writes - w0));
    uint64_t y0 = d.s.syncs;
    char up[64];
    snprintf(up, sizeof(up), "ums%d:/after-oom.txt", im->vol);
    CHECK(vwrite_usb(up, "x", 1) == 0 && d.s.syncs > y0, "defer: after the failed job a USB close flushes again (%llu SYNCs)",
          (unsigned long long)(d.s.syncs - y0));
    diskio_defer_sync(0), g_defer_on = 0;    // a mutant must not spoil the next case
    // (2) a deferred move cancelled after 2 of 6 files
    const int f0 = g_flush_calls;
    y0 = d.s.syncs;
    rc = move_run(&g_fs, src, 1, dst, cancel_third, NULL, elog, NULL, &r, err, sizeof(err));
    int at_usb = 0;
    for (int i = 0; i < 6; i++) {
        snprintf(up, sizeof(up), "/Df/d%d.bin", i);
        at_usb += usb_exists(im->vol, up);
    }
    const int nflush = g_flush_calls - f0;
    CHECK(rc == 1 && r.moved == 0 && r.flushes == 0 && sd_count("Df") == 6 && at_usb >= 2 && at_usb < 6,
          "defer: cancelled move: rc %d moved %llu flushes %llu, %d sources at SD (want 6), %d copied", rc,
          (unsigned long long)r.moved, (unsigned long long)r.flushes, sd_count("Df"), at_usb);
    // move_plan's probe flush + exactly one flush in the cancel branch, both sent to the drive
    CHECK(nflush == 2 && d.s.syncs - y0 == 2 && g_defer_on == 0, "defer: cancelled move: %d flushes (want plan 1 + cancel 1), "
          "%llu SYNCs reached the drive (want 2), deferral %s", nflush, (unsigned long long)(d.s.syncs - y0), g_defer_on ? "ON" : "off");
    diskio_defer_sync(0), g_defer_on = 0;
    CHECK(d.s.violations == 0, "defer: device violations %d", d.s.violations);
    drive_down(&d);
    const int fr = drive_fsck(&d, im, out, sizeof(out));
    CHECK(fr == 0, "defer: fsck (%s): %d\n%s", im->name, fr, out);
    printf("defer %s: malloc failure -> -ENOMEM, deferral off, next close flushes; cancelled move after %d of 6: 0 sources "
           "deleted, %d flushes (plan + cancel), fsck clean\n", im->name, at_usb, nflush);
    sh("rm -rf '%s/Df'", g_mux.sd);
    unlink(d.img);
}

int main(int argc, char** argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    ulog_set(logfn, 0);
    g_images = argc > 1 ? argv[1] : "usbfs2rw/test/images";
    g_work = argc > 2 ? argv[2] : "build/host/work";
    if (sh("mkdir -p '%s' && rm -rf '%s/sd' && mkdir -p '%s/sd'", g_work, g_work, g_work)) return 2;
    char abs_work[900];
    if (!realpath(g_work, abs_work)) return 2;
    snprintf(g_mux.sd, sizeof(g_mux.sd), "%s/sd", abs_work);    // absolute: the shell checks cd into it
    test_shatest();
    test_paths();
    static const Img tree[] = {{"fat32-mbr.img", 512, 0}, {"mbr-exfat.img", 512, 0}, {"gpt4k-fat32.img", 4096, 0},
                               {"gpt4k.img", 4096, 1}, {"gpt-fat16-exfat.img", 512, 1}};
    for (size_t i = 0; i < sizeof(tree) / sizeof(tree[0]); i++) test_tree(&tree[i]);
    test_refuse();
    static const Img nm[] = {{"fat32-mbr.img", 512, 0}, {"mbr-exfat.img", 512, 0}, {"gpt-fat16-exfat.img", 512, 1}};
    for (size_t i = 0; i < sizeof(nm) / sizeof(nm[0]); i++) test_names(&nm[i]);
    for (size_t i = 0; i < sizeof(nm) / sizeof(nm[0]); i++) test_move_within(&nm[i]);
    test_review();
    static const Img cut[] = {{"fat32-mbr.img", 512, 0}, {"mbr-exfat.img", 512, 0}, {"gpt4k-fat32.img", 4096, 0}};
    for (size_t i = 0; i < sizeof(cut) / sizeof(cut[0]); i++) test_cut(&cut[i]);
    static const Img tw_ex = {"mbr-exfat.img", 512, 0}, tw_fat = {"fat32-mbr.img", 512, 0};
    test_twin(&tw_ex, 2);
    test_twin(&tw_fat, 2);
    test_faults();
    static const Img mv[] = {{"fat32-mbr.img", 512, 0}, {"mbr-exfat.img", 512, 0}, {"gpt4k-fat32.img", 4096, 0}};
    for (size_t i = 0; i < sizeof(mv) / sizeof(mv[0]); i++) test_move(&mv[i]);
    static const Img mvc[] = {{"fat32-mbr.img", 512, 0}, {"mbr-exfat.img", 512, 0}};
    for (size_t i = 0; i < sizeof(mvc) / sizeof(mvc[0]); i++) test_move_cut(&mvc[i]);
    static const Img df[] = {{"fat32-mbr.img", 512, 0}, {"mbr-exfat.img", 512, 0}};
    for (size_t i = 0; i < sizeof(df) / sizeof(df[0]); i++) test_defer(&df[i]);
    // 4.3.0: the copy and move cut sweeps again with 16 KiB WRITE(10)s offered (blk_write: whole 16 KiB units at
    // unit-aligned LBAs; the cut lands inside a 16 KiB command too); the stock images' clusters are < 16 KiB
    // FatFs writes at most one cluster per disk_write: big-cluster volumes (exFAT 256 KiB whole disk, FAT32 16 KiB MBR)
    snprintf(g_bigdir, sizeof(g_bigdir), "%s/big", abs_work);
    CHECK(sh("rm -rf '%s' && mkdir -p '%s' && cd '%s' && truncate -s 256M big-exfat256k.img && mkfs.exfat -q -c 256K "
             "big-exfat256k.img > /dev/null && truncate -s 1100M big-fat32-16k.img && printf 'label: dos\\nstart=2048, type=c\\n' "
             "| sfdisk -q big-fat32-16k.img && mkfs.vfat -F 32 -s 32 --offset 2048 big-fat32-16k.img > /dev/null",
             g_bigdir, g_bigdir, g_bigdir) == 0, "write16: big-cluster images made");
    static const Img big[] = {{"big-exfat256k.img", 512, 0}, {"big-fat32-16k.img", 512, 0}};
    const uint64_t w0 = g_w16;
    g_write16 = 1;
    for (size_t i = 0; i < sizeof(big) / sizeof(big[0]); i++) test_cut(&big[i]);
    for (size_t i = 0; i < sizeof(big) / sizeof(big[0]); i++) test_move_cut(&big[i]);
    g_write16 = 0;
    sh("rm -rf '%s'", g_bigdir);
    CHECK(g_w16 - w0 > 0 && g_w16_unaligned == 0 && w0 == 0 && g_w16_violations == 0, "write16: %llu 16 KiB WRITE(10)s in "
          "the second pass (%llu in the first), %llu at an unaligned LBA, %llu device violations", (unsigned long long)(g_w16 - w0),
          (unsigned long long)w0, (unsigned long long)g_w16_unaligned, (unsigned long long)g_w16_violations);
    printf("write16: copy + move cut sweeps with 16 KiB WRITE(10)s: %llu of them, all at 16 KiB-aligned LBAs\n",
           (unsigned long long)(g_w16 - w0));
    printf("fsck: %d runs, %d clean\n", g_fsck_runs, g_fsck_clean);
    if (g_fail) {
        printf("app_test: FAILED %d of %d cases\n", g_fail, g_cases);
        return 1;
    }
    printf("app_test: PASS %d cases, %d fsck runs clean\n", g_cases, g_fsck_clean);
    return 0;
}
