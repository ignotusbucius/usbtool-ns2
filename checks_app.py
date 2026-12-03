#!/usr/bin/env python3
"""usbcopy app checks (`make check`, after usbfs2rw/checks.py). The app may write only where its path policy allows,
and may open no filesystem but the SD card (and usbfs2rw's USB volumes).

  check A1  linked ELF: no NAND/BIS, save data, content/system storage, ncm, set:sys/cal, nifm, spl, bpc, SMC, fsldr,
            lr, romfs, device operator, format, socket/bsd/nxlink/sfdnsres/ssl (no network at all), no libounce usbHs*
            code; the only fs openers / mounts linked are fsOpenSdCardFileSystem, fsdevMountDevice, fsdevMountSdmc.
  check A2  per-object imports pinned for main.o, fsops.o, copy.o, paths.o, ui.o, font.o: copy.o, paths.o and (5.0.0)
            the UI renderer ui.o + font.o are pure (no file, no libnx call); only fsops.o calls the POSIX mutators
            (mkdir unlink rmdir rename open); main.o's file writes are the log (fopen, mkdir of its folder) only.
  check A3  source: main.c's only "sdmc:" strings are the log folder / file and the SD root, one fopen (the log, "a"),
            two mkdir (the log folders), no other file call (5.0.0: one read-only statvfs of the volume root, for the
            free-space bar, path_allowed-gated); every user-file write goes through copy.c's copy_run / delete_tree /
            make_folder on g_console_fs; (5.4.0) plus make_folder_named and rename_entry, each called once.
  check A4  source: fsops.c gates each op on paths.c first (mutators: path_writable; reads: path_allowed), exactly one
            POSIX call per op, open() only O_RDONLY or O_WRONLY|O_CREAT|O_EXCL; copy.c calls each FsOps path op only
            inside its one g_* gate (path_allowed / path_writable); paths.c's prefixes (sdmc:/, ums0..7:/) and its
            protected folders (sdmc:/Nintendo, sdmc:/kaihen, sdmc:/switch/usbtool + the old sdmc:/switch/usbcopy) are pinned.
  check A5  machine code of fsops.o: every mkdir / unlink / rmdir / rename / open call is unreachable without the
            path_writable (open for reading: path_allowed) call and from its false edge.
  check A6  the verify-before-rename rule in copy.c: the rename to the final name follows the sha256 + size compare.
            (5.4.0) The one other g_rename is rename_entry's (a user rename): path_deletable first, never from or to a
            .ucpart name, never over an existing entry.
  check A7  move (v4): a source file is deleted (drop_source) only when copy_file reported made = 1 (set only after the
            verified rename, or after an existing destination file compared equal by size + sha256); the deletion is
            path_deletable-gated (never a protected path or a parent of one), needs the source drive usable, resolves a
            rename twin first and goes through g_unlink; a source folder is removed only when empty; move_plan walks
            every source entry with path_deletable before anything is copied; ZL is the move button, confirmed with A;
            (5.0.0) the delete confirm needs Y, and a tap outside a card is B (cancel).
Usage: python3 -I checks_app.py <PREFIX> <BUILD> [--usb-stage-timing]
"""
import os
import re
import subprocess
import sys

PREFIX, BUILD = sys.argv[1], sys.argv[2]
if sys.argv[3:] not in ([], ['--usb-stage-timing']):
    sys.exit('usage: checks_app.py PREFIX BUILD [--usb-stage-timing]')
USB_STAGE_TIMING = bool(sys.argv[3:])
ELF = f'{BUILD}/usbtool.elf'    # 5.2.0: TARGET usbtool (was usbcopy)


def fail(n, msg):
    print(f'check {n} FAILED: {msg}')
    sys.exit(1)


def run(args):
    return subprocess.run(args, check=True, capture_output=True, text=True).stdout


def code_lines(path):
    return [l for l in open(path).read().split('\n') if not re.match(r'^\s*//', l)]


def count(lines, s):
    return sum(l.count(s) for l in lines)


def body(lines, defline, n):
    idx = [i for i, l in enumerate(lines) if l == defline]
    if len(idx) != 1:
        fail(n, f'definition line not found exactly once: {defline!r}')
    i, out = idx[0] + 1, []
    while lines[i] != '}':
        out.append(lines[i])
        i += 1
    return out


def undefined(obj):
    return sorted({l.split()[-1] for l in run([PREFIX + 'nm', '-u', obj]).split('\n') if l.strip()})


# ---------------------------------------------------------------- objdump parsing (as usbfs2rw/checks.py)
def functions(dis):
    out, cur = {}, None
    for line in dis.split('\n'):
        m = re.match(r'^[0-9a-f]+ <([^>]+)>:$', line)
        if m:
            cur = m.group(1)
            out[cur] = []
            continue
        if cur is None:
            continue
        m = re.match(r'^\s+([0-9a-f]+):\t[0-9a-f]+ \t(\S+)\t?(.*)$', line)
        if m:
            out[cur].append({'a': int(m.group(1), 16), 'mn': m.group(2), 'ops': m.group(3).split('//')[0].strip(),
                             'rel': None})
            continue
        m = re.match(r'^\s+[0-9a-f]+: (R_AARCH64_\S+)\s+(\S+)$', line)
        if m and out[cur]:
            out[cur][-1]['rel'] = (m.group(1), m.group(2))
    return out


def ops(i):
    return [x.strip() for x in re.split(r',(?![^\[]*\])', i['ops'])] if i['ops'] else []


def callee(i):
    if i['rel'] and i['rel'][0] in ('R_AARCH64_CALL26', 'R_AARCH64_JUMP26'):
        return re.sub(r'^\.text\.', '', i['rel'][1])
    return None


def cfg(ins):
    by = {i['a']: k for k, i in enumerate(ins)}
    succ = []
    for k, i in enumerate(ins):
        nxt = [k + 1] if k + 1 < len(ins) else []
        mn = i['mn']
        m = re.search(r'\b([0-9a-f]+) <', i['ops'])
        tgt = by.get(int(m.group(1), 16)) if m else None
        if mn == 'ret' or (mn == 'b' and i['rel']):
            succ.append([])
        elif mn == 'b':
            succ.append([tgt])
        elif mn.startswith('b.') or mn in ('cbz', 'cbnz', 'tbz', 'tbnz'):
            succ.append([tgt] + nxt)
        elif mn in ('br', 'blr'):
            succ.append(None)
        else:
            succ.append(nxt)
    return succ


def reach(succ, start, cut=()):
    seen, todo = set(), [start]
    while todo:
        k = todo.pop()
        if k is None or k in seen or k in cut:
            continue
        seen.add(k)
        todo.extend(succ[k])
    return seen


NOWRITE = ('str', 'strb', 'strh', 'stp', 'stur', 'sturb', 'sturh', 'cmp', 'cmn', 'tst', 'nop', 'prfm')


def guard_edges(ins, succ, g, polarity, n, name):
    """The (true, false) successor of the branch that tests the result of the call at index g. The result is tracked
    through plain register moves; any call, unconditional branch or overwrite before the test fails the check.
    polarity 'bool': true = nonzero (bit 0); 'zero': true = 0 (BOT_OK)."""
    regs = {'0'}
    k = g + 1
    while k < len(ins):
        i, o = ins[k], ops(ins[k])
        mn = i['mn']
        num = lambda r: re.sub(r'^[wx]', '', r)
        if mn in ('cbz', 'cbnz', 'tbz', 'tbnz') and num(o[0]) in regs:
            if mn in ('tbz', 'tbnz') and o[1] != '#0':
                fail(n, f'{name}: guard result tested on bit {o[1]}, not bit 0')
            tgt, nxt = succ[k][0], k + 1
            zero_edge, nonzero_edge = (tgt, nxt) if mn in ('cbz', 'tbz') else (nxt, tgt)
            return (nonzero_edge, zero_edge) if polarity == 'bool' else (zero_edge, nonzero_edge)
        if mn.startswith('b') or callee(i) or mn in ('ret', 'blr', 'br'):
            fail(n, f'{name}: {mn} before the guard result is tested')
        if mn in ('mov', 'uxtb', 'and') and len(o) == 2 and num(o[1]) in regs and mn != 'and':
            regs.add(num(o[0]))
        elif mn == 'and' and len(o) == 3 and num(o[1]) in regs and o[2] in ('#0x1', '#0xff'):
            regs.add(num(o[0]))
        elif o and mn not in NOWRITE and num(o[0]) in regs:
            regs.discard(num(o[0]))
            if not regs:
                fail(n, f'{name}: guard result overwritten before its test ({mn} {i["ops"]})')
        k += 1
    fail(n, f'{name}: guard result never tested')



