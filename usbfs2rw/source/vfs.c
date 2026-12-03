// usbfs2rw vfs: read-write file/directory API over FatFs (see vfs.h).
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include "ff.h"
#include "vfs.h"
#include "ulog.h"

struct VfsFile {
    FIL fil;
    int vol;
    int open;
    int writable;             // opened O_WRONLY / O_RDWR
    int append;               // O_APPEND: every write goes to the end
    struct VfsFile* next;     // the list of open files (synced and closed by vfs_unmount)
};
struct VfsDir {
    DIR dir;
    int vol;
    int open;
};
size_t vfs_file_size(void) { return sizeof(VfsFile); }
size_t vfs_dir_size(void) { return sizeof(VfsDir); }

static FATFS g_fs[VFS_MAX_VOLUMES];
static VfsFile* g_files;    // every open VfsFile
static Blk* g_blk[VFS_MAX_VOLUMES];
static int g_wf_remounted[VFS_MAX_VOLUMES];
static int g_mounted[VFS_MAX_VOLUMES];
static uint64_t g_start[VFS_MAX_VOLUMES], g_count[VFS_MAX_VOLUMES];

static int err(FRESULT r) {
    switch (r) {
    case FR_OK: return 0;
    case FR_NO_FILE:
    case FR_NO_PATH: return -ENOENT;
    case FR_INVALID_NAME: return -EINVAL;
    case FR_DENIED: return -EACCES;
    case FR_EXIST: return -EEXIST;
    case FR_INVALID_OBJECT: return -EBADF;
    case FR_WRITE_PROTECTED: return -EROFS;
    case FR_INVALID_DRIVE:
    case FR_NOT_ENABLED:
    case FR_NO_FILESYSTEM: return -ENODEV;
    case FR_TIMEOUT:
    case FR_LOCKED: return -EBUSY;
    case FR_NOT_ENOUGH_CORE: return -ENOMEM;
    case FR_TOO_MANY_OPEN_FILES: return -EMFILE;
    case FR_INVALID_PARAMETER: return -EINVAL;
    default: return -EIO;    // FR_DISK_ERR, FR_INT_ERR, FR_NOT_READY, FR_MKFS_ABORTED
    }
}

const char* vfs_fs_name(int t) {
    return t == VFS_FS_FAT12 ? "FAT12" : t == VFS_FS_FAT16 ? "FAT16" : t == VFS_FS_FAT32 ? "FAT32" : t == VFS_FS_EXFAT ? "exFAT" : "none";
}

static void after_write_failure(int vol);
static int vol_ok(int vol) {
    if (vol < 0 || vol >= VFS_MAX_VOLUMES || !g_mounted[vol]) return 0;
    after_write_failure(vol);
    return 1;
}

// "dev:/a/b" or "/a/b" -> "N:/a/b". -ENAMETOOLONG / -EINVAL (a second ':' or a control character).
static int fpath(int vol, const char* path, char* out, size_t outsz) {
    if (!path) return -EINVAL;
    const char* c = strchr(path, ':');
    const char* p = c ? c + 1 : path;
    if (strchr(p, ':')) return -EINVAL;
    for (const char* q = p; *q; q++)
        if ((unsigned char)*q < 0x20) return -EINVAL;
    const int n = snprintf(out, outsz, "%d:%s%s", vol, *p == '/' ? "" : "/", p);
    if (n < 0 || (size_t)n >= outsz) return -ENAMETOOLONG;
    return 0;
}

static int is_root(const char* fp) { return fp[2] == '/' && fp[3] == 0; }

// After a failed write, FatFs's sector window can stay dirty, and every later window move would try to write it again
// (and fail): reads would fail too. So once the drive latched write_failed, the volume is remounted, once: the unwritten
// state is dropped (what reached the drive stays, as after a cut), the files open on it become invalid (EBADF), FatFs
// then refuses every write (STA_PROTECT -> EROFS), and reads go on.
static void list_remove(VfsFile* f);
static void after_write_failure(int vol) {
    if (vol < 0 || vol >= VFS_MAX_VOLUMES || !g_mounted[vol] || !g_blk[vol] || !g_blk[vol]->write_failed ||
        g_wf_remounted[vol])
        return;
    g_wf_remounted[vol] = 1;
    for (VfsFile* f = g_files; f;) {
        VfsFile* nx = f->next;
        if (f->open && f->vol == vol) f->open = 0, list_remove(f);
        f = nx;
    }
    char drv[4] = {(char)('0' + vol), ':', 0, 0};
    f_mount(NULL, drv, 0);
    const FRESULT r = f_mount(&g_fs[vol], drv, 1);
    ulog(0, "vfs: volume %d: a write failed; remounted (rc %d): no further writes, reads go on, open files closed", vol,
         (int)r);
}

