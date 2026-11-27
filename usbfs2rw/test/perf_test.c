// usbfs2rw host perf test (ASan + UBSan): the device work per MiB of a large sequential file write (and its read-back)
// through the real vfs / FatFs / diskio / blk stack onto test/sim.h's BOT simulator, on a freshly made 2 GiB exFAT
// (256 KiB clusters, large-cluster test layout) and FAT32 (32 KiB clusters) whole-disk image. usbcopy writes in
// 1 MiB chunks with an fsync every 32 MiB; this does the same. Per 16 MiB window of file offset it records the SCSI
// commands, READ(10) / WRITE(10) counts and bytes; the test FAILS when the commands per MiB at the end of the file
// exceed those at the start by more than 10 % (an O(n) slowdown), or a read-back needs more than the file's own
// sectors plus 2 % metadata. Usage: perf_test <scratch dir> [MiB]
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "bot.h"
#include "blk.h"
#include "vfs.h"
#include "mountset.h"
#include "ulog.h"
#include "sim.h"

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

static void logfn(int level, const char* line) {
    if (level == 0 && getenv("USBCOPY_VERBOSE")) printf("    | %s\n", line);
}

static uint8_t g_cache[BLK_LINES * BLK_LINE_BYTES];

typedef struct { uint64_t cmds, writes, wbytes, reads, rbytes; } Cnt;
static Cnt snap(const Sim* s, const Blk* b) {
    return (Cnt){.cmds = s->cbws, .writes = s->writes, .wbytes = s->write_bytes, .reads = s->reads, .rbytes = b->bytes_read};
}