def gated(F, fn, guard, target, n, nguards=1):
    """In function fn, every call of `target` is unreachable from the entry without passing each call of `guard`,
    and unreachable from each guard call's false edge."""
    if fn not in F:
        fail(n, f'{fn} not found in the object')
    ins = F[fn]
    succ = cfg(ins)
    if None in succ:
        fail(n, f'{fn}: indirect branch')
    ts = [k for k, i in enumerate(ins) if callee(i) == target]
    gs = [k for k, i in enumerate(ins) if callee(i) == guard]
    if len(ts) != 1 or len(gs) != nguards:
        fail(n, f'{fn}: {len(ts)} calls of {target} (want 1), {len(gs)} calls of {guard} (want {nguards})')
    for g in gs:
        t, f = guard_edges(ins, succ, g, 'bool', n, fn)
        if ts[0] in reach(succ, 0, cut={g}):
            fail(n, f'{fn}: {target} reachable without calling {guard} @0x{ins[g]["a"]:x}')
        if ts[0] in reach(succ, f):
            fail(n, f'{fn}: {target} reachable from the false edge of {guard} @0x{ins[g]["a"]:x}')
        if ts[0] not in reach(succ, t):
            fail(n, f'{fn}: {target} not reachable from the true edge (analysis broken)')
    return f'{fn}:{target}<-{guard}x{len(gs)}'


# ---------------------------------------------------------------- A1
DENIED = re.compile(r'^(fsOpenBis\w*|\w*SaveData\w*|ncm\w*|set(Initialize|Exit|GetServiceSession|Get[A-Z]\w*|Make[A-Z]\w*)'
                    r'|setsys\w*|setcal\w*|nifm\w*|spl[A-Z]\w*|bpc\w*|smc[A-Z]\w*|svcCallSecureMonitor|fsldr\w*|lr[A-Z]\w*'
                    r'|romfs\w*|fsOpenDeviceOperator|fsFormat\w*|fsOpenContentStorage\w*|fsOpenDataStorage\w*'
                    r'|fsOpenFileSystem\w*|fsOpenImageDirectory\w*|fsOpenCustomStorage\w*|fsOpenGameCard\w*|fsOpenSdCardDetect\w*'
                    r'|usb[A-Z]\w*|socket\w*|bsd[A-Z]\w*|nxlink(?!Setup$)\w*|sfdnsres\w*|ssl[A-Z]\w*|fsFsCommit)(\.\w+\.\d+)?$')
ALLOWED_OPENS = 'fsOpenSdCardFileSystem fsdevMountDevice fsdevMountSdmc'


def checkA1():
    n = 'A1'
    syms = [l.split()[-1] for l in run([PREFIX + 'nm', ELF]).split('\n') if len(l.split()) >= 2]
    bad = sorted({s for s in syms if DENIED.match(s)})
    if bad:
        fail(n, f'denied symbol linked: {bad}')
    opens = ' '.join(sorted({s for s in syms if re.match(r'^fs(Open|devMount)', s)}))
    if opens != ALLOWED_OPENS:
        fail(n, f'fs opens / mounts linked: {opens}')
    print(f'check A1: no NAND/BIS/save/content/system-storage/ncm/set/nifm/spl/bpc/SMC/fsldr/lr/romfs/format/network/'
          f'usbHs*-library symbol in usbtool.elf; fs opens + mounts linked: {opens} (the SD card only)')


# ---------------------------------------------------------------- A2
IMPORTS = {
    'paths': 'memcpy strchr strlen strncmp strrchr',
    'shatest': 'calloc free malloc strcmp',
    'copy': 'free malloc memcpy memset name_ok path_allowed path_base path_deletable path_is_root path_join path_parent '
            'path_root path_within path_writable realloc snprintf strcmp strdup strlen vsnprintf '
            # 4.1.0: the ARMv8-crypto SHA-256 of libounce (pure computation: no file, no IPC)
            'sha256ContextCreate sha256ContextGetHash sha256ContextUpdate '
            # The SD writer uses only thread/lock/condition primitives (wake is inline in libounce).
            'abort condvarWaitTimeout mutexLock mutexUnlock svcSignalProcessWideKey threadClose threadCreate threadStart threadWaitForExit',
    'fsops': 'close closedir __errno fsync mkdir open opendir path_allowed path_root path_writable read readdir rename '
             'rmdir snprintf stat statvfs strlen unlink copy_alloc_unit usbfs2_drive usbfs2_drop_cache usbfs2_first_cluster '
             'usbfs2_defer_sync usbfs2_resolve_twin usbfs2_sync usbfs2_volume usbfs2_volume_count write',
    # 5.0.0 (UI only): the console calls (consoleInit/Clear/Update/Exit, printf/putchar/puts, memmove) are gone; the
    # libounce framebuffer (framebufferCreate/MakeLinear/Begin/End/Close on nwindowGetDefault), the touch screen
    # (hidInitializeTouchScreen, hidGetTouchScreenStates: shared-memory reads), malloc (the two canvases), strchr,
    # one read-only statvfs (the free-space bar) and the ui_* renderer are new (5.1.0: + ui_fmt_dur for durations, strstr to
    # put the engine's error text in plain words)
    'main': 'appletInitialize appletLockExit appletUnlockExit appletMainLoop armGetSystemTick armTicksToNs atexit calloc '
            'copy_plan copy_run delete_plan delete_tree diagAbortWithResult fclose fflush '
            'memcpy move_plan move_run sha_selftest sha256ContextCreate sha256ContextGetHash sha256ContextUpdate '
            'fileno fopen fprintf fsdevMountSdmc fsInitialize fsync g_console_fs hidInitialize __libnx_init_cwd '
            '__libnx_init_time make_folder memset mkdir __nx_applet_type __nx_win_init padConfigureInput '
            'padGetButtons padGetButtonsDown padInitializeWithMask padUpdate path_allowed path_base path_is_root '
            'path_join path_parent path_root qsort smInitialize snprintf strcasecmp strcmp strlen '
            'svcSleepThread timeInitialize usbfs2_drive usbfs2_exit usbfs2_init usbfs2_mount usbfs2_poll '
            'usbfs2_set_verbosity usbfs2_unmount usbfs2_volume usbfs2_volume_count vsnprintf '
            'framebufferBegin framebufferClose framebufferCreate framebufferEnd framebufferMakeLinear nwindowGetDefault '
            'hidGetTouchScreenStates hidInitializeTouchScreen malloc statvfs strchr strstr '
            'ui_clear ui_dim ui_draw_card ui_draw_main ui_draw_progress ui_fmt_dur ui_fmt_size ui_hit_card ui_hit_footer ui_hit_pane '
            'ui_init ui_to_rgb565 '
            # 5.4.0: the keyboard (osk.c) and the named-folder / rename engine calls
            'folder_suggest make_folder_named osk_text path_deletable rename_entry move_within',
    # 5.4.0: the system keyboard (the swkbd library applet): no file, no fs call
    'osk': 'swkbdClose swkbdConfigMakePresetDefault swkbdConfigSetGuideText swkbdConfigSetHeaderText '
           'swkbdConfigSetInitialText swkbdConfigSetOkButtonText swkbdCreate swkbdShow',
    # 5.0.0: the renderer and the font (stb_truetype over the two embedded TTF files): memory + math only
    'ui': 'font_glyph font_init font_kern memcpy memset snprintf strchr strlen '
          'atan2f cosf sinf',    # 5.3.0: the hold ring (an arc around the key glyph)
    'font': 'calloc free malloc memcpy memset powf sqrt',
}
MUTATORS = {'mkdir', 'unlink', 'rmdir', 'rename', 'open', 'creat', 'truncate', 'ftruncate', 'remove', 'fopen', 'freopen',
            'link', 'symlink', 'chmod', 'utimes'}