static void list_add(VfsFile* f) {
    f->next = g_files;
    g_files = f;
}

static void list_remove(VfsFile* f) {
    for (VfsFile** p = &g_files; *p; p = &(*p)->next)
        if (*p == f) {
            *p = f->next;
            break;
        }
    f->next = NULL;
}

// 1 when the object exists (f_stat FR_OK), and its attributes in *attr.
static int exists(const char* fp, BYTE* attr) {
    FILINFO fi;
    memset(&fi, 0, sizeof(fi));
    if (f_stat(fp, &fi) != FR_OK) return 0;
    if (attr) *attr = fi.fattrib;
    return 1;
}

int vfs_mount(int vol, Blk* b, uint64_t start, uint64_t count, int* fstype) {
    *fstype = VFS_FS_NONE;
    if (vol < 0 || vol >= VFS_MAX_VOLUMES || g_mounted[vol] || !b || b->dead) return -EINVAL;
    diskio_attach(vol, b, start, count);
    char drv[4] = {(char)('0' + vol), ':', 0, 0};
    const FRESULT r = f_mount(&g_fs[vol], drv, 1);    // 1 = mount now (reads the boot record only)
    if (r != FR_OK) {
        f_mount(NULL, drv, 0);
        diskio_detach(vol);
        ulog(1, "vfs: volume %d (start %llu): f_mount rc=%d", vol, (unsigned long long)start, (int)r);
        return err(r);
    }
    g_mounted[vol] = 1;
    g_blk[vol] = b;
    g_wf_remounted[vol] = 0;
    g_start[vol] = start;
    g_count[vol] = count;
    *fstype = g_fs[vol].fs_type;    // FS_FAT12 1, FS_FAT16 2, FS_FAT32 3, FS_EXFAT 4 == VFS_FS_*
    return 0;
}

void vfs_unmount(int vol) {
    if (vol < 0 || vol >= VFS_MAX_VOLUMES || !g_mounted[vol]) return;
    for (VfsFile* f = g_files; f;) {    // sync + close what is still open on this volume (a clean unmount)
        VfsFile* nx = f->next;
        if (f->open && f->vol == vol) {
            const FRESULT r = f_close(&f->fil);
            if (f->writable) ulog(0, "vfs: volume %d: a file still open for writing was synced and closed at unmount (rc %d)",
                                  vol, (int)r);
            f->open = 0;
            list_remove(f);
        }
        f = nx;
    }
    char drv[4] = {(char)('0' + vol), ':', 0, 0};
    f_mount(NULL, drv, 0);    // invalidates every FIL/DIR of the volume (they then fail with -EBADF)
    diskio_detach(vol);
    g_mounted[vol] = 0;
    g_blk[vol] = NULL;
}

int vfs_info(int vol, VfsInfo* o) {
    if (!vol_ok(vol)) return -ENODEV;
    const FATFS* fs = &g_fs[vol];
    o->fstype = fs->fs_type;
    o->cluster_bytes = (uint32_t)fs->csize * fs->ssize;
    o->clusters = fs->n_fatent >= 2 ? fs->n_fatent - 2 : 0;
    o->start = g_start[vol];
    o->count = g_count[vol];
    return 0;
}

static time_t fat_time(WORD fdate, WORD ftime) {
    if (!fdate) return 0;
    int y = 1980 + (fdate >> 9), m = (fdate >> 5) & 15, d = fdate & 31;
    if (m < 1 || m > 12 || d < 1) return 0;
    // days from civil (proleptic Gregorian), UTC
    y -= m <= 2;
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153u * (unsigned)(m + (m > 2 ? -3 : 9)) + 2) / 5 + (unsigned)d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    const long long days = (long long)era * 146097 + (long long)doe - 719468;
    return (time_t)(days * 86400 + (ftime >> 11) * 3600 + ((ftime >> 5) & 63) * 60 + (ftime & 31) * 2);
}

