// usbfs2rw diskio: FatFs media access over blk.c, READ-WRITE. FatFs physical drive N = mounted volume N = one
// partition (start/count in device blocks) of one Blk. Every read and write is range-checked against that partition
// before blk.c sees it, so FatFs can never touch a block outside the partition it mounted (partition tables and other
// partitions included). CTRL_SYNC = SYNCHRONIZE CACHE(10). After a failed write the volume reports STA_PROTECT, so
// FatFs refuses every further write operation (FR_WRITE_PROTECTED) instead of retrying.
#include <string.h>
#include "ff.h"
#include "diskio.h"
#include "blk.h"
#include "vfs.h"

_Static_assert(FF_FS_READONLY == 0, "usbfs2rw: the read-write FatFs configuration (source/ffconf.h)");
_Static_assert(FF_USE_MKFS == 0 && FF_USE_EXPAND == 0 && FF_USE_CHMOD == 0 && FF_USE_LABEL == 0 && FF_USE_STRFUNC == 0 &&
                   FF_USE_FORWARD == 0 && FF_USE_TRIM == 0 && FF_MULTI_PARTITION == 0,
               "usbfs2rw: no format / partition / label / chmod / expand / trim");
_Static_assert(FF_VOLUMES == VFS_MAX_VOLUMES, "one FatFs volume per vfs volume");

typedef struct {
    Blk* blk;
    uint64_t start, count;
} Drive;
static Drive g_drive[FF_VOLUMES];

void diskio_attach(int pdrv, Blk* b, uint64_t start, uint64_t count) {
    if (pdrv < 0 || pdrv >= FF_VOLUMES) return;
    g_drive[pdrv] = (Drive){.blk = b, .start = start, .count = count};
}

void diskio_detach(int pdrv) {
    if (pdrv < 0 || pdrv >= FF_VOLUMES) return;
    g_drive[pdrv] = (Drive){0};
}

static Drive* drive(BYTE pdrv) {
    if (pdrv >= FF_VOLUMES || !g_drive[pdrv].blk || g_drive[pdrv].blk->dead) return NULL;
    return &g_drive[pdrv];
}

DSTATUS disk_status(BYTE pdrv) {
    const Drive* d = drive(pdrv);
    if (!d) return STA_NOINIT | STA_PROTECT;
    return d->blk->write_failed ? STA_PROTECT : 0;
}

DSTATUS disk_initialize(BYTE pdrv) { return disk_status(pdrv); }

static int in_part(const Drive* d, LBA_t sector, UINT count) {
    return count != 0 && (uint64_t)sector < d->count && count <= d->count - sector;
}

DRESULT disk_read(BYTE pdrv, BYTE* buff, LBA_t sector, UINT count) {
    Drive* d = drive(pdrv);
    if (!d) return RES_NOTRDY;
    if (!buff || !in_part(d, sector, count)) return RES_PARERR;
    const int rc = blk_read(d->blk, d->start + sector, count, buff);
    return rc == BLK_OK ? RES_OK : rc == BLK_DEAD ? RES_NOTRDY : RES_ERROR;
}

DRESULT disk_write(BYTE pdrv, const BYTE* buff, LBA_t sector, UINT count) {
    Drive* d = drive(pdrv);
    if (!d) return RES_NOTRDY;
    if (d->blk->write_failed) return RES_WRPRT;
    if (!buff || !in_part(d, sector, count)) return RES_PARERR;
    const int rc = blk_write(d->blk, d->start + sector, count, buff);
    return rc == BLK_OK ? RES_OK : rc == BLK_DEAD ? RES_NOTRDY : RES_ERROR;
}

// 4.2.0: while set (usbcopy, for the duration of a job to the USB drive), CTRL_SYNC (FatFs sync_fs: after every
// f_sync / f_close / f_rename / f_mkdir / f_unlink) does not send SYNCHRONIZE CACHE; FatFs has already written its
// window. The job sends one flush (usbfs2_sync) per folder and at its end instead; usbfs2_unmount always syncs.
static int g_defer_sync;
void diskio_defer_sync(int on) { g_defer_sync = on != 0; }

DRESULT disk_ioctl(BYTE pdrv, BYTE cmd, void* buff) {
    Drive* d = drive(pdrv);
    if (!d) return RES_NOTRDY;
    switch (cmd) {
    case CTRL_SYNC: {
        if (g_defer_sync) return d->blk->dead ? RES_NOTRDY : d->blk->write_failed ? RES_ERROR : RES_OK;
        const int rc = blk_sync(d->blk);
        return rc == BLK_OK ? RES_OK : rc == BLK_DEAD ? RES_NOTRDY : RES_ERROR;
    }
    case GET_SECTOR_COUNT:
        if (d->count > (LBA_t)-1) return RES_PARERR;
        *(LBA_t*)buff = (LBA_t)d->count;
        return RES_OK;
    case GET_SECTOR_SIZE:
        *(WORD*)buff = (WORD)d->blk->block;
        return RES_OK;
    case GET_BLOCK_SIZE:
        *(DWORD*)buff = 1;
        return RES_OK;
    default:    // CTRL_TRIM (FF_USE_TRIM 0: never asked) and everything else: refused
        return RES_PARERR;
    }
}
