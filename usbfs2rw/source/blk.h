// usbfs2rw blk: pure SCSI-over-BOT block layer, READ-WRITE variant. Runs on any BlkTransport: usbhs2.c on the console,
// the BOT device simulator in test/host_test.c on the build machine. Every CBW comes from bot.c (allow-list
// {00,03,12,25,28,2A,35}; WRITE(10) the only data-out command). A transport or protocol failure (timeout, bad report,
// short CBW, bad/mismatched CSW, phase error) marks the device DEAD: no further command is ever sent to it (no reset,
// no Clear-Halt, no retry). A WRITE(10) the device fails (CSW status 1 or a residue) latches write_failed: no further
// WRITE(10) is sent (reads and SYNCHRONIZE CACHE still are), so one bad write never becomes a retry storm.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "bot.h"

#ifdef USBFS2_STAGE_TIMING
#include "usbfs2_timing.h"
// Internal: callers must hold the library lock (or otherwise serialize all Blk use).
void blk_timing_set_enabled(bool enabled);
void blk_timing_snapshot(Usbfs2TimingSnapshot* out);
#endif

enum { BLK_OK = 0, BLK_EIO = -5, BLK_DEAD = -19, BLK_RANGE = -22 };

typedef struct {
    void* ctx;
    // Bulk OUT: the 31-byte CBW. The transport re-checks the exact bytes it sends with bot_check_cbw(cbw, block).
    // 0 = sent and all 31 bytes transferred; anything else = transport failure.
    int (*send_cbw)(void* ctx, const uint8_t* cbw, uint32_t block);
    // Bulk OUT, the data-out phase of a WRITE(10) (at most BOT_MAX_DATA bytes), right after its CBW. The transport sends
    // it only when the CBW it just sent announced exactly `len` data-out bytes. 0 = all `len` bytes transferred.
    int (*send_data)(void* ctx, const uint8_t* data, uint32_t len);
    // Bulk IN, data phase of at most BOT_MAX_DATA bytes into the transport's buffer. 0 = completed (*got may be < len:
    // a short packet ends the phase); anything else = transport failure.
    int (*recv_data)(void* ctx, uint32_t len, const uint8_t** data, uint32_t* got);
    // Bulk IN, the 13-byte CSW. 0 = completed; anything else = transport failure.
    int (*recv_csw)(void* ctx, const uint8_t** csw, uint32_t* got);
    // Optional (4.2.0): the data phase of a READ(10) of exactly BOT_MAX_READ bytes as one 4-URB batch. 0 = all received
    // (*got = len); anything else = transport failure. multi_ok: 1 while 16 KiB reads may be used (cleared for the
    // rest of the run after any batch anomaly).
    int (*recv_data16)(void* ctx, uint32_t len, const uint8_t** data, uint32_t* got);
    int (*multi_ok)(void* ctx);
#ifndef BOT_NO_WRITE16
    // Optional (4.3.0): the data-out phase of a WRITE(10) of exactly BLK_MAX_WRITE bytes, right after its CBW, as one
    // 4-URB batch. 0 = all sent; anything else = transport failure. wmulti_ok: 1 while 16 KiB writes may be used
    // (cleared for the rest of the run when the server refuses a batch or after any batch anomaly).
    int (*send_data16)(void* ctx, const uint8_t* data, uint32_t len);
    int (*wmulti_ok)(void* ctx);
#endif
    // Optional: 1 when the USB state-change event fired since the last call (possible unplug / re-enumeration).
    int (*changed)(void* ctx);
    void (*sleep_ms)(void* ctx, uint32_t ms);
} BlkTransport;

#define BLK_MAX_TUR_ATTEMPTS 8           // usbbotprobe's rule (retry only on UNIT ATTENTION / NOT READY ASC 04), 500 ms apart
#define BLK_TUR_RETRY_MS 500
#define BLK_MAX_CONSEC_ERRORS 8          // this many CSW-status-1 failures in a row also mark the device dead
// Every READ(10) / WRITE(10) moves at most BLK_MAX_XFER bytes (one page, see BOT_MAX_DATA in bot.h).
#define BLK_MAX_XFER BOT_MAX_DATA
#define BLK_MAX_READ BOT_MAX_READ        // a READ(10) through a 4-URB batch (transport recv_data16)
#define BLK_MAX_WRITE BOT_MAX_WRITE      // 4.3.0: a WRITE(10) through a 4-URB OUT batch (transport send_data16)
#define BLK_LINE_BYTES 0x1000            // cache line: one page (= BLK_MAX_XFER)
#define BLK_LINES 64                     // 256 KiB cache
_Static_assert(BLK_LINE_BYTES <= BLK_MAX_XFER, "a cache line is one READ(10)");
#define BLK_MAX_BLOCKS_10 0x100000000ULL // READ(10) addresses at most 2^32 blocks (READ CAPACITY(16)/READ(16) not used)

