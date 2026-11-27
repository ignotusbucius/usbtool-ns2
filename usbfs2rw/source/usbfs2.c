// usbfs2rw: orchestration (see include/usbfs2.h): usb:hs session -> interface -> blk -> partitions -> FatFs volumes ->
// devoptab devices, all under one mutex. Unmount = remove the devices, sync + close open files, unmount FatFs, ONE
// SYNCHRONIZE CACHE(10), then release the interface.
#include <string.h>
#include <switch.h>
#include "usbfs2.h"
#include "usbhs2.h"
#include "blk.h"
#include "mountset.h"
#include "vfs.h"
#include "ulog.h"
#include "usbfs2_dev.h"

_Static_assert((int)USBFS2_FS_FAT12 == (int)VFS_FS_FAT12 && (int)USBFS2_FS_EXFAT == (int)VFS_FS_EXFAT, "fs type numbers");

static Mutex g_lock;
static int g_inited;
static int g_mounted;
static uint32_t g_mounts;    // successful attaches + blk_init (a new drive: usbcopy compares it)
static Blk g_blk;
static MountSet g_ms;
static uint8_t g_cache[BLK_LINES * BLK_LINE_BYTES] __attribute__((aligned(64)));

void usbfs2_lock(void) { mutexLock(&g_lock); }
void usbfs2_unlock(void) { mutexUnlock(&g_lock); }

#ifdef USBFS2_STAGE_TIMING
void usbfs2_timing_set_enabled(bool enabled) {
    usbfs2_lock();
    blk_timing_set_enabled(enabled);
    usbfs2_unlock();
}

void usbfs2_timing_snapshot(Usbfs2TimingSnapshot* out) {
    usbfs2_lock();
    blk_timing_snapshot(out);
    usbfs2_unlock();
}
#endif

int usbfs2_init(Usbfs2LogFn log, int verbosity) {
    usbfs2_lock();
    if (log) ulog_set(log, verbosity);
    int rc = 0;
    if (!g_inited) {
        rc = uhs2_open();
        if (rc == 0) g_inited = 1;
        ulog(0, "usbfs2: usb:hs session %s", rc == 0 ? "open" : "NOT open");
    }
    usbfs2_unlock();
    return rc;
}

static int unmount_locked(const char* why) {
    if (!g_mounted) return 0;
    ulog(0, "usbfs2: unmount (%s)", why);
    for (int i = 0; i < g_ms.nvol; i++) usbfs2_dev_remove(g_ms.vol[i].vol);
    ms_unmount(&g_ms);    // vfs_unmount syncs and closes every file still open
    int rc = -1;
    if (!g_blk.dead) {
        rc = blk_sync(&g_blk) == BLK_OK && !g_blk.write_failed ? 0 : -1;
        ulog(0, "usbfs2: final SYNCHRONIZE CACHE(10) %s%s", rc == 0 ? "ok" : "FAILED",
             g_blk.sync_unsupported ? " (not supported by the drive)" : "");
    } else {
        ulog(0, "usbfs2: drive dead; nothing flushed at unmount");
    }
    blk_kill(&g_blk, why);
    uhs2_detach();
    g_mounted = 0;
    return rc;
}

static int mount_locked(void) {
    if (!g_inited) return -1;
    if (g_mounted) return g_ms.nvol;
    if (uhs2_attach() != 0) return -1;
    BlkTransport t;
    uhs2_transport(&t);
    if (blk_init(&g_blk, &t, g_cache) != BLK_OK) {
        ulog(0, "usbfs2: the drive did not become ready; interface released");
        uhs2_detach();
        return -1;
    }
    const int n = ms_mount(&g_ms, &g_blk);
    if (n < 0 || g_blk.dead) {
        ms_unmount(&g_ms);
        blk_kill(&g_blk, "partition scan failed");
        uhs2_detach();
        return -1;
    }
    g_mounted = 1;
    g_mounts++;
    for (int i = 0; i < g_ms.nvol; i++) {
        const int rc = usbfs2_dev_add(g_ms.vol[i].vol);
        ulog(0, "usbfs2: ums%d: %s (%s)", g_ms.vol[i].vol, rc == 0 ? "mounted" : "devoptab AddDevice failed",
             vfs_fs_name(g_ms.vol[i].fstype));
    }
    return g_ms.nvol;
}

void usbfs2_set_verbosity(int verbosity) {
    usbfs2_lock();
    ulog_set_verbosity(verbosity);
    usbfs2_unlock();
}

int usbfs2_mount(void) {
    usbfs2_lock();
    const int rc = mount_locked();
    usbfs2_unlock();
    return rc;
}

int usbfs2_volume_count(void) {
    usbfs2_lock();
    const int n = g_mounted ? g_ms.nvol : 0;
    usbfs2_unlock();
    return n;
}

