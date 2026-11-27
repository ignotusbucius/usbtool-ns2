// usbfs2rw host test (`make host-check`, ASan + UBSan): the same source/bot.c, blk.c, part.c, mountset.c, vfs.c,
// diskio.c, ffsystem.c and third_party FatFs (read-write source/ffconf.h) that go into libusbfs2rw, run against
//   - unit vectors (BOT allow-list sweep of all 256 opcodes: exactly {00,03,12,25,28,2A,35} pass; READ(10) / WRITE(10)
//     / SYNCHRONIZE CACHE(10) forms; the data-out length rule; CSW; sense rule; memory guard; profile),
//   - the simulated USB mass-storage device of test/sim.h over WORK COPIES of the images of test/mkimages.sh,
//   - a read pass over all 7 images (manifest: partitions, filesystems, every file's sha256, every directory's entry
//     count) that must leave each work copy byte-identical (reading never writes, also in the read-write build),
//   - a read-write pass on every FAT12/16/32 and exFAT volume: create / write (odd chunkings) / append / truncate /
//     O_TRUNC / rename / unlink / mkdir / rmdir / many files / long + UTF-8 names / FF_FS_LOCK refusals / a file left
//     open at unmount; read back; unmount + SYNCHRONIZE CACHE; the build machine's fsck.vfat / fsck.exfat must call the
//     partition clean; remount and verify every file again (and the image's own manifest files); delete everything ->
//     fsck clean, free space back; no WRITE(10) outside the partition (the bytes outside it are unchanged),
//   - write faults: medium error on a WRITE(10) (write_failed latches: no further WRITE(10), EROFS, reads go on),
//     transport death (nothing more sent), SYNCHRONIZE CACHE ILLEGAL REQUEST (remembered), out-of-partition writes
//     refused by diskio before blk; the read faults of usbfs2 (UNIT ATTENTION / NOT READY, phase error, bad CSW tag,
//     CSW in data phase, medium errors, state change, corrupt GPT, block size, > 2 TiB); a partition fuzz,
//   - cuts: the device dies in the middle of a WRITE(10) at many points of a write job on FAT32 / exFAT (512 B and
//     4 KiB sectors); the image must then fsck clean or with only cut-benign findings (lost clusters, free count, the
//     partial file), and after the checker's repair every manifest file must still read back with its sha256.
// Usage: build/host_test <test/images directory> <scratch directory>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "bot.h"
#include "blk.h"
#include "part.h"
#include "vfs.h"
#include "mountset.h"
#include "ulog.h"
#include "ff.h"
#include "diskio.h"
#include "sha256.h"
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

static int g_verbose;
static const char* g_work;
static void logfn(int level, const char* line) {
    if (g_verbose || level == 0) printf("    | %s\n", line);
}

// ------------------------------------------------------------------ unit vectors: bot.c
static void raw_cbw(uint8_t* c, uint32_t tag, uint32_t len, uint8_t flags, uint8_t lun, const uint8_t* cb, uint8_t cbl) {
    memset(c, 0, BOT_CBW_LEN);
    c[0] = 'U', c[1] = 'S', c[2] = 'B', c[3] = 'C';
    memcpy(c + 4, &tag, 4);
    memcpy(c + 8, &len, 4);
    c[12] = flags, c[13] = lun, c[14] = cbl;
    memcpy(c + 15, cb, cbl);
}