static void fill_stat(struct stat* st, const FILINFO* fi, uint32_t blksize) {
    memset(st, 0, sizeof(*st));
    st->st_mode = (fi->fattrib & AM_DIR) ? (S_IFDIR | 0755) : (S_IFREG | 0644);
    if (fi->fattrib & AM_RDO) st->st_mode &= ~(mode_t)0222;
    st->st_nlink = 1;
    st->st_size = (off_t)((fi->fattrib & AM_DIR) ? 0 : fi->fsize);
    st->st_blksize = blksize;
    st->st_blocks = (st->st_size + 511) / 512;
    st->st_mtime = st->st_atime = st->st_ctime = fat_time(fi->fdate, fi->ftime);
}

static uint32_t blksize(int vol) { return (uint32_t)g_fs[vol].csize * g_fs[vol].ssize; }

int vfs_open(VfsFile* f, int vol, const char* path, int flags) {
    memset(f, 0, sizeof(*f));
    const int acc = flags & O_ACCMODE;
    if (acc != O_RDONLY && acc != O_WRONLY && acc != O_RDWR) return -EINVAL;
    if (acc == O_RDONLY && (flags & (O_CREAT | O_TRUNC | O_APPEND))) return -EINVAL;
    if (!vol_ok(vol)) return -ENODEV;
    char fp[VFS_PATH_MAX];
    int rc = fpath(vol, path, fp, sizeof(fp));
    if (rc) return rc;
    if (is_root(fp)) return -EISDIR;
    BYTE mode = acc == O_RDONLY ? FA_READ : acc == O_WRONLY ? FA_WRITE : (FA_READ | FA_WRITE);
    if (!(flags & O_CREAT)) mode |= FA_OPEN_EXISTING;
    else if (flags & O_EXCL) mode |= FA_CREATE_NEW;
    else if (flags & O_TRUNC) mode |= FA_CREATE_ALWAYS;
    else mode |= FA_OPEN_ALWAYS;
    BYTE attr = 0;
    const int existed = exists(fp, &attr);
    if (existed && (attr & AM_DIR)) return (flags & O_CREAT) && (flags & O_EXCL) ? -EEXIST : -EISDIR;
    const int wf0 = g_wf_remounted[vol];
    FRESULT r = f_open(&f->fil, fp, mode);
    after_write_failure(vol);
    if (!wf0 && g_wf_remounted[vol] && r == FR_OK) {    // the open itself failed a write: the remount invalidated it
        memset(f, 0, sizeof(*f));
        return -EROFS;
    }
    if (r == FR_DENIED) return existed ? -EACCES : -ENOSPC;
    if (r != FR_OK) return err(r);
    if ((flags & O_TRUNC) && !(flags & O_CREAT) && acc != O_RDONLY) {
        r = f_truncate(&f->fil);    // the pointer is at 0 after f_open
        after_write_failure(vol);
        if (r == FR_OK && g_wf_remounted[vol] && !wf0) return memset(f, 0, sizeof(*f)), -EROFS;
        if (r != FR_OK) {
            (void)f_close(&f->fil);
            return err(r);
        }
    }
    f->vol = vol;
    f->open = 1;
    f->writable = acc != O_RDONLY;
    f->append = (flags & O_APPEND) != 0;
    list_add(f);
    return 0;
}

int vfs_close(VfsFile* f) {
    after_write_failure(f->vol);
    if (!f->open) return -EBADF;
    f->open = 0;
    list_remove(f);
    const FRESULT r = f_close(&f->fil);    // a written file: flush data, FAT and directory entry, then CTRL_SYNC
    after_write_failure(f->vol);
    return f->writable ? err(r) : 0;
}

static long long write_(VfsFile* f, const void* buf, size_t len);
long long vfs_write(VfsFile* f, const void* buf, size_t len) {
    after_write_failure(f->vol);
    const long long n = write_(f, buf, len);
    after_write_failure(f->vol);
    return n;
}