#define WIN_MIB 16
// frag: before the big file, fill the volume's first part with 4 KiB..64 KiB files and delete every other one, so the
// free space the big file gets is fragmented (cluster allocation then searches the FAT / bitmap between holes).
static void run(const char* work, const char* name, const char* mkfs, uint32_t mib, int frag) {
    char img[1200], cmd[4200];
    snprintf(img, sizeof(img), "%s/perf-%s.img", work, name);
    snprintf(cmd, sizeof(cmd), "rm -f '%s' && truncate -s 2G '%s' && %s '%s' > /dev/null", img, img, mkfs, img);
    if (system(cmd)) {
        CHECK(0, "%s: mkfs failed", name);
        return;
    }
    Sim s;
    Blk b;
    MountSet m;
    CHECK(sim_open(&s, img, 512, 1) == 0, "sim");
    s.wlo = 1, s.whi = s.blocks;
    BlkTransport t = sim_transport(&s);
    CHECK(blk_init(&b, &t, g_cache) == BLK_OK && ms_mount(&m, &b) == 1, "%s: mount", name);
    VfsInfo vi;
    vfs_info(0, &vi);
    VfsFile* f = calloc(1, vfs_file_size());
    if (frag) {
        CHECK(vfs_mkdir(0, "ums0:/frag") == 0, "%s: mkdir", name);
        static uint8_t small[65536];
        for (int i = 0; i < 2000; i++) {
            char p[64];
            snprintf(p, sizeof(p), "ums0:/frag/f%04d", i);
            CHECK(vfs_open(f, 0, p, O_WRONLY | O_CREAT | O_EXCL) == 0 && vfs_write(f, small, 4096u * (1 + i % 16)) > 0 &&
                      vfs_close(f) == 0, "%s: small file %d", name, i);
        }
        for (int i = 0; i < 2000; i += 2) {
            char p[64];
            snprintf(p, sizeof(p), "ums0:/frag/f%04d", i);
            CHECK(vfs_unlink(0, p) == 0, "%s: unlink %d", name, i);
        }
    }
    CHECK(vfs_open(f, 0, "ums0:/big.bin.ucpart", O_WRONLY | O_CREAT | O_EXCL) == 0, "%s: create", name);
    uint8_t* buf = malloc(1u << 20);
    for (size_t i = 0; i < (1u << 20); i++) buf[i] = (uint8_t)(i * 31 + 7);
    const uint32_t nwin = mib / WIN_MIB;
    Cnt* w = calloc(nwin + 1, sizeof(Cnt));
    w[0] = snap(&s, &b);
    for (uint32_t i = 0; i < mib; i++) {
        buf[0] = (uint8_t)i;
        CHECK(vfs_write(f, buf, 1u << 20) == (1 << 20), "%s: write MiB %u", name, i);
        if ((i + 1) % 32 == 0) CHECK(vfs_fsync(f) == 0, "fsync");
        if ((i + 1) % WIN_MIB == 0) w[(i + 1) / WIN_MIB] = snap(&s, &b);
    }
    CHECK(vfs_close(f) == 0, "%s: close", name);
    const Cnt wend = snap(&s, &b);
    // read-back (usbcopy's verify): sequential 1 MiB reads, cache dropped first
    blk_drop_cache(&b);
    CHECK(vfs_open(f, 0, "ums0:/big.bin.ucpart", O_RDONLY) == 0, "%s: reopen", name);
    uint64_t got = 0;
    long long n;
    while ((n = vfs_read(f, buf, 1u << 20)) > 0) got += (uint64_t)n;
    vfs_close(f);
    const Cnt rend = snap(&s, &b);
    CHECK(got == (uint64_t)mib << 20, "%s: read back %llu", name, (unsigned long long)got);
    // commands per MiB, per window
    double first = 0, last = 0, mx = 0;
    printf("perf %s%s (cluster %u B, %u MiB written in 1 MiB chunks, fsync / 32 MiB): commands per MiB by file offset:\n",
           name, frag ? " fragmented free space" : "", vi.cluster_bytes, mib);
    for (uint32_t k = 0; k < nwin; k++) {
        const double c = (double)(w[k + 1].cmds - w[k].cmds) / WIN_MIB;
        const double r = (double)(w[k + 1].reads - w[k].reads) / WIN_MIB;
        const double wr = (double)(w[k + 1].writes - w[k].writes) / WIN_MIB;
        if (k == 0) first = c;
        if (k == nwin - 1) last = c;
        if (c > mx) mx = c;
        if (k < 3 || k >= nwin - 2 || getenv("USBCOPY_VERBOSE"))
            printf("    %5u..%5u MiB: %7.1f cmds/MiB (WRITE(10) %6.1f, READ(10) %6.1f)\n", k * WIN_MIB, (k + 1) * WIN_MIB, c, wr, r);
    }
    const double wdata = (double)(wend.wbytes - w[0].wbytes) / ((double)mib * 1048576.0);
    const double rdata = (double)(rend.rbytes - wend.rbytes) / ((double)mib * 1048576.0);
    const double rcmds = (double)(rend.cmds - wend.cmds) / mib;
    printf("perf %s: write %.1f -> %.1f cmds/MiB (max %.1f), %.3f bytes written per byte; read-back %.1f cmds/MiB, %.3f "
           "bytes read per byte\n", name, first, last, mx, wdata, rcmds, rdata);
    // fragmented: the first window also crosses the holes, so compare against the steady state (window 2)
    if (frag && nwin > 3) first = (double)(w[3].cmds - w[2].cmds) / WIN_MIB;
    CHECK(last <= first * 1.10 + 1 && mx <= first * 1.10 + 1 + (frag ? first : 0), "%s: O(n) write slowdown: %.1f -> %.1f cmds/MiB (max %.1f)", name,
          first, last, mx);
    CHECK(wdata <= 1.02 + (frag ? 0.02 : 0) && rdata <= 1.02, "%s: %.3f bytes written / %.3f read per byte", name, wdata, rdata);
    CHECK(s.violations == 0, "%s: device violations %d", name, s.violations);
    free(w);
    free(buf);
    free(f);
    ms_unmount(&m);
    sim_close(&s);
    unlink(img);
}

int main(int argc, char** argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    ulog_set(logfn, 0);
    const char* work = argc > 1 ? argv[1] : "build/host/work";
    const uint32_t mib = argc > 2 ? (uint32_t)atoi(argv[2]) : 512;
    mkdir(work, 0755);
    run(work, "exfat-256k", "mkfs.exfat -q -c 256K", mib, 0);
    run(work, "exfat-256k", "mkfs.exfat -q -c 256K", mib, 1);
    run(work, "fat32-4k", "mkfs.vfat -F 32 -S 512 -s 8", mib, 0);
    run(work, "fat32-4k", "mkfs.vfat -F 32 -S 512 -s 8", mib, 1);
    if (g_fail) {
        printf("perf_test: FAILED %d of %d cases\n", g_fail, g_cases);
        return 1;
    }
    printf("perf_test: PASS %d cases\n", g_cases);
    return 0;
}
