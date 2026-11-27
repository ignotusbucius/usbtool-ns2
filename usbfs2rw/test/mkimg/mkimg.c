// usbfs2 HOST-ONLY test-image populator: copies a directory tree into an existing FAT/exFAT filesystem inside an image
// file, with a READ-WRITE FatFs build (test/mkimg/ffconf.h). Built by test/mkimages.sh with the host compiler into
// build/mkimg/; never part of the NRO or libusbfs2 (whose FatFs is read-only, source/ffconf.h). It writes only to the
// image file named on its command line.
//   mkimg <image> <partition byte offset> <sector size> <sector count> <source dir>
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#define DIR FF_DIR    // FatFs and POSIX both name a type DIR; only POSIX DIR is used here
#include "ff.h"
#include "diskio.h"
#undef DIR

static int g_fd = -1;
static off_t g_off;
static WORD g_ss;
static LBA_t g_count;

DSTATUS disk_status(BYTE pdrv) { return pdrv ? STA_NOINIT : 0; }
DSTATUS disk_initialize(BYTE pdrv) { return disk_status(pdrv); }
DRESULT disk_read(BYTE pdrv, BYTE* buff, LBA_t sector, UINT count) {
    if (pdrv || sector + count > g_count) return RES_PARERR;
    const ssize_t n = (ssize_t)count * g_ss;
    return pread(g_fd, buff, (size_t)n, g_off + (off_t)sector * g_ss) == n ? RES_OK : RES_ERROR;
}
DRESULT disk_write(BYTE pdrv, const BYTE* buff, LBA_t sector, UINT count) {
    if (pdrv || sector + count > g_count) return RES_PARERR;
    const ssize_t n = (ssize_t)count * g_ss;
    return pwrite(g_fd, buff, (size_t)n, g_off + (off_t)sector * g_ss) == n ? RES_OK : RES_ERROR;
}
DRESULT disk_ioctl(BYTE pdrv, BYTE cmd, void* buff) {
    if (pdrv) return RES_PARERR;
    switch (cmd) {
    case CTRL_SYNC: return fsync(g_fd) == 0 ? RES_OK : RES_ERROR;
    case GET_SECTOR_COUNT: *(LBA_t*)buff = g_count; return RES_OK;
    case GET_SECTOR_SIZE: *(WORD*)buff = g_ss; return RES_OK;
    case GET_BLOCK_SIZE: *(DWORD*)buff = 1; return RES_OK;
    default: return RES_PARERR;
    }
}
void* ff_memalloc(UINT n) { return malloc(n); }
void ff_memfree(void* p) { free(p); }

static int copy_tree(const char* src, const char* dst) {
    DIR* d = opendir(src);
    if (!d) return perror(src), 1;
    struct dirent* e;
    char names[1024][256];
    int n = 0;
    while ((e = readdir(d)) && n < 1024)
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) snprintf(names[n++], 256, "%s", e->d_name);
    closedir(d);
    qsort(names, (size_t)n, 256, (int (*)(const void*, const void*))strcmp);
    for (int i = 0; i < n; i++) {
        char s[2048], t[2048];
        snprintf(s, sizeof(s), "%s/%s", src, names[i]);
        snprintf(t, sizeof(t), "%s/%s", dst, names[i]);
        struct stat st;
        if (stat(s, &st)) return perror(s), 1;
        if (S_ISDIR(st.st_mode)) {
            FRESULT r = f_mkdir(t);
            if (r != FR_OK && r != FR_EXIST) return fprintf(stderr, "f_mkdir %s: %d\n", t, r), 1;
            if (copy_tree(s, t)) return 1;
            continue;
        }
        FILE* in = fopen(s, "rb");
        if (!in) return perror(s), 1;
        FIL f;
        FRESULT r = f_open(&f, t, FA_WRITE | FA_CREATE_ALWAYS);
        if (r != FR_OK) return fprintf(stderr, "f_open %s: %d\n", t, r), 1;
        static char buf[1 << 16];
        size_t k;
        while ((k = fread(buf, 1, sizeof(buf), in)) > 0) {
            UINT bw = 0;
            if (f_write(&f, buf, (UINT)k, &bw) != FR_OK || bw != k) return fprintf(stderr, "f_write %s\n", t), 1;
        }
        fclose(in);
        if (f_close(&f) != FR_OK) return fprintf(stderr, "f_close %s\n", t), 1;
    }
    return 0;
}

int main(int argc, char** argv) {
    if (argc != 6) return fprintf(stderr, "usage: mkimg <image> <offset> <sector size> <sectors> <srcdir>\n"), 2;
    g_fd = open(argv[1], O_RDWR);
    if (g_fd < 0) return perror(argv[1]), 1;
    g_off = (off_t)strtoull(argv[2], NULL, 0);
    g_ss = (WORD)strtoul(argv[3], NULL, 0);
    g_count = (LBA_t)strtoull(argv[4], NULL, 0);
    FATFS fs;
    FRESULT r = f_mount(&fs, "0:", 1);
    if (r != FR_OK) return fprintf(stderr, "f_mount: %d\n", r), 1;
    int rc = copy_tree(argv[5], "0:");
    f_mount(NULL, "0:", 0);
    close(g_fd);
    return rc;
}
