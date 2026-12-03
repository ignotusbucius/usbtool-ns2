// usbcopy copy engine: plan / copy / verify / delete / mkdir over an FsOps table. The console build passes POSIX calls
// (newlib -> fsdev for sdmc:, usbfs2rw devoptab for umsN:), the host test a mux of a host directory
// and usbfs2rw's vfs over a simulated USB drive). Every path goes through paths.c before an op is called: reads need
// path_allowed, every create / write / rename / delete needs path_writable.
//
// Copy of one file: destination "<name>.ucpart" created O_EXCL, data written in 1 MiB chunks (sha256 of the source
// bytes on the way), fsync every 32 MiB and at the end, closed; drop the USB cache; read back -> sha256 + size must equal
// the source's; then renamed to "<name>". An existing destination file is never overwritten (skipped and counted); an
// existing destination folder is merged into. The first error stops the job (no retry): when the device of a path is
// gone (drive_ok < 0) nothing more is sent to it, not even the cleanup of a partial .ucpart file. Source files named
// "*.ucpart" are never copied. A "<name>.ucpart" that shares its data with "<name>" (a cut in the middle of the final
// rename, after the verify) is resolved by the next copy or delete that meets it: the .ucpart entry is detached from
// the clusters and removed (resolve_twin), "<name>" keeps the verified data. Plain unlink of either name is never
// done while they share (it would free clusters the other still uses); if resolving fails, the job stops.
//
// Move (v4): the same copy + verify path; a SOURCE file is deleted only after its destination copy was read back,
// compared (sha256 + size) and renamed to its final name; a source folder is removed only when it is empty after its
// files moved. A destination file that already exists is never overwritten: when its size and sha256 equal the source's
// (e.g. a move cut after the rename, run again) the source is deleted, otherwise it stays at the source (and so does
// its folder), as does every "*.ucpart" source and a file whose foreign .ucpart is in the way. Before a source is
// deleted, the destination drive must flush its cache (FsOps.flush == 0): on a USB drive that rejects SYNCHRONIZE
// CACHE (it cannot confirm the verified bytes are on its medium) the move copies + verifies and KEEPS every source. The first error (verify mismatch, read / write error,
// drive gone, cancel or an exit request) stops the move: the file in flight and every file not yet moved keep their
// source. Every source entry must be path_deletable (not protected, holding no protected path), checked for the whole
// walk before anything is copied, and again right before each deletion.
#pragma once
#include <stddef.h>
#include <stdint.h>

#define COPY_PART_SUFFIX ".ucpart"
#define COPY_CHUNK (1u << 20)
#define COPY_SYNC_EVERY (32u << 20)
#define COPY_SD_WRITER_MIN (32u << 20)
#define COPY_SD_READER_MIN (32u << 20)
#define COPY_MAX_DEPTH 24
#define COPY_MAX_SOURCES 256

