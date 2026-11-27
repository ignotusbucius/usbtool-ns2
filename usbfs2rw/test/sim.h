// usbfs2rw host tests: a simulated USB mass-storage device (Bulk-Only Transport state machine over a disk image file),
// shared by test/host_test.c and the app test. It counts every opcode it receives, flags as a
// violation any opcode outside the read-write allow-list {00,03,12,25,28,2A,35}, any CBW the transport re-check would
// refuse, any phase out of order, any data-out phase whose length is not the WRITE(10)'s, any WRITE(10) outside the
// allowed LBA window (wlo..whi: the partition under test), and counts every call made after the device died.
// Faults: UNIT ATTENTION / NOT READY, transport death at the Nth CBW, at the Nth WRITE(10) data phase (after writing
// only part of it: a device cut mid-write), CSW status 1 on the Nth WRITE(10) (medium error), phase error, bad CSW tag,
// CSW in the data phase, read errors in an LBA range or at the Nth READ(10), SYNCHRONIZE CACHE answered ILLEGAL REQUEST,
// reads of blocks written by multi-block WRITE(10)s (file data, not FatFs's one-sector metadata) corrupted (a lying
// device: the verify read must catch it).
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include "bot.h"
#include "blk.h"

static int sim_op_ok(uint8_t op) {
    return op == 0x00 || op == 0x03 || op == 0x12 || op == 0x25 || op == 0x28 || op == 0x2a || op == 0x35;
}

typedef struct {
    int fd;
    uint32_t block;
    uint64_t blocks;
    int phase;    // 0 expect CBW, 1 data-in pending, 2 CSW pending, 3 CSW in the data phase, 4 data-out expected
    uint8_t data[0x4000];              // up to max_data bytes per data phase
    uint32_t max_data;                 // BOT_MAX_DATA (default) or 0x4000 for the multi-URB probe's 16 KiB READ(10)
    uint32_t data_len;
    uint64_t dout_lba;
    uint32_t dout_len;
    uint8_t csw[BOT_CSW_LEN];
    uint8_t sense[18];
    uint64_t cbws, ops[256], writes, write_bytes, syncs, reads;
    uint64_t fail_read_at;             // the Nth READ(10) (counted in `reads`) -> CSW status 1, sense 03/11/00
    uint32_t max_len;
    int violations, recheck_refusals;
    int transport_dead;
    uint64_t calls_after_dead;
    uint64_t wlo, whi;                 // WRITE(10) allowed in [wlo, whi) (whi 0 = no write allowed anywhere)
    uint8_t* written;                  // one byte per block: written in this session
    // faults
    uint64_t fail_cbw_at, phase_err_at, bad_tag_at, csw_in_data_at;
    uint64_t die_at_write;             // the Nth WRITE(10): half its blocks land, then the transport dies
    uint64_t medium_err_at_write;      // the Nth WRITE(10): CSW status 1, sense 03/0C/00, nothing written
    int64_t err_lba_lo, err_lba_hi;    // READ(10) overlapping [lo, hi] -> CSW status 1, sense 03/11/00
    int ua_count, notready_count, changed, cap_ffffffff, sync_illegal, corrupt_written;
    uint32_t report_block;             // 0 = the real block
    int64_t flip_off;                  // byte of the image XORed with 0xff when read
    int write16;                       // 4.3.0: the transport offers 16 KiB WRITE(10)s (send_data16 / wmulti_ok)
    uint64_t w16, w16_unaligned;       // 4.3.0: 16 KiB WRITE(10)s received; those at an LBA not a multiple of 16 KiB
} Sim;

static void sim_sense(Sim* s, uint8_t key, uint8_t asc, uint8_t ascq) {
    memset(s->sense, 0, sizeof(s->sense));
    s->sense[0] = 0x70, s->sense[2] = key, s->sense[7] = 10, s->sense[12] = asc, s->sense[13] = ascq;
}

static void sim_be32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24), p[1] = (uint8_t)(v >> 16), p[2] = (uint8_t)(v >> 8), p[3] = (uint8_t)v;
}

static void sim_csw(Sim* s, uint32_t tag, uint32_t len, uint32_t moved, uint8_t status) {
    if (s->phase_err_at && s->cbws == s->phase_err_at) status = 2;
    memcpy(s->csw, "USBS", 4);
    if (s->bad_tag_at && s->cbws == s->bad_tag_at) tag ^= 0x5a5a;
    memcpy(s->csw + 4, &tag, 4);
    const uint32_t residue = len - (moved < len ? moved : len);
    memcpy(s->csw + 8, &residue, 4);
    s->csw[12] = status;
}