static void test_bot(void) {
    uint8_t c[BOT_CBW_LEN];
    // every opcode, both CDB lengths, every plausible data length/direction: only the 7 allow-listed opcodes pass
    int passed_ops[256] = {0};
    static const uint32_t lens[] = {0, 8, 18, 36, 512, 4096, 65536};
    for (int op = 0; op < 256; op++)
        for (int cbl = 6; cbl <= 16; cbl += 4)
            for (size_t li = 0; li < sizeof(lens) / sizeof(lens[0]); li++)
                for (int fl = 0; fl < 2; fl++) {
                    uint8_t cb[16] = {(uint8_t)op};
                    if (cbl == 6) cb[4] = (uint8_t)lens[li];
                    else cb[8] = (uint8_t)(lens[li] / 512);
                    raw_cbw(c, 7, lens[li], fl ? 0x80 : 0x00, 0, cb, (uint8_t)cbl);
                    if (bot_check_cbw(c, 512) == BOT_OK) passed_ops[op] = 1;
                }
    int bad = 0, good = 0;
    for (int op = 0; op < 256; op++) {
        if (passed_ops[op] && !sim_op_ok((uint8_t)op)) bad++;
        if (passed_ops[op] && sim_op_ok((uint8_t)op)) good++;
    }
    CHECK(bad == 0 && good == 7, "%d non-allow-listed opcodes passed, %d of 7 allowed ones", bad, good);
    for (int op = 0; op < 256; op++) {
        if (sim_op_ok((uint8_t)op)) continue;
        uint8_t cb[10] = {(uint8_t)op};
        raw_cbw(c, 1, 0, 0, 0, cb, op < 0x20 ? 6 : 10);
        CHECK(bot_check_cbw(c, 512) == BOT_REFUSED_OPCODE, "op 0x%02x not refused by the allow-list", op);
    }
    // named write / destructive opcodes other than WRITE(10) / SYNCHRONIZE CACHE(10), through the builder, both
    // directions: WRITE(6/12/16), WRITE AND VERIFY, WRITE SAME(10/16), FORMAT UNIT, MODE SELECT(6/10), UNMAP, START
    // STOP, SEND DIAGNOSTIC, WRITE BUFFER, ATA PASS-THROUGH(12/16), SYNCHRONIZE CACHE(16), REASSIGN, ...
    static const uint8_t writes[] = {0x0A, 0x8A, 0xAA, 0x2E, 0x8E, 0x91, 0x04, 0x15, 0x55, 0x1B, 0x1E, 0x3B, 0x41,
                                     0x93, 0x42, 0xA1, 0x85, 0x9E, 0x88, 0x07, 0x3F, 0x5D, 0x07, 0x24, 0x2F};
    for (size_t i = 0; i < sizeof(writes); i++) {
        uint8_t cb[10] = {writes[i]};
        memset(c, 0xee, sizeof(c));
        const int r = bot_build_cbw(c, 1, 512, 0x80, cb, writes[i] < 0x20 ? 6 : 10, 512);
        uint8_t z[BOT_CBW_LEN] = {0};
        CHECK(r == BOT_REFUSED_OPCODE && !memcmp(c, z, sizeof(z)), "write-class op 0x%02x built (rc %d)", writes[i], r);
        CHECK(bot_build_cbw(c, 1, 512, 0x00, cb, writes[i] < 0x20 ? 6 : 10, 512) != BOT_OK, "0x%02x data-out", writes[i]);
    }
    // golden CBWs
    static const uint8_t tur[BOT_CBW_LEN] = {0x55, 0x53, 0x42, 0x43, 0x01, 0, 0, 0, 0, 0, 0, 0, 0x00, 0, 6};
    CHECK(bot_build_cbw(c, 1, 0, 0, bot_cb_test_unit_ready, 6, 0) == BOT_OK && !memcmp(c, tur, sizeof(tur)), "TUR golden");
    static const uint8_t rd[BOT_CBW_LEN] = {0x55, 0x53, 0x42, 0x43, 0x09, 0, 0, 0, 0x00, 0x10, 0x00, 0x00, 0x80, 0, 10,
                                            0x28, 0x00, 0x12, 0x34, 0x56, 0x78, 0x00, 0x00, 0x08, 0x00};
    CHECK(bot_build_read10(c, 9, 0x12345678, 8, 512) == BOT_OK && !memcmp(c, rd, sizeof(rd)), "READ(10) golden (4 KiB)");
    static const uint8_t wr[BOT_CBW_LEN] = {0x55, 0x53, 0x42, 0x43, 0x0a, 0, 0, 0, 0x00, 0x10, 0x00, 0x00, 0x00, 0, 10,
                                            0x2a, 0x00, 0x12, 0x34, 0x56, 0x78, 0x00, 0x00, 0x01, 0x00};
    CHECK(bot_build_write10(c, 10, 0x12345678, 1, 4096) == BOT_OK && !memcmp(c, wr, sizeof(wr)), "WRITE(10) golden (4 KiB)");
    CHECK(bot_cbw_dout_len(c, 4096) == 4096 && bot_cbw_dout_len(c, 512) == 0, "dout len only with the block it was built for");
    static const uint8_t sy[BOT_CBW_LEN] = {0x55, 0x53, 0x42, 0x43, 0x0b, 0, 0, 0, 0, 0, 0, 0, 0x00, 0, 10, 0x35};
    CHECK(bot_build_cbw(c, 11, 0, BOT_FLAG_NO_DATA, bot_cb_sync_cache10, 10, 0) == BOT_OK && !memcmp(c, sy, sizeof(sy)),
          "SYNCHRONIZE CACHE(10) golden");
    CHECK(bot_cbw_dout_len(c, 512) == 0, "SYNC has no data-out");
    CHECK(bot_build_read10(c, 9, 7, 8, 512) == BOT_OK && bot_cbw_dout_len(c, 512) == 0, "READ has no data-out");
    CHECK(bot_cbw_dout_len(NULL, 512) == 0, "NULL dout");
    CHECK(bot_max_xfer == BOT_MAX_DATA && BOT_MAX_DATA == 0x1000 && BLK_MAX_XFER == 0x1000 && BLK_LINE_BYTES == 0x1000,
          "one-page transfer cap");
    CHECK(bot_build_read10(c, 9, 7, BOT_MAX_DATA / 512, 512) == BOT_OK, "READ(10) at the cap, 512-byte blocks");
    // 4.2.0: a READ(10) may carry BOT_MAX_READ (0x4000: one 4-URB batch); nothing above
    CHECK(BOT_MAX_READ == 0x4000 && bot_build_read10(c, 9, 7, BOT_MAX_READ / 512, 512) == BOT_OK &&
              bot_build_read10(c, 9, 7, BOT_MAX_READ / 4096, 4096) == BOT_OK, "READ(10) at the 16 KiB read cap");
    CHECK(bot_build_read10(c, 9, 7, BOT_MAX_READ / 512 + 1, 512) == BOT_REFUSED_DATA_LENGTH &&
              bot_build_read10(c, 9, 7, BOT_MAX_READ / 4096 + 1, 4096) == BOT_REFUSED_DATA_LENGTH, "READ(10) over the read cap");
    CHECK(bot_build_write10(c, 9, 7, BOT_MAX_DATA / 512, 512) == BOT_OK, "WRITE(10) at the cap, 512-byte blocks");
    CHECK(bot_build_write10(c, 9, 7, BOT_MAX_DATA / 4096, 4096) == BOT_OK, "WRITE(10) at the cap, 4 KiB blocks");
    // 4.3.0: a WRITE(10) may announce up to BOT_MAX_WRITE (0x4000: one 4-URB OUT batch); nothing above
    CHECK(BOT_MAX_WRITE == 0x4000 && bot_build_write10(c, 9, 7, BOT_MAX_WRITE / 512, 512) == BOT_OK &&
              bot_cbw_dout_len(c, 512) == BOT_MAX_WRITE && bot_build_write10(c, 9, 7, BOT_MAX_WRITE / 4096, 4096) == BOT_OK,
          "WRITE(10) at the 16 KiB write cap");
    CHECK(bot_build_write10(c, 9, 7, BOT_MAX_WRITE / 512 + 1, 512) == BOT_REFUSED_DATA_LENGTH, "WRITE(10) over the cap");
    CHECK(bot_build_write10(c, 9, 7, BOT_MAX_WRITE / 4096 + 1, 4096) == BOT_REFUSED_DATA_LENGTH, "WRITE(10) over the cap 4K");
    CHECK(bot_build_write10(c, 9, 7, 0, 512) != BOT_OK, "WRITE(10) count 0");
    CHECK(bot_build_write10(c, 9, 7, 1, 0) == BOT_REFUSED_BLOCK, "WRITE(10) unknown block");
    CHECK(bot_build_write10(c, 9, 7, 1, 520) == BOT_REFUSED_BLOCK, "WRITE(10) block 520");
    CHECK(bot_build_read10(c, 9, 7, 1, 512) == BOT_OK && bot_check_cbw(c, 0) == BOT_REFUSED_BLOCK, "re-check without block");
    {
        uint8_t cb[16] = {0x28, 0x08, 0, 0, 0, 1, 0, 0, 1, 0};    // FUA
        CHECK(bot_build_cbw(c, 1, 512, 0x80, cb, 10, 512) == BOT_REFUSED_FIELDS, "READ(10) FUA bit");
        cb[1] = 0, cb[6] = 1;
        CHECK(bot_build_cbw(c, 1, 512, 0x80, cb, 10, 512) == BOT_REFUSED_FIELDS, "READ(10) group");
        cb[6] = 0, cb[9] = 0x80;
        CHECK(bot_build_cbw(c, 1, 512, 0x80, cb, 10, 512) == BOT_REFUSED_FIELDS, "READ(10) control");
        cb[9] = 0;
        CHECK(bot_build_cbw(c, 1, 512, 0x00, cb, 10, 512) == BOT_REFUSED_DIRECTION, "READ(10) data-out flag");
        CHECK(bot_build_cbw(c, 1, 1024, 0x80, cb, 10, 512) == BOT_REFUSED_DATA_LENGTH, "READ(10) len != count*block");
        CHECK(bot_build_cbw(c, 1, 512, 0x80, cb, 12, 512) != BOT_OK, "READ(10) cb_len 12");
        raw_cbw(c, 1, 512, 0x80, 1, cb, 10);
        CHECK(bot_check_cbw(c, 512) == BOT_REFUSED_LUN, "LUN 1");
        raw_cbw(c, 1, 512, 0x80, 0, cb, 10);
        c[15 + 12] = 1;
        CHECK(bot_check_cbw(c, 512) == BOT_REFUSED_CB_TAIL, "CDB tail");
        raw_cbw(c, 1, 512, 0x80, 0, cb, 10);
        c[0] = 'X';
        CHECK(bot_check_cbw(c, 512) == BOT_REFUSED_SIGNATURE, "signature");
        CHECK(bot_check_cbw(NULL, 512) == BOT_REFUSED_ARGS, "NULL");
    }
    {    // WRITE(10) forms
        uint8_t cb[16] = {0x2a, 0x08, 0, 0, 0, 1, 0, 0, 1, 0};    // FUA
        CHECK(bot_build_cbw(c, 1, 512, 0x00, cb, 10, 512) == BOT_REFUSED_FIELDS, "WRITE(10) FUA bit");
        cb[1] = 0x20;
        CHECK(bot_build_cbw(c, 1, 512, 0x00, cb, 10, 512) == BOT_REFUSED_FIELDS, "WRITE(10) WRPROTECT");
        cb[1] = 0, cb[6] = 1;
        CHECK(bot_build_cbw(c, 1, 512, 0x00, cb, 10, 512) == BOT_REFUSED_FIELDS, "WRITE(10) group");
        cb[6] = 0, cb[9] = 0x80;
        CHECK(bot_build_cbw(c, 1, 512, 0x00, cb, 10, 512) == BOT_REFUSED_FIELDS, "WRITE(10) control");
        cb[9] = 0;
        CHECK(bot_build_cbw(c, 1, 512, 0x80, cb, 10, 512) == BOT_REFUSED_DIRECTION, "WRITE(10) data-in flag");
        CHECK(bot_build_cbw(c, 1, 0, 0x00, cb, 10, 512) == BOT_REFUSED_DATA_LENGTH, "WRITE(10) without data");
        CHECK(bot_build_cbw(c, 1, 1024, 0x00, cb, 10, 512) == BOT_REFUSED_DATA_LENGTH, "WRITE(10) len != count*block");
        CHECK(bot_build_cbw(c, 1, 512, 0x00, cb, 10, 512) == BOT_OK, "WRITE(10) plain");
        // SYNCHRONIZE CACHE(10) forms: everything after the opcode must be 0, no data
        uint8_t sc[10] = {0x35, 0x02};    // IMMED
        CHECK(bot_build_cbw(c, 1, 0, 0x00, sc, 10, 0) == BOT_REFUSED_FIELDS, "SYNC IMMED");
        sc[1] = 0, sc[5] = 1;
        CHECK(bot_build_cbw(c, 1, 0, 0x00, sc, 10, 0) == BOT_REFUSED_FIELDS, "SYNC LBA");
        sc[5] = 0, sc[8] = 1;
        CHECK(bot_build_cbw(c, 1, 0, 0x00, sc, 10, 0) == BOT_REFUSED_FIELDS, "SYNC count");
        CHECK(bot_build_cbw(c, 1, 512, 0x80, bot_cb_sync_cache10, 10, 0) != BOT_OK, "SYNC with data-in");
        CHECK(bot_build_cbw(c, 1, 512, 0x00, bot_cb_sync_cache10, 10, 0) != BOT_OK, "SYNC with data-out");
    }
    {    // the fixed forms
        uint8_t cb[6] = {0x12, 0x01, 0, 0, 36, 0};    // INQUIRY EVPD
        CHECK(bot_build_cbw(c, 1, 36, 0x80, cb, 6, 0) == BOT_REFUSED_FIELDS, "INQUIRY EVPD");
        CHECK(bot_build_cbw(c, 1, 36, 0x80, bot_cb_inquiry, 6, 0) == BOT_OK, "INQUIRY");
        CHECK(bot_build_cbw(c, 1, 18, 0x80, bot_cb_request_sense, 6, 0) == BOT_OK, "REQUEST SENSE");
        CHECK(bot_build_cbw(c, 1, 8, 0x80, bot_cb_read_capacity10, 10, 0) == BOT_OK, "READ CAPACITY(10)");
        CHECK(bot_build_cbw(c, 1, 0, 0, bot_cb_inquiry, 6, 0) != BOT_OK, "INQUIRY without data");
        CHECK(bot_build_cbw(c, 1, 36, 0x00, bot_cb_inquiry, 6, 0) != BOT_OK, "INQUIRY data-out");
        uint8_t tu[6] = {0, 0, 0, 0, 1, 0};
        CHECK(bot_build_cbw(c, 1, 0, 0, tu, 6, 0) == BOT_REFUSED_FIELDS, "TUR with a field");
    }
    // CSW
    uint8_t csw[13] = {'U', 'S', 'B', 'S', 5, 0, 0, 0, 3, 0, 0, 0, 1};
    uint32_t res;
    uint8_t st;
    CHECK(bot_check_csw(csw, 5, &res, &st) == BOT_OK && res == 3 && st == 1, "CSW ok");
    CHECK(bot_check_csw(csw, 6, &res, &st) == BOT_CSW_TAG_MISMATCH, "CSW tag");
    csw[3] = 'X';
    CHECK(bot_check_csw(csw, 5, &res, &st) == BOT_CSW_BAD_SIGNATURE, "CSW sig");
    // sense rule + fields
    uint8_t s[18] = {0x70, 0, 0x06, 0, 0, 0, 0, 10, 0, 0, 0, 0, 0x28, 0};
    CHECK(bot_sense_retryable(s, 18) == 1, "UA retry");
    s[2] = 2, s[12] = 4;
    CHECK(bot_sense_retryable(s, 18) == 1, "NOT READY 04 retry");
    s[12] = 0x3a;
    CHECK(bot_sense_retryable(s, 18) == 0, "no medium: no retry");
    s[2] = 3, s[12] = 0x11;
    CHECK(bot_sense_retryable(s, 18) == 0, "medium error: no retry");
    uint8_t k, a, q;
    bot_sense_fields(s, 18, &k, &a, &q);
    CHECK(k == 3 && a == 0x11 && q == 0, "sense fields");
    s[0] = 0x72, s[2] = 6;
    CHECK(bot_sense_retryable(s, 18) == 0, "descriptor format: no retry");
    bot_sense_fields(s, 18, &k, &a, &q);
    CHECK(k == 0xff, "descriptor format: no fields");
    CHECK(bot_sense_retryable(s, 17) == 0, "short sense");
    // capacity
    uint8_t cap[8] = {0x77, 0x3b, 0xfc, 0xaf, 0, 0, 2, 0};
    uint32_t last, blk;
    CHECK(bot_parse_capacity10(cap, &last, &blk) == BOT_OK && last == 0x773bfcafu && blk == 512, "capacity");
    cap[6] = 2, cap[7] = 8;
    CHECK(bot_parse_capacity10(cap, &last, &blk) == BOT_CAPACITY_BLOCK, "capacity 520");
    // memory guard
    BotMemInfo mi = {.addr = 0x10000, .size = 0x40000, .type = 5, .attr = 0, .perm = 3};
    CHECK(bot_mem_check(&mi, 0x20000, 0x2000, 1) == BOT_OK, "heap ok");
    CHECK(bot_mem_check(&mi, 0x20800, 0x1000, 1) == BOT_MEM_MISALIGNED, "misaligned");
    CHECK(bot_mem_check(&mi, 0x4f000, 0x2000, 1) == BOT_MEM_OUTSIDE_BLOCK, "past block");
    CHECK(bot_mem_check(&mi, 0x8000, 0x1000, 1) == BOT_MEM_OUTSIDE_BLOCK, "before block");
    mi.type = 0x0b;
    CHECK(bot_mem_check(&mi, 0x20000, 0x1000, 1) == BOT_MEM_NOT_HEAP, "static (0xb) refused");
    mi.type = 5, mi.perm = 1;
    CHECK(bot_mem_check(&mi, 0x20000, 0x1000, 1) == BOT_MEM_NOT_RW, "perm R");
    mi.perm = 3, mi.attr = 1;
    CHECK(bot_mem_check(&mi, 0x20000, 0x1000, 1) == BOT_MEM_ATTR, "borrowed attr");
    CHECK(bot_mem_check(&mi, 0x20000, 0x1000, 0) == BOT_OK, "borrowed allowed for report page");
    CHECK(bot_ranges_overlap(0x20000, 0x2000, 0x22000, 0x1000) == 0, "adjacent pages");
    CHECK(bot_ranges_overlap(0x20000, 0x2000, 0x21000, 0x1000) == 1, "last page shared");
    CHECK(bot_ranges_overlap(0x20000, 0, 0x50000, 0x1000) == 1, "zero length");
    // profile pick
    uint8_t p[BOT_PROFILE_SIZE] = {0};
    p[0] = 112;
    static const uint8_t ifd[9] = {9, 4, 0, 0, 2, 8, 6, 0x50, 0};
    memcpy(p + 0x2a, ifd, 9);
    static const uint8_t ein[8] = {1, 7, 5, 0x81, 2, 0, 2, 0}, eout[8] = {1, 7, 5, 0x02, 2, 0, 2, 0};
    memcpy(p + 0x36, ein, 8);
    memcpy(p + 0x3e, eout, 8);
    BotIface f;
    CHECK(bot_profile_pick(p, sizeof(p), &f) == BOT_OK && f.id == 112 && f.in_addr == 0x81 && f.out_addr == 0x02 &&
              f.in_mps == 512, "profile 1536");
    p[0x2f] = 3;
    CHECK(bot_profile_pick(p, sizeof(p), &f) == BOT_PROFILE_NOT_MSC, "HID refused");
}