def checkA2():
    n = 'A2'
    for o, want in IMPORTS.items():
        got = set(undefined(f'{BUILD}/{o}.o'))
        allowed = set(want.split())
        if USB_STAGE_TIMING and o == 'main':
            timing = {'usbfs2_timing_delta', 'usbfs2_timing_set_enabled', 'usbfs2_timing_snapshot'}
            if not timing <= got:
                fail(n, 'main.o is missing diagnostic timing imports')
            allowed |= timing
        extra = sorted(got - allowed)
        if extra:
            fail(n, f'{o}.o imports outside its allow-list: {extra}')
    for o in ('paths', 'copy', 'shatest', 'ui', 'font', 'osk'):
        if set(undefined(f'{BUILD}/{o}.o')) & (MUTATORS | {'read', 'write', 'close', 'stat', 'statvfs', 'opendir', 'fopen'}):
            fail(n, f'{o}.o calls a file function (must be pure)')
    if set(undefined(f'{BUILD}/main.o')) & MUTATORS != {'fopen', 'mkdir'}:
        fail(n, 'main.o: the only file mutators are fopen + mkdir (the log)')
    print('check A2: imports of main.o / fsops.o / copy.o / paths.o / ui.o / font.o pinned; copy.o, paths.o, ui.o and font.o '
          'pure; the POSIX mutators only in fsops.o; main.o writes only through fopen + mkdir (the log)')


# ---------------------------------------------------------------- A3
def checkA3():
    n = 'A3'
    m = code_lines('source/main.c')
    sd = [l for l in m if 'sdmc:' in l]
    if sd != ['#define LOG_DIR0 "sdmc:/switch"', '#define LOG_DIR "sdmc:/switch/usbtool"',    # 5.2.0 (was .../usbcopy)
              '#define LOG_PATH "sdmc:/switch/usbtool/usbtool.log"', '#define SD_ROOT "sdmc:/"']:
        fail(n, f'"sdmc:" strings in main.c: {sd}')
    if [l for l in m if re.search(r'"(save|bis|user|system|safe|sdcard|nand|romfs|host|prodinfo|calib)[0-9a-z]*:', l, re.I)]:
        fail(n, 'another device string in main.c')
    if sorted(set(re.findall(r'"ums[^"]*"', '\n'.join(m)))) != ['"ums0:/"']:
        fail(n, 'main.c names a USB volume other than through usbfs2 ("ums0:/" as the start folder only)')
    fo = [l.strip() for l in m if re.search(r'(?<![\w.>])fopen\(', l)]
    if fo != ['g_log = fopen(LOG_PATH, "a");']:
        fail(n, f'fopen calls in main.c: {fo}')
    mk = [l.strip() for l in m if re.search(r'(?<![\w.>])mkdir\(', l)]
    if mk != ['mkdir(LOG_DIR0, 0755);    // EEXIST is fine', 'mkdir(LOG_DIR, 0755);']:
        fail(n, f'mkdir calls in main.c: {mk}')
    sv = [l.strip() for l in m if re.search(r'(?<![\w.>])statvfs\(', l)]
    if sv != ['if (path_allowed(root) && statvfs(root, &sv) == 0)']:
        fail(n, f'statvfs calls in main.c (5.0.0: one, read-only, path_allowed-gated): {sv}')
    if any(re.search(r'(?<![\w.>])(open|unlink|rename|rmdir|remove|creat|truncate|ftruncate|freopen|fdopen|fs[A-Z]\w*|fsdevMountDevice)\(', l)
           and 'fsInitialize()' not in l and 'fsdevMountSdmc()' not in l for l in m):
        fail(n, 'main.c calls a file / fs function of its own')
    for c, k in (('copy_run(FS, src, n, t->path, progress, &g, engine_log, NULL, &res, err, sizeof(err))', 1),
                 ('delete_tree(FS, src, n, engine_log, NULL, err, sizeof(err))', 1),
                 ('move_run(FS, src, n, t->path, progress, &g, engine_log, NULL, &res, err, sizeof(err))', 1),
                 ('make_folder(FS, p->path, made, sizeof(made), err, sizeof(err))', 1),
                 ('rc = make_folder_named(FS, p->path, name, made, sizeof(made), err, sizeof(err));', 1),
                 ('const int rc = rename_entry(FS, src, name, out, sizeof(out), err, sizeof(err));', 1),
                 ('const int rc = move_within(FS, src, g_ncut, p->path, &moved, err, sizeof(err));', 1),
                 ('static const FsOps* const FS = &g_console_fs;', 1)):
        if count(m, c) != k:
            fail(n, f'main.c: {c!r} not exactly {k}x')
    if count(m, 'FS->') - count(m, 'FS->ctx') != count(m, 'FS->opendir(') + count(m, 'FS->readdir(') + count(m, 'FS->closedir(') + \
            count(m, 'FS->stat(') + count(m, 'FS->space('):
        fail(n, 'main.c uses only the read ops of the FsOps table directly (listing, stat, free space)')
    if not os.environ.get('USBCOPY_NO_SOURCE_PINS') and body(m, 'static bool loop_ok(void) {', n) != ['    if (!g_exit_req && !appletMainLoop()) g_exit_req = 1;', '    return !g_exit_req;']:
        fail(n, 'loop_ok latches the exit request')
    if os.environ.get('USBCOPY_NO_SOURCE_PINS'):
        pass
    elif count(m, 'appletMainLoop()') != 1 or count(m, 'loop_ok()') != 3 or count(m, '    while (!quit && loop_ok()) {') != 1 \
            or count(m, '        while (loop_ok()) {') != 1 or count(m, '    if (!loop_ok()) g->cancel = 1;') != 1:
        fail(n, 'appletMainLoop only inside loop_ok; ask(), progress() and the main loop use loop_ok()')
    mb = body(m, 'int main(void) {', n)
    if mb[:1] != ['    const Result lock_rc = appletLockExit();']:
        fail(n, 'main: appletLockExit is the first statement (5.0.0: before the framebuffer; 4.x: right after consoleInit)')
    rets = [i for i, l in enumerate(mb) if l.strip().startswith('return ')]
    if len(rets) != 2 or any(mb[i - 1].strip() != 'appletUnlockExit();' for i in rets) or count(m, 'appletUnlockExit();') != 2:
        fail(n, 'main: appletUnlockExit right before each return')
    init = body(m, 'void __appInit(void) {', n)
    if count(init, 'fsdevMountSdmc();') != 1 or any(re.search(r'fsOpen|fsdevMountDevice|Bis|SaveData', l) for l in init):
        fail(n, '__appInit mounts the SD card and nothing else')
    print('check A3: main.c: "sdmc:" only in the log folder/file and SD-root defines, no other device string, one fopen '
          '(log, "a"), two mkdir (log folders), no other file call; user files only via copy_run / delete_tree / '
          'make_folder / make_folder_named / rename_entry / move_within on g_console_fs; __appInit mounts only the SD card')