static int sim_send_cbw(void* ctx, const uint8_t* cbw, uint32_t block) {
    Sim* s = (Sim*)ctx;
    if (s->transport_dead) return s->calls_after_dead++, -1;
    uint32_t clen;
    memcpy(&clen, cbw + 8, 4);
    const int probe16 = s->max_data > BOT_MAX_DATA && cbw[15] == 0x28 && clen <= s->max_data;    // the probe's READ(10)
    if (!probe16 && bot_check_cbw(cbw, block) != BOT_OK) {    // what usbhs2.c does on the console before every OUT send
        s->recheck_refusals++;
        return -1;
    }
    if (s->phase != 0) s->violations++;
    s->cbws++;
    if (s->fail_cbw_at && s->cbws == s->fail_cbw_at) {
        s->transport_dead = 1;
        return -1;
    }
    const uint8_t* cb = cbw + 15;
    const uint8_t op = cb[0];
    s->ops[op]++;
    if (!sim_op_ok(op)) s->violations++;    // an opcode outside the allow-list reached the device
    uint32_t tag, len;
    memcpy(&tag, cbw + 4, 4);
    memcpy(&len, cbw + 8, 4);
    if (len > (s->max_data ? s->max_data : BOT_MAX_DATA)) s->violations++;    // a data phase above the transfer cap
    if (len > s->max_len) s->max_len = len;
    uint8_t status = 0;
    s->data_len = 0;
    memset(s->data, 0, len < sizeof(s->data) ? len : sizeof(s->data));
    switch (op) {
    case 0x00:
        if (s->ua_count > 0) s->ua_count--, sim_sense(s, 6, 0x29, 0), status = 1;
        else if (s->notready_count > 0) s->notready_count--, sim_sense(s, 2, 4, 1), status = 1;
        break;
    case 0x03:
        memcpy(s->data, s->sense, 18), s->data_len = 18, sim_sense(s, 0, 0, 0), s->sense[0] = 0x70;
        break;
    case 0x12:
        s->data[1] = 0x80, s->data[2] = 6, s->data[3] = 2, s->data[4] = 31;
        memcpy(s->data + 8, "USBFS2  HOST SIMULATOR  0001", 28);
        s->data_len = 36;
        break;
    case 0x25:
        sim_be32(s->data, s->cap_ffffffff ? 0xffffffffu : (uint32_t)(s->blocks - 1));
        sim_be32(s->data + 4, s->report_block ? s->report_block : s->block);
        s->data_len = 8;
        break;
    case 0x28: {
        const uint64_t lba = (uint64_t)cb[2] << 24 | cb[3] << 16 | cb[4] << 8 | cb[5];
        const uint32_t cnt = (uint32_t)cb[7] << 8 | cb[8];
        s->reads++;
        if (len != cnt * s->block || lba + cnt > s->blocks) {
            sim_sense(s, 5, 0x21, 0), status = 1;
            break;
        }
        if (s->fail_read_at && s->reads == s->fail_read_at) {
            sim_sense(s, 3, 0x11, 0), status = 1;
            break;
        }
        if (s->err_lba_hi >= 0 && (int64_t)lba <= s->err_lba_hi && (int64_t)(lba + cnt - 1) >= s->err_lba_lo) {
            sim_sense(s, 3, 0x11, 0), status = 1;
            break;
        }
        if (pread(s->fd, s->data, len, (off_t)(lba * s->block)) != (ssize_t)len) {
            sim_sense(s, 3, 0x11, 0), status = 1;
            break;
        }
        if (s->flip_off >= 0 && (uint64_t)s->flip_off >= lba * s->block && (uint64_t)s->flip_off < lba * s->block + len)
            s->data[s->flip_off - (int64_t)(lba * s->block)] ^= 0xff;
        if (s->corrupt_written && s->written)
            for (uint32_t i = 0; i < cnt; i++)
                if (s->written[lba + i] == 2) s->data[(size_t)i * s->block] ^= 0x01;
        s->data_len = len;
        break;
    }
    case 0x2a: {
        const uint64_t lba = (uint64_t)cb[2] << 24 | cb[3] << 16 | cb[4] << 8 | cb[5];
        const uint32_t cnt = (uint32_t)cb[7] << 8 | cb[8];
        s->writes++;
        if (len == 0x4000) s->w16++, s->w16_unaligned += lba % (0x4000 / s->block) != 0;
        if (cbw[12] != 0x00 || len != cnt * s->block || len == 0) s->violations++;
        if (lba + cnt > s->blocks || s->whi == 0 || lba < s->wlo || lba + cnt > s->whi) {
            s->violations++;    // a write outside the window under test (partition table, other partition, ...)
            s->dout_lba = ~0ull;
        } else {
            s->dout_lba = lba;
        }
        s->dout_len = len;
        s->phase = 4;
        if (s->medium_err_at_write && s->writes == s->medium_err_at_write) s->dout_lba = ~0ull - 1;
        sim_csw(s, tag, len, len, 0);
        return 0;
    }
    case 0x35:
        s->syncs++;
        if (s->sync_illegal) sim_sense(s, 5, 0x20, 0), status = 1;
        break;
    default:
        status = 1, sim_sense(s, 5, 0x20, 0);
    }
    sim_csw(s, tag, len, s->data_len, status);
    s->phase = len ? 1 : 2;
    if (len && s->csw_in_data_at && s->cbws == s->csw_in_data_at) s->phase = 3;    // CSW instead of data
    return 0;
}

