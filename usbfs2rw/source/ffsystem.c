// usbfs2rw: FatFs OS hooks. FF_USE_LFN 3 keeps the long-name buffer on the heap; FF_FS_REENTRANT 0 (usbfs2.c holds one
// lock around every FatFs call), so no ff_mutex_* hooks are needed. get_fattime: the local clock (FF_FS_NORTC 0), or
// 2025-01-01 00:00 when the clock reads before 2020 (unset).
#include <stdlib.h>
#include <time.h>
#include "ff.h"

void* ff_memalloc(UINT msize) { return malloc((size_t)msize); }
void ff_memfree(void* mblock) { free(mblock); }

DWORD get_fattime(void) {
    const time_t now = time(NULL);
    struct tm tm;
    if (now == (time_t)-1 || !localtime_r(&now, &tm) || tm.tm_year < 120 || tm.tm_year > 207)
        return (DWORD)(2025 - 1980) << 25 | (DWORD)1 << 21 | (DWORD)1 << 16;
    return (DWORD)(tm.tm_year - 80) << 25 | (DWORD)(tm.tm_mon + 1) << 21 | (DWORD)tm.tm_mday << 16 |
           (DWORD)tm.tm_hour << 11 | (DWORD)tm.tm_min << 5 | (DWORD)(tm.tm_sec / 2);
}