# ---------------------------------------------------------------- A4
FSOPS = {
    # function definition: (first statement after (void)ctx, the one POSIX call line)
    'static int f_stat_(void* ctx, const char* p, int* is_dir, uint64_t* size) {': ('    if (!path_allowed(p)) return -EPERM;', '    if (stat(p, &st)) return neg();'),
    'static int f_mkdir_(void* ctx, const char* p) {': ('    if (!path_writable(p)) return -EPERM;', '    return mkdir(p, 0755) ? neg() : 0;'),
    'static int f_unlink_(void* ctx, const char* p) {': ('    if (!path_writable(p)) return -EPERM;', '    return unlink(p) ? neg() : 0;'),
    'static int f_rmdir_(void* ctx, const char* p) {': ('    if (!path_writable(p)) return -EPERM;', '    return rmdir(p) ? neg() : 0;'),
    'static int f_rename_(void* ctx, const char* a, const char* b) {': (
        '    if (!path_writable(a) || !path_writable(b) || path_root(a) != path_root(b)) return -EPERM;', '    return rename(a, b) ? neg() : 0;'),
    'static int f_open_read_(void* ctx, const char* p, void** h) {': ('    if (!path_allowed(p)) return -EPERM;', '    const int fd = open(p, O_RDONLY);'),
    'static int f_create_excl_(void* ctx, const char* p, void** h) {': (
        '    if (!path_writable(p)) return -EPERM;', '    const int fd = open(p, O_WRONLY | O_CREAT | O_EXCL, 0644);'),
    'static int f_opendir_(void* ctx, const char* p, void** d) {': ('    if (!path_allowed(p)) return -EPERM;', '    DIR* dir = opendir(p);'),
    'static int f_space_(void* ctx, const char* p, uint64_t* free_bytes, uint32_t* cluster) {': ('    if (!path_allowed(p)) return -EPERM;', '    if (statvfs(root, &sv)) return neg();'),
    'static int f_resolve_twin_(void* ctx, const char* keep, const char* part) {': (
        '    if (!path_writable(keep) || !path_writable(part) || path_root(keep) != path_root(part)) return -EPERM;',
        '    return usbfs2_resolve_twin(keep, part) ? -EIO : 0;'),
}
GATES = {
    'static int g_stat(const FsOps* fs, const char* p, int* d, uint64_t* s) {': ['    if (!path_allowed(p)) return -EPERM;', '    return fs->stat(fs->ctx, p, d, s);'],
    'static int g_mkdir(const FsOps* fs, const char* p) {': ['    if (!path_writable(p)) return -EPERM;', '    return fs->mkdir(fs->ctx, p);'],
    'static int g_unlink(const FsOps* fs, const char* p) {': ['    if (!path_writable(p)) return -EPERM;', '    return fs->unlink(fs->ctx, p);'],
    'static int g_rmdir(const FsOps* fs, const char* p) {': ['    if (!path_writable(p)) return -EPERM;', '    return fs->rmdir(fs->ctx, p);'],
    'static int g_rename(const FsOps* fs, const char* a, const char* b) {': [
        '    if (!path_writable(a) || !path_writable(b) || path_root(a) != path_root(b)) return -EPERM;', '    return fs->rename(fs->ctx, a, b);'],
    'static int g_open_read(const FsOps* fs, const char* p, void** h) {': ['    if (!path_allowed(p)) return -EPERM;', '    return fs->open_read(fs->ctx, p, h);'],
    'static int g_create(const FsOps* fs, const char* p, void** h) {': ['    if (!path_writable(p)) return -EPERM;', '    return fs->create_excl(fs->ctx, p, h);'],
    'static int g_opendir(const FsOps* fs, const char* p, void** d) {': ['    if (!path_allowed(p)) return -EPERM;', '    return fs->opendir(fs->ctx, p, d);'],
    'static int g_space(const FsOps* fs, const char* p, uint64_t* f, uint32_t* c) {': ['    if (!path_allowed(p)) return -EPERM;', '    return fs->space(fs->ctx, p, f, c);'],
    'static int g_resolve_twin(const FsOps* fs, const char* keep, const char* part) {': [
        '    if (!path_writable(keep) || !path_writable(part) || path_root(keep) != path_root(part)) return -EPERM;',
        '    return fs->resolve_twin ? fs->resolve_twin(fs->ctx, keep, part) : -ENOSYS;'],
}


def checkA4():
    n = 'A4'
    if os.environ.get('USBCOPY_NO_SOURCE_PINS'):    # mutants.sh @obj: the machine-code check A5 alone must kill
        print('check A4: skipped (USBCOPY_NO_SOURCE_PINS)')
        return
    f = code_lines('source/fsops.c')
    for d, (gate, call) in FSOPS.items():
        b = body(f, d, n)
        if b[:2] != ['    (void)ctx;', gate] or b.count(call) != 1:
            fail(n, f'fsops {d.split("(")[0].split()[-1]}: must start with {gate.strip()!r} and call {call.strip()!r} once')
    for fn, k in (('mkdir(', 1), ('unlink(', 1), ('rmdir(', 1), ('rename(', 1), ('open(', 2), ('opendir(', 1),
                  ('statvfs(', 1)):
        c = sum(len(re.findall(r'(?<![\w.>])' + re.escape(fn), l)) for l in f)
        if c != k:
            fail(n, f'fsops.c: {fn} called {c}x (want {k})')
    if any(re.search(r'(?<![\w.>])(fopen|creat|truncate|ftruncate|remove|freopen|link|symlink|chmod|fs[A-Z]\w*)\(', l) for l in f):
        fail(n, 'fsops.c: another file / fs call')
    c = code_lines('source/copy.c')
    for d, want in GATES.items():
        if body(c, d, n) != want:
            fail(n, f'copy.c gate {d.split("(")[0].split()[-1]} body')
    for op in ('stat', 'mkdir', 'unlink', 'rmdir', 'rename', 'open_read', 'create_excl', 'opendir', 'space', 'resolve_twin'):
        if count(c, f'fs->{op}(') != 1:
            fail(n, f'copy.c: fs->{op}( outside its gate')
    for op in ('stat', 'mkdir', 'unlink', 'rmdir', 'rename', 'open_read', 'create_excl', 'opendir', 'space'):
        if count(c, f'r->fs->{op}(') or count(c, f'c->fs->{op}('):
            fail(n, f'copy.c: a direct {op} call')
    p = code_lines('source/paths.c')
    pj = ' '.join(l.strip() for l in p)
    if pj.count('static const char* const kProtected[] = {"sdmc:/Nintendo", "sdmc:/kaihen", "sdmc:/hbmenu.nro", "sdmc:/switch/ounceshell.nro", '
                # 5.2.0: + this app's new name (usbtool) next to the old one (usbcopy, still protected)
                '"sdmc:/switch/ounceshell", "sdmc:/switch/ftpd-allow.nro", "sdmc:/switch/usbtool.nro", "sdmc:/switch/usbtool", '
                '"sdmc:/switch/usbcopy.nro", "sdmc:/switch/usbcopy"};') != 1:
        fail(n, 'paths.c: the protected SD paths')
    if body(c, 'uint32_t copy_alloc_unit(int root, uint64_t unit) {', n) != [
            '    if (root == ROOT_SD) return 0x20000u;', '    return unit && unit <= 0x2000000u ? (uint32_t)unit : 0x8000u;']:
        fail(n, 'copy.c copy_alloc_unit: 0x20000 on the SD card (fsdev reports 1)')
    if count(f, '    *cluster = copy_alloc_unit(path_root(p), unit);    // SD: 0x20000 (fsdev reports a unit of 1)') != 1:
        fail(n, 'fsops.c f_space_ must use copy_alloc_unit')
    cf = body(c, 'static int copy_file(RunCtx* r, const char* src, const char* dst, uint64_t size, int* made) {', n)
    k = [i for i, l in enumerate(cf) if '        rc = g_unlink(r->fs, part);' == l]
    if len(k) != 1 or '        if (!parts_known(part)) {    // not ours (or from an earlier session): never deleted, the file is skipped' not in cf[:k[0]]:
        fail(n, 'copy_file deletes a stale .ucpart only when this session created it')
    dt = body(c, 'int delete_tree(const FsOps* fs, const char* const* paths, int n, CopyLogFn log, void* lctx, char* err, size_t errsz) {', n)
    if dt[:3] != ['    DelCtx p = {.fs = fs, .err = err, .errsz = errsz};',
                  '    const int rc = del_all(&p, paths, n);    // the whole walk first: a protected entry anywhere -> nothing is deleted',
                  '    if (rc) return rc;']:
        fail(n, 'delete_tree walks everything (no removal) before deleting anything')
    if body(p, 'static size_t prefix_len(const char* p) {', n) != [
            '    if (!p) return 0;', '    if (!strncmp(p, "sdmc:/", 6)) return 6;',
            "    if (!strncmp(p, \"ums\", 3) && p[3] >= '0' && p[3] <= '7' && p[4] == ':' && p[5] == '/') return 6;",
            '    return 0;']:
        fail(n, 'paths.c: prefixes are exactly sdmc:/ and ums0..7:/')
    if body(p, 'int path_writable(const char* p) {', n) != [
            '    if (!path_allowed(p) || path_is_root(p)) return 0;',
            '    if (path_root(p) == ROOT_SD && has_short_alias(p)) return 0;',
            '    for (size_t i = 0; i < sizeof(kProtected) / sizeof(kProtected[0]); i++)',
            '        if (within_nocase(kProtected[i], p)) return 0;', '    return 1;']:
        fail(n, 'paths.c: path_writable')
    pa = body(p, 'int path_allowed(const char* p) {', n)
    for l in ('        if (len == 0 || len > NAME_LIMIT) return 0;    // empty component ("//", trailing \'/\') or too long',
              "        if ((len == 1 && s[0] == '.') || (len == 2 && s[0] == '.' && s[1] == '.')) return 0;",
              "            if (c < 0x20 || c == 0x7f || c == ':' || c == '\\\\') return 0;"):
        if pa.count(l) != 1:
            fail(n, f'paths.c path_allowed: {l.strip()!r}')
    print('check A4: fsops.c: every op starts with its paths.c gate (mutators path_writable, reads path_allowed) and makes '
          'one POSIX call; open() only O_RDONLY or O_WRONLY|O_CREAT|O_EXCL; copy.c: each FsOps path op only inside its '
          'gate; paths.c: prefixes sdmc:/ + ums0..7:/, no ""/"."/".." components, protected sdmc:/Nintendo, '
          'sdmc:/kaihen, sdmc:/switch/usbtool, sdmc:/switch/usbcopy')