// ------------------------------------------------------------------ helpers
static uint8_t g_cache[BLK_LINES * BLK_LINE_BYTES];

static int file_sha(const char* path, char out[65]) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    Sha256 h;
    sha256_init(&h);
    static uint8_t buf[1 << 20];
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0) sha256_update(&h, buf, (size_t)n);
    close(fd);
    sha256_hex(&h, out);
    return 0;
}

// sha256 of the image bytes outside blocks [lo, hi).
static void outside_sha(const char* path, uint64_t lo, uint64_t hi, uint32_t block, char out[65]) {
    int fd = open(path, O_RDONLY);
    Sha256 h;
    sha256_init(&h);
    static uint8_t buf[1 << 16];
    const off_t end = lseek(fd, 0, SEEK_END);
    for (off_t off = 0; off < end;) {
        if ((uint64_t)off >= lo * block && (uint64_t)off < hi * block) {
            off = (off_t)(hi * block);
            continue;
        }
        size_t n = sizeof(buf);
        if ((uint64_t)off < lo * block && (uint64_t)off + n > lo * block) n = (size_t)(lo * block - (uint64_t)off);
        if (off + (off_t)n > end) n = (size_t)(end - off);
        if (pread(fd, buf, n, off) != (ssize_t)n) break;
        sha256_update(&h, buf, n);
        off += (off_t)n;
    }
    close(fd);
    sha256_hex(&h, out);
}

// A sparse work copy of an image (the originals in test/images stay read-only).
static int work_copy(const char* dir, const char* name, char* out, size_t n) {
    snprintf(out, n, "%s/%s", g_work, name);
    char cmd[2048];
    snprintf(cmd, sizeof(cmd), "rm -f '%s' && cp --sparse=always '%s/%s' '%s' && chmod u+w '%s'", out, dir, name, out, out);
    return system(cmd);
}

typedef struct {
    char kind[8];
    char f[5][512];
} Line;

static int split(char* s, Line* l) {
    memset(l, 0, sizeof(*l));
    char* save = NULL;
    char* t = strtok_r(s, "\t\n", &save);
    if (!t) return 0;
    snprintf(l->kind, sizeof(l->kind), "%s", t);
    int n = 0;
    while (n < 5 && (t = strtok_r(NULL, "\t\n", &save))) snprintf(l->f[n++], sizeof(l->f[0]), "%s", t);
    return 1;
}

static int read_file_vfs(int vol, const char* path, uint8_t** out, long long* outn) {
    VfsFile* f = calloc(1, vfs_file_size());
    int rc = vfs_open(f, vol, path, O_RDONLY);
    if (rc) {
        free(f);
        return rc;
    }
    struct stat st;
    vfs_fstat(f, &st);
    uint8_t* buf = malloc((size_t)st.st_size + 1);
    long long done = 0;
    static const size_t chunks[] = {1, 511, 512, 4096, 65536, 100000, 3, 16384};
    int k = 0;
    for (;;) {
        const size_t want = chunks[k++ % 8];
        long long r = vfs_read(f, buf + done, (size_t)(st.st_size - done) < want ? (size_t)(st.st_size - done) : want);
        if (r < 0) {
            free(buf), vfs_close(f), free(f);
            return (int)r;
        }
        if (r == 0) break;
        done += r;
    }
    long long extra = vfs_read(f, buf, 1);
    CHECK(extra == 0, "read at EOF returned %lld", extra);
    vfs_close(f);
    free(f);
    *out = buf;
    *outn = done;
    return 0;
}

static void seek_checks(int vol, const char* path, const uint8_t* whole, long long n) {
    VfsFile* f = calloc(1, vfs_file_size());
    if (vfs_open(f, vol, path, O_RDONLY)) {
        free(f);
        return;
    }
    uint64_t x = 0x9e3779b97f4a7c15ull ^ (uint64_t)n;
    static uint8_t buf[70000];
    for (int i = 0; i < 24; i++) {
        x ^= x << 13, x ^= x >> 7, x ^= x << 17;
        const long long off = n ? (long long)(x % (uint64_t)n) : 0;
        const size_t len = (size_t)(x >> 40) % sizeof(buf);
        CHECK(vfs_seek(f, off, SEEK_SET) == off, "seek %lld", off);
        const long long r = vfs_read(f, buf, len);
        const long long want = (n - off) < (long long)len ? n - off : (long long)len;
        CHECK(r == want && !memcmp(buf, whole + off, (size_t)want), "%s: read %zu at %lld -> %lld (want %lld)", path, len,
              off, r, want);
    }
    CHECK(vfs_seek(f, 0, SEEK_END) == n, "SEEK_END");
    CHECK(vfs_seek(f, -1, SEEK_SET) == -EINVAL, "negative seek");
    vfs_close(f);
    free(f);
}

// The manifest's files of volume `vol` of the image section starting at man_off: every sha256 must match.
typedef struct {
    int vol;
    char path[256];
    long long size;
    char sha[65];
} ManFile;
static ManFile g_mf[1024];
static int g_nmf;

// The manifest's files of one image (vol -1: all volumes), volume numbers moved by `shift`.
static void load_manifest(const char* dir, const char* name, int vol, int newvol) {
    char mp[1024], ln[2048];
    snprintf(mp, sizeof(mp), "%s/manifest.tsv", dir);
    FILE* man = fopen(mp, "r");
    Line l;
    int in = 0;
    g_nmf = 0;
    while (man && fgets(ln, sizeof(ln), man) && split(ln, &l)) {
        if (!strcmp(l.kind, "image")) in = !strcmp(l.f[0], name);
        else if (in && !strcmp(l.kind, "file") && (vol < 0 || atoi(l.f[0]) == vol) && g_nmf < 1024) {
            ManFile* mf = &g_mf[g_nmf++];
            mf->vol = vol < 0 ? atoi(l.f[0]) : newvol;
            snprintf(mf->path, sizeof(mf->path), "%.255s", l.f[1]);
            mf->size = atoll(l.f[2]);
            snprintf(mf->sha, sizeof(mf->sha), "%.64s", l.f[3]);
        }
    }
    if (man) fclose(man);
}

