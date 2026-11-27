// usbfs2rw blk: SCSI-over-BOT block layer, READ-WRITE variant (see blk.h). Pure: no IPC, no libnx; the transport
// does the USB.
#include <string.h>
#include "blk.h"
#include "ulog.h"

#ifdef USBFS2_STAGE_TIMING
#ifdef USBFS2_TIMING_HOST
extern uint64_t usbfs2_timing_host_now(void);
#define timing_now usbfs2_timing_host_now
#else
#include <switch/arm/counter.h>
#define timing_now armGetSystemTick
#endif

// Access is serialized by the existing usbfs2 lock (or by the host caller).
static bool g_timing_enabled;
static Usbfs2TimingSnapshot g_timing;

void blk_timing_set_enabled(bool enabled) { g_timing_enabled = enabled; }
void blk_timing_snapshot(Usbfs2TimingSnapshot* out) { *out = g_timing; }

void usbfs2_timing_delta(Usbfs2TimingSnapshot* out, const Usbfs2TimingSnapshot* before, const Usbfs2TimingSnapshot* after) {
    for (int i = 0; i < USBFS2_TIMING_BUCKET_COUNT; i++) {
        const Usbfs2TimingBucket* b = &before->bucket[i];
        const Usbfs2TimingBucket* a = &after->bucket[i];
        out->bucket[i] = (Usbfs2TimingBucket){
            .command_count = a->command_count - b->command_count,
            .command_ticks = a->command_ticks - b->command_ticks,
            .data_count = a->data_count - b->data_count,
            .data_ticks = a->data_ticks - b->data_ticks,
            .status_count = a->status_count - b->status_count,
            .status_ticks = a->status_ticks - b->status_ticks,
            .data_bytes = a->data_bytes - b->data_bytes,
        };
    }
}

static Usbfs2TimingBucket* timing_bucket(uint8_t op, uint32_t len) {
    if (op == 0x28) return &g_timing.bucket[len == BLK_MAX_READ ? USBFS2_TIMING_READ_16K : USBFS2_TIMING_READ_SMALL];
    if (op == 0x2a) return &g_timing.bucket[len == BLK_MAX_WRITE ? USBFS2_TIMING_WRITE_16K : USBFS2_TIMING_WRITE_SMALL];
    return NULL;
}

// Wrap only a real transport callback, once, preserving its result and short-circuit guards.
#define TIMED_STAGE(stage, call) ({                       \
    const uint64_t start = timing ? timing_now() : 0;     \
    const int result = (call);                            \
    if (timing) {                                         \
        const uint64_t elapsed = timing_now() - start;    \
        timing->stage##_ticks += elapsed;                 \
        timing->stage##_count++;                          \
    }                                                     \
    result;                                               \
})
#define TIMED_BYTES(n) do { if (timing) timing->data_bytes += (n); } while (0)
#else
#define TIMED_STAGE(stage, call) (call)
#define TIMED_BYTES(n) ((void)0)
#endif

enum { SCSI_PASS, SCSI_CHECK, SCSI_STOP };