static long long write_(VfsFile* f, const void* buf, size_t len) {
    if (!f->open || !f->writable) return -EBADF;
    if (len == 0) return 0;
    FRESULT r;
    if (f->append && (r = f_lseek(&f->fil, f_size(&f->fil))) != FR_OK) return err(r);
    size_t done = 0;
    while (done < len) {
        const UINT want = (len - done) > 0x40000000u ? 0x40000000u : (UINT)(len - done);
        UINT bw = 0;
        r = f_write(&f->fil, (const uint8_t*)buf + done, want, &bw);
        if (r != FR_OK) return done ? (long long)done : err(r);
        done += bw;
        if (bw < want) break;    // volume full, or the FAT 4 GiB file size limit
    }
    if (done == 0) return (g_fs[f->vol].fs_type != FS_EXFAT && f_size(&f->fil) >= 0xFFFFFFFFull) ? -EFBIG : -ENOSPC;
    return (long long)done;
}

int vfs_ftruncate(VfsFile* f, long long len) {
    after_write_failure(f->vol);
    if (!f->open || !f->writable) return -EBADF;
    if (len < 0 || (unsigned long long)len > f_size(&f->fil)) return -EINVAL;    // shrink only (no allocation)
    const FSIZE_t keep = f_tell(&f->fil);
    FRESULT r = f_lseek(&f->fil, (FSIZE_t)len);
    if (r == FR_OK) r = f_truncate(&f->fil);
    if (r == FR_OK) r = f_lseek(&f->fil, keep < (FSIZE_t)len ? keep : (FSIZE_t)len);
    after_write_failure(f->vol);
    return err(r);
}

int vfs_fsync(VfsFile* f) {
    after_write_failure(f->vol);
    if (!f->open) return -EBADF;
    const int rc = f->writable ? err(f_sync(&f->fil)) : 0;
    after_write_failure(f->vol);
    return rc;
}

int vfs_mkdir(int vol, const char* path) {
    if (!vol_ok(vol)) return -ENODEV;
    char fp[VFS_PATH_MAX];
    int rc = fpath(vol, path, fp, sizeof(fp));
    if (rc) return rc;
    if (is_root(fp) || exists(fp, NULL)) return -EEXIST;
    const FRESULT r = f_mkdir(fp);
    after_write_failure(vol);
    return r == FR_DENIED ? -ENOSPC : err(r);
}

int vfs_unlink(int vol, const char* path) {
    if (!vol_ok(vol)) return -ENODEV;
    char fp[VFS_PATH_MAX];
    int rc = fpath(vol, path, fp, sizeof(fp));
    if (rc) return rc;
    BYTE attr = 0;
    if (is_root(fp)) return -EISDIR;
    if (!exists(fp, &attr)) return -ENOENT;
    if (attr & AM_DIR) return -EISDIR;
    const FRESULT r = f_unlink(fp);    // FR_DENIED = read-only file -> EACCES; FR_LOCKED = open -> EBUSY
    after_write_failure(vol);
    return err(r);
}

int vfs_rmdir(int vol, const char* path) {
    if (!vol_ok(vol)) return -ENODEV;
    char fp[VFS_PATH_MAX];
    int rc = fpath(vol, path, fp, sizeof(fp));
    if (rc) return rc;
    BYTE attr = 0;
    if (is_root(fp)) return -EBUSY;
    if (!exists(fp, &attr)) return -ENOENT;
    if (!(attr & AM_DIR)) return -ENOTDIR;
    const FRESULT r = f_unlink(fp);
    after_write_failure(vol);
    return r == FR_DENIED ? ((attr & AM_RDO) ? -EACCES : -ENOTEMPTY) : err(r);
}

int vfs_first_cluster(int vol, const char* path, uint64_t* cluster) {
    *cluster = 0;
    if (!vol_ok(vol)) return -ENODEV;
    char fp[VFS_PATH_MAX];
    int rc = fpath(vol, path, fp, sizeof(fp));
    if (rc) return rc;
    BYTE attr = 0;
    if (is_root(fp) || !exists(fp, &attr)) return -ENOENT;
    if (attr & AM_DIR) return -EISDIR;
    FIL fil;
    const FRESULT r = f_open(&fil, fp, FA_READ | FA_OPEN_EXISTING);
    if (r != FR_OK) return err(r);
    *cluster = fil.obj.sclust;
    (void)f_close(&fil);
    return 0;
}

// ff.c's private FIL.flag bits (R0.16 ff.c lines 62-63; checks.py check 8 pins those two lines).
#define VFS_FA_MODIFIED 0x40
#define VFS_FA_DIRTY 0x80