static int verify_manifest_files(int vol, const char* what) {
    int bad = 0, n = 0;
    for (int i = 0; i < g_nmf; i++) {
        if (g_mf[i].vol != vol) continue;
        uint8_t* data = NULL;
        long long sz = 0;
        const int rc = read_file_vfs(vol, g_mf[i].path, &data, &sz);
        char hex[65] = "";
        if (rc == 0) {
            Sha256 h;
            sha256_init(&h);
            sha256_update(&h, data, (size_t)sz);
            sha256_hex(&h, hex);
            free(data);
        }
        if (rc || sz != g_mf[i].size || strcmp(hex, g_mf[i].sha)) {
            bad++;
            if (bad < 4) printf("    %s: manifest file %d:%s rc %d size %lld\n", what, vol, g_mf[i].path, rc, sz);
        }
        n++;
    }
    CHECK(bad == 0, "%s: %d of %d manifest files differ", what, bad, n);
    return n;
}

// ------------------------------------------------------------------ the read-only pass (work copy must not change)
static void readonly_pass(const char* dir, FILE* man, Line* hdr) {
    char path[1024], img[1024];
    snprintf(path, sizeof(path), "%s/%s", dir, hdr->f[0]);
    const uint32_t block = (uint32_t)atoi(hdr->f[1]);
    printf("image %s (block %u, %s, %s partitions, %s volumes)\n", hdr->f[0], block, hdr->f[2], hdr->f[3], hdr->f[4]);
    CHECK(work_copy(dir, hdr->f[0], img, sizeof(img)) == 0, "work copy %s", hdr->f[0]);
    Sim s;
    if (sim_open(&s, img, block, 1)) {
        CHECK(0, "cannot open %s (run test/mkimages.sh on the build machine)", img);
        return;
    }
    BlkTransport t = sim_transport(&s);
    Blk b;
    CHECK(blk_init(&b, &t, g_cache) == BLK_OK, "blk_init %s", hdr->f[0]);
    CHECK(b.block == block && b.blocks == s.blocks, "capacity");
    MountSet m;
    const int nv = ms_mount(&m, &b);
    CHECK(!strcmp(part_scheme_name(m.scheme), hdr->f[2]), "scheme %s != %s", part_scheme_name(m.scheme), hdr->f[2]);
    CHECK(m.nparts == atoi(hdr->f[3]), "parts %d != %s", m.nparts, hdr->f[3]);
    CHECK(nv == atoi(hdr->f[4]), "volumes %d != %s", nv, hdr->f[4]);
    char ln[2048];
    Line l;
    int files = 0, dirs = 0;
    g_nmf = 0;
    while (fgets(ln, sizeof(ln), man) && split(ln, &l) && strcmp(l.kind, "end")) {
        if (!strcmp(l.kind, "part")) {
            const int i = atoi(l.f[0]);
            CHECK(i < m.nparts && !strcmp(part_fs_name(m.part_fs[i]), l.f[1]), "part %d fs %s != %s", i,
                  i < m.nparts ? part_fs_name(m.part_fs[i]) : "-", l.f[1]);
        } else if (!strcmp(l.kind, "vol")) {
            const int v = atoi(l.f[0]);
            CHECK(v < m.nvol && !strcmp(vfs_fs_name(m.vol[v].fstype), l.f[1]), "vol %d %s != %s", v,
                  v < m.nvol ? vfs_fs_name(m.vol[v].fstype) : "-", l.f[1]);
        } else if (!strcmp(l.kind, "dir")) {
            const int v = atoi(l.f[0]);
            VfsDir* d = calloc(1, vfs_dir_size());
            int n = 0, rc = vfs_opendir(d, v, l.f[1]);
            CHECK(rc == 0, "opendir %d:%s rc %d", v, l.f[1], rc);
            if (rc == 0) {
                char name[256];
                struct stat st;
                while (vfs_readdir(d, name, sizeof(name), &st) == 0) n++;
                vfs_closedir(d);
            }
            CHECK(n == atoi(l.f[2]), "dir %d:%s has %d entries, want %s", v, l.f[1], n, l.f[2]);
            free(d);
            dirs++;
        } else if (!strcmp(l.kind, "file")) {
            const int v = atoi(l.f[0]);
            if (g_nmf < 1024) {
                ManFile* mf = &g_mf[g_nmf++];
                mf->vol = v;
                snprintf(mf->path, sizeof(mf->path), "%.255s", l.f[1]);
                mf->size = atoll(l.f[2]);
                snprintf(mf->sha, sizeof(mf->sha), "%.64s", l.f[3]);
            }
            struct stat st;
            CHECK(vfs_stat(v, l.f[1], &st) == 0 && st.st_size == atoll(l.f[2]) && S_ISREG(st.st_mode), "stat %d:%s", v, l.f[1]);
            uint8_t* data = NULL;
            long long n = 0;
            if (read_file_vfs(v, l.f[1], &data, &n) == 0) {
                if (files % 37 == 0 || n > 60000) seek_checks(v, l.f[1], data, n);
                free(data);
            }
            files++;
        } else if (!strcmp(l.kind, "sha")) {
            for (int v = 0; v < m.nvol; v++) verify_manifest_files(v, "read pass");
            ms_unmount(&m);
            sim_close(&s);
            char hex[65];
            CHECK(file_sha(img, hex) == 0 && !strcmp(hex, l.f[0]), "image %s changed by reading (sha256 %s)", hdr->f[0], hex);
        }
    }
    CHECK(s.violations == 0 && s.recheck_refusals == 0 && s.writes == 0, "device saw %d violations / %d refused CBWs / %llu writes",
          s.violations, s.recheck_refusals, (unsigned long long)s.writes);
    printf("  %d files (sha256 ok), %d dirs; read pass: %llu CBWs (READ(10) %llu, WRITE(10) %llu, SYNC %llu), image unchanged\n",
           files, dirs, (unsigned long long)s.cbws, (unsigned long long)s.ops[0x28], (unsigned long long)s.ops[0x2a],
           (unsigned long long)s.ops[0x35]);
}

// ------------------------------------------------------------------ the read-write pass
typedef struct {
    char path[300];
    uint8_t* data;
    size_t n;
    int live;
} Model;
static Model g_model[400];
static int g_nmodel;

static Model* model_get(const char* path) {
    for (int i = 0; i < g_nmodel; i++)
        if (g_model[i].live && !strcmp(g_model[i].path, path)) return &g_model[i];
    return NULL;
}

static void model_set(const char* path, const uint8_t* d, size_t n) {
    Model* m = model_get(path);
    if (!m) {
        m = &g_model[g_nmodel++];
        snprintf(m->path, sizeof(m->path), "%s", path);
        m->live = 1;
        m->data = NULL;
    }
    free(m->data);
    m->data = malloc(n ? n : 1);
    if (n) memcpy(m->data, d, n);
    m->n = n;
}

static void model_clear(void) {
    for (int i = 0; i < g_nmodel; i++) free(g_model[i].data);
    g_nmodel = 0;
}

static uint8_t* rnd(size_t n, uint32_t seed) {
    uint8_t* p = malloc(n ? n : 1);
    uint64_t x = 0x9e3779b97f4a7c15ull * (seed + 1);
    for (size_t i = 0; i < n; i++) x ^= x << 13, x ^= x >> 7, x ^= x << 17, p[i] = (uint8_t)(x >> 24);
    return p;
}

static int vwrite(int vol, const char* path, const uint8_t* d, size_t n, int flags, size_t chunk) {
    VfsFile* f = calloc(1, vfs_file_size());
    int rc = vfs_open(f, vol, path, flags);
    if (rc) {
        free(f);
        return rc;
    }
    size_t done = 0;
    while (done < n && rc == 0) {
        const size_t k = n - done < chunk ? n - done : chunk;
        const long long w = vfs_write(f, d + done, k);
        if (w < 0) rc = (int)w;
        else if ((size_t)w != k) rc = -ENOSPC;
        else done += k;
        if (rc == 0 && done >= n / 2 && done - k < n / 2) rc = vfs_fsync(f);    // one mid-file fsync
    }
    const int crc = vfs_close(f);
    free(f);
    return rc ? rc : crc;
}

static int verify_model(int vol, const char* what) {
    int bad = 0, n = 0;
    for (int i = 0; i < g_nmodel; i++) {
        if (!g_model[i].live) continue;
        uint8_t* data = NULL;
        long long sz = 0;
        const int rc = read_file_vfs(vol, g_model[i].path, &data, &sz);
        if (rc || (size_t)sz != g_model[i].n || (sz && memcmp(data, g_model[i].data, (size_t)sz))) {
            bad++;
            if (bad < 4) printf("    %s: %d:%s rc %d size %lld want %zu\n", what, vol, g_model[i].path, rc, sz, g_model[i].n);
        }
        if (rc == 0) free(data);
        n++;
    }
    CHECK(bad == 0, "%s: %d of %d written files differ", what, bad, n);
    return n;
}

static uint64_t vol_free(int vol) {
    struct statvfs sv;
    if (vfs_statvfs(vol, &sv)) return 0;
    return (uint64_t)sv.f_bfree * sv.f_frsize;
}

static int is_exfat_vol(const MountSet* m, int v) { return m->vol[v].fstype == VFS_FS_EXFAT; }