# ---------------------------------------------------------------- A5
def checkA5():
    n = 'A5'
    F = functions(run([PREFIX + 'objdump', '-dr', f'{BUILD}/fsops.o']))
    proven = [gated(F, 'f_resolve_twin_', 'path_writable', 'usbfs2_resolve_twin', n, 2),
              gated(F, 'f_mkdir_', 'path_writable', 'mkdir', n), gated(F, 'f_unlink_', 'path_writable', 'unlink', n),
              gated(F, 'f_rmdir_', 'path_writable', 'rmdir', n), gated(F, 'f_rename_', 'path_writable', 'rename', n, 2),
              gated(F, 'f_create_excl_', 'path_writable', 'open', n), gated(F, 'f_open_read_', 'path_allowed', 'open', n),
              gated(F, 'f_opendir_', 'path_allowed', 'opendir', n), gated(F, 'f_stat_', 'path_allowed', 'stat', n)]
    calls = sorted({callee(i) for f, ins in F.items() for i in ins if callee(i) in MUTATORS | {'stat', 'opendir'}})
    if calls != ['mkdir', 'open', 'opendir', 'rename', 'rmdir', 'stat', 'unlink']:
        fail(n, f'fsops.o file calls: {calls}')
    owners = sorted(f for f, ins in F.items() for i in ins if callee(i) in MUTATORS)
    if owners != ['f_create_excl_', 'f_mkdir_', 'f_open_read_', 'f_rename_', 'f_rmdir_', 'f_unlink_']:
        fail(n, f'functions calling a mutator: {owners}')
    print(f'check A5: fsops.o machine code: every file call unreachable without its paths.c gate and from the gate\'s '
          f'false edge ({", ".join(p.split(":")[0] for p in proven)}); f_rename_ passes both path_writable calls')


