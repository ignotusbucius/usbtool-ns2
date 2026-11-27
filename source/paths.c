// usbcopy paths: the path policy (see paths.h). Pure.
#include <string.h>
#include "paths.h"

// The protected SD paths: nothing inside them (or the path itself) is ever created, written, renamed or deleted.
//   sdmc:/Nintendo                 the console's own SD data (installed content, save data on SD)
//   sdmc:/kaihen                   the kaiHEN loader (plugins, ftpd allowlist)
//   sdmc:/hbmenu.nro               the homebrew menu kaiHEN starts: without it no homebrew launches
//   sdmc:/switch/ounceshell.nro    OunceShell (FTP): optional file manager
//   sdmc:/switch/ounceshell        its folder, if any
//   sdmc:/switch/ftpd-allow.nro    the FTP allowlist editor
//   sdmc:/switch/usbtool.nro       this app (5.2.0: USB Tool)
//   sdmc:/switch/usbtool           this app's log
//   sdmc:/switch/usbcopy.nro       this app before 5.2.0 (USB Copy), if a copy is left there
//   sdmc:/switch/usbcopy           its log
static const char* const kProtected[] = {"sdmc:/Nintendo", "sdmc:/kaihen", "sdmc:/hbmenu.nro", "sdmc:/switch/ounceshell.nro",
                                         "sdmc:/switch/ounceshell", "sdmc:/switch/ftpd-allow.nro", "sdmc:/switch/usbtool.nro",
                                         "sdmc:/switch/usbtool", "sdmc:/switch/usbcopy.nro", "sdmc:/switch/usbcopy"};

static int lower(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }

// Length of the device prefix including its '/' ("sdmc:/" 6, "umsN:/" 6), 0 when there is none.
static size_t prefix_len(const char* p) {
    if (!p) return 0;
    if (!strncmp(p, "sdmc:/", 6)) return 6;
    if (!strncmp(p, "ums", 3) && p[3] >= '0' && p[3] <= '7' && p[4] == ':' && p[5] == '/') return 6;
    return 0;
}

int path_root(const char* p) {
    if (!prefix_len(p)) return ROOT_NONE;
    return p[0] == 's' ? ROOT_SD : p[3] - '0';
}

int path_allowed(const char* p) {
    const size_t k = prefix_len(p);
    if (!k) return 0;
    const size_t n = strlen(p);
    if (n >= PATH_LIMIT) return 0;
    if (n == k) return 1;    // the root
    const char* s = p + k;
    for (;;) {
        const char* e = strchr(s, '/');
        const size_t len = e ? (size_t)(e - s) : strlen(s);
        if (len == 0 || len > NAME_LIMIT) return 0;    // empty component ("//", trailing '/') or too long
        if ((len == 1 && s[0] == '.') || (len == 2 && s[0] == '.' && s[1] == '.')) return 0;
        for (size_t i = 0; i < len; i++) {
            const unsigned char c = (unsigned char)s[i];
            if (c < 0x20 || c == 0x7f || c == ':' || c == '\\') return 0;
        }
        if (!e) return 1;
        s = e + 1;
    }
}

int path_is_root(const char* p) {
    const size_t k = prefix_len(p);
    return k && p[k] == 0;
}

static int within_nocase(const char* outer, const char* inner) {
    size_t i = 0;
    for (; outer[i]; i++)
        if (lower((unsigned char)outer[i]) != lower((unsigned char)inner[i])) return 0;
    return inner[i] == 0 || inner[i] == '/';
}

// 1 when a component of p looks like a FAT 8.3 short-name alias ("NINTEN~1", "USBCOP~1.NRO": 1..6 characters other
// than '.' and '~', then '~' and a digit), which on a FAT SD card can name a protected long name.
static int has_short_alias(const char* p) {
    for (const char* s = p + prefix_len(p); *s;) {
        size_t k = 0;
        while (s[k] && s[k] != '/' && s[k] != '.' && s[k] != '~') k++;
        if (k >= 1 && k <= 6 && s[k] == '~' && s[k + 1] >= '0' && s[k + 1] <= '9') return 1;
        const char* e = strchr(s, '/');
        if (!e) break;
        s = e + 1;
    }
    return 0;
}

int path_writable(const char* p) {
    if (!path_allowed(p) || path_is_root(p)) return 0;
    if (path_root(p) == ROOT_SD && has_short_alias(p)) return 0;
    for (size_t i = 0; i < sizeof(kProtected) / sizeof(kProtected[0]); i++)
        if (within_nocase(kProtected[i], p)) return 0;
    return 1;
}

// 1 when a protected path lies strictly inside p ("sdmc:/switch" holds "sdmc:/switch/usbcopy.nro"), compared without
// case; a root holds everything on it.
int path_holds_protected(const char* p) {
    if (!path_allowed(p) || path_is_root(p)) return 1;
    for (size_t i = 0; i < sizeof(kProtected) / sizeof(kProtected[0]); i++)
        if (strlen(kProtected[i]) > strlen(p) && within_nocase(p, kProtected[i])) return 1;
    return 0;
}

int path_deletable(const char* p) { return path_writable(p) && !path_holds_protected(p); }

int path_within(const char* outer, const char* inner) {
    const size_t n = strlen(outer);
    if (strncmp(outer, inner, n)) return 0;
    if (inner[n] == 0) return 1;
    return outer[n - 1] == '/' || inner[n] == '/';    // a root "x:/" contains everything on it
}

int path_join(char* out, size_t n, const char* dir, const char* name) {
    if (!out || n == 0) return -1;
    out[0] = 0;
    if (!path_allowed(dir) || !name || !name[0] || strchr(name, '/')) return -1;
    const size_t a = strlen(dir), b = strlen(name);
    const int slash = dir[a - 1] != '/';
    if (a + (size_t)slash + b + 1 > n) return -1;
    memcpy(out, dir, a);
    if (slash) out[a] = '/';
    memcpy(out + a + (size_t)slash, name, b + 1);
    if (!path_allowed(out)) {
        out[0] = 0;
        return -1;
    }
    return 0;
}

int path_parent(char* out, size_t n, const char* p) {
    if (!out || n == 0 || !path_allowed(p)) return -1;
    const size_t k = prefix_len(p), len = strlen(p);
    if (len + 1 > n) return -1;
    memcpy(out, p, len + 1);
    if (len == k) return 0;    // the root's parent is the root
    char* slash = strrchr(out, '/');
    if ((size_t)(slash - out) < k) slash = out + k - 1;
    slash[(size_t)(slash - out) == k - 1 ? 1 : 0] = 0;
    return 0;
}

const char* path_base(const char* p) {
    const size_t k = prefix_len(p);
    if (!k || !p[k]) return p + strlen(p);
    const char* s = strrchr(p, '/');
    return s + 1;
}

int name_ok(const char* name) {
    if (!name) return 0;
    const size_t n = strlen(name);
    if (n == 0 || n > NAME_LIMIT || !strcmp(name, ".") || !strcmp(name, "..")) return 0;
    if (name[n - 1] == ' ' || name[n - 1] == '.') return 0;
    for (size_t i = 0; i < n; i++) {
        const unsigned char c = (unsigned char)name[i];
        if (c < 0x20 || c == 0x7f || strchr("\"*/:<>?\\|", c)) return 0;
    }
    return 1;
}