// The write job on one mounted volume. Returns the number of files written.
static int rw_ops(int v, uint64_t free0, VfsFile** left) {
    const int small = free0 < (8u << 20);
    CHECK(vfs_mkdir(v, "/rw") == 0 && vfs_mkdir(v, "/rw/sub") == 0 && vfs_mkdir(v, "/rw/sub/deeper") == 0, "mkdir");
    CHECK(vfs_mkdir(v, "/rw") == -EEXIST && vfs_mkdir(v, "/") == -EEXIST, "mkdir existing");
    CHECK(vfs_mkdir(v, "/no/such/parent") == -ENOENT, "mkdir without parent");
    static const size_t sizes[] = {0, 1, 511, 512, 4095, 4096, 4097, 65539, 200000, 1572864 + 123};
    static const size_t chunks[] = {1, 511, 4096, 65536, 100000, 7, 4096, 3000, 65536, 1 << 20};
    int nf = 0;
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        if (small && sizes[i] > 300000) continue;
        char p[64];
        snprintf(p, sizeof(p), "/rw/f%zu.bin", i);
        uint8_t* d = rnd(sizes[i], (uint32_t)i);
        const int rc = vwrite(v, p, d, sizes[i], O_WRONLY | O_CREAT | O_EXCL, chunks[i] < 4 && sizes[i] > 5000 ? 4096 : chunks[i]);
        CHECK(rc == 0, "write %s (%zu bytes): %d", p, sizes[i], rc);
        if (rc == 0) model_set(p, d, sizes[i]), nf++;
        free(d);
    }
    // refusals
    uint8_t x[16] = "0123456789abcde";
    CHECK(vwrite(v, "/rw/f1.bin", x, 4, O_WRONLY | O_CREAT | O_EXCL, 4) == -EEXIST, "O_EXCL on existing");
    CHECK(vwrite(v, "/rw", x, 4, O_WRONLY | O_CREAT, 4) == -EISDIR, "open a folder for writing");
    VfsFile* f = calloc(1, vfs_file_size());
    VfsFile* g = calloc(1, vfs_file_size());
    CHECK(vfs_open(f, v, "/rw/f2.bin", O_RDONLY | O_CREAT) == -EINVAL, "O_RDONLY|O_CREAT refused");
    // append
    CHECK(vfs_open(f, v, "/rw/f2.bin", O_WRONLY | O_APPEND) == 0 && vfs_write(f, x, 10) == 10 && vfs_close(f) == 0, "append");
    {
        Model* m = model_get("/rw/f2.bin");
        uint8_t* nd = malloc(m->n + 10);
        memcpy(nd, m->data, m->n), memcpy(nd + m->n, x, 10);
        model_set("/rw/f2.bin", nd, m->n + 10);
        free(nd);
    }
    // ftruncate (shrink only), seek past EOF refused, O_TRUNC
    if (model_get("/rw/f8.bin")) {
        CHECK(vfs_open(f, v, "/rw/f8.bin", O_RDWR) == 0, "open rdwr");
        CHECK(vfs_ftruncate(f, 1234) == 0, "ftruncate 1234");
        CHECK(vfs_ftruncate(f, 99999) == -EINVAL, "ftruncate up refused");
        CHECK(vfs_seek(f, 5000, SEEK_SET) == -EINVAL, "seek past EOF on a writable file refused");
        CHECK(vfs_close(f) == 0, "close");
        Model* m = model_get("/rw/f8.bin");
        m->n = 1234;
    }
    CHECK(vwrite(v, "/rw/f7.bin", x, 10, O_WRONLY | O_TRUNC, 10) == 0, "O_TRUNC");
    model_set("/rw/f7.bin", x, 10);
    // FF_FS_LOCK: a second writer, unlink / rename of an open file
    CHECK(vfs_open(f, v, "/rw/f5.bin", O_WRONLY) == 0, "open writer");
    CHECK(vfs_open(g, v, "/rw/f5.bin", O_WRONLY) == -EBUSY, "second writer refused (EBUSY)");
    CHECK(vfs_unlink(v, "/rw/f5.bin") == -EBUSY, "unlink of an open file refused");
    CHECK(vfs_close(f) == 0, "close writer");
    // rename / unlink / rmdir
    CHECK(vfs_rename(v, "/rw/f3.bin", v, "/rw/sub/renamed.bin") == 0, "rename into a folder");
    {
        Model* m = model_get("/rw/f3.bin");
        snprintf(m->path, sizeof(m->path), "/rw/sub/renamed.bin");
    }
    CHECK(vfs_rename(v, "/rw/f1.bin", v, "/rw/f2.bin") == -EEXIST, "rename onto an existing name refused");
    CHECK(vfs_rename(v, "/rw/f1.bin", v + 1, "/rw/x.bin") == -EXDEV, "rename across volumes refused");
    CHECK(vfs_rename(v, "/rw/nope", v, "/rw/x") == -ENOENT, "rename missing");
    CHECK(vfs_unlink(v, "/rw/f4.bin") == 0 && vfs_unlink(v, "/rw/f4.bin") == -ENOENT, "unlink");
    model_get("/rw/f4.bin")->live = 0;
    CHECK(vfs_unlink(v, "/rw/sub") == -EISDIR, "unlink a folder refused");
    CHECK(vfs_rmdir(v, "/rw/sub") == -ENOTEMPTY, "rmdir non-empty refused");
    CHECK(vfs_rmdir(v, "/rw/f2.bin") == -ENOTDIR, "rmdir a file refused");
    CHECK(vfs_rmdir(v, "/rw/sub/deeper") == 0, "rmdir empty");
    CHECK(vfs_rmdir(v, "/") == -EBUSY, "rmdir root refused");
    // long and UTF-8 names, and a folder with many entries (directory growth past one cluster)
    const char* un = "/rw/Ünïcødé long name with spaces and more 0123456789 abcdefghijklmnopqrstuvwxyz.txt";
    CHECK(vwrite(v, un, x, 15, O_WRONLY | O_CREAT | O_TRUNC, 15) == 0, "UTF-8 long name");
    model_set(un, x, 15);
    CHECK(vfs_mkdir(v, "/rw/many") == 0, "mkdir many");
    const int many = small ? 40 : 150;
    for (int i = 0; i < many; i++) {
        char p[96];
        snprintf(p, sizeof(p), "/rw/many/entry number %03d with a long file name.dat", i);
        uint8_t* d = rnd((size_t)(37 * i), (uint32_t)(1000 + i));
        const int rc = vwrite(v, p, d, (size_t)(37 * i), O_WRONLY | O_CREAT | O_EXCL, 4096);
        if (rc == 0) model_set(p, d, (size_t)(37 * i));
        else CHECK(0, "many: %s rc %d", p, rc);
        free(d);
    }
    // a file left open for writing: synced and closed by the unmount
    CHECK(vfs_open(g, v, "/rw/left-open.bin", O_WRONLY | O_CREAT | O_EXCL) == 0 && vfs_write(g, x, 12) == 12, "left open");
    CHECK(read_file_vfs(v, "/rw/left-open.bin", &(uint8_t*){NULL}, &(long long){0}) == -EBUSY, "reading a file being written: EBUSY");
    free(f);
    *left = g;    // closed (synced) by vfs_unmount; the caller checks that vfs_close(g) then says EBADF
    return nf;
}

static void rw_pass(const char* dir, const char* name, uint32_t block) {
    char img[1024];
    CHECK(work_copy(dir, name, img, sizeof(img)) == 0, "work copy %s", name);
    load_manifest(dir, name, -1, 0);
    Sim s;
    if (sim_open(&s, img, block, 1)) {
        CHECK(0, "cannot open %s", img);
        return;
    }
    BlkTransport t = sim_transport(&s);
    Blk b;
    MountSet m;
    CHECK(blk_init(&b, &t, g_cache) == BLK_OK, "blk_init");
    const int nv = ms_mount(&m, &b);
    MountSet info = m;    // partition table, kept for the remounts
    for (int v = 0; v < nv; v++) {
        const PartEntry* pe = &info.parts[info.vol[v].part];
        const int exf = is_exfat_vol(&info, v);
        char out0[65], out1[65];
        outside_sha(img, pe->start, pe->start + pe->count, block, out0);
        if (v > 0) {    // remount the whole set: every volume of the drive, writes allowed in volume v only
            CHECK(blk_init(&b, &t, g_cache) == BLK_OK, "blk_init");
            ms_mount(&m, &b);
        }
        s.wlo = pe->start, s.whi = pe->start + pe->count;
        const uint64_t w0 = s.writes, y0 = s.ops[0x35];
        model_clear();
        const uint64_t free0 = vol_free(v);
        CHECK(free0 > 0, "free space on vol %d", v);
        VfsFile* left = NULL;
        const int nf = rw_ops(v, free0, &left);
        verify_model(v, "after writing");
        model_set("/rw/left-open.bin", (const uint8_t*)"0123456789ab", 12);    // complete once the unmount closed it
        const uint64_t free1 = vol_free(v);
        CHECK(free1 < free0, "free space shrank (%llu -> %llu)", (unsigned long long)free0, (unsigned long long)free1);
        ms_unmount(&m);    // syncs the file left open
        CHECK(left && vfs_close(left) == -EBADF, "the file left open was closed by the unmount");
        free(left);
        CHECK(blk_sync(&b) == BLK_OK, "final SYNCHRONIZE CACHE");
        CHECK(s.ops[0x35] > y0 + 10, "SYNCHRONIZE CACHE sent per sync (%llu)", (unsigned long long)(s.ops[0x35] - y0));
        char scratch[1200], out[16384];
        snprintf(scratch, sizeof(scratch), "%s.p%d", img, v);
        int fr = fsck_part(img, pe->start, pe->count, block, exf, 0, scratch, out, sizeof(out));
        CHECK(fr == 0, "fsck after writes %s vol %d: %d\n%s", name, v, fr, out);
        // remount: everything is there, the original files too
        CHECK(blk_init(&b, &t, g_cache) == BLK_OK, "blk_init again");
        CHECK(ms_mount(&m, &b) == nv, "remount");
        const int nm = verify_model(v, "after remount");
        verify_manifest_files(v, "after writes");
        // delete everything that was written: fsck clean, free space back
        int del = 0;
        for (int i = 0; i < g_nmodel; i++)
            if (g_model[i].live) del += vfs_unlink(v, g_model[i].path) == 0;
        CHECK(vfs_rmdir(v, "/rw/many") == 0 && vfs_rmdir(v, "/rw/sub") == 0 && vfs_rmdir(v, "/rw") == 0, "rmdirs");
        const uint64_t free2 = vol_free(v);
        CHECK(free2 == free0, "free space back after deleting (%llu, was %llu)", (unsigned long long)free2,
              (unsigned long long)free0);
        ms_unmount(&m);
        CHECK(blk_sync(&b) == BLK_OK, "sync");
        fr = fsck_part(img, pe->start, pe->count, block, exf, 0, scratch, out, sizeof(out));
        CHECK(fr == 0, "fsck after deleting %s vol %d: %d\n%s", name, v, fr, out);
        unlink(scratch);
        outside_sha(img, pe->start, pe->start + pe->count, block, out1);
        CHECK(!strcmp(out0, out1), "bytes outside the partition changed");
        CHECK(s.violations == 0 && s.recheck_refusals == 0, "device: %d violations, %d refused", s.violations, s.recheck_refusals);
        printf("rw %s vol %d (%s): %d files written + %d deleted, %llu WRITE(10) (%llu KiB), %llu SYNC, fsck clean x2, "
               "outside unchanged\n", name, v, vfs_fs_name(info.vol[v].fstype), nm, del,
               (unsigned long long)(s.writes - w0), (unsigned long long)(s.write_bytes >> 10),
               (unsigned long long)(s.ops[0x35] - y0));
        (void)nf;
        s.wlo = s.whi = 0;
        ms_unmount(&m);
    }
    model_clear();
    sim_close(&s);
    unlink(img);
}

