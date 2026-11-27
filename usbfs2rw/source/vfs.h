// usbfs2rw vfs: READ-WRITE file/directory API over FatFs volumes (pure: no IPC, no libnx). devoptab.c maps newlib's
// devoptab onto it on the console; test/host_test.c and the usbcopy host test call it directly. Every function returns
// >= 0 or -errno. Writing: open with O_WRONLY/O_RDWR (+ O_CREAT/O_EXCL/O_TRUNC/O_APPEND), write, ftruncate (shrink
// only), fsync, mkdir, unlink, rename (same volume, never over an existing name), rmdir (empty only). No chmod, utime,
// link, symlink, label, format. Seeking past the end of a writable file is refused (FatFs would allocate on seek).
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include "blk.h"

#define VFS_MAX_VOLUMES 8
#define VFS_PATH_MAX 1024

enum { VFS_FS_NONE = 0, VFS_FS_FAT12, VFS_FS_FAT16, VFS_FS_FAT32, VFS_FS_EXFAT };

// Opaque (they hold FatFs FIL / DIR; FatFs's DIR would clash with POSIX DIR in devoptab.c). Storage of
// vfs_file_size() / vfs_dir_size() bytes, 8-byte aligned, provided by the caller (newlib's fileStruct / dirStruct).
typedef struct VfsFile VfsFile;
typedef struct VfsDir VfsDir;
size_t vfs_file_size(void);
size_t vfs_dir_size(void);

typedef struct {
    int fstype;               // VFS_FS_*
    uint32_t cluster_bytes;
    uint64_t clusters;
    uint64_t start, count;    // partition, in device blocks
} VfsInfo;

// diskio.c: FatFs drive N -> partition of `b`.
void diskio_attach(int pdrv, Blk* b, uint64_t start, uint64_t count);
void diskio_detach(int pdrv);
// 4.2.0: 1 = CTRL_SYNC does not send SYNCHRONIZE CACHE (the caller flushes per folder / job), 0 = every CTRL_SYNC does.
void diskio_defer_sync(int on);

// Mount volume `vol` (0..7) on a partition. 0 and *fstype set, or -ENODEV when it holds no FAT/exFAT filesystem.
int vfs_mount(int vol, Blk* b, uint64_t start, uint64_t count, int* fstype);
void vfs_unmount(int vol);
int vfs_info(int vol, VfsInfo* out);
const char* vfs_fs_name(int fstype);

// Unmount: every file still open on the volume is synced and closed first (later calls on it fail with EBADF).
// `path` may carry a "device:" prefix (as devoptab passes it); only the part after the first ':' is used.
// O_RDONLY with O_CREAT / O_TRUNC / O_APPEND -> -EINVAL. vfs_close of a written file returns its f_close result.
int vfs_open(VfsFile* f, int vol, const char* path, int flags);
int vfs_close(VfsFile* f);
long long vfs_read(VfsFile* f, void* buf, size_t len);
// Returns the bytes written (a short count = the volume is full / FAT 4 GiB limit), or -errno when nothing was.
long long vfs_write(VfsFile* f, const void* buf, size_t len);
int vfs_ftruncate(VfsFile* f, long long len);
int vfs_fsync(VfsFile* f);
int vfs_mkdir(int vol, const char* path);
int vfs_unlink(int vol, const char* path);
int vfs_rmdir(int vol, const char* path);
int vfs_rename(int vol, const char* from, int vol2, const char* to);
// The first data cluster of a file (0 = empty file). Two names with the same nonzero first cluster share their data:
// what a cut in the middle of a rename can leave (deleting either name would free clusters the other still uses).
int vfs_first_cluster(int vol, const char* path, uint64_t* cluster);
// Resolve such a pair: `part` and `keep` share the same nonzero first cluster and size. The directory entry of `part`
// is detached from the clusters (start cluster 0, size 0: the chain / bitmap stays allocated, for `keep`), then `part`
// is unlinked (an empty file: nothing is freed). 0, or -errno with nothing changed when the pair is not such a twin.
int vfs_detach_twin(int vol, const char* keep, const char* part);
long long vfs_seek(VfsFile* f, long long off, int whence);
int vfs_fstat(VfsFile* f, struct stat* st);
int vfs_stat(int vol, const char* path, struct stat* st);
int vfs_opendir(VfsDir* d, int vol, const char* path);
// 0 = one entry (name, st), 1 = end of directory, < 0 = error.
int vfs_readdir(VfsDir* d, char* name, size_t namesz, struct stat* st);
int vfs_rewinddir(VfsDir* d);
int vfs_closedir(VfsDir* d);
// f_bfree / f_bavail = FatFs f_getfree (the free cluster count; a full FAT / bitmap scan the first time).
int vfs_statvfs(int vol, struct statvfs* st);