static int sim_send_data(void* ctx, const uint8_t* data, uint32_t len) {
    Sim* s = (Sim*)ctx;
    if (s->transport_dead) return s->calls_after_dead++, -1;
    if (s->phase != 4 || len != s->dout_len) {
        s->violations++;
        s->transport_dead = 1;
        return -1;
    }
    s->phase = 2;
    uint32_t tag;
    memcpy(&tag, s->csw + 4, 4);
    if (s->dout_lba == ~0ull - 1) {    // medium error: nothing written, CSW status 1
        sim_sense(s, 3, 0x0c, 0);
        s->csw[12] = 1;
        return 0;
    }
    if (s->dout_lba == ~0ull) {    // refused (outside the window): nothing written, CSW status 1
        sim_sense(s, 5, 0x21, 0);
        s->csw[12] = 1;
        return 0;
    }
    const uint32_t cnt = len / s->block;
    uint32_t keep = cnt;
    const int die = s->die_at_write && s->writes == s->die_at_write;
    if (die) keep = cnt / 2;    // the cut: only part of this command reaches the medium
    if (keep && pwrite(s->fd, data, (size_t)keep * s->block, (off_t)(s->dout_lba * s->block)) != (ssize_t)keep * s->block)
        s->violations++;
    if (s->written)
        for (uint32_t i = 0; i < keep; i++) s->written[s->dout_lba + i] = cnt > 1 ? 2 : 1;
    s->write_bytes += (uint64_t)keep * s->block;
    if (die) {
        s->transport_dead = 1;
        return -1;
    }
    return 0;
}

static int sim_recv_data(void* ctx, uint32_t len, const uint8_t** data, uint32_t* got) {
    Sim* s = (Sim*)ctx;
    if (s->transport_dead) return s->calls_after_dead++, -1;
    if (s->phase == 3) {
        *data = s->csw, *got = BOT_CSW_LEN, s->phase = 0;
        return 0;
    }
    if (s->phase != 1) s->violations++;
    *data = s->data;
    *got = s->data_len < len ? s->data_len : len;
    s->phase = 2;
    return 0;
}

static int sim_recv_csw(void* ctx, const uint8_t** csw, uint32_t* got) {
    Sim* s = (Sim*)ctx;
    if (s->transport_dead) return s->calls_after_dead++, -1;
    if (s->phase != 2) {    // e.g. a CSW read with nothing pending: a real device would time out
        s->violations += s->phase != 0;
        s->transport_dead = 1;
        return -1;
    }
    *csw = s->csw, *got = BOT_CSW_LEN, s->phase = 0;
    return 0;
}

static int sim_changed(void* ctx) {
    Sim* s = (Sim*)ctx;
    const int c = s->changed;
    s->changed = 0;
    return c;
}
static void sim_sleep(void* ctx, uint32_t ms) { (void)ctx, (void)ms; }

// Opens `path` (O_RDWR when rw, else O_RDONLY). No write is allowed until wlo/whi are set.
static int sim_open(Sim* s, const char* path, uint32_t block, int rw) {
    memset(s, 0, sizeof(*s));
    s->fd = open(path, rw ? O_RDWR : O_RDONLY);
    if (s->fd < 0) return -1;
    s->block = block;
    s->blocks = (uint64_t)lseek(s->fd, 0, SEEK_END) / block;
    s->err_lba_lo = s->err_lba_hi = -1;
    s->flip_off = -1;
    s->written = calloc((size_t)s->blocks, 1);
    return 0;
}

static void sim_close(Sim* s) {
    if (s->fd >= 0) close(s->fd);
    s->fd = -1;
    free(s->written);
    s->written = NULL;
}

#ifndef BOT_NO_WRITE16
// 4.3.0: a 16 KiB data-out phase in one call (what usbhs2.c's 4-URB OUT batch delivers to the device), while s->write16
static int sim_send_data16(void* ctx, const uint8_t* data, uint32_t len) {
    return len == BOT_MAX_WRITE && ((Sim*)ctx)->write16 ? sim_send_data(ctx, data, len) : -1;
}
static int sim_wmulti_ok(void* ctx) { return ((Sim*)ctx)->write16; }
#endif

static BlkTransport sim_transport(Sim* s) {
    return (BlkTransport){.ctx = s, .send_cbw = sim_send_cbw, .send_data = sim_send_data, .recv_data = sim_recv_data,
                          .recv_csw = sim_recv_csw,
#ifndef BOT_NO_WRITE16
                          .send_data16 = sim_send_data16, .wmulti_ok = sim_wmulti_ok,
#endif
                          .changed = sim_changed, .sleep_ms = sim_sleep};
}