typedef struct {
    // every function returns 0 / >= 0 on success or -errno
    int (*stat)(void* ctx, const char* path, int* is_dir, uint64_t* size);
    int (*mkdir)(void* ctx, const char* path);
    int (*unlink)(void* ctx, const char* path);
    int (*rmdir)(void* ctx, const char* path);
    int (*rename)(void* ctx, const char* from, const char* to);
    int (*open_read)(void* ctx, const char* path, void** h);
    int (*create_excl)(void* ctx, const char* path, void** h);    // O_WRONLY | O_CREAT | O_EXCL
    long long (*read)(void* ctx, void* h, void* buf, size_t n);
    long long (*write)(void* ctx, void* h, const void* buf, size_t n);
    int (*fsync)(void* ctx, void* h);
    int (*close)(void* ctx, void* h);
    int (*opendir)(void* ctx, const char* path, void** d);
    int (*readdir)(void* ctx, void* d, char* name, size_t n);    // 0 = one entry (not "." / ".."), 1 = end
    int (*closedir)(void* ctx, void* d);
    // free bytes and the allocation unit (cluster) of the filesystem holding path
    int (*space)(void* ctx, const char* path, uint64_t* free_bytes, uint32_t* cluster);
    // largest file size the filesystem of path can hold (0xFFFFFFFF on FAT12/16/32, UINT64_MAX when unknown)
    uint64_t (*max_file)(void* ctx, const char* path);
    // 0 while the device of path can still be used; -errno once it failed (drive gone / write failed)
    int (*drive_ok)(void* ctx, const char* path);
    // forget cached device blocks of path's device before a verify read (may be NULL)
    void (*drop_cache)(void* ctx, const char* path);
    // 1 when the files a and b share their data (same nonzero first cluster: a cut in the middle of a rename), 0 when
    // not or unknown (may be NULL)
    int (*same_data)(void* ctx, const char* a, const char* b);
    // resolve such a pair: detach `part` from the shared clusters and remove it, `keep` keeps the data (may be NULL)
    int (*resolve_twin)(void* ctx, const char* keep, const char* part);
    // flush the drive of path to its medium (USB: SYNCHRONIZE CACHE(10); SD: 0). -EOPNOTSUPP when the drive cannot
    // confirm it (it answers SYNCHRONIZE CACHE with ILLEGAL REQUEST: its read-back may come from its own cache), other
    // -errno when the flush failed. A move deletes a source only after the destination's flush returned 0.
    int (*flush)(void* ctx, const char* path);
    // 4.2.0: 1 = the drive of path stops flushing its cache after every file operation (the job flushes once per
    // folder and at its end), 0 = back (may be NULL)
    void (*defer_sync)(void* ctx, const char* path, int on);
    // Monotonic clock in ns (may be NULL: no timing). With SD overlap the clock must be callable on either thread,
    // and the separate SD and USB handles must support concurrent operations. The worker owns only SD stage
    // create/write/sync/close (USB->SD) or SD source open/read/close (SD->USB). Everything else stays on caller.
    uint64_t (*now_ns)(void* ctx);
    void* ctx;
} FsOps;

typedef struct {
    uint64_t files, dirs, bytes;     // to copy (files that exist at the destination are not counted)
    uint64_t skip_files;             // destination file exists: skipped
    uint64_t need_bytes;             // estimated allocation at the destination (cluster-rounded, + directories)
    uint64_t free_bytes;             // free at the destination
    uint32_t dst_cluster;
    int dst_no_flush;                // move_plan: the destination drive cannot flush (no SYNCHRONIZE CACHE): copy only
} CopyPlan;

typedef struct {
    const char* src;                 // the file being copied
    uint64_t file_done, file_size;
    uint64_t done_bytes, total_bytes;
    uint64_t files_done, files_total;
    int verifying;                   // 1 while the copy is being read back
    int skip_allowed, skip_pending;   // Copy only; opt-in for this file, never inherited
    uint64_t file_epoch, verify_skipped_bytes;
    // The job so far: bytes and wall ns spent in the copy stage and in read-back verification, separately.
    uint64_t copy_bytes, copy_ns, verify_bytes, verify_ns;
} CopyProgress;

// A skip is an explicit per-file request. Any other nonzero response stops the job.
// The engine refuses a skip unless this is an ordinary copy and skip_allowed is set.
enum { COPY_STOP = 1, COPY_SKIP_CHECK = 2 };
typedef int (*CopyProgressFn)(void* ctx, const CopyProgress* p);
typedef void (*CopyLogFn)(void* ctx, const char* line);

typedef struct {
    uint64_t files, dirs, bytes, skip_files, verified, unverified;
    uint64_t shared_twins;           // "<name>.ucpart" sharing data with "<name>" found and resolved
    uint64_t skip_differs;           // skipped existing files whose size differs from the source (not overwritten)
    uint64_t skip_parts;             // not copied: "<name>.ucpart" exists and was not created by this USB Copy session
    uint64_t moved;                  // move: source files deleted after their verified copy got its final name
    uint64_t src_kept;               // move: source files left in place (skipped, or a .ucpart)
    uint64_t src_dirs_removed;       // move: source folders removed (empty after their files moved)
    uint64_t src_dirs_kept;          // move: source folders left (not empty)
    uint64_t same_existing;          // move: destination file already there with the same size + sha256: source deleted
    uint64_t src_no_flush;           // move: sources kept because the destination drive cannot flush its cache
    uint64_t flushes;                // 4.2.0: destination flushes sent by the job (one per folder + the job end)
    // Service times (0 without a clock); read/hash and write/periodic fsync may run concurrently, so do not sum
    // these to find wall time. The copy and verify wall phases are disjoint subsets of ns_total.
    uint64_t ns_src_read, ns_dst_write, ns_commit, ns_verify_read, ns_hash, ns_total;
    uint64_t ns_copy_wall, ns_verify_wall, overlap_files; // overlap_files counts writer starts, even failed/cancelled files
    uint64_t sd_reader_files;       // reader starts, even failed/cancelled files; b_src_read includes discarded prefetch
    uint64_t b_src_read, b_dst_write, b_verify_read, b_hash;
    int cancelled;
} CopyResult;

