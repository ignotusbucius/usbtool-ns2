// usbcopy paths: the path policy, pure (no libnx; host-tested). Every path usbcopy touches is "sdmc:/..." (the SD card,
// libounce fsdev over fsOpenSdCardFileSystem) or "umsN:/..." (N = 0..7, a USB volume of usbfs2rw). Nothing else is
// ever opened: the console's NAND / BIS / save / system filesystems have no name here and no code path.
#pragma once
#include <stddef.h>

#define PATH_LIMIT 768     // bytes incl. the device prefix (fsdev FS_MAX_PATH is 0x301; usbfs2rw VFS_PATH_MAX 1024)
#define NAME_LIMIT 255     // bytes of one name (FAT/exFAT long names)

enum { ROOT_NONE = -1, ROOT_SD = 100 };    // path_root(): ROOT_SD, 0..7 = umsN, ROOT_NONE

// ROOT_SD for "sdmc:/...", N for "umsN:/..." (N 0..7), ROOT_NONE otherwise.
int path_root(const char* p);
// 1 when p is an allowed path: "sdmc:/" or "umsN:/" followed by '/'-separated names, each 1..NAME_LIMIT bytes, no
// "." / ".." component, no empty component (no "//", no trailing '/' except the root itself), no ':' or '\\' or
// control character after the prefix, shorter than PATH_LIMIT.
int path_allowed(const char* p);
// 1 when usbcopy may create / write / rename / delete p: path_allowed, not a root, and not a protected SD path or inside
// one (paths.c kProtected: sdmc:/Nintendo, sdmc:/kaihen, sdmc:/hbmenu.nro, OunceShell, the FTP allowlist editor, this
// app and its log), compared without case.
int path_writable(const char* p);
// 1 when p is a root ("sdmc:/" or "umsN:/").
int path_is_root(const char* p);
// 1 when a protected path (path_writable's list) lies strictly inside p, or p is a root or not allowed.
int path_holds_protected(const char* p);
// 1 when a move may delete p at its source: path_writable(p) and p holds no protected path (never a protected path or a
// parent of one).
int path_deletable(const char* p);
// 1 when `inner` is `outer` or inside it ("ums0:/a" contains "ums0:/a/b", not "ums0:/ab").
int path_within(const char* outer, const char* inner);
// dir + "/" + name into out (no double '/' after a root). 0, or -1 when the result is not path_allowed.
int path_join(char* out, size_t n, const char* dir, const char* name);
// The parent directory of p into out (the root stays the root). 0 or -1.
int path_parent(char* out, size_t n, const char* p);
// The last component of p (a pointer into p; "" for a root).
const char* path_base(const char* p);
// 1 when `name` can be created on FAT / exFAT (and the SD card): 1..NAME_LIMIT bytes, none of  " * / : < > ? \ |
// or a control character, not "." / "..", not ending in ' ' or '.'.
int name_ok(const char* name);