int vfs_detach_twin(int vol, const char* keep, const char* part) {
    if (!vol_ok(vol)) return -ENODEV;
    char a[VFS_PATH_MAX], b[VFS_PATH_MAX];
    int rc = fpath(vol, keep, a, sizeof(a));
    if (rc || (rc = fpath(vol, part, b, sizeof(b)))) return rc;
    FILINFO fa, fb;
    memset(&fa, 0, sizeof(fa));
    memset(&fb, 0, sizeof(fb));
    if (is_root(a) || is_root(b) || !strcmp(a, b) || f_stat(a, &fa) != FR_OK || f_stat(b, &fb) != FR_OK) return -ENOENT;
    if ((fa.fattrib | fb.fattrib) & (AM_DIR | AM_RDO) || fa.fsize != fb.fsize) return -EINVAL;
    uint64_t ca = 0, cb = 0;
    if ((rc = vfs_first_cluster(vol, keep, &ca)) || (rc = vfs_first_cluster(vol, part, &cb))) return rc;
    if (ca == 0 || ca != cb) return -EINVAL;    // not a shared pair: never touched
    FIL fil;
    FRESULT r = f_open(&fil, b, FA_WRITE | FA_OPEN_EXISTING);
    if (r != FR_OK) return err(r);
    // f_sync writes the directory entry from these fields: start cluster 0, size 0, no fragment pending; nothing in
    // the file buffer is dirty (nothing was written), so no data sector is written and no cluster is freed
    fil.obj.sclust = 0;
    fil.obj.objsize = 0;
    fil.obj.stat = 0;
    fil.obj.n_frag = 0;
    fil.fptr = 0;
    fil.clust = 0;
    fil.sect = 0;
    fil.flag = (BYTE)((fil.flag | VFS_FA_MODIFIED) & ~VFS_FA_DIRTY);
    r = f_close(&fil);
    after_write_failure(vol);
    if (r != FR_OK) return err(r);
    uint64_t c2 = 1;
    if (vfs_first_cluster(vol, part, &c2) || c2 != 0) return -EIO;
    r = f_unlink(b);    // an empty file now: only its directory entry goes
    after_write_failure(vol);
    if (r != FR_OK) return err(r);
    if (vfs_first_cluster(vol, keep, &c2) || c2 != ca) return -EIO;
    ulog(0, "vfs: volume %d: %s shared its clusters with %s (a rename cut in the middle); detached and removed", vol, b, a);
    return 0;
}

// 1 when a and b are different strings that differ only in ASCII letter case: on FAT / exFAT the same entry.
static int case_only(const char* a, const char* b) {
    int diff = 0;
    for (;; a++, b++) {
        const int x = (*a >= 'A' && *a <= 'Z') ? *a + 32 : *a, y = (*b >= 'A' && *b <= 'Z') ? *b + 32 : *b;
        if (x != y) return 0;
        diff |= *a != *b;
        if (!*a) return diff;
    }
}

int vfs_rename(int vol, const char* from, int vol2, const char* to) {
    if (!vol_ok(vol)) return -ENODEV;
    if (vol2 != vol) return -EXDEV;
    char a[VFS_PATH_MAX], b[VFS_PATH_MAX];
    int rc = fpath(vol, from, a, sizeof(a));
    if (rc || (rc = fpath(vol, to, b, sizeof(b)))) return rc;
    if (is_root(a) || is_root(b)) return -EBUSY;
    if (!exists(a, NULL)) return -ENOENT;
    // never replaces an existing name; a change of letter case only (the same entry) goes on to f_rename, which itself
    // refuses a name held by another object (FR_EXIST)
    if (exists(b, NULL) && !case_only(a, b)) return -EEXIST;    // never replaces an existing name
    const FRESULT r = f_rename(a, b);
    after_write_failure(vol);
    return err(r);
}

long long vfs_read(VfsFile* f, void* buf, size_t len) {
    after_write_failure(f->vol);
    if (!f->open) return -EBADF;
    size_t done = 0;
    while (done < len) {
        const UINT want = (len - done) > 0x40000000u ? 0x40000000u : (UINT)(len - done);
        UINT br = 0;
        const FRESULT r = f_read(&f->fil, (uint8_t*)buf + done, want, &br);
        if (r != FR_OK) return done ? (long long)done : err(r);
        done += br;
        if (br < want) break;    // end of file
    }
    return (long long)done;
}