typedef struct {
    uint64_t first;    // first LBA of the line (multiple of the line's block count)
    uint32_t count;    // valid blocks (< full line only at the end of the disk)
    uint32_t age;
    int valid;
} BlkLine;

typedef struct {
    BlkTransport t;
    int dead;
    uint32_t tag;
    uint32_t block;           // bytes per block (512/1024/2048/4096)
    uint64_t blocks;          // addressable blocks (last LBA + 1, at most 2^32)
    int capped;               // READ CAPACITY(10) returned 0xffffffff: the drive is >= 2 TiB, only 2^32 blocks used
    char vendor[9], product[17], rev[5];
    uint8_t type, rmb;
    uint32_t consec_errors;
    int write_failed;         // a WRITE(10) failed: no further WRITE(10) (sticky until the next blk_init)
    int sync_unsupported;     // SYNCHRONIZE CACHE(10) answered ILLEGAL REQUEST once: not sent again
    uint8_t sense_key, sense_asc, sense_ascq;    // the last REQUEST SENSE (0xff = none)
    uint64_t cmds, bytes_read, cache_hits, cache_misses;
    uint64_t bytes_written, writes, syncs;
    uint32_t clock;
    BlkLine line[BLK_LINES];
    uint8_t* cache;           // BLK_LINES * BLK_LINE_BYTES, from the allocator given to blk_init
} Blk;

// TEST UNIT READY (sense-retry rule), INQUIRY, READ CAPACITY(10). `cache` must hold BLK_LINES * BLK_LINE_BYTES.
int blk_init(Blk* b, const BlkTransport* t, uint8_t* cache);
// Read `count` blocks at `lba` into dst. BLK_RANGE for anything past the end; BLK_DEAD once the device is dead;
// BLK_EIO for a command the device failed (CSW status 1, residue) while the protocol stayed in step.
int blk_read(Blk* b, uint64_t lba, uint32_t count, void* dst);
// Write `count` blocks at `lba` from src (WRITE(10)s of at most BLK_MAX_XFER bytes; 4.3.0: whole 16 KiB units at
// unit-aligned LBAs as one BLK_MAX_WRITE WRITE(10) through send_data16 while wmulti_ok; overlapping cache lines are
// dropped first). BLK_RANGE past the end, BLK_DEAD once the device is dead, BLK_EIO when a WRITE(10) failed (or one
// failed before: write_failed). Nothing is retried.
int blk_write(Blk* b, uint64_t lba, uint32_t count, const void* src);
// SYNCHRONIZE CACHE(10) of the whole medium. BLK_OK also when the device does not support it (ILLEGAL REQUEST,
// remembered: not sent again); BLK_EIO for any other failure; BLK_DEAD when dead.
int blk_sync(Blk* b);
// Forget every cached block (a verify read then goes to the device).
void blk_drop_cache(Blk* b);
// One TEST UNIT READY (after a USB state change): BLK_OK when it passed, else the device is marked dead.
int blk_check(Blk* b);
// The idle presence probe (v4 hot-swap: the client state event does not fire on unplug, HOTPLUG.md): one TEST UNIT READY.
// BLK_OK when it passed or the drive answered CHECK CONDITION (REQUEST SENSE then reads the sense: a spun-down or
// "becoming ready" drive is kept); BLK_DEAD when the transport failed (an unplugged drive: BatchBufferAsync 0x525 or no
// completion; blk marks it dead at once) or the sense says MEDIUM NOT PRESENT (02/3A).
int blk_probe(Blk* b);
// Forget the cache and refuse every further command (unmount / unplug).
void blk_kill(Blk* b, const char* why);