# ---------------------------------------------------------------- A6
def checkA6():
    n = 'A6'
    c = code_lines('source/copy.c')
    def ordered(defline, *wanted):
        lines = body(c, defline, n)
        at = -1
        for s in wanted:
            if lines.count(s) != 1 or lines.index(s) <= at:
                fail(n, f'{defline.split("(")[0]}: missing, duplicate or out-of-order {s.strip()!r}')
            at = lines.index(s)
        return lines

    stage_call = '    rc = copy_stage(r, src, part, size, &hs, &created);'
    cf = ordered('static int copy_file(RunCtx* r, const char* src, const char* dst, uint64_t size, int* made) {',
            '    if ((size_t)snprintf(part, sizeof(part), "%s%s", dst, COPY_PART_SUFFIX) >= sizeof(part) || !path_writable(part))',
            stage_call, '        if (created) drop_part(r, part);',
            '    if (r->fs->drop_cache) r->fs->drop_cache(r->fs->ctx, part);',
            '    const int queued = r->pr.skip_pending && r->pr.skip_allowed && !r->move;',
            '        rc = hash_file(r, part, got, &vsize);',
            '    const int skipped = rc == COPY_SKIP_CHECK && r->pr.skip_allowed && !r->move;',
            '    if (!skipped && (rc || vsize != size || strcmp(want, got))) {',
            '        if (rc || part_is_dir || part_size != size) {',
            '    rc = g_stat(r->fs, dst, &d_is_dir, &d_size);',
            '    if (rc != -ENOENT) {',
            '    if (r->progress && r->progress(r->pctx, &r->pr)) {',
            '    rc = g_rename(r->fs, part, dst);',
            '    *made = !skipped; // moves may act only on a positively verified copy')
    call_at = cf.index(stage_call)
    if cf[call_at + 1:call_at + 6] != ['    if (rc) {', '        if (created) drop_part(r, part);',
                                      '        if (rc == COPY_STOP) r->res->cancelled = 1;', '        return rc;', '    }']:
        fail(n, 'a failed stage must return without publication and remove only its own partial')
    stage = ordered('static int copy_stage(RunCtx* r, const char* src, const char* part, uint64_t size, Sha256* hash, int* created) {',
                    '    *created = 0;',
                    '    if (size >= COPY_SD_READER_MIN && path_root(src) == ROOT_SD && dst_root >= 0 && dst_root <= 7) {',
                    '        if (extra && worker_start(&a.io, reader_main, &a)) {',
                    '            const int rc = copy_stage_sd_reader(r, &a, part, size, hash, extra, created, start);',
                    '            free(extra);', '            return rc;',
                    '    if (rc) return msg(r->err, r->errsz, "cannot open %s: %s", src, estr(rc)), rc;',
                    '    const int threaded = spare && writer_start(&w, r->fs, part);',
                    '        rc = w.open_rc;',
                    '        rc = g_create(r->fs, part, &out);',
                    '    if (rc) {', '    } else {', '        *created = 1;', '        r->pr.skip_allowed = !r->move;',
                    '        if (pending) {', '            writer_wait(&w, r, start, &cancelled);',
                    '            writer_submit(&w, data, (size_t)n);',
                    '        const Chunk c = write_chunk(r->fs, out, data, (size_t)n, &since_sync);',
                    '    const int crc_in = r->fs->close(r->fs->ctx, in);',
                    '    if (!rc && !cancelled && r->pr.file_done != size) {',
                    '    if (!rc && !cancelled && crc_in) {',
                    '        writer_finish(&w, r, start, !rc && !cancelled, &cancelled);', '        crc_out = w.close_rc;',
                    '    if (*created) crc_out = close_stage(r->fs, out, !rc && !cancelled, &r->res->ns_commit);',
                    '    free(spare);', '    if (!rc && !cancelled && crc_out) {', '    return cancelled ? COPY_STOP : rc;')
    if count(stage, 'return ') != 3:
        fail(n, 'copy_stage must not return while it owns a handle or worker')
    reader_stage = ordered('static int copy_stage_sd_reader(RunCtx* r, SdReader* a, const char* part, uint64_t size, Sha256* hash,',
            '    int rc = a->open_rc;', '    if (!rc && !cancelled) {',
            '            rc = g_create(r->fs, part, &out);',
            '            if (rc) msg(r->err, r->errsz, "cannot create %s: %s", part, estr(rc));',
            '            else {', '                *created = 1;', '                r->pr.skip_allowed = !r->move;',
            '        const long long n = reader_reap(a, r, start, &cancelled);',
            '        if (n < 0 || n > COPY_CHUNK) {',
            '        if ((uint64_t)n > remaining || (!n && remaining)) {',
            '        const Chunk c = write_chunk(r->fs, out, data, (size_t)n, &since_sync);',
            '    if (pending) (void)reader_reap(a, r, start, &cancelled);',
            '    worker_finish(&a->io, r, start, &cancelled);',
            '    if (!rc && !cancelled && a->close_rc) {', '        rc = a->close_rc;',
            '    if (*created) {',
            '        const int crc_out = close_stage(r->fs, out, !rc && !cancelled, &r->res->ns_commit);',
            '    return rc ? rc : (cancelled ? COPY_STOP : 0);')
    if count(reader_stage, 'return ') != 1:
        fail(n, 'reverse stage must drain, join, and close before returning')
    ordered('static void reader_main(void* arg) {',
            '    const int open_rc = g_open_read(a->fs, a->src, &in);', '    a->open_rc = open_rc;',
            '        if (w->finish) break;',
            '        a->n = a->fs->read(a->fs->ctx, in, data, COPY_CHUNK);',
            '        a->close_rc = a->fs->close(a->fs->ctx, in);')
    ordered('static void writer_main(void* arg) {',
            '    const int open_rc = g_create(w->fs, w->part, &out);', '    w->open_rc = open_rc;',
            '        if (w->io.finish) break;',
            '        const Chunk c = write_chunk(w->fs, out, data, size, &since_sync);',
            '    if (!open_rc) w->close_rc = close_stage(w->fs, out, sync, &w->close_ns);')
    ordered('static void writer_finish(SdWriter* w, RunCtx* r, uint64_t start, int sync, int* cancelled) {',
            '    worker_finish(&w->io, r, start, cancelled);')
    ordered('static void worker_finish(SdWorker* w, RunCtx* r, uint64_t start, int* cancelled) {',
            '    worker_wait(w, r, start, cancelled);',
            '    if (R_FAILED(threadWaitForExit(&w->thread)) || R_FAILED(threadClose(&w->thread))) abort();',
            '    if (pthread_join(w->thread, NULL)) abort();',
            '    copy_poll(r, start, cancelled);    // also catch Stop if the final close beat the first timed wait')
    ordered('static int close_stage(const FsOps* fs, void* out, int sync, uint64_t* ns_commit) {',
            '    const int frc = sync ? fs->fsync(fs->ctx, out) : 0;',
            '    const int crc = fs->close(fs->ctx, out);', '    return frc ? frc : crc;')
    ordered('static void copy_poll(RunCtx* r, uint64_t start, int* cancelled) {',
            '    if (action == COPY_SKIP_CHECK && r->pr.skip_allowed && !r->move) r->pr.skip_pending = 1;',
            '    else if (action) *cancelled = 1;')
    if count(c, 'g_rename(') != 4 or count(c, 'g_create(') != 4:
        fail(n, 'one final rename + rename_entry\'s + move_within\'s; one stage-create site per mutually exclusive branch')
    mw = ordered('int move_within(const FsOps* fs, const char* const* srcs, int n, const char* dst_dir, int* moved, char* err,',
                 '        if (!path_deletable(s)) return msg(err, errsz, "%s is protected", s), -EPERM;',
                 '        if (is_part_name(s)) return msg(err, errsz, "%s is a half-finished copy (delete it instead)", path_base(s)), -EPERM;',
                 '        if (path_root(s) != path_root(dst_dir)) return msg(err, errsz, "%s is on another drive", s), -EXDEV;',
                 '        if (path_within(s, dst_dir)) return msg(err, errsz, "%s can\'t go inside itself (folder into itself)", path_base(s)), -EINVAL;',
                 '        if (!path_writable(dst)) return msg(err, errsz, "%s is protected", dst), -EPERM;',
                 '        if (rc == 0) return msg(err, errsz, "%s already exists as %s", path_base(s), is_dir ? "a folder" : "a file"), -EEXIST;',
                 '        rc = g_rename(fs, srcs[i], dst);')
    if count(mw, 'g_rename(') != 1:
        fail(n, 'move_within: one g_rename, after every source passed its checks')
    ren = ordered('int rename_entry(const FsOps* fs, const char* src, const char* name, char* out, size_t outsz, char* err, size_t errsz) {',
                  '    if (!path_deletable(src)) return msg(err, errsz, "%s is protected", src), -EPERM;',
                  '    if (is_part_name(src)) return msg(err, errsz, "%s is a half-finished copy (delete it instead)", path_base(src)), -EPERM;',
                  '    if (!name_ok(name) || is_part_name(name)) return msg(err, errsz, "\\"%s\\": name not valid on FAT/exFAT", name), -EINVAL;',
                  '    if (!path_writable(dst)) return msg(err, errsz, "%s is protected", dst), -EPERM;',
                  '        const int s = g_stat(fs, dst, &is_dir, &sz);',
                  '        if (s != -ENOENT) return msg(err, errsz, "cannot check %s: %s", dst, estr(s)), s;',
                  '    rc = g_rename(fs, src, dst);')
    if ren[0] != '    if (!path_deletable(src)) return msg(err, errsz, "%s is protected", src), -EPERM;' or count(ren, 'g_rename(') != 1:
        fail(n, 'rename_entry: path_deletable first, one g_rename after the name and existence checks')
    print('check A6: exclusive .ucpart with serial I/O or joined SD worker; only verified data or '
          'Copy-only opt-in with a size check can reach the final rename; rename_entry: path_deletable, no .ucpart, '
          'no existing entry before its one g_rename; move_within: every source checked before its renames')


