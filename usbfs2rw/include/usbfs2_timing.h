// Optional, in-process BOT stage telemetry for usbfs2rw. No USB I/O.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef USBFS2_STAGE_TIMING
#ifdef __cplusplus
extern "C" {
#endif

enum {
    USBFS2_TIMING_READ_SMALL,
    USBFS2_TIMING_READ_16K,
    USBFS2_TIMING_WRITE_SMALL,
    USBFS2_TIMING_WRITE_16K,
    USBFS2_TIMING_BUCKET_COUNT,
};

typedef struct {
    uint64_t command_count, command_ticks;  // CBW callback
    uint64_t data_count, data_ticks;        // data callback (16 KiB: includes any internal fallback)
    uint64_t status_count, status_ticks;    // separate CSW callback (not a CSW received as data)
    uint64_t data_bytes;                    // accepted data-phase bytes, not necessarily CSW success or durable bytes
} Usbfs2TimingBucket;

typedef struct {
    Usbfs2TimingBucket bucket[USBFS2_TIMING_BUCKET_COUNT];
} Usbfs2TimingSnapshot;

// Counts include callbacks returning failure. Ticks are elapsed armGetSystemTick() ticks around transport callbacks;
// they include transport-side CPU work/waiting, not just bus time, and exclude block-layer copies/checks. Cache hits,
// SCSI commands other than READ(10)/WRITE(10), and filesystem I/O that doesn't reach BOT aren't measured.
// Use these between benchmark operations, not from a usbfs2 log callback (the first two acquire the library lock).
// Totals persist across mounts and toggles, and timing starts disabled in each process.
void usbfs2_timing_set_enabled(bool enabled);
void usbfs2_timing_snapshot(Usbfs2TimingSnapshot* out);
void usbfs2_timing_delta(Usbfs2TimingSnapshot* out, const Usbfs2TimingSnapshot* before, const Usbfs2TimingSnapshot* after);

#ifdef __cplusplus
}
#endif
#endif