// ------------------------------------------------------------------ write faults
static void open_rw(const char* dir, const char* name, uint32_t block, Sim* s, char* img, size_t n) {
    CHECK(work_copy(dir, name, img, n) == 0, "work copy");
    if (sim_open(s, img, block, 1)) CHECK(0, "open %s", img);
}

static void test_write_faults(const char* dir) {
    Sim s;
    Blk b;
    BlkTransport t;
    MountSet m;
    char img[1024];
    static uint8_t buf[1 << 16];
    memset(buf, 0x5a, sizeof(buf));

    // medium error on a WRITE(10): write_failed latches; no further WRITE(10); reads go on; new writes EROFS
    open_rw(dir, "fat32-mbr.img", 512, &s, img, sizeof(img)), t = sim_transport(&s);
    CHECK(blk_init(&b, &t, g_cache) == BLK_OK && ms_mount(&m, &b) == 1, "mount");
    s.wlo = 2048, s.whi = 2048 + 129024;
    s.medium_err_at_write = s.writes + 3;
    VfsFile* f = calloc(1, vfs_file_size());
    CHECK(vfs_open(f, 0, "/bad.bin", O_WRONLY | O_CREAT) == 0, "open");
    long long w = vfs_write(f, buf, sizeof(buf));
    int frc = vfs_fsync(f);
    CHECK((w < 0 || frc < 0) && b.write_failed && !b.dead, "medium error -> error + write_failed (w %lld fsync %d)", w, frc);
    const uint64_t w1 = s.writes;
    CHECK(vfs_write(f, buf, 4096) < 0 || vfs_fsync(f) < 0, "further writes fail");
    vfs_close(f);
    CHECK(vfs_open(f, 0, "/bad2.bin", O_WRONLY | O_CREAT) == -EROFS, "new write -> EROFS");
    CHECK(vfs_mkdir(0, "/d") == -EROFS, "mkdir -> EROFS");
    CHECK(s.writes == w1, "no WRITE(10) after the failure (%llu more)", (unsigned long long)(s.writes - w1));
    uint8_t* data = NULL;
    long long n = 0;
    CHECK(read_file_vfs(0, "/README.TXT", &data, &n) == 0 && n == 23, "reads go on");
    free(data);
    ms_unmount(&m);
    CHECK(s.writes == w1, "no WRITE(10) at unmount either");
    free(f);
    sim_close(&s);
    printf("fault medium-error: write_failed latched, %llu WRITE(10) after it, reads ok\n", (unsigned long long)(s.writes - w1));

    // transport death in a data-out phase: dead, nothing more sent (no retry storm)
    open_rw(dir, "mbr-exfat.img", 512, &s, img, sizeof(img)), t = sim_transport(&s);
    CHECK(blk_init(&b, &t, g_cache) == BLK_OK && ms_mount(&m, &b) == 1, "mount");
    s.wlo = 2048, s.whi = 2048 + 129024;
    s.die_at_write = s.writes + 5;
    f = calloc(1, vfs_file_size());
    CHECK(vfs_open(f, 0, "/dies.bin", O_WRONLY | O_CREAT) == 0, "open");
    for (int i = 0; i < 8; i++) (void)vfs_write(f, buf, sizeof(buf));
    (void)vfs_fsync(f);
    CHECK(b.dead && s.transport_dead, "dead");
    (void)vfs_close(f);
    CHECK(vfs_open(f, 0, "/x", O_WRONLY | O_CREAT) < 0 && read_file_vfs(0, "/README.TXT", &data, &n) < 0, "everything refused");
    ms_unmount(&m);
    CHECK(blk_sync(&b) == BLK_DEAD, "no sync when dead");
    CHECK(s.calls_after_dead == 0, "calls after death: %llu", (unsigned long long)s.calls_after_dead);
    free(f);
    sim_close(&s);
    printf("fault transport-death: dead, %llu calls after it\n", (unsigned long long)s.calls_after_dead);

    // SYNCHRONIZE CACHE ILLEGAL REQUEST: ok, remembered, never sent again
    open_rw(dir, "fat32-mbr.img", 512, &s, img, sizeof(img)), t = sim_transport(&s);
    blk_init(&b, &t, g_cache);
    s.sync_illegal = 1;
    CHECK(blk_sync(&b) == BLK_OK && b.sync_unsupported && blk_sync(&b) == BLK_OK && s.ops[0x35] == 1 && !b.write_failed,
          "SYNC unsupported: once");
    sim_close(&s);

    // diskio refuses anything outside the partition before blk sees it
    open_rw(dir, "gpt-fat16-exfat.img", 512, &s, img, sizeof(img)), t = sim_transport(&s);
    blk_init(&b, &t, g_cache);
    CHECK(ms_mount(&m, &b) == 2, "mount");
    s.wlo = 0, s.whi = s.blocks;    // the device would accept anything: the refusal must be diskio's
    const uint64_t c0 = s.cbws;
    CHECK(disk_write(1, buf, 150000, 1) == RES_PARERR && disk_write(1, buf, 149999, 2) == RES_PARERR &&
              disk_write(0, buf, 32768, 1) == RES_PARERR && disk_write(9, buf, 0, 1) == RES_NOTRDY &&
              disk_write(1, buf, 0, 0) == RES_PARERR && s.cbws == c0, "out-of-partition writes refused, nothing sent");
    CHECK(disk_ioctl(1, CTRL_TRIM, NULL) == RES_PARERR && s.cbws == c0, "no TRIM");
    ms_unmount(&m);
    sim_close(&s);
    unlink(img);
    printf("fault limits: SYNC-unsupported remembered, out-of-partition writes refused by diskio\n");
}

// ------------------------------------------------------------------ cuts: the device dies mid-WRITE(10)
static int cut_job(int v, const uint8_t* big, size_t n) {
    VfsFile* f = calloc(1, vfs_file_size());
    int rc = vfs_mkdir(v, "/cutdir");
    for (int i = 0; i < 6 && rc >= -EEXIST; i++) {
        char p[64];
        snprintf(p, sizeof(p), "/cutdir/small %d.txt", i);
        rc = vwrite(v, p, big + i, 3000 + (size_t)i * 1000, O_WRONLY | O_CREAT | O_TRUNC, 4096);
    }
    if (vfs_open(f, v, "/cutdir/big.bin", O_WRONLY | O_CREAT | O_TRUNC) == 0) {
        for (size_t done = 0; done < n;) {
            const size_t k = n - done < 65536 ? n - done : 65536;
            if (vfs_write(f, big + done, k) != (long long)k) break;
            done += k;
            if (done == n / 2 && vfs_fsync(f)) break;
        }
        (void)vfs_close(f);
    }
    (void)vfs_unlink(v, "/cutdir/small 0.txt");
    (void)vfs_rename(v, "/cutdir/small 1.txt", v, "/cutdir/renamed.txt");
    free(f);
    return rc;
}