int usbfs2_volume(int i, Usbfs2Volume* o) {
    usbfs2_lock();
    int rc = -1;
    if (g_mounted && i >= 0 && i < g_ms.nvol) {
        const MsVolume* v = &g_ms.vol[i];
        const PartEntry* p = &g_ms.parts[v->part];
        VfsInfo vi = {0};
        vfs_info(v->vol, &vi);
        memset(o, 0, sizeof(*o));
        o->device[0] = 'u', o->device[1] = 'm', o->device[2] = 's', o->device[3] = (char)('0' + v->vol);
        memcpy(o->root, o->device, 4);
        o->root[4] = ':', o->root[5] = '/';
        o->fstype = v->fstype;
        o->fs_name = vfs_fs_name(v->fstype);
        o->scheme = part_scheme_name(p->scheme);
        o->part_index = p->index;
        o->start_block = p->start;
        o->block_count = p->count;
        o->block_size = g_blk.block;
        o->cluster_bytes = vi.cluster_bytes;
        o->clusters = vi.clusters;
        rc = 0;
    }
    usbfs2_unlock();
    return rc;
}

int usbfs2_drive(Usbfs2Drive* o) {
    usbfs2_lock();
    memset(o, 0, sizeof(*o));
    o->attached = uhs2_attached();
    o->dead = g_blk.dead;
    uhs2_identity(&o->iface_id, &o->vid, &o->pid);
    memcpy(o->vendor, g_blk.vendor, sizeof(o->vendor));
    memcpy(o->product, g_blk.product, sizeof(o->product));
    memcpy(o->rev, g_blk.rev, sizeof(o->rev));
    o->block_size = g_blk.block;
    o->blocks = g_blk.blocks;
    o->capped = g_blk.capped;
    o->commands = g_blk.cmds;
    o->bytes_read = g_blk.bytes_read;
    o->cache_hits = g_blk.cache_hits;
    o->cache_misses = g_blk.cache_misses;
    o->bytes_written = g_blk.bytes_written;
    o->writes = g_blk.writes;
    o->syncs = g_blk.syncs;
    o->write_failed = g_blk.write_failed;
    o->sync_unsupported = g_blk.sync_unsupported;
    o->mounts = g_mounts;
    o->attaches = uhs2_attach_count();
    usbfs2_unlock();
    return 0;
}

// v4 hot-swap (HOTPLUG.md): the client state event fires when an interface is assigned to us (a drive plugged in) or
// ours is released, NOT at an unplug; so while mounted every poll sends one TEST UNIT READY (blk_probe: an unplugged
// drive fails the transfer, 0x525). Dead -> unmount: devices removed, files closed, interface + endpoints closed, the
// client session kept. Unmounted -> an attach only when uhs2_attach_due() (state event latched, gap, bound).
int usbfs2_poll(void) {
    usbfs2_lock();
    int changed = 0;
    if (g_mounted) {
        if (!g_blk.dead && uhs2_state_changed()) {
            ulog(0, "usbfs2: USB state changed; checking the drive");
            (void)blk_check(&g_blk);
        } else if (!g_blk.dead) {
            (void)blk_probe(&g_blk);
        }
        if (g_blk.dead) {
            (void)unmount_locked("drive gone or failed");
            changed = 1;
        }
    } else if (g_inited && uhs2_attach_due()) {
        ulog(0, "usbfs2: USB state changed; one attach attempt");
        changed = mount_locked() >= 0;
    }
    usbfs2_unlock();
    return changed;
}

void usbfs2_defer_sync(int on) {
    usbfs2_lock();
    diskio_defer_sync(on);
    ulog(1, "usbfs2: per-operation SYNCHRONIZE CACHE %s", on ? "deferred (flushed per folder / job)" : "on");
    usbfs2_unlock();
}

int usbfs2_sync(void) {
    usbfs2_lock();
    const int rc = g_mounted && blk_sync(&g_blk) == BLK_OK ? 0 : -1;
    usbfs2_unlock();
    return rc;
}

int usbfs2_first_cluster(const char* path, uint64_t* cluster) {
    *cluster = 0;
    if (!path || strncmp(path, "ums", 3) || path[3] < '0' || path[3] > '7' || path[4] != ':') return -1;
    usbfs2_lock();
    const int rc = g_mounted ? vfs_first_cluster(path[3] - '0', path, cluster) : -1;
    usbfs2_unlock();
    return rc;
}

int usbfs2_resolve_twin(const char* keep, const char* part) {
    if (!keep || !part || strncmp(keep, "ums", 3) || keep[3] < '0' || keep[3] > '7' || keep[4] != ':' ||
        strncmp(part, keep, 5))
        return -1;
    usbfs2_lock();
    const int rc = g_mounted ? vfs_detach_twin(keep[3] - '0', keep, part) : -1;
    usbfs2_unlock();
    return rc;
}

void usbfs2_drop_cache(void) {
    usbfs2_lock();
    if (g_mounted) blk_drop_cache(&g_blk);
    usbfs2_unlock();
}

int usbfs2_unmount(void) {
    usbfs2_lock();
    const int rc = unmount_locked("requested");
    usbfs2_unlock();
    return rc;
}

void usbfs2_exit(void) {
    usbfs2_lock();
    (void)unmount_locked("exit");
    if (g_inited) uhs2_close();
    g_inited = 0;
    ulog(0, "usbfs2: usb:hs session closed");
    usbfs2_unlock();
}