# ---------------------------------------------------------------- A7
def checkA7():
    n = 'A7'
    if os.environ.get('USBCOPY_NO_SOURCE_PINS'):    # mutants.sh @host: the host tests must kill move mutants alone
        print('check A7: skipped (USBCOPY_NO_SOURCE_PINS)')
        return
    c = code_lines('source/copy.c')
    re_ = body(c, 'static int run_entry(RunCtx* r, const char* src, const char* dst, int depth) {', n)
    blk = ['    if (!is_dir) {', '        int made = 0;', '        rc = copy_file(r, src, dst, size, &made);',
           '        if (rc || !r->move) return rc;', '        if (!made) {', '            r->res->src_kept++;',
           '            logf_(r, "kept at the source (not copied by this move): %s", src);', '            return 0;',
           '        }', '        if (r->deferred) return pend_add(r, src);    // deleted after this folder\'s flush',
           '        return drop_source(r, src, dst);', '    }']
    if not any(re_[i:i + len(blk)] == blk for i in range(len(re_))):
        fail(n, 'run_entry: a source file is deleted only when copy_file returned 0 with made = 1')
    if re_[-5:] != ['    names_free(&l);', '    if (rc) return pend_drop_from(r, from), rc;    // an error: the waiting sources of this folder stay',
                    '    if (r->deferred && (rc = commit(r, from))) return rc;    // the folder\'s one flush (move: then its sources)',
                    '    if (!r->move) return 0;', '    return drop_source_dir(r, src);']:
        fail(n, 'run_entry: a source folder is considered for removal only after all its entries moved without error')
    cf = body(c, 'static int copy_file(RunCtx* r, const char* src, const char* dst, uint64_t size, int* made) {', n)
    made_lines = ('*made = 1;', '*made = !skipped; // moves may act only on a positively verified copy')
    if cf[0] != '    *made = 0;' or count(cf, '*made =') != 3:
        fail(n, 'copy_file: made starts 0 and has exactly two success assignments')
    k = [i for i, l in enumerate(cf) if l.strip() in made_lines]
    if len(k) != 2 or cf[k[0]].strip() != made_lines[0] or cf[k[1]].strip() != made_lines[1]:
        fail(n, 'copy_file: only verified publication or verified existing files may authorize source removal')
    ren = cf.index('    rc = g_rename(r->fs, part, dst);')
    if not (k[1] > ren and cf[k[1] - 1] == '    r->pr.files_done++;'):
        fail(n, 'copy_file: made = 1 after the verified rename')
    if cf[k[0] - 1] != '            if (same) {' or '            if ((rc = same_content(r, src, dst, size, &same))) return rc;' not in cf[:k[0]]:
        fail(n, 'copy_file: the other made = 1 only when same_content found equal bytes')
    sc = body(c, 'static int same_content(RunCtx* r, const char* src, const char* dst, uint64_t size, int* same) {', n)
    if sc[-1] != '    return 0;' or sc[-2] != '    *same = na == size && nb == size && !strcmp(a, b);':
        fail(n, 'same_content: equal only with both sizes = the source size and equal sha256')
    ds = body(c, 'static int drop_source(RunCtx* r, const char* src, const char* dst) {', n)
    if not ds[0].startswith('    if (!path_deletable(src)) return ') or ds[1] != '    int rc = r->fs->drive_ok(r->fs->ctx, src);':
        fail(n, 'drop_source: path_deletable first, then the source drive check')
    fl = '    rc = r->fs->flush ? r->fs->flush(r->fs->ctx, dst) : -EOPNOTSUPP;'
    if ds.count(fl) != 1 or '        return 0;' not in ds[ds.index(fl):ds.index(fl) + 9]:
        fail(n, 'drop_source: the destination flush (no flush -> source kept) before anything is deleted')
    if ds[-1] != '    return drop_verified(r, src);' or count(ds, 'g_unlink(') != 0:
        fail(n, 'drop_source: the flush, THEN drop_verified (no deletion of its own)')
    dv = body(c, 'static int drop_verified(RunCtx* r, const char* src) {', n)
    if not dv[0].startswith('    if (!path_deletable(src)) return ') or dv[1] != '    int rc = r->fs->drive_ok(r->fs->ctx, src);':
        fail(n, 'drop_verified: path_deletable first, then the source drive check')
    order = [dv.index('    if (twin_shares(r->fs, src, keep, tw, sizeof(keep))) {'), dv.index('    if ((rc = g_unlink(r->fs, src)))')]
    if order != sorted(order) or count(dv, 'g_unlink(') != 1:
        fail(n, 'drop_verified: a rename twin resolved before the one g_unlink')
    cm = body(c, 'static int commit(RunCtx* r, int from) {', n)
    ia = cm.index('    int rc = r->fs->flush ? r->fs->flush(r->fs->ctx, r->dst_root) : -EOPNOTSUPP;')
    idv = cm.index('    for (int i = from; i < r->npend && rc == 0; i++) rc = drop_verified(r, r->pend[i]);')
    if not ia < idv or cm[idv - 1] != '    }' or '    if (rc) {' not in cm[ia:idv] or '    if (rc == -EOPNOTSUPP) {    // the drive cannot confirm: every waiting source stays' not in cm[ia:idv]:
        fail(n, 'commit: one flush; the waiting sources deleted only when it returned 0 (kept on EOPNOTSUPP and on failure)')
    if count(c, 'drop_verified(') != 4:
        fail(n, 'drop_verified only from drop_source and commit')
    dd = body(c, 'static int drop_source_dir(RunCtx* r, const char* src) {', n)
    for l in ('    const int empty = l.n == 0;', '    if (!empty) {', '    if (!path_deletable(src)) return msg(r->err, r->errsz, "%s is protected: not removed", src), -EPERM;',
              '    if ((rc = g_rmdir(r->fs, src))) return msg(r->err, r->errsz, "cannot remove the emptied folder %s: %s", src, estr(rc)), rc;'):
        if dd.count(l) != 1:
            fail(n, f'drop_source_dir: {l.strip()!r}')
    if [i for i, l in enumerate(dd) if 'g_rmdir' in l][0] < dd.index('    if (!empty) {'):
        fail(n, 'drop_source_dir: rmdir only after the emptiness check')
    if count(c, 'drop_source(r, src, dst)') != 1 or count(c, 'drop_source(') != 2 or count(c, 'drop_source_dir(') != 2 or count(c, 'g_rmdir(') != 3:
        fail(n, 'drop_source / drop_source_dir / g_rmdir use counts')
    mpl = [i for i, l in enumerate(c) if l.startswith('int move_plan(')]
    if len(mpl) != 1 or c[mpl[0] + 2] != '    int rc = copy_plan(fs, srcs, nsrc, dst_dir, plan, err, errsz);'             or '        if ((rc = move_check(fs, srcs[i], 0, err, errsz))) return rc;' not in c[mpl[0]:mpl[0] + 12]:
        fail(n, 'move_plan: copy_plan, then move_check of every source')
    mc = body(c, 'static int move_check(const FsOps* fs, const char* p, int depth, char* err, size_t errsz) {', n)
    if not mc[4].startswith('    if (!path_deletable(p)) return ') or '        rc = move_check(fs, s2, depth + 1, err, errsz);' not in mc:
        fail(n, 'move_check: path_deletable on every entry of the walk')
    rj = [l for l in c if 'move ? move_plan(' in l]
    if len(rj) != 1:
        fail(n, 'run_job: move_plan (not copy_plan) for a move')
    p = code_lines('source/paths.c')
    if p.count('int path_deletable(const char* p) { return path_writable(p) && !path_holds_protected(p); }') != 1:
        fail(n, 'paths.c path_deletable')
    if body(p, 'int path_holds_protected(const char* p) {', n) != [
            '    if (!path_allowed(p) || path_is_root(p)) return 1;',
            '    for (size_t i = 0; i < sizeof(kProtected) / sizeof(kProtected[0]); i++)',
            '        if (strlen(kProtected[i]) > strlen(p) && within_nocase(p, kProtected[i])) return 1;', '    return 0;']:
        fail(n, 'paths.c path_holds_protected')
    m = code_lines('source/main.c')
    if count(m, '        else if (act & HidNpadButton_ZL) g_ncut ? do_put_menu(&pad) : do_transfer(&pad, 1);') != 1 or             count(m, '        else if (act & HidNpadButton_X) do_transfer(&pad, 0);') != 1:
        fail(n, 'main.c: X = copy, ZL = move')
    dt = body(m, 'static void do_transfer(PadState* pad, int move) {', n)
    # 5.4.0: the answer is kept; Y (another folder on this drive) only starts picking a folder and returns
    aq = [i for i, l in enumerate(dt) if l == '    const u64 ans = ask(pad, &card);']
    ca = [i for i, l in enumerate(dt) if l == '    if (!(ans & HidNpadButton_A)) {']
    ra = [i for i, l in enumerate(dt) if 'move_run(' in l or 'copy_run(' in l]
    if count(m, 'ask(pad, &card)') != 2 or len(aq) != 1 or len(ca) != 1 or ca[0] != aq[0] + 6 \
            or dt[aq[0] + 1:aq[0] + 6] != ['    if (here_ok && (ans & HidNpadButton_Y)) {', '        say("%s", "");', '        do_cut();',
                                           '        return;', '    }'] \
            or dt[ca[0] + 1:ca[0] + 3] != ['        note("%s cancelled", what);', '        return;'] \
            or not ra or min(ra) < ca[0]:
        fail(n, 'main.c: the copy / move confirm needs A (5.0.0: the card), before copy_run / move_run')
    dd = body(m, 'static void do_delete(PadState* pad) {', n)
    cy = [i for i, l in enumerate(dd) if l == '    if (!(ask(pad, &card) & HidNpadButton_Y)) {']
    rd = [i for i, l in enumerate(dd) if 'delete_tree(' in l]
    if len(cy) != 1 or dd[cy[0] + 1:cy[0] + 3] != ['        note("delete cancelled");', '        return;'] or len(rd) != 1 or rd[0] < cy[0]:
        fail(n, 'main.c: the delete confirm needs Y, before delete_tree')
    ak = body(m, 'static u64 ask(PadState* pad, const UiCard* card) {', n)
    # 5.4.0: D-pad moves the highlight, A presses it, B backs out, a tap presses a button; nothing else answers.
    # 5.3.0 (kept): a hold card returns its action (hb = btn[0]) only from the completed-hold block, after HOLD_NS of
    # A held while btn[0] is highlighted (at_hold) from a press that began after the card opened (armed), or a finger.
    if count(ak, 'padGetButtonsDown(pad)') != 1 or count(ak, '                if (h == UINT64_MAX) return HidNpadButton_B;    // a tap outside the card: back') != 1:
        fail(n, 'ask(): the buttons pressed, or a tap: a card button = its bit, outside the card = B')
    rets = [l.strip() for l in ak if 'return ' in l]
    hold = ['        const u64 hb = card->hold ? card->btn[0].bit : 0;    // the action to hold (0: no hold on this card)',
            '        int armed = !(padGetButtons(pad) & HidNpadButton_A);',
            '            const int at_hold = hb && fo == 0;',
            '                if (!(held & HidNpadButton_A)) armed = 1;',
            '                const int finger = tt.down && tt.armed && !toff && ui_hit_card(tt.x, tt.y) == hb;',
            '                const int pressing = (at_hold && armed && (held & HidNpadButton_A)) || finger;',
            '                    f = f0 + armTicksToNs(now - hold_at) / (double)HOLD_NS;',
            '                if (f >= 1) {    // the hold completed: the ring closes, a check on the glyph, then the action']
    fi = [i for i, l in enumerate(ak) if l == hold[-1]]
    if any(count(ak, l) != 1 for l in hold) or rets != [
            'if (h == UINT64_MAX) return HidNpadButton_B;    // a tap outside the card: back',
            'if (h && h != hb) return h;                     // a tapped button (the action of a hold card is held)',
            'if (b & HidNpadButton_B) return HidNpadButton_B;    // B: back, at once',
            'if (k.nbtn == 0) return HidNpadButton_A;',
            'if (k.btn[fo].bit != hb) return k.btn[fo].bit;', 'return hb;', 'return 0;'] \
            or count(ak, '            if (!at_hold && (b & HidNpadButton_A)) {') != 1 \
            or len(fi) != 1 or ak[fi[0] + 4] != '                    return hb;' \
            or count(m, '#define HOLD_NS 2000000000ULL      // 5.3.0: a confirm card\'s action button must be held this long') != 1:
        fail(n, 'ask(): a hold card returns its action button only after a full 2.0 s hold of A on it, begun after '
                'the card opened (5.3.0 / 5.4.0)')
    if count(m, 'UiCard card = {.kind = move ? UI_CARD_MOVE : UI_CARD_COPY, .title = ct, .nline = 0, .nbtn = here_ok ? 3 : 2, .hold = 1};') != 1 \
            or count(m, '    card.btn[0] = (UiButton){HidNpadButton_A, move ? (no_flush ? "Copy only" : "Move") : "Copy", UI_G_A, NULL, 0};') != 1 \
            or count(m, '        card.btn[1] = (UiButton){HidNpadButton_Y, s->usb ? "Another USB folder" : "Another microSD folder", UI_G_Y, NULL, 0},') != 1 \
            or count(m, 'UiCard card = {.kind = UI_CARD_DELETE, .title = ct, .nline = 2, .nbtn = 2, .hold = 1};') != 1 \
            or count(m, '.hold = 1') != 2 or count(m, 'card.btn[0] = (UiButton){HidNpadButton_Y, "Delete", UI_G_Y, NULL, 0};') != 1 \
            or count(m, '    card.focus = 1;    // 5.4.0: the highlight starts on "Keep it": move right to Delete, then hold A') != 1:
        fail(n, 'the copy / move and delete cards are hold cards; the delete card opens on "Keep it" (5.3.0 / 5.4.0)')
    print('check A7: move: a source file deleted only after copy_file set made (verified rename, or an equal existing '
          'file), path_deletable + drive check + twin resolve + one g_unlink; a source folder removed only when empty, '
          'after all its entries; move_plan walks every source entry with path_deletable first; ZL = move, A confirms; '
          'the delete confirm needs Y; a tap outside a card = B; (5.3.0) copy / move / delete need a full 2.0 s hold of '
          'their button, begun after the card opened')