static uint32_t rd32le(const uint8_t* p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

void blk_kill(Blk* b, const char* why) {
    if (!b->dead) ulog(0, "blk: device marked dead (%s); no further SCSI command will be sent", why);
    b->dead = 1;
    for (int i = 0; i < BLK_LINES; i++) b->line[i].valid = 0;
}

static void ascii(char* dst, const uint8_t* src, size_t n) {
    for (size_t i = 0; i < n; i++) dst[i] = (src[i] >= 0x20 && src[i] < 0x7f) ? (char)src[i] : '.';
    dst[n] = 0;
    for (size_t i = n; i > 0 && dst[i - 1] == ' '; i--) dst[i - 1] = 0;
}

// One SCSI command through BOT: CBW (already built by bot.c) on OUT, then the data phase of `len` bytes: on OUT from
// `src` when src != NULL (WRITE(10) only), else on IN (copied to dst); then the CSW on IN. Any transport failure or
// protocol violation kills the device (STOP). CSW status 1 = CHECK. *residue gets the CSW residue.
static int scsi_exec(Blk* b, const char* name, const uint8_t* cbw, uint32_t len, uint8_t* dst, uint32_t* got,
                     const uint8_t* src, uint32_t* residue_out) {
    if (b->dead) return SCSI_STOP;
    const uint32_t tag = rd32le(cbw + 4);
    *got = 0;
    if (residue_out) *residue_out = 0;
    b->cmds++;
    ulog(2, "scsi %s tag=%u len=%u%s", name, tag, len, src ? " (data-out)" : "");
    if (src && (!len || !b->t.send_data)) {
        blk_kill(b, "data-out command without data or without a data-out transport");
        return SCSI_STOP;
    }
#ifdef USBFS2_STAGE_TIMING
    Usbfs2TimingBucket* const timing = g_timing_enabled ? timing_bucket(cbw[15], len) : NULL;
#endif
    if (TIMED_STAGE(command, b->t.send_cbw(b->t.ctx, cbw, b->block)) != 0) {
        blk_kill(b, "CBW transfer failed");
        return SCSI_STOP;
    }
    const uint8_t* csw = NULL;
    uint32_t n = 0;
    if (len && src) {
#ifndef BOT_NO_WRITE16
        const int big = len > BLK_MAX_XFER;    // only a WRITE(10) of BLK_MAX_WRITE through send_data16 (write10)
        if (big ? (len != BLK_MAX_WRITE || !b->t.send_data16 || TIMED_STAGE(data, b->t.send_data16(b->t.ctx, src, len)) != 0)
                : TIMED_STAGE(data, b->t.send_data(b->t.ctx, src, len)) != 0) {
#else
        if (TIMED_STAGE(data, b->t.send_data(b->t.ctx, src, len)) != 0) {
#endif
            blk_kill(b, "data-out transfer failed");
            return SCSI_STOP;
        }
        *got = len;
        TIMED_BYTES(len);
    } else if (len) {
        const uint8_t* d = NULL;
        const int big = len > BLK_MAX_XFER;    // only a READ(10) of BLK_MAX_READ through recv_data16 (read10)
        if ((big ? (len != BLK_MAX_READ || !b->t.recv_data16 || TIMED_STAGE(data, b->t.recv_data16(b->t.ctx, len, &d, &n)) != 0)
                 : TIMED_STAGE(data, b->t.recv_data(b->t.ctx, len, &d, &n)) != 0) || n > len || !d) {
            blk_kill(b, "data transfer failed");
            return SCSI_STOP;
        }
        uint32_t r0;
        uint8_t s0;
        if (n == BOT_CSW_LEN && len != BOT_CSW_LEN && bot_check_csw(d, tag, &r0, &s0) == BOT_OK) {
            // The device skipped the data phase and sent its CSW (seen on some bridges after an error).
            ulog(0, "scsi %s: CSW arrived in the data phase (status %u residue %u)", name, s0, r0);
            csw = d;
            n = 0;
        } else {
            if (dst && n) memcpy(dst, d, n);
            *got = n;
            TIMED_BYTES(n);
        }
    }
    uint8_t cswbuf[BOT_CSW_LEN];
    if (csw) {
        memcpy(cswbuf, csw, BOT_CSW_LEN);
    } else {
        uint32_t cn = 0;
        if (TIMED_STAGE(status, b->t.recv_csw(b->t.ctx, &csw, &cn)) != 0 || cn != BOT_CSW_LEN || !csw) {
            blk_kill(b, "CSW transfer failed");
            return SCSI_STOP;
        }
        memcpy(cswbuf, csw, BOT_CSW_LEN);
    }
    uint32_t residue = 0;
    uint8_t status = 0xff;
    const int c = bot_check_csw(cswbuf, tag, &residue, &status);
    if (residue_out) *residue_out = residue;
    ulog(2, "scsi %s CSW %s residue=%u status=%u got=%u", name, bot_reason(c), residue, status, *got);
    if (c != BOT_OK) {
        blk_kill(b, bot_reason(c));
        return SCSI_STOP;
    }
    if (status == 0) {
        if (residue != len - *got) ulog(1, "scsi %s: residue %u, received %u of %u bytes", name, residue, *got, len);
        return SCSI_PASS;
    }
    if (status == 1) return SCSI_CHECK;
    blk_kill(b, "CSW phase error / bad status");
    return SCSI_STOP;
}

// REQUEST SENSE after a CSW status 1. Returns 1 when TEST UNIT READY may be retried, 0 when not, -1 with no sense data.
// The key / ASC / ASCQ are kept in b->sense_* (0xff when there was no fixed-format sense).
static int request_sense(Blk* b) {
    uint8_t cbw[BOT_CBW_LEN], s[18];
    b->sense_key = b->sense_asc = b->sense_ascq = 0xff;
    if (bot_build_cbw(cbw, b->tag++, 18, BOT_FLAG_DATA_IN, bot_cb_request_sense, 6, b->block) != BOT_OK) return -1;
    memset(s, 0, sizeof(s));
    uint32_t got = 0;
    if (scsi_exec(b, "REQUEST SENSE", cbw, 18, s, &got, NULL, NULL) != SCSI_PASS || got < 18) return -1;
    ulog(0, "sense: response=0x%02x key=0x%x asc=0x%02x ascq=0x%02x", s[0] & 0x7f, s[2] & 0x0f, s[12], s[13]);
    bot_sense_fields(s, got, &b->sense_key, &b->sense_asc, &b->sense_ascq);
    return bot_sense_retryable(s, got);
}

static int simple(Blk* b, const char* name, const uint8_t* cb, uint8_t cb_len, uint32_t len, uint8_t* dst,
                  uint32_t* got) {
    uint8_t cbw[BOT_CBW_LEN];
    const int v = bot_build_cbw(cbw, b->tag++, len, len ? BOT_FLAG_DATA_IN : BOT_FLAG_NO_DATA, cb, cb_len, b->block);
    if (v != BOT_OK) {
        ulog(0, "REFUSED: %s CBW not built (%s); nothing sent", name, bot_reason(v));
        return SCSI_STOP;
    }
    return scsi_exec(b, name, cbw, len, dst, got, NULL, NULL);
}

// TEST UNIT READY, retried only while the sense says UNIT ATTENTION or NOT READY / becoming ready (usbbotprobe rule).
static int tur_until_ready(Blk* b, uint32_t attempts) {
    for (uint32_t a = 1; a <= attempts && !b->dead; a++) {
        uint32_t got;
        const int r = simple(b, "TEST UNIT READY", bot_cb_test_unit_ready, 6, 0, NULL, &got);
        if (r == SCSI_PASS) return 1;
        if (r != SCSI_CHECK) break;
        const int s = request_sense(b);
        ulog(0, "TEST UNIT READY attempt %u: sense %s", a, s == 1 ? "retryable" : s == 0 ? "not retryable" : "none");
        if (s != 1 || a == attempts) break;
        if (b->t.sleep_ms) b->t.sleep_ms(b->t.ctx, BLK_TUR_RETRY_MS);
    }
    return 0;
}

int blk_init(Blk* b, const BlkTransport* t, uint8_t* cache) {
    memset(b, 0, sizeof(*b));
    b->t = *t;
    b->tag = 1;
    b->sense_key = b->sense_asc = b->sense_ascq = 0xff;
    b->cache = cache;
    if (!cache || !t->send_cbw || !t->recv_data || !t->recv_csw) {
        b->dead = 1;
        return BLK_DEAD;
    }
    if (!tur_until_ready(b, BLK_MAX_TUR_ATTEMPTS)) {
        blk_kill(b, "TEST UNIT READY did not pass");
        return BLK_DEAD;
    }
    uint8_t q[36];
    uint32_t got = 0;
    memset(q, 0, sizeof(q));
    int r = simple(b, "INQUIRY", bot_cb_inquiry, 6, 36, q, &got);
    if (r == SCSI_CHECK) (void)request_sense(b);
    if (r != SCSI_PASS || got < 36) {
        blk_kill(b, "INQUIRY did not pass");
        return BLK_DEAD;
    }
    b->type = q[0] & 0x1f;
    b->rmb = q[1] >> 7;
    ascii(b->vendor, q + 8, 8);
    ascii(b->product, q + 16, 16);
    ascii(b->rev, q + 32, 4);
    ulog(0, "inquiry: type=0x%02x rmb=%u vendor='%s' product='%s' rev='%s'", b->type, b->rmb, b->vendor, b->product,
         b->rev);
    if ((q[0] >> 5) != 0 || (b->type != 0x00 && b->type != 0x0e)) {
        blk_kill(b, "not a direct-access block device");
        return BLK_DEAD;
    }
    uint8_t c[8];
    for (int attempt = 0; attempt < 2; attempt++) {
        memset(c, 0, sizeof(c));
        r = simple(b, "READ CAPACITY(10)", bot_cb_read_capacity10, 10, 8, c, &got);
        if (r != SCSI_CHECK || request_sense(b) != 1) break;
    }
    uint32_t last = 0, block = 0;
    if (r != SCSI_PASS || got < 8 || bot_parse_capacity10(c, &last, &block) != BOT_OK) {
        ulog(0, "capacity: rc=%d got=%u last=%u block=%u", r, got, last, block);
        blk_kill(b, "READ CAPACITY(10) did not pass or block length unsupported");
        return BLK_DEAD;
    }
    b->block = block;
    b->capped = last == 0xffffffffu;
    b->blocks = (uint64_t)last + 1;
    ulog(0, "capacity: last_lba=%u block=%u bytes=%llu%s", last, block, (unsigned long long)(b->blocks * block),
         b->capped ? " (>= 2 TiB: only the first 2^32 blocks are addressable with READ(10))" : "");
    if (BLK_LINE_BYTES % block) {
        blk_kill(b, "block larger than a cache line");
        return BLK_DEAD;
    }
    return BLK_OK;
}

// One READ(10) of `count` blocks (count * block <= BLK_MAX_XFER) at `lba` into dst.
static int read10(Blk* b, uint64_t lba, uint32_t count, uint8_t* dst) {
    if (b->dead) return BLK_DEAD;
    if (count == 0 || lba + count > b->blocks || lba + count > BLK_MAX_BLOCKS_10) return BLK_RANGE;
    if (count * b->block > BLK_MAX_XFER && (count * b->block != BLK_MAX_READ || !b->t.recv_data16)) return BLK_RANGE;
    uint8_t cbw[BOT_CBW_LEN];
    const int v = bot_build_read10(cbw, b->tag++, (uint32_t)lba, (uint16_t)count, b->block);
    if (v != BOT_OK) {
        ulog(0, "REFUSED: READ(10) CBW not built (%s); nothing sent", bot_reason(v));
        return BLK_EIO;
    }
    uint32_t got = 0;
    const uint32_t len = count * b->block;
    const int r = scsi_exec(b, "READ(10)", cbw, len, dst, &got, NULL, NULL);
    if (r == SCSI_STOP) return BLK_DEAD;
    if (r == SCSI_PASS && got == len) {
        b->consec_errors = 0;
        b->bytes_read += len;
        return BLK_OK;
    }
    if (r == SCSI_CHECK) (void)request_sense(b);
    ulog(0, "READ(10) lba=%llu count=%u failed (%s, %u of %u bytes)", (unsigned long long)lba, count,
         r == SCSI_CHECK ? "CSW status 1" : "short data", got, len);
    if (++b->consec_errors >= BLK_MAX_CONSEC_ERRORS) blk_kill(b, "too many consecutive read errors");
    return b->dead ? BLK_DEAD : BLK_EIO;
}

static BlkLine* line_get(Blk* b, uint64_t lba, int* rc) {
    const uint32_t per = BLK_LINE_BYTES / b->block;
    const uint64_t first = lba - lba % per;
    BlkLine* victim = &b->line[0];
    for (int i = 0; i < BLK_LINES; i++) {
        BlkLine* l = &b->line[i];
        if (l->valid && l->first == first) {
            l->age = ++b->clock;
            b->cache_hits++;
            *rc = BLK_OK;
            return l;
        }
        if (!l->valid || (victim->valid && l->age < victim->age)) victim = l;
    }
    b->cache_misses++;
    uint64_t count = b->blocks - first;
    if (count > per) count = per;
    if (first + count > BLK_MAX_BLOCKS_10) count = BLK_MAX_BLOCKS_10 - first;
    victim->valid = 0;
    *rc = read10(b, first, (uint32_t)count, b->cache + (size_t)(victim - b->line) * BLK_LINE_BYTES);
    if (*rc != BLK_OK) return NULL;
    victim->first = first;
    victim->count = (uint32_t)count;
    victim->age = ++b->clock;
    victim->valid = 1;
    return victim;
}

int blk_check(Blk* b) {
    if (b->dead) return BLK_DEAD;
    uint32_t got;
    const int r = simple(b, "TEST UNIT READY", bot_cb_test_unit_ready, 6, 0, NULL, &got);
    if (r == SCSI_PASS) return BLK_OK;
    if (r == SCSI_CHECK) (void)request_sense(b);
    blk_kill(b, "TEST UNIT READY after a state change did not pass (unplug or medium change)");
    return BLK_DEAD;
}

int blk_probe(Blk* b) {
    if (b->dead) return BLK_DEAD;
    uint32_t got;
    const int r = simple(b, "TEST UNIT READY", bot_cb_test_unit_ready, 6, 0, NULL, &got);
    if (r == SCSI_PASS) return BLK_OK;
    if (r == SCSI_CHECK) {
        (void)request_sense(b);
        if (b->dead) return BLK_DEAD;
        if (b->sense_key == 0x2 && b->sense_asc == 0x3a) blk_kill(b, "the drive reports MEDIUM NOT PRESENT");
        return b->dead ? BLK_DEAD : BLK_OK;
    }
    return BLK_DEAD;    // a transport failure: scsi_exec marked the device dead
}

int blk_read(Blk* b, uint64_t lba, uint32_t count, void* dst) {
    if (b->dead) return BLK_DEAD;
    if (lba >= b->blocks || count > b->blocks - lba || lba + count > BLK_MAX_BLOCKS_10) return BLK_RANGE;
    if (count == 0) return BLK_OK;
    if (b->t.changed && b->t.changed(b->t.ctx)) {
        ulog(0, "blk: USB state changed; one TEST UNIT READY before the next read");
        if (blk_check(b) != BLK_OK) return BLK_DEAD;
    }
    uint8_t* out = (uint8_t*)dst;
    const uint32_t bs = b->block;
    if ((uint64_t)count * bs > BLK_LINE_BYTES) {    // large read: straight into dst, at most BLK_MAX_XFER per command
        const uint32_t max = BLK_MAX_XFER / bs, big = BLK_MAX_READ / bs;
        while (count) {
            // 4.2.0: whole 16 KiB units through one 4-URB batch while the transport allows it, the rest in 4 KiB
            const int multi = b->t.recv_data16 && b->t.multi_ok && b->t.multi_ok(b->t.ctx) && count >= big;
            const uint32_t n = multi ? big : count > max ? max : count;
            const int rc = read10(b, lba, n, out);
            if (rc != BLK_OK) return rc;
            lba += n;
            count -= n;
            out += (size_t)n * bs;
        }
        return BLK_OK;
    }
    while (count) {    // small read: through the cache
        int rc;
        BlkLine* l = line_get(b, lba, &rc);
        if (!l) return rc;
        const uint32_t off = (uint32_t)(lba - l->first);
        uint32_t n = l->count - off;
        if (n > count) n = count;
        memcpy(out, b->cache + (size_t)(l - b->line) * BLK_LINE_BYTES + (size_t)off * bs, (size_t)n * bs);
        lba += n;
        count -= n;
        out += (size_t)n * bs;
    }
    return BLK_OK;
}

// ---- writes (usbfs2rw) ----

void blk_drop_cache(Blk* b) {
    for (int i = 0; i < BLK_LINES; i++) b->line[i].valid = 0;
}

// Drop every cache line that shares a block with [lba, lba + count): a failed or partial write must not leave old
// bytes cached for blocks whose device contents are now unknown.
static void drop_lines(Blk* b, uint64_t lba, uint64_t count) {
    for (int i = 0; i < BLK_LINES; i++) {
        BlkLine* l = &b->line[i];
        if (l->valid && l->first < lba + count && lba < l->first + l->count) l->valid = 0;
    }
}

// One WRITE(10) of `count` blocks (count * block <= BLK_MAX_XFER, or 4.3.0 == BLK_MAX_WRITE) at `lba` from src. A CSW status 1 or a nonzero
// residue latches write_failed (REQUEST SENSE is read once for the log); nothing is retried.
static int write10(Blk* b, uint64_t lba, uint32_t count, const uint8_t* src) {
    if (b->dead) return BLK_DEAD;
    if (b->write_failed) return BLK_EIO;
#ifndef BOT_NO_WRITE16    // 4.3.0: or exactly BLK_MAX_WRITE through send_data16
    if (count == 0 || lba + count > b->blocks || lba + count > BLK_MAX_BLOCKS_10 ||
        (count * b->block > BLK_MAX_XFER && (count * b->block != BLK_MAX_WRITE || !b->t.send_data16)))
#else
    if (count == 0 || count * b->block > BLK_MAX_XFER || lba + count > b->blocks || lba + count > BLK_MAX_BLOCKS_10)
#endif
        return BLK_RANGE;
    uint8_t cbw[BOT_CBW_LEN];
    const int v = bot_build_write10(cbw, b->tag++, (uint32_t)lba, (uint16_t)count, b->block);
    if (v != BOT_OK) {
        ulog(0, "REFUSED: WRITE(10) CBW not built (%s); nothing sent", bot_reason(v));
        return BLK_EIO;
    }
    uint32_t got = 0, residue = 0;
    const uint32_t len = count * b->block;
    const int r = scsi_exec(b, "WRITE(10)", cbw, len, NULL, &got, src, &residue);
    if (r == SCSI_STOP) return BLK_DEAD;
    if (r == SCSI_PASS && got == len && residue == 0) {
        b->writes++;
        b->bytes_written += len;
        return BLK_OK;
    }
    if (r == SCSI_CHECK) (void)request_sense(b);
    b->write_failed = 1;
    ulog(0, "WRITE(10) lba=%llu count=%u FAILED (%s, residue %u, sense key 0x%x asc 0x%02x); no further WRITE(10) will be "
         "sent", (unsigned long long)lba, count, r == SCSI_CHECK ? "CSW status 1" : "residue", residue, b->sense_key,
         b->sense_asc);
    return b->dead ? BLK_DEAD : BLK_EIO;
}

int blk_write(Blk* b, uint64_t lba, uint32_t count, const void* src) {
    if (b->dead) return BLK_DEAD;
    if (b->write_failed) return BLK_EIO;
    if (!src || lba >= b->blocks || count > b->blocks - lba || lba + count > BLK_MAX_BLOCKS_10) return BLK_RANGE;
    if (count == 0) return BLK_OK;
    if (b->t.changed && b->t.changed(b->t.ctx)) {
        ulog(0, "blk: USB state changed; one TEST UNIT READY before the next write");
        if (blk_check(b) != BLK_OK) return BLK_DEAD;
    }
    drop_lines(b, lba, count);
    const uint8_t* in = (const uint8_t*)src;
    const uint32_t bs = b->block, max = BLK_MAX_XFER / bs;
#ifndef BOT_NO_WRITE16
    const uint32_t big = BLK_MAX_WRITE / bs;
    while (count) {
        // 4.3.0: a whole 16 KiB unit at a unit-aligned LBA through one 4-URB OUT batch while the transport allows it;
        // otherwise 4 KiB pieces, cut at the next unit boundary so the following units are aligned
        const int multi = b->t.send_data16 && b->t.wmulti_ok && b->t.wmulti_ok(b->t.ctx);
        uint32_t n = count > max ? max : count;
        if (multi && lba % big == 0 && count >= big) n = big;
        else if (multi && lba % big && big - lba % big < n) n = (uint32_t)(big - lba % big);
#else
    while (count) {
        const uint32_t n = count > max ? max : count;
#endif
        const int rc = write10(b, lba, n, in);
        if (rc != BLK_OK) return rc;
        lba += n;
        count -= n;
        in += (size_t)n * bs;
    }
    return BLK_OK;
}

int blk_sync(Blk* b) {
    if (b->dead) return BLK_DEAD;
    if (b->sync_unsupported) return BLK_OK;
    uint32_t got = 0;
    const int r = simple(b, "SYNCHRONIZE CACHE(10)", bot_cb_sync_cache10, 10, 0, NULL, &got);
    if (r == SCSI_PASS) {
        b->syncs++;
        return BLK_OK;
    }
    if (r == SCSI_STOP) return BLK_DEAD;
    (void)request_sense(b);
    if (b->sense_key == 0x5) {    // ILLEGAL REQUEST: the drive has no cache command (it writes through); remember it
        b->sync_unsupported = 1;
        ulog(0, "blk: SYNCHRONIZE CACHE(10) not supported by the drive (ILLEGAL REQUEST); not sent again");
        return BLK_OK;
    }
    b->write_failed = 1;    // the drive could not commit its cache: stop writing
    ulog(0, "blk: SYNCHRONIZE CACHE(10) FAILED (sense key 0x%x asc 0x%02x); no further WRITE(10) will be sent",
         b->sense_key, b->sense_asc);
    return b->dead ? BLK_DEAD : BLK_EIO;
}
