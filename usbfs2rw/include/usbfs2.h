// usbfs2rw: READ-WRITE USB mass-storage filesystems for Switch 2 homebrew (libounce / kaiHEN), public API
// (libusbfs2rw.a; the read-only library is usbfs2's libusbfs2.a, which this does not replace).
// FAT12/16/32 and exFAT volumes of the first USB drive appear as newlib devices "ums0:" .. "ums7:" (fopen, open,
// write, fsync, ftruncate, stat, opendir/readdir, mkdir, unlink, rename, rmdir, statvfs with free space). The USB layer
// sends only the SCSI opcodes TEST UNIT READY, REQUEST SENSE, INQUIRY, READ CAPACITY(10), READ(10), WRITE(10) and
// SYNCHRONIZE CACHE(10). No format, partition, label or TRIM. A failed write stops all further writes (EROFS / EIO);
// an unplug or transport error stops every command. Thread-safe: one internal mutex serialises every call and op.
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef USBFS2_LOGFN_DEFINED
#define USBFS2_LOGFN_DEFINED
// level 0 = milestones and errors, 1 = every setup/teardown IPC ("pre <step>"), 2 = every bulk transfer.
typedef void (*Usbfs2LogFn)(int level, const char* line);
#endif

enum { USBFS2_FS_NONE = 0, USBFS2_FS_FAT12, USBFS2_FS_FAT16, USBFS2_FS_FAT32, USBFS2_FS_EXFAT };

typedef struct {
    char device[8];        // "ums0"
    char root[8];          // "ums0:/"
    int fstype;            // USBFS2_FS_*
    const char* fs_name;   // "FAT32", "exFAT", ...
    const char* scheme;    // "MBR", "GPT", "whole-disk"
    int part_index;        // index in its partition table (MBR 1..4 primary, 5.. logical; GPT 1..; whole-disk 0)
    uint64_t start_block, block_count;
    uint32_t block_size;
    uint32_t cluster_bytes;
    uint64_t clusters;
} Usbfs2Volume;

typedef struct {
    int attached, dead;
    uint16_t vid, pid;
    uint32_t iface_id;
    char vendor[9], product[17], rev[5];
    uint32_t block_size;
    uint64_t blocks;       // addressable (at most 2^32: READ(10))
    int capped;            // the drive is >= 2 TiB; only the first 2 TiB are addressable
    uint64_t commands, bytes_read, cache_hits, cache_misses;
    uint64_t bytes_written, writes, syncs;
    int write_failed;      // a WRITE(10) or SYNCHRONIZE CACHE failed: no further write is sent until the next mount
    int sync_unsupported;  // the drive answered SYNCHRONIZE CACHE(10) with ILLEGAL REQUEST (write-through drive)
    uint32_t mounts;       // drives brought up so far in this process (changes when a new drive is mounted)
    uint32_t attaches;     // interfaces acquired so far (at most 32 per process)
} Usbfs2Drive;

// Opens the one usb:hs session (process lifetime; mass-storage filter only). log may be NULL.
int usbfs2_init(Usbfs2LogFn log, int verbosity);
// Change the log verbosity (0..2) at any time.
void usbfs2_set_verbosity(int verbosity);
// Attaches the first USB mass-storage interface and mounts its FAT/exFAT volumes. Returns the number of volumes
// mounted (0 = a drive but no supported volume), or < 0 (-1 no drive / USB error).
int usbfs2_mount(void);
int usbfs2_volume_count(void);
int usbfs2_volume(int i, Usbfs2Volume* out);
int usbfs2_drive(Usbfs2Drive* out);
// Call about once a second, from one thread, between jobs. While mounted: one TEST UNIT READY (an unplugged drive fails
// it; the USB state event does not fire on unplug); after an unplug or any transfer error the volumes are unmounted and
// the interface released (the usb:hs session stays open). With nothing mounted: when a drive was plugged in (state
// event), one attach + mount attempt, at least 1 s apart, at most 32 drives per process; a drive that failed while
// still plugged in is not attached again until it is unplugged and plugged in again.
// Returns 1 when the drive / the set of mounted volumes changed, else 0.
int usbfs2_poll(void);
// 4.2.0: 1 = FatFs's per-operation flush (after every file close / rename / mkdir / delete) no longer sends
// SYNCHRONIZE CACHE(10); the caller sends one (usbfs2_sync) per folder and per job. 0 = back to every operation.
void usbfs2_defer_sync(int on);
// SYNCHRONIZE CACHE(10) now (0 = ok or not supported by the drive, < 0 = failed / no drive). Files must still be
// fsync'd / closed first: this flushes only the drive's own cache.
int usbfs2_sync(void);
// The first data cluster of the file at "umsN:/path" (0 = empty). usbcopy uses it to see that two names share their
// data (a cut in the middle of a rename), and then deletes neither. 0 or < 0.
int usbfs2_first_cluster(const char* path, uint64_t* cluster);
// Resolve that pair: detach "<part>" from the shared clusters and remove it; "<keep>" keeps the data. 0 or < 0.
int usbfs2_resolve_twin(const char* keep, const char* part);
// Forget every cached block, so the next reads come from the drive (usbcopy: before reading a copy back to verify it).
void usbfs2_drop_cache(void);
// Unmount every volume (files still open are synced and closed), SYNCHRONIZE CACHE(10), release the interface (the
// usb:hs client session stays open). Returns 0 when everything was flushed, < 0 when a flush failed or the drive was gone.
int usbfs2_unmount(void);
// usbfs2_unmount, then close the usb:hs session. Call from atexit / before the process exits.
void usbfs2_exit(void);

#ifdef __cplusplus
}
#endif
