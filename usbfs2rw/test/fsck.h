// usbfs2rw host tests: run the build machine's own filesystem checkers (dosfstools fsck.vfat, exfatprogs fsck.exfat:
// implementations independent of FatFs) on one partition of a test image. The partition is copied (sparse) into a
// scratch file first, so the image itself is never touched by a checker.
//   fsck_part(): 0 = clean (fsck exit 0); 1 = only "benign after a cut" findings (lost / unreferenced clusters, free
//   cluster count, a file whose cluster chain is longer than its size (the partial file), FAT copies differing); 3 = also
//   the directory entry of the file in flight torn by the cut (FAT: an orphaned long-name part; exFAT: an entry set
//   whose checksum / second sector did not land, or a rename's old + new entry on the same clusters): the callers then
//   require the checker's repair to give a clean volume with every other file byte-exact; 2 = anything else; -1 = the
//   checker is missing or could not run. `out` gets the checker's output.
#pragma once
#include <errno.h>
#include <fcntl.h>
#include <regex.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

// Copy blocks [start, start + count) of img into dst (zero chunks skipped: the copy stays sparse). 0 = ok.
static int part_extract(const char* img, uint64_t start, uint64_t count, uint32_t block, const char* dst) {
    int in = open(img, O_RDONLY), out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (in < 0 || out < 0) {
        if (in >= 0) close(in);
        if (out >= 0) close(out);
        return -1;
    }
    const uint64_t total = count * block;
    int rc = ftruncate(out, (off_t)total);
    static uint8_t buf[1 << 16], zero[1 << 16];
    for (uint64_t off = 0; rc == 0 && off < total; off += sizeof(buf)) {
        const size_t n = total - off < sizeof(buf) ? (size_t)(total - off) : sizeof(buf);
        if (pread(in, buf, n, (off_t)(start * block + off)) != (ssize_t)n) rc = -1;
        else if (memcmp(buf, zero, n) && pwrite(out, buf, n, (off_t)off) != (ssize_t)n) rc = -1;
    }
    close(in);
    close(out);
    return rc;
}

// Lines a checker prints that are not findings, and the findings a device cut mid-write left in the cut tests (and
// nothing broader): lost chains, the FSINFO free count, the partial file's chain longer than its size, FAT copies
// differing (cut between FAT 1 and FAT 2).
static const char* const kFsckInfo[] = {
    "^fsck\\.fat [0-9]", "^exfatprogs version", "^Leaving filesystem unchanged\\.$",
    "^[^ ].*: [0-9]+ files, [0-9]+/[0-9]+ clusters$", "^ *$", "^/.*[^:]$", "^  Using first FAT\\.$",
    "^  Auto-correcting\\.$"};
static const char* const kFsckBenign[] = {
    "^Reclaimed [0-9]+ unused clusters? \\([0-9]+ bytes\\)( in [0-9]+ chains?)?\\.$",
    "^Free cluster summary wrong \\([0-9]+ vs\\. really [0-9]+\\)$",
    "^  File size is [0-9]+ bytes, cluster chain length is > [0-9]+ bytes\\.$",
    "^  Truncating file to [0-9]+ bytes\\.$",
    "^FATs differ but appear to be intact\\.$",
};

static const char* const kFsckTorn[] = {
    "^Orphaned long file name part \".*\"$", "^  Auto-deleting\\.$",
    "^ERROR: .*: the checksum 0x[0-9a-f]+ of a file is wrong, expected: 0x[0-9a-f]+ at 0x[0-9a-f]+\\. Delete \\(y/N\\)\\? n$",
    "^ERROR: .*: unknown entry type 0x[0-9a-f]+ at 0x[0-9a-f]+\\. Delete \\(y/N\\)\\? n$",
    "^ERROR: .*: cluster is already allocated for the other file\\. truncated to 0 bytes at 0x[0-9a-f]+\\. Truncate \\(y/N\\)\\? n$",
    "^[^ ].*: corrupted\\. directories [0-9]+, files [0-9]+$", "^[^ ].*: files corrupted [0-9]+, files fixed 0$",
    // FAT: the rename twin ("<name>.ucpart  and" / "<name>" / "share clusters.")
    "^  share clusters\\.$", "^  Truncating second to 0 bytes\\.$",
    "^  File size is [0-9]+ bytes, cluster chain length is 0 bytes\\.$",
};

static int fsck_line_matches(const char* line, const char* const* pats, size_t n) {
    for (size_t i = 0; i < n; i++) {
        regex_t re;
        if (regcomp(&re, pats[i], REG_EXTENDED | REG_NOSUB)) continue;
        const int m = regexec(&re, line, 0, NULL, 0) == 0;
        regfree(&re);
        if (m) return 1;
    }
    return 0;
}

// Run "<tool> <args> <file>"; output (stdout + stderr) into out. Returns the exit status, or -1.
static int fsck_exec(const char* cmd, char* out, size_t outsz) {
    FILE* p = popen(cmd, "r");
    if (!p) return -1;
    size_t n = 0;
    out[0] = 0;
    char line[512];
    while (fgets(line, sizeof(line), p)) {
        const size_t k = strlen(line);
        if (n + k + 1 < outsz) memcpy(out + n, line, k + 1), n += k;
    }
    const int st = pclose(p);
    if (st == -1 || !WIFEXITED(st)) return -1;
    return WEXITSTATUS(st);
}

// Classify a non-clean output: 1 when every line is information or a benign finding, 3 when some are a torn in-flight
// entry (and the rest benign / information), else 2.
static int fsck_classify(const char* out) {
    const char* s = out;
    int benign = 0, torn = 0;
    while (*s) {
        const char* e = strchr(s, '\n');
        const size_t k = e ? (size_t)(e - s) : strlen(s);
        char line[512];
        snprintf(line, sizeof(line), "%.*s", (int)(k < sizeof(line) - 1 ? k : sizeof(line) - 1), s);
        if (fsck_line_matches(line, kFsckBenign, sizeof(kFsckBenign) / sizeof(kFsckBenign[0]))) benign++;
        else if (fsck_line_matches(line, kFsckTorn, sizeof(kFsckTorn) / sizeof(kFsckTorn[0]))) torn++;
        else if (!fsck_line_matches(line, kFsckInfo, sizeof(kFsckInfo) / sizeof(kFsckInfo[0]))) return 2;
        s += k + (e ? 1 : 0);
    }
    return torn ? 3 : benign ? 1 : 2;
}

static int g_fsck_runs, g_fsck_clean;

// `scratch` is a file name the partition is copied to. repair: run the checker's automatic repair on the copy
// (fsck.vfat -a / fsck.exfat -y) and then a second -n pass, whose result is returned.
static int fsck_part(const char* img, uint64_t start, uint64_t count, uint32_t block, int exfat, int repair,
                     const char* scratch, char* out, size_t outsz) {
    out[0] = 0;
    if (part_extract(img, start, count, block, scratch)) return -1;
    char cmd[2600];
    const char* tool = exfat ? "fsck.exfat" : "fsck.vfat";
    if (repair) {
        snprintf(cmd, sizeof(cmd), "%s %s '%s' 2>&1", tool, exfat ? "-y" : "-a -w", scratch);
        (void)fsck_exec(cmd, out, outsz);
    }
    snprintf(cmd, sizeof(cmd), "%s -n '%s' 2>&1", tool, scratch);
    const int rc = fsck_exec(cmd, out, outsz);
    g_fsck_runs++;
    if (rc < 0 || rc == 127 || rc == 126 || rc >= 8) return -1;
    if (rc == 0) {
        g_fsck_clean++;
        return 0;
    }
    return fsck_classify(out);
}