// The instrument: each checker must fail a damaged partition (else "clean" would mean nothing).
static void test_fsck_controls(const char* dir) {
    static const struct { const char* name; uint32_t block; int exfat; uint64_t start, count; uint64_t off; } c[] = {
        // FAT32: FAT 1 and FAT 2 entry of the root directory's cluster 2 zeroed (root chain freed)
        {"fat32-mbr.img", 512, 0, 2048, 129024, 0},
        // exFAT: the boot checksum sector (sector 11) damaged
        {"mbr-exfat.img", 512, 1, 2048, 129024, 11 * 512},
    };
    for (int i = 0; i < 2; i++) {
        char img[1024], scratch[1200], out[16384];
        CHECK(work_copy(dir, c[i].name, img, sizeof(img)) == 0, "work copy");
        snprintf(scratch, sizeof(scratch), "%s.ctl", img);
        int fd = open(img, O_RDWR);
        if (!c[i].exfat) {
            uint8_t bs[512];
            CHECK(pread(fd, bs, 512, (off_t)(c[i].start * 512)) == 512, "read VBR");
            const uint32_t rsv = (uint32_t)(bs[14] | bs[15] << 8), fsz = (uint32_t)(bs[36] | bs[37] << 8 | bs[38] << 16 | bs[39] << 24);
            const uint8_t z[4] = {0};
            for (int k = 0; k < 2; k++)
                CHECK(pwrite(fd, z, 4, (off_t)((c[i].start + rsv + (uint64_t)k * fsz) * 512 + 8)) == 4, "zero FAT[2]");
        } else {
            uint8_t b;
            CHECK(pread(fd, &b, 1, (off_t)(c[i].start * 512 + c[i].off)) == 1, "read");
            b ^= 0xff;
            CHECK(pwrite(fd, &b, 1, (off_t)(c[i].start * 512 + c[i].off)) == 1, "write");
        }
        close(fd);
        const int fr = fsck_part(img, c[i].start, c[i].count, c[i].block, c[i].exfat, 0, scratch, out, sizeof(out));
        CHECK(fr == 2, "control: %s on a damaged %s must report damage (class %d):\n%s", c[i].exfat ? "fsck.exfat" : "fsck.vfat",
              c[i].name, fr, out);
        printf("fsck control %s: damaged partition -> class %d (must be 2)\n", c[i].exfat ? "fsck.exfat" : "fsck.vfat", fr);
        unlink(scratch);
        unlink(img);
    }
    g_fsck_runs -= 2;
}

static void test_cuts(const char* dir) {
    static const struct { const char* name; uint32_t block; int vol; } imgs[] = {
        {"fat32-mbr.img", 512, 0}, {"mbr-exfat.img", 512, 0}, {"gpt4k-fat32.img", 4096, 0}, {"gpt4k.img", 4096, 1}};
    const size_t n = 1u << 20;
    uint8_t* big = rnd(n + 8, 77);
    for (size_t ii = 0; ii < sizeof(imgs) / sizeof(imgs[0]); ii++) {
        // the manifest files of this image's volume (checked after repair, when the partition is mounted alone: vol 0)
        load_manifest(dir, imgs[ii].name, imgs[ii].vol, 0);
        // count the WRITE(10)s of the whole job once, then cut at points spread over it
        uint64_t total = 0;
        int clean = 0, benign = 0, torn = 0, other = 0, intact = 0, points = 0;
        for (int pass = 0; pass < 13; pass++) {
            char img[1024];
            Sim s;
            Blk b;
            MountSet m;
            open_rw(dir, imgs[ii].name, imgs[ii].block, &s, img, sizeof(img));
            BlkTransport t = sim_transport(&s);
            CHECK(blk_init(&b, &t, g_cache) == BLK_OK && ms_mount(&m, &b) > imgs[ii].vol, "mount %s", imgs[ii].name);
            const PartEntry pe = m.parts[m.vol[imgs[ii].vol].part];
            const int exf = is_exfat_vol(&m, imgs[ii].vol);
            s.wlo = pe.start, s.whi = pe.start + pe.count;
            const uint64_t w0 = s.writes;
            if (pass > 0) {
                // cut points: the first writes (directory / FAT), then spread to the end of the job
                static const uint64_t first[] = {1, 2, 3, 4, 5, 7, 11};
                s.die_at_write = w0 + (pass <= 7 ? first[pass - 1] : 1 + (total - 1) * (uint64_t)(pass - 7) / 6);
            }
            cut_job(imgs[ii].vol, big, n);
            if (pass == 0) {
                total = s.writes - w0;
                ms_unmount(&m);
                blk_sync(&b);
                sim_close(&s);
                unlink(img);
                continue;
            }
            CHECK(b.dead && s.calls_after_dead == 0, "cut %s at write %llu: dead=%d, %llu calls after", imgs[ii].name,
                  (unsigned long long)(s.die_at_write - w0), b.dead, (unsigned long long)s.calls_after_dead);
            ms_unmount(&m);
            sim_close(&s);
            points++;
            char scratch[1200], out[16384];
            snprintf(scratch, sizeof(scratch), "%s.cut", img);
            const int fr = fsck_part(img, pe.start, pe.count, imgs[ii].block, exf, 0, scratch, out, sizeof(out));
            if (fr == 0) clean++;
            else if (fr == 1) benign++;
            else if (fr == 3) torn++;
            else {
                other++;
                printf("    cut %s at write %llu of %llu: fsck class %d:\n%s\n", imgs[ii].name,
                       (unsigned long long)(s.die_at_write - w0), (unsigned long long)total, fr, out);
            }
            if (fr == 1 && getenv("USBFS2_SHOWFSCK")) printf("    benign (cut at %llu):\n%s\n", (unsigned long long)(s.die_at_write - w0), out);
            // repair a copy with the checker, then mount it alone: every original file must still be intact
            const int rr = fsck_part(img, pe.start, pe.count, imgs[ii].block, exf, 1, scratch, out, sizeof(out));
            CHECK(rr == 0, "after repair, %s cut at %llu still not clean: %d\n%s", imgs[ii].name,
                  (unsigned long long)(s.die_at_write - w0), rr, out);
            Sim r;
            if (sim_open(&r, scratch, imgs[ii].block, 0) == 0) {
                BlkTransport rt = sim_transport(&r);
                Blk rb;
                MountSet rm;
                if (blk_init(&rb, &rt, g_cache) == BLK_OK && ms_mount(&rm, &rb) == 1) {
                    const int before = g_fail;
                    verify_manifest_files(0, "after cut + repair");
                    intact += g_fail == before;
                    ms_unmount(&rm);
                } else {
                    CHECK(0, "repaired %s does not mount", imgs[ii].name);
                }
                sim_close(&r);
            }
            unlink(scratch);
            unlink(img);
        }
        CHECK(other == 0, "%s: %d cut points left non-benign damage", imgs[ii].name, other);
        CHECK(intact == points, "%s: original files intact after repair at %d of %d cut points", imgs[ii].name, intact, points);
        printf("cut %s (%s): %d cut points over %llu WRITE(10)s: fsck clean %d, only lost clusters / partial file %d, "
               "torn in-flight entry %d, other 0 = %s; after repair all original files intact at %d of %d\n", imgs[ii].name,
               imgs[ii].block == 4096 ? "4 KiB sectors" : "512 B sectors", points, (unsigned long long)total, clean,
               benign, torn, other ? "NO" : "yes", intact, points);
    }
    free(big);
}

// ------------------------------------------------------------------ the read faults of usbfs2 (unchanged rules)
static void open_fat32(const char* dir, Sim* s) {
    char p[1024];
    snprintf(p, sizeof(p), "%s/fat32-mbr.img", dir);
    if (sim_open(s, p, 512, 0)) CHECK(0, "open %s", p);
}