// The allocation unit used for the free-space estimate: on the SD card 0x20000 (libounce fsdev's statvfs reports
// f_bsize = f_frsize = 1 there, and SDXC exFAT clusters are up to 128 KiB: never assume less), else the filesystem's own
// unit (0x8000 when it reports none). Used by fsops.c (console) and the host test's mux alike.
uint32_t copy_alloc_unit(int root, uint64_t unit);
// Forget the ".ucpart" files this process created (host test only: simulates a new USB Copy session).
void copy_forget_parts(void);

// Checks and sums the job: every source (files or folders, all in one directory) -> into dst_dir. 0, or -errno with
// a message in err (refusal reasons: paths, same folder, folder into itself, protected destination, name not valid on
// FAT/exFAT, path too long, too deep, file too large for the destination, not enough free space, unreadable source).
int copy_plan(const FsOps* fs, const char* const* srcs, int nsrc, const char* dst_dir, CopyPlan* plan, char* err,
              size_t errsz);
// Runs the job (copy_plan first, again, inside). 0 when every file was copied and verified (or skipped as existing),
// 1 when cancelled, -errno with a message on the first error.
int copy_run(const FsOps* fs, const char* const* srcs, int nsrc, const char* dst_dir, CopyProgressFn progress, void* pctx,
             CopyLogFn log, void* lctx, CopyResult* res, char* err, size_t errsz);
// copy_plan, then the move rules: every source entry (the whole walk) path_deletable, the source drive usable.
int move_plan(const FsOps* fs, const char* const* srcs, int nsrc, const char* dst_dir, CopyPlan* plan, char* err,
              size_t errsz);
// Runs a move (move_plan first, again, inside): copy_run's copy + verify, then each source file deleted after its
// verified rename, emptied source folders removed. 0, 1 when cancelled, -errno on the first error (see above).
int move_run(const FsOps* fs, const char* const* srcs, int nsrc, const char* dst_dir, CopyProgressFn progress, void* pctx,
             CopyLogFn log, void* lctx, CopyResult* res, char* err, size_t errsz);
// The per-job breakdown line (also logged at the end of every copy_run / move_run).
void copy_breakdown_text(const CopyResult* r, char* out, size_t n);
// Counts what delete_tree would remove.
int delete_plan(const FsOps* fs, const char* const* paths, int n, uint64_t* files, uint64_t* dirs, uint64_t* bytes,
                char* err, size_t errsz);
// Deletes files and folders (recursively, depth-first). Every path must be path_writable. Stops at the first error.
int delete_tree(const FsOps* fs, const char* const* paths, int n, CopyLogFn log, void* lctx, char* err, size_t errsz);
// Creates "New folder", or "New folder (2)" .. "(99)" when taken, in dir. 0 with the path in made, or -errno.
int make_folder(const FsOps* fs, const char* dir, char* made, size_t madesz, char* err, size_t errsz);
// 5.4.0: the first free "New folder" / "New folder (N)" name in dir, for the keyboard to suggest. 0 or -errno.
int folder_suggest(const FsOps* fs, const char* dir, char* name, size_t namesz);
// 5.4.0: creates the folder <name> in dir, never over an existing entry. 0 with the path in made, or -errno.
int make_folder_named(const FsOps* fs, const char* dir, const char* name, char* made, size_t madesz, char* err,
                      size_t errsz);
// 5.4.0: renames src (path_deletable, not a .ucpart) to <name> in its folder, never over an existing entry; on USB the
// drive is flushed after. 0 with the new path in out, or -errno.
int rename_entry(const FsOps* fs, const char* src, const char* name, char* out, size_t outsz, char* err, size_t errsz);
// 5.4.0: moves srcs into dst_dir on the same volume by renaming (no copy); every source is checked first, nothing is
// overwritten. 0 with *moved = n, or -errno with *moved = how many moved before the error.
int move_within(const FsOps* fs, const char* const* srcs, int n, const char* dst_dir, int* moved, char* err,
                size_t errsz);