# ---------------------------------------------------------------- A8
def checkA8():
    n = 'A8'
    m = code_lines('source/main.c')
    mb = body(m, 'int main(void) {', n)
    st = [i for i, l in enumerate(mb) if l == '        const int hw = sha_selftest(&kShaHw), sw = sha_selftest(&kShaSw);']
    loop = [i for i, l in enumerate(mb) if l == '    while (!quit && loop_ok()) {']
    if len(st) != 1 or len(loop) != 1 or st[0] > loop[0] or mb[st[0] + 1] != '        g_sha_bad = hw != 0 || sw != 0;':
        fail(n, 'main: both SHA-256 self-tests run (and set g_sha_bad) before the main loop')
    if count(m, 'static int g_sha_bad = 1;') != 1 or count(m, 'g_sha_bad = ') != 2:
        fail(n, 'g_sha_bad starts 1 (no test = no copy) and is set only by the self-test')
    dt = body(m, 'static void do_transfer(PadState* pad, int move) {', n)
    if dt[3:7] != ['    if (g_sha_bad) {', '        note("%s refused: hash self-test failed: copying disabled", what);',
                   '        return;', '    }']:
        fail(n, 'do_transfer refuses copy and move first thing when the self-test failed')
    # 5.0.1: no picture (framebuffer failed) -> copy, move and delete refused before any plan / card / engine call
    nf = ['    if (!g_fb_ok) {', None, '        return;', '    }']
    dd = body(m, 'static void do_delete(PadState* pad) {', n)
    if os.environ.get('USBCOPY_NO_SOURCE_PINS'):
        pass
    elif [l if i != 1 else None for i, l in enumerate(dt[7:11])] != nf or not dt[8].startswith('        note("%s refused: no picture') \
            or [l if i != 1 else None for i, l in enumerate(dd[1:5])] != nf or not dd[2].startswith('        note("delete refused: no picture') \
            or count(m, 'if (!g_fb_ok) {') != 4 or count(m, 'g_fb_ok = ') != 2:
        fail(n, 'do_transfer / do_delete refuse first thing when there is no picture (5.0.1)')
    nm = body(m, 'static void do_name_menu(PadState* pad) {', n)    # 5.4.0: the new folder / rename card too
    if not os.environ.get('USBCOPY_NO_SOURCE_PINS') and ([l if i != 1 else None for i, l in enumerate(nm[1:5])] != nf
                                                         or not nm[2].startswith('        note("new folder / rename refused: no picture')):
        fail(n, 'do_name_menu refuses first thing when there is no picture (5.4.0)')
    pm = body(m, 'static void do_put_menu(PadState* pad) {', n)    # 5.4.0: the put-here card (ZL while moving)
    if not os.environ.get('USBCOPY_NO_SOURCE_PINS') and ([l if i != 1 else None for i, l in enumerate(pm[1:5])] != nf
                                                         or not pm[2].startswith('        note("put here refused: no picture')):
        fail(n, 'do_put_menu refuses first thing when there is no picture (5.4.0)')
    mb = body(m, 'int main(void) {', n)
    ti = [i for i, l in enumerate(mb) if l == '    hidInitializeTouchScreen();']
    lb = body(m, 'static void log_line(const char* line) {', n)
    if len(ti) != 1 or mb[ti[0] - 1] != '    log_line("touch: hidInitializeTouchScreen");' or \
            lb[-2:] != ['    fflush(g_log);', '    fsync(fileno(g_log));']:
        fail(n, 'main: the touch init is preceded by its log line, flushed + fsynced (log_line) (5.0.1)')
    if count(m, 'copy_run(') != 1 or count(m, 'move_run(') != 1 or count(m, 'do_transfer(') != 3:
        fail(n, 'copy_run / move_run only from do_transfer')
    t = code_lines('source/shatest.c') if not os.environ.get('USBCOPY_NO_SOURCE_PINS') else []
    for l in (() if not t else ('    if (!one(m, ctx, (const uint8_t*)"", 0, whole, kEmpty)) bad = 1;', '    return bad;',
              'static const char kPattern[] = "ca6073392ee71dbd1a2d356c3caa233f8f828ae17f8f8ba8570ee3491be128ab";',
              '    static const size_t pieces[] = {1, 63, 64, 65, 4096, 0};')):
        if t.count(l) != 1:
            fail(n, f'shatest.c: {l.strip()!r}')
    print('check A8: the SHA-256 self-test (hw + sw, 4 fixed vectors incl. a 1 MiB pattern in 1/63/64/65/4096-byte pieces) '
          'runs in main() before the main loop; g_sha_bad starts 1 and only the self-test clears it; do_transfer refuses '
          'copy and move first thing when it failed; copy_run / move_run only from do_transfer; (5.0.1) with no picture '
          'copy / move / delete (5.4.0: and the new folder / rename card) are refused first thing; the touch init follows its flushed + fsynced log line')


def main():
    checkA1()
    checkA2()
    checkA3()
    checkA4()
    checkA5()
    checkA6()
    checkA7()
    checkA8()


main()