static void test_read_faults(const char* dir) {
    Sim s;
    Blk b;
    BlkTransport t;
    MountSet m;
    static uint8_t buf[65536];

    open_fat32(dir, &s), s.ua_count = 2, t = sim_transport(&s);
    CHECK(blk_init(&b, &t, g_cache) == BLK_OK && s.ops[0] == 3 && s.ops[3] == 2, "UA x2 -> 3 TURs, 2 SENSE");
    sim_close(&s);
    open_fat32(dir, &s), s.notready_count = 100, t = sim_transport(&s);
    CHECK(blk_init(&b, &t, g_cache) == BLK_DEAD && s.ops[0] == BLK_MAX_TUR_ATTEMPTS && b.dead, "NOT READY forever -> dead");
    CHECK(blk_read(&b, 0, 1, buf) == BLK_DEAD && blk_write(&b, 0, 1, buf) == BLK_DEAD && s.cbws == 2 * BLK_MAX_TUR_ATTEMPTS,
          "nothing after dead");
    sim_close(&s);
    open_fat32(dir, &s), s.report_block = 520, t = sim_transport(&s);
    CHECK(blk_init(&b, &t, g_cache) == BLK_DEAD && s.ops[0x28] == 0, "block 520 refused, no READ");
    sim_close(&s);
    open_fat32(dir, &s), s.cap_ffffffff = 1, t = sim_transport(&s);
    CHECK(blk_init(&b, &t, g_cache) == BLK_OK && b.capped && b.blocks == 0x100000000ull, ">= 2 TiB capped");
    sim_close(&s);
    for (uint64_t at = 1; at <= 5; at++) {
        open_fat32(dir, &s), s.fail_cbw_at = at, t = sim_transport(&s);
        int rc = blk_init(&b, &t, g_cache);
        if (rc == BLK_OK) ms_mount(&m, &b), ms_unmount(&m);
        CHECK(s.transport_dead && b.dead && s.calls_after_dead == 0, "death at CBW %llu", (unsigned long long)at);
        sim_close(&s);
    }
    open_fat32(dir, &s), t = sim_transport(&s);
    blk_init(&b, &t, g_cache);
    s.phase_err_at = s.cbws + 1;
    CHECK(blk_read(&b, 2048, 1, buf) == BLK_DEAD && b.dead, "phase error -> dead");
    sim_close(&s);
    open_fat32(dir, &s), t = sim_transport(&s);
    blk_init(&b, &t, g_cache);
    s.bad_tag_at = s.cbws + 1;
    CHECK(blk_read(&b, 2048, 1, buf) == BLK_DEAD, "bad CSW tag -> dead");
    sim_close(&s);
    open_fat32(dir, &s), t = sim_transport(&s);
    blk_init(&b, &t, g_cache);
    CHECK(ms_mount(&m, &b) == 1, "mount");
    s.err_lba_lo = 2048 + 4000, s.err_lba_hi = 2048 + 120000;
    uint8_t* data = NULL;
    long long n = 0;
    int rc = read_file_vfs(0, "/Movies/Some Film (2024)/film.mkv", &data, &n);
    CHECK(rc == -EIO && !b.dead, "medium error -> EIO (rc %d), device alive", rc);
    if (rc == 0) free(data);
    s.err_lba_lo = s.err_lba_hi = -1;
    s.csw_in_data_at = s.cbws + 1;
    CHECK(blk_read(&b, 2048 + 64, 1, buf) == BLK_EIO && !b.dead, "CSW in data phase -> EIO, alive");
    CHECK(blk_read(&b, 2048 + 64, 1, buf) == BLK_OK, "next read ok");
    s.err_lba_lo = 0, s.err_lba_hi = 1 << 30;
    int k = 0;
    while (!b.dead && k < 50) blk_read(&b, 3000 + (uint64_t)k * 64, 64, buf), k++;
    CHECK(b.dead && k == BLK_MAX_CONSEC_ERRORS, "dead after %d consecutive errors (k %d)", BLK_MAX_CONSEC_ERRORS, k);
    ms_unmount(&m);
    sim_close(&s);
    open_fat32(dir, &s), t = sim_transport(&s);
    blk_init(&b, &t, g_cache);
    s.changed = 1;
    const uint64_t tur0 = s.ops[0];
    CHECK(blk_read(&b, 100, 1, buf) == BLK_OK && s.ops[0] == tur0 + 1, "state change -> one TUR, read ok");
    s.changed = 1, s.transport_dead = 1;
    CHECK(blk_read(&b, 200, 1, buf) == BLK_DEAD && b.dead && s.calls_after_dead == 1, "unplug -> dead after one try");
    CHECK(blk_read(&b, 300, 1, buf) == BLK_DEAD && s.calls_after_dead == 1, "no retry storm");
    sim_close(&s);
    open_fat32(dir, &s), t = sim_transport(&s);
    blk_init(&b, &t, g_cache);
    const uint64_t c2 = s.cbws;
    CHECK(blk_read(&b, s.blocks, 1, buf) == BLK_RANGE && blk_write(&b, s.blocks, 1, buf) == BLK_RANGE &&
              blk_write(&b, s.blocks - 1, 2, buf) == BLK_RANGE && blk_write(&b, ~0ull, 2, buf) == BLK_RANGE && s.cbws == c2,
          "range refused locally");
    sim_close(&s);
    char p[1024];
    snprintf(p, sizeof(p), "%s/gpt-fat16-exfat.img", dir);
    for (int which = 0; which < 2; which++) {
        if (sim_open(&s, p, 512, 0)) return;
        s.flip_off = which ? 512 + 40 : 1024 + 130;
        t = sim_transport(&s);
        blk_init(&b, &t, g_cache);
        CHECK(ms_mount(&m, &b) == 0 && m.nparts == 0, "corrupt GPT %s -> no volumes", which ? "header" : "entries");
        ms_unmount(&m);
        sim_close(&s);
    }
}

// ------------------------------------------------------------------ 4.3.0: 16 KiB WRITE(10)s in blk_write
// On a blank scratch drive: a write starting off a 16 KiB boundary goes in 4 KiB pieces up to the boundary, then whole
// 16 KiB units (each one WRITE(10) through send_data16, at a unit-aligned LBA), then the rest; the bytes read back equal;
// without the transport's 16 KiB writes (wmulti_ok 0) the same write is all <= 4 KiB.
static void test_write16(void) {
    char img[1100];
    snprintf(img, sizeof(img), "%s/w16.img", g_work);
    char cmd[2400];
    snprintf(cmd, sizeof(cmd), "rm -f '%s' && truncate -s 4M '%s'", img, img);
    CHECK(system(cmd) == 0, "w16 image");
    static uint8_t pat[200 * 512], back[200 * 512];
    for (size_t i = 0; i < sizeof(pat); i++) pat[i] = (uint8_t)(i * 7 + i / 512);
    for (int on = 1; on >= 0; on--) {
        Sim s;
        if (sim_open(&s, img, 512, 1)) return;
        s.wlo = 0, s.whi = s.blocks, s.max_data = 0x4000, s.write16 = on;
        BlkTransport t = sim_transport(&s);
        Blk b;
        CHECK(blk_init(&b, &t, g_cache) == BLK_OK, "w16 blk_init");
        const uint64_t w0 = s.writes;
        CHECK(blk_write(&b, 7, 200, pat) == BLK_OK, "w16 %d: unaligned 200-block write", on);
        blk_drop_cache(&b);
        memset(back, 0, sizeof(back));
        CHECK(blk_read(&b, 7, 200, back) == BLK_OK && !memcmp(pat, back, sizeof(pat)), "w16 %d: read back identical", on);
        // 7..32: 8 + 8 + 8 + 1; 32..192: five 16 KiB units; 192..207: 8 + 7
        CHECK(on ? s.w16 == 5 && s.w16_unaligned == 0 && s.writes - w0 == 11 : s.w16 == 0 && s.writes - w0 == 25,
              "w16 %d: %llu WRITE(10)s, %llu of 16 KiB (%llu unaligned)", on, (unsigned long long)(s.writes - w0),
              (unsigned long long)s.w16, (unsigned long long)s.w16_unaligned);
        CHECK(s.violations == 0, "w16 %d: device violations %d", on, s.violations);
        sim_close(&s);
    }
    unlink(img);
    printf("write16: an unaligned 200-block write = 4 KiB pieces to the 16 KiB boundary, 5 x 16 KiB at aligned LBAs, the "
           "rest; read back identical; without 16 KiB writes 25 x <= 4 KiB\n");
}

// ------------------------------------------------------------------ partition fuzz (ASan/UBSan must stay quiet)
static uint8_t g_fuzz[8][4096];
static uint64_t g_fx;
static int fuzz_rd(void* ctx, uint64_t lba, uint32_t count, void* buf) {
    (void)ctx;
    for (uint32_t i = 0; i < count; i++) memcpy((uint8_t*)buf + 512 * i, g_fuzz[(lba + i) & 7], 512);
    return 0;
}

static void test_part_fuzz(void) {
    CHECK(part_crc32(0, "123456789", 9) == 0xCBF43926u, "crc32 vector");
    PartEntry e[PART_MAX];
    int scheme;
    for (int it = 0; it < 20000; it++) {
        for (int k = 0; k < 8; k++)
            for (int i = 0; i < 512; i++) g_fx = g_fx * 6364136223846793005ull + 1442695040888963407ull, g_fuzz[k][i] = (uint8_t)(g_fx >> 56);
        if (it & 1) g_fuzz[0][510] = 0x55, g_fuzz[0][511] = 0xAA;
        if (it & 2) for (int i = 0; i < 4; i++) g_fuzz[0][446 + 16 * i] = 0, g_fuzz[0][446 + 16 * i + 4] = (it & 4) ? 0xEE : (i & 1) ? 0x0C : 0x05;
        if (it & 16) for (int k = 1; k < 8; k++) g_fuzz[k][510] = 0x55, g_fuzz[k][511] = 0xAA;
        if (it & 8) memcpy(g_fuzz[1], "EFI PART", 8);
        const uint64_t blocks = 1 + (g_fx >> 40);
        const int k = part_scan(fuzz_rd, NULL, 512, blocks, e, PART_MAX, &scheme);
        for (int i = 0; i < k; i++) CHECK(e[i].count && e[i].start < blocks && e[i].count <= blocks - e[i].start, "fuzz entry outside disk");
        part_probe_fs(g_fuzz[0], 4096);
    }
}

int main(int argc, char** argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    ulog_set(logfn, 1);
    g_verbose = getenv("USBFS2_VERBOSE") != NULL;
    const char* dir = argc > 1 ? argv[1] : "test/images";
    g_work = argc > 2 ? argv[2] : "build/work";
    char cmd[1200];
    snprintf(cmd, sizeof(cmd), "mkdir -p '%s'", g_work);
    if (system(cmd)) return 2;
    test_bot();
    printf("bot: %d cases\n", g_cases);
    ulog_set(logfn, g_verbose ? 2 : 0);
    test_part_fuzz();
    printf("part fuzz: done (%d cases)\n", g_cases);
    test_write16();
    char mp[1024];
    snprintf(mp, sizeof(mp), "%s/manifest.tsv", dir);
    FILE* man = fopen(mp, "r");
    CHECK(man != NULL, "no %s: run test/mkimages.sh on the build machine first", mp);
    int images = 0;
    char names[8][64];
    uint32_t blocks[8];
    if (man) {
        char ln[2048];
        Line l;
        while (fgets(ln, sizeof(ln), man))
            if (split(ln, &l) && !strcmp(l.kind, "image") && images < 8) {
                snprintf(names[images], sizeof(names[0]), "%.63s", l.f[0]);
                blocks[images] = (uint32_t)atoi(l.f[1]);
                readonly_pass(dir, man, &l);
                images++;
            }
        fclose(man);
    }
    CHECK(images == 7, "%d images (want 7)", images);
    for (int i = 0; i < images; i++) rw_pass(dir, names[i], blocks[i]);
    test_fsck_controls(dir);
    test_write_faults(dir);
    test_cuts(dir);
    test_read_faults(dir);
    if (g_fail) {
        printf("host_test: FAILED %d of %d cases\n", g_fail, g_cases);
        return 1;
    }
    printf("host_test: PASS %d cases, %d images, %d fsck runs clean\n", g_cases, images, g_fsck_clean);
    return 0;
}