long long vfs_seek(VfsFile* f, long long off, int whence) {
    if (!f->open) return -EBADF;
    long long base;
    switch (whence) {
    case SEEK_SET: base = 0; break;
    case SEEK_CUR: base = (long long)f_tell(&f->fil); break;
    case SEEK_END: base = (long long)f_size(&f->fil); break;
    default: return -EINVAL;
    }
    if ((off < 0 && -off > base) || (off > 0 && base > (long long)0x7fffffffffffffffLL - off)) return -EINVAL;
    if (f->writable && (unsigned long long)(base + off) > f_size(&f->fil)) return -EINVAL;    // no allocate-on-seek
    const FRESULT r = f_lseek(&f->fil, (FSIZE_t)(base + off));    // a read-only file: clamped to the file size
    if (r != FR_OK) return err(r);
    return (long long)f_tell(&f->fil);
}

int vfs_fstat(VfsFile* f, struct stat* st) {
    if (!f->open) return -EBADF;
    FILINFO fi;
    memset(&fi, 0, sizeof(fi));
    fi.fsize = f_size(&f->fil);
    fill_stat(st, &fi, blksize(f->vol));
    return 0;
}

int vfs_stat(int vol, const char* path, struct stat* st) {
    if (!vol_ok(vol)) return -ENODEV;
    char fp[VFS_PATH_MAX];
    int rc = fpath(vol, path, fp, sizeof(fp));
    if (rc) return rc;
    FILINFO fi;
    memset(&fi, 0, sizeof(fi));
    if (is_root(fp)) {
        fi.fattrib = AM_DIR;
    } else {
        const FRESULT r = f_stat(fp, &fi);
        if (r != FR_OK) return err(r);
    }
    fill_stat(st, &fi, blksize(vol));
    return 0;
}

int vfs_opendir(VfsDir* d, int vol, const char* path) {
    memset(d, 0, sizeof(*d));
    if (!vol_ok(vol)) return -ENODEV;
    char fp[VFS_PATH_MAX];
    int rc = fpath(vol, path, fp, sizeof(fp));
    if (rc) return rc;
    const FRESULT r = f_opendir(&d->dir, fp);
    if (r != FR_OK) return err(r);
    d->vol = vol;
    d->open = 1;
    return 0;
}

int vfs_readdir(VfsDir* d, char* name, size_t namesz, struct stat* st) {
    if (!d->open) return -EBADF;
    for (;;) {
        FILINFO fi;
        const FRESULT r = f_readdir(&d->dir, &fi);
        if (r != FR_OK) return err(r);
        if (fi.fname[0] == 0) return 1;
        if (!strcmp(fi.fname, ".") || !strcmp(fi.fname, "..")) continue;
        const size_t n = strlen(fi.fname);
        if (n + 1 > namesz) {
            ulog(0, "vfs: a %u-byte name does not fit the %u-byte directory entry buffer; skipped", (unsigned)n,
                 (unsigned)namesz);
            continue;
        }
        memcpy(name, fi.fname, n + 1);
        if (st) fill_stat(st, &fi, blksize(d->vol));
        return 0;
    }
}

int vfs_rewinddir(VfsDir* d) {
    if (!d->open) return -EBADF;
    return err(f_rewinddir(&d->dir));
}

int vfs_closedir(VfsDir* d) {
    if (!d->open) return -EBADF;
    d->open = 0;
    (void)f_closedir(&d->dir);
    return 0;
}

int vfs_statvfs(int vol, struct statvfs* st) {
    if (!vol_ok(vol)) return -ENODEV;
    memset(st, 0, sizeof(*st));
    const FATFS* fs = &g_fs[vol];
    st->f_bsize = st->f_frsize = (unsigned long)fs->csize * fs->ssize;
    st->f_blocks = fs->n_fatent >= 2 ? fs->n_fatent - 2 : 0;
    char drv[4] = {(char)('0' + vol), ':', 0, 0};
    DWORD nfree = 0;
    FATFS* pfs = NULL;
    const FRESULT r = f_getfree(drv, &nfree, &pfs);
    if (r != FR_OK) return err(r);
    st->f_bfree = st->f_bavail = nfree;
    st->f_namemax = 255;
    st->f_flag = 0;    // writable (a volume whose drive failed a write refuses writes with EROFS)
    return 0;
}
