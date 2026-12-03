#!/usr/bin/env python3
"""usbfs2rw static checks (homebrew/usbcopy `make check`; the host tests run separately, `make host-check`). = usbfs2's
checks.py (v1b) with every read-only pin replaced by its read-write rule; the protocol checks (3-6, 11) are unchanged.

  check 1   linked ELF (the usbcopy NRO): deny-list (NAND/BIS, save data, ncm, set*, nifm, spl, bpc, SMC, fsldr, device
            operator, format, any libounce usbHs/usbDs/usbComms code, FatFs format / partition / label / chmod / utime /
            expand / forward / chdir); fs opens = SD only.
  check 2   per-object call allow-lists: every external symbol each object of libusbfs2rw uses is pinned, so a new call
            (fopen, svc*, AddDevice, f_mkfs, ...) in any layer fails; pure layers call no libnx at all.
  check 3   the one service: "usb:hs" is the only service-name string, smGetService is called once (usbhs2.c), the
            name immediate 0x73683a627375 appears exactly once in usbhs2.o.
  check 4   the mass-storage filter: .rodata.kOpenIn in usbhs2.o = the 0x28 bytes of usbhs2probe v4 / usbbotprobe.
  check 5   domain form only (as usbfs2): every send unreachable without its noipa guard's true edge, one request form.
  check 6   BindBuffer once per endpoint (as usbfs2), memory guard pinned; OUT data 0x5000 (4.3.0: data-out region +0,
            CBW page +0x4000), IN 0x5000.
  check 7   SCSI allow-list {00,03,12,25,28,2A,35}: bytes in bot.c and bot.o, read only by bot_check_cbw; WRITE(10) the
            only data-out command (direction rule, byte 1 / group / control 0, len == count x block <= 0x1000, 4.3.0:
            or exactly 0x4000 as one 4-URB OUT batch, ep_cmd2_batch_out4; the library is built without BOT_NO_WRITE16);
            SYNCHRONIZE CACHE(10) all-zero CDB; 5 fixed CDB templates; the OUT send (ep_cmd2_batch_out) is unreachable
            unless bot_check_cbw returned BOT_OK on the CBW bytes, and carries either those 31 bytes or the data-out
            phase of exactly the length that CBW announces, only while armed by it; the OUT buffer is written only by
            the CBW copy, the data-out copy and the zero fill.
  check 8   FatFs read-write but bounded: ffconf.h pins (no mkfs / expand / chmod / label / forward / strfunc / trim /
            multi-partition; FF_FS_LOCK 16), sources = PROVENANCE sha256, ff.o defines exactly the pinned function set,
            disk_write defined only by diskio.o.
  check 9   front ends: vfs_open's flag rules; devoptab wires write ops to vfs.c, link/symlink/chmod/fchmod/utimes ->
            ENOTSUP.
  check 10  partition bounds: diskio range-checks every read and write against the mounted partition before blk.c, a
            failed write latches (RES_WRPRT / STA_PROTECT), no TRIM; blk.c drops cache lines before a write.
  check 11  teardown order (as usbfs2); unmount = devices removed, files synced + closed, ONE SYNCHRONIZE CACHE, then the
            interface; the client session stays open across unmount.
  check 12  v4 hot-swap (HOTPLUG.md): at most USBHS2_MAX_ATTACHES (32) interfaces per process, at least
            USBHS2_ATTACH_GAP_MS (1000) between attempts, never the interface id released last, a bind only on an
            endpoint object opened in the current attach (and once), a new attach refused while an old object is open;
            the state event latched for blk and re-attach separately; the idle probe; the re-attach / detach / poll path
            never closes the client or root session (source, and the machine-code call graph of usbhs2.o).
Usage: python3 -I checks.py <PREFIX> <BUILD> <ELF>
"""
import hashlib
import re
import subprocess
import sys

if len(sys.argv) not in (4, 5) or sys.argv[4:] not in ([], ['--stage-timing']):
    sys.exit(f'usage: {sys.argv[0]} PREFIX BUILD ELF [--stage-timing]')
PREFIX, BUILD, ELF = sys.argv[1:4]
STAGE_TIMING = sys.argv[4:] == ['--stage-timing']
NOIPA = 'static __attribute__((noipa)) '
import os
SRCPIN = 'USBFS2_NO_SOURCE_PINS' not in os.environ


def fail(n, msg):
    print(f'check {n} FAILED: {msg}')
    sys.exit(1)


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


def at(lines, s, n, where=''):
    idx = [i for i, l in enumerate(lines) if l == s]
    if len(idx) != 1:
        fail(n, f'{where}line not present exactly once ({len(idx)}): {s!r}')
    return idx[0]


def run(args):
    return subprocess.run(args, check=True, capture_output=True, text=True).stdout


SRC = {k: code_lines(f'source/{k}') for k in ('usbhs2.c', 'bot.c', 'bot.h', 'blk.c', 'vfs.c', 'devoptab.c',
                                              'usbfs2.c', 'diskio.c', 'ffconf.h', 'part.c', 'mountset.c')}
U = SRC['usbhs2.c']
ALL_SRC = [l for k in SRC for l in SRC[k]] + code_lines('include/usbfs2.h')

LIB = ['bot', 'blk', 'part', 'mountset', 'vfs', 'diskio', 'ffsystem', 'ulog', 'usbhs2', 'devoptab', 'usbfs2', 'ff',
       'ffunicode']


# ---------------------------------------------------------------- objdump parsing (as usbbotprobe's checks.py)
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


def dominated(F, fn, guard, polarity, n, nsends):
    ins = F[fn]
    succ = cfg(ins)
    if None in succ:
        fail(n, f'{fn}: indirect branch')
    sends = [k for k, i in enumerate(ins) if callee(i) == 'svcSendSyncRequest']
    gs = [k for k, i in enumerate(ins) if callee(i) == guard]
    if len(sends) != nsends or len(gs) != 1:
        fail(n, f'{fn}: {len(sends)} sends (want {nsends}), {len(gs)} calls of {guard} (want 1)')
    t, f = guard_edges(ins, succ, gs[0], polarity, n, fn)
    for s in sends:
        if s in reach(succ, 0, cut={gs[0]}):
            fail(n, f'{fn}: send @0x{ins[s]["a"]:x} reachable without calling {guard}')
        if s in reach(succ, f):
            fail(n, f'{fn}: send @0x{ins[s]["a"]:x} reachable from the false edge of {guard}')
        if s not in reach(succ, t):
            fail(n, f'{fn}: send not reachable from the true edge of {guard} (analysis broken)')
    return f'{fn}:{guard}'


def one_form(ins, fn, n):
    """libounce's serviceDispatch picks the domain or the non-domain request form on Service.object_id (Service +8;
    Ep.s is at +16, so +24 through an Ep pointer). Every conditional branch on a value loaded from [x, #8] or [x, #24]
    that can still reach a send must be a refusal (one of its edges cannot reach a send): then the compiled request
    is the domain form only."""
    succ = cfg(ins)
    sends = {k for k, i in enumerate(ins) if callee(i) == 'svcSendSyncRequest'}
    reach_send = {k for k in range(len(ins)) if reach(succ, k) & sends}
    tested = 0
    for k, i in enumerate(ins):
        if i['mn'] not in ('cbz', 'cbnz') or k not in reach_send:
            continue
        r = re.sub(r'^[wx]', '', ops(i)[0])
        src = None
        for j in range(k - 1, max(-1, k - 12), -1):
            o = ops(ins[j])
            if o and re.sub(r'^[wx]', '', o[0]) == r and ins[j]['mn'] not in NOWRITE:
                src = ins[j]
                break
        if src and src['mn'] == 'ldr' and re.match(r'^\[x\d+, #(8|24)\]$', ops(src)[1] if len(ops(src)) > 1 else ''):
            tested += 1
            if all(t is not None and t in reach_send for t in succ[k]):
                fail(n, f'{fn}: object_id branch @0x{i["a"]:x} leads to a send on both edges (non-domain form compiled)')
    if tested == 0:
        fail(n, f'{fn}: no object_id refusal test found before the send (analysis broken?)')


def sfci(ins):
    """Number of "SFCI" request magics materialised (mov #0x4653; movk #0x4943, lsl #16) in one function."""
    low = {ops(i)[0] for i in ins if i['mn'] == 'mov' and len(ops(i)) == 2 and ops(i)[1] == '#0x4653'}
    return sum(1 for i in ins if i['mn'] == 'movk' and ops(i)[0] in low and ops(i)[1:] == ['#0x4943', 'lsl #16'])


def section_hex(obj, name):
    out = BUILD + '/section.bin'
    run([PREFIX + 'objcopy', '-O', 'binary', '--only-section=' + name, obj, out])
    return open(out, 'rb').read().hex()


def syms(path, kinds=None):
    out = []
    for l in run([PREFIX + 'nm', path]).split('\n'):
        p = l.split()
        if len(p) >= 2 and (kinds is None or p[-2] in kinds):
            out.append(p[-1])
    return out


def undefined(obj):
    return sorted({l.split()[-1] for l in run([PREFIX + 'nm', '-u', obj]).split('\n') if l.strip()})


# ---------------------------------------------------------------- check 1
DENIED = re.compile(r'^(fsOpenBis\w*|\w*SaveData\w*|ncm\w*|set(Initialize|Exit|GetServiceSession|Get[A-Z]\w*|Make[A-Z]\w*)'
                    r'|setsys\w*|setcal\w*|nifm\w*|spl[A-Z]\w*|bpc\w*|smc[A-Z]\w*|svcCallSecureMonitor|fsldr\w*'
                    r'|fsOpenDeviceOperator|fsFormat\w*|fsOpenContentStorage\w*|fsOpenDataStorage\w*|fsOpenFileSystem\w*'
                    r'|usb[A-Z]\w*'
                    r'|f_(chmod|utime|setlabel|getlabel|mkfs|fdisk|expand|putc|puts|printf|forward|chdir|chdrive|getcwd'
                    r'|setcp|findfirst|findnext)|create_partition|disk_ioctl_trim)(\.\w+\.\d+)?$')
ALLOWED_OPENS = 'fsOpenSdCardFileSystem fsdevMountDevice fsdevMountSdmc'


def check1():
    n = 1
    allsyms = syms(ELF)
    bad = sorted({s for s in allsyms if DENIED.match(s)})
    if bad:
        fail(n, f'denied symbol linked: {bad}')
    opens = ' '.join(sorted({l.split()[2] for l in run([PREFIX + 'nm', ELF]).split('\n')
                             if len(l.split()) == 3 and l.split()[1] in 'TtWw' and re.match(r'^fs(Open|devMount)', l.split()[2])}))
    if opens != ALLOWED_OPENS:
        fail(n, f'fs opens: {opens}')
    for o in LIB:
        bad = sorted({s for s in syms(f'{BUILD}/{o}.o') if DENIED.match(s)})
        if bad:
            fail(n, f'{o}.o: denied symbol {bad}')
    print(f'check 1: no NAND/save/ncm/set/nifm/spl/bpc/SMC/fsldr/format/usbHs*-library or FatFs format/partition/label/'
          f'chmod/utime/expand symbol in the ELF or any library object; fs opens linked: {opens} (the SD card only)')


# ---------------------------------------------------------------- check 2
CALLS = {
    'bot': 'memcpy memset',
    'blk': 'bot_build_cbw bot_build_read10 bot_build_write10 bot_cb_inquiry bot_cb_read_capacity10 bot_cb_request_sense '
           'bot_cb_sync_cache10 bot_cb_test_unit_ready bot_check_csw bot_parse_capacity10 bot_reason bot_sense_fields '
           'bot_sense_retryable memcpy memset ulog',
    'part': 'memcpy ulog',
    'mountset': 'blk_read memset part_fs_name part_guid_str part_probe_fs part_scan part_scheme_name ulog vfs_fs_name '
                'vfs_info vfs_mount vfs_unmount',
    'vfs': 'diskio_attach diskio_detach f_close f_closedir f_getfree f_lseek f_mkdir f_mount f_open f_opendir f_read strcmp '
           'f_readdir f_rename f_stat f_sync f_truncate f_unlink f_write memcpy memset snprintf strchr strlen ulog',
    'diskio': 'blk_read blk_sync blk_write',
    'ffsystem': 'free localtime_r malloc time',
    'ulog': 'snprintf vsnprintf',
    'ff': 'disk_initialize disk_ioctl disk_read disk_status disk_write ff_memalloc ff_memfree ff_oem2uni ff_uni2oem '
          'ff_wtoupper get_fattime memcpy memset strchr',
    'ffunicode': '',
    'usbhs2': 'aligned_alloc armDCacheFlush bot_cbw_dout_len bot_check_cbw bot_mem_check bot_profile_pick '
              'bot_ranges_overlap bot_reason free memcpy memset smGetServiceWrapper svcCloseHandle svcQueryMemory '
              'svcResetSignal svcSendSyncRequest svcSleepThread svcWaitSynchronization tmemClose tmemCreateFromMemory '
              'ulog ulog_hex',
    'devoptab': 'AddDevice RemoveDevice strchr usbfs2_lock usbfs2_unlock vfs_close vfs_closedir vfs_dir_size vfs_file_size '
                'vfs_fstat vfs_fsync vfs_ftruncate vfs_mkdir vfs_open vfs_opendir vfs_read vfs_readdir vfs_rename '
                'vfs_rewinddir vfs_rmdir vfs_seek vfs_stat vfs_statvfs vfs_unlink vfs_write',
    'usbfs2': 'blk_check blk_drop_cache blk_init blk_kill blk_probe blk_sync diskio_defer_sync ms_mount ms_unmount mutexLock mutexUnlock '
              'part_scheme_name strncmp uhs2_attach uhs2_attach_count uhs2_attach_due uhs2_attached uhs2_close uhs2_detach '
              'uhs2_identity uhs2_open '
              'uhs2_state_changed uhs2_transport ulog ulog_set ulog_set_verbosity usbfs2_dev_add usbfs2_dev_remove '
              'vfs_detach_twin vfs_first_cluster vfs_fs_name vfs_info',
}


def check2():
    n = 2
    for o, want in CALLS.items():
        got = undefined(f'{BUILD}/{o}.o')
        want = sorted(want.split())
        extra = sorted(set(got) - set(want))
        # Diagnostic mode adds exactly these calls to the in-process blk counters;
        # in particular blk.o and usbhs2.o get no new external calls (clock is inline).
        expected = ['blk_timing_set_enabled', 'blk_timing_snapshot'] if STAGE_TIMING and o == 'usbfs2' else []
        if extra != expected:
            fail(n, f'{o}.o calls outside its stock allow-list: {extra} (expected {expected})')
    if STAGE_TIMING:
        internal = set(syms(f'{BUILD}/blk.o', 'T'))
        if not {'blk_timing_set_enabled', 'blk_timing_snapshot'} <= internal:
            fail(n, 'stage-timing calls must resolve to the in-process blk.o counters')
    pure = ['bot', 'blk', 'part', 'mountset', 'vfs', 'diskio', 'ffsystem', 'ulog', 'ff', 'ffunicode']
    for k in ('bot.c', 'blk.c', 'part.c', 'mountset.c', 'vfs.c', 'diskio.c', 'ffconf.h'):
        if any('switch.h' in l for l in SRC[k]):
            fail(n, f'{k} includes switch.h (pure layer)')
    inc = sorted(k for k in SRC if any(l.startswith('#include <switch.h>') for l in SRC[k]))
    if inc != ['usbfs2.c', 'usbhs2.c']:
        fail(n, f'switch.h included by {inc} (want usbfs2.c usbhs2.c)')
    print(f'check 2: every external symbol of the {len(CALLS)} objects is on its pinned allow-list; only usbhs2.o makes '
          f'IPC/svc calls, only devoptab.o registers devices, no library object opens a file; {len(pure)} pure layers use no libnx')


# ---------------------------------------------------------------- check 3
def check3(dis):
    n = 3
    names = sorted({m for l in ALL_SRC for m in re.findall(r'"[A-Za-z0-9_-]+(?::[A-Za-z0-9_-]*)+"', l)})
    allowed_paths = {'"usb:hs"'}
    if [x for x in names if x not in allowed_paths]:
        fail(n, f'service-name-like strings in source: {names}')
    at(U, '#define USBHS_NAME "usb:hs"', n)
    if count(ALL_SRC, 'smGetService(') != 1 or count(U, '    Result rc = smGetService(&g_root, USBHS_NAME);') != 1:
        fail(n, 'smGetService must be called once, as smGetService(&g_root, USBHS_NAME), in usbhs2.c')
    for o in LIB:
        d = run([PREFIX + 'objdump', '-dr', f'{BUILD}/{o}.o'])
        c = len(re.findall(r'R_AARCH64_(?:CALL|JUMP)26\s+smGetServiceWrapper$', d, re.M))
        if c != (1 if o == 'usbhs2' else 0):
            fail(n, f'{o}.o calls smGetServiceWrapper {c} times')
    if not (re.search(r'mov\s+x1, #0x7375\s', dis) and re.search(r'movk\s+x1, #0x3a62, lsl #16', dis)
            and re.search(r'movk\s+x1, #0x7368, lsl #32', dis)
            and len(re.findall(r'movk?\s+x1, #0x(?:7375|3a62|7368)', dis)) == 3):
        fail(n, 'usbhs2.o does not pass the encoded name 0x73683a627375 (usb:hs) exactly once')
    print('check 3: the only service-name string is "usb:hs"; one smGetService (usbhs2.c), one smGetServiceWrapper call in '
          'usbhs2.o and none elsewhere; name immediate 0x73683a627375 once')


# ---------------------------------------------------------------- check 4
WANT_IN_RAW = '00000000000000000000000000000000000000000000010801060150000000000000000000000000'


def check4():
    n = 4
    raw = section_hex(f'{BUILD}/usbhs2.o', '.rodata.kOpenIn')
    if raw != WANT_IN_RAW:
        fail(n, f'root cmd 0 raw bytes in usbhs2.o are {raw}')
    if (count(U, '.present = 1') != 3 or
            not all(l in U for l in ('        .bInterfaceClass = {.present = 1, .value = 0x08},     // mass storage',
                                     '        .bInterfaceSubClass = {.present = 1, .value = 0x06},  // SCSI transparent command set',
                                     '        .bInterfaceProtocol = {.present = 1, .value = 0x50},  // bulk-only transport',
                                     '    const OpenClientIn* src = &kOpenIn;', '    memcpy(&in, src, sizeof(in));',
                                     '    if (!raw_is_msc(&in)) {'))):
        fail(n, 'filter source / runtime guard not pinned')
    rb = body(U, 'static bool raw_is_msc(const OpenClientIn* in) {', n)
    if rb != ['    static const u8 want[6] = {0x01, 0x08, 0x01, 0x06, 0x01, 0x50};',
              '    const volatile u8* b = (const volatile u8*)in;', '    for (size_t i = 0; i < sizeof(*in); i++)',
              '        if (b[i] != ((i >= 0x16 && i < 0x1c) ? want[i - 0x16] : 0)) return false;', '    return true;']:
        fail(n, 'raw_is_msc body')
    if count(U, 'root_cmd0_domain(') != 2 or count(U, 'kOpenIn') != 2:
        fail(n, 'root_cmd0_domain / kOpenIn use counts')
    print(f'check 4: root cmd 0 raw 0x28 bytes in usbhs2.o = {raw} (filter 8/6/0x50 at +0x16, u64 0); raw_is_msc guard '
          'and the .rodata copy pinned; one root cmd 0 call')


# ---------------------------------------------------------------- check 5
WRAPPERS = {
    # fn: (definition line, guard line right before the dispatch, first dispatch line, sends, guard function)
    'root_cmd0_domain': ('Result root_cmd0_domain(Service* root, const OpenClientIn* in, Service* client) {',
                         '    if (!guard_root_domain(root) || !serviceIsDomain(root)) return REFUSED_NOT_DOMAIN;',
                         '    Result rc = serviceDispatchIn(root, ROOT_CMD_OPEN_CLIENT, *in, .in_num_handles = 1,', 1,
                         'guard_root_domain'),
    'client_cmd0_event': ('Result client_cmd0_event(Service* client) {', '    if (!guard_obj(client) || !serviceIsDomainSubservice(client)) return REFUSED_NOT_DOMAIN;',
                          '    Result rc = serviceDispatch(client, CLIENT_CMD_STATE_EVENT);', 1, 'guard_obj'),
    'client_cmd1_profile': ('Result client_cmd1_profile(Service* client) {', '    if (!guard_obj(client) || !serviceIsDomainSubservice(client)) return REFUSED_NOT_DOMAIN;',
                            '    Result rc = serviceDispatch(client, CLIENT_CMD_QUERY_PROFILE,', 1, 'guard_obj'),
    'client_cmd2_acquire': ('Result client_cmd2_acquire(Service* client, Service* iface) {',
                            '    if (!guard_obj(client) || !serviceIsDomainSubservice(client)) return REFUSED_NOT_DOMAIN;',
                            '    Result rc = serviceDispatchIn(client, CLIENT_CMD_ACQUIRE, id, .out_num_objects = 1, .out_objects = iface, );',
                            1, 'guard_obj'),
    'iface_cmd4_open_ep': ('Result iface_cmd4_open_ep(Service* iface, Ep* e) {', '    if (!guard_obj(iface) || !serviceIsDomainSubservice(iface)) return REFUSED_NOT_DOMAIN;',
                           '    Result rc = serviceDispatchIn(iface, IFACE_CMD_OPEN_ENDPOINT, in, .out_num_objects = 1, .out_objects = &e->s, );',
                           1, 'guard_obj'),
    'ep_cmd0_bind': ('Result ep_cmd0_bind(Ep* e) {', '    if (!guard_obj(&e->s) || !serviceIsDomainSubservice(&e->s)) return REFUSED_NOT_DOMAIN;',
                     '    Result rc = serviceDispatchIn(&e->s, EP_CMD_BIND_BUFFER, in, .in_num_handles = 1, .in_handles = {e->tm.handle}, );',
                     1, 'guard_obj'),
    'ep_cmd1_event': ('Result ep_cmd1_event(Ep* e) {', '    if (!guard_obj(&e->s) || !serviceIsDomainSubservice(&e->s)) return REFUSED_NOT_DOMAIN;',
                      '    Result rc = serviceDispatch(&e->s, EP_CMD_COMPLETION_EVENT);', 1, 'guard_obj'),
    'ep_cmd2_batch_out': ('Result ep_cmd2_batch_out(u32 offset, u32 size, u32 block) {', '    if (!guard_obj(&e->s) || !serviceIsDomainSubservice(&e->s)) return REFUSED_NOT_DOMAIN;',
                          '    Result rc = serviceDispatchInOut(&e->s, EP_CMD_BATCH, in, xid, .buffer_attrs = {SfBufferAttr_In | SfBufferAttr_HipcPointer},',
                          1, 'guard_obj'),
    'ep_cmd2_batch_in': ('Result ep_cmd2_batch_in(u32 offset, u32 size) {', '    if (!guard_obj(&e->s) || !serviceIsDomainSubservice(&e->s)) return REFUSED_NOT_DOMAIN;',
                         '    Result rc = serviceDispatchInOut(&e->s, EP_CMD_BATCH, in, xid, .buffer_attrs = {SfBufferAttr_In | SfBufferAttr_HipcPointer},',
                         1, 'guard_obj'),
    'ep_cmd2_batch_in4': ('Result ep_cmd2_batch_in4(void) {', '    if (!guard_obj(&e->s) || !serviceIsDomainSubservice(&e->s)) return REFUSED_NOT_DOMAIN;',
                          '    Result rc = serviceDispatchInOut(&e->s, EP_CMD_BATCH, in, xid, .buffer_attrs = {SfBufferAttr_In | SfBufferAttr_HipcPointer},',
                          1, 'guard_obj'),
    'ep_cmd2_batch_out4': ('Result ep_cmd2_batch_out4(void) {', '    if (!guard_obj(&e->s) || !serviceIsDomainSubservice(&e->s)) return REFUSED_NOT_DOMAIN;',
                           '    Result rc = serviceDispatchInOut(&e->s, EP_CMD_BATCH, in, xid, .buffer_attrs = {SfBufferAttr_In | SfBufferAttr_HipcPointer},',
                           1, 'guard_obj'),
    'ep_cmd3_cancel': ('Result ep_cmd3_cancel(Ep* e) {', '    if (!guard_obj(&e->s) || !serviceIsDomainSubservice(&e->s)) return REFUSED_NOT_DOMAIN;',
                       '    Result rc = serviceDispatchIn(&e->s, EP_CMD_CANCEL, in);', 1, 'guard_obj'),
}
NO_RAW_IPC = re.compile(r'serviceCreateNonDomainSubservice|serviceClone|cmifClone|cmifMakeRequest|cmifMakeControlRequest|'
                        r'cmifConvertCurrentObjectToDomain|svcSendSyncRequest|hipcMakeRequest|serviceMakeRequest|'
                        r'serviceDispatchImpl|serviceAssumeDomain|NX_SERVICE_ASSUME_NON_DOMAIN|target_session|\.context =')
SENDS = {'root_convert_domain': 1, 'root_cmd0_domain': 1, 'client_cmd0_event': 1, 'client_cmd1_profile': 1,
         'client_cmd2_acquire': 1, 'iface_cmd4_open_ep': 1, 'ep_cmd0_bind': 1, 'ep_cmd1_event': 1, 'ep_cmd2_batch_out': 1,
         'ep_cmd2_batch_in': 1, 'ep_cmd2_batch_in4': 1, 'ep_cmd2_batch_out4': 1, 'ep_cmd3_cancel': 1, 'close_obj': 1,
         'close_root': 1}


def check5(F, dis):
    n = 5
    if SRCPIN:    # source pins (USBFS2_NO_SOURCE_PINS=1 skips them: machine-code checks alone)
        disp = [l for l in U if 'serviceDispatch' in l]
        if sorted(disp) != sorted(w[2] for w in WRAPPERS.values()):
            fail(n, f'dispatch lines differ from the {len(WRAPPERS)} pinned ones: {sorted(set(disp) ^ set(w[2] for w in WRAPPERS.values()))}')
        for fn, (d, g, l, _, _) in WRAPPERS.items():
            b = body(U, NOIPA + d, n)
            i = [k for k, x in enumerate(b) if x == l]
            if len(i) != 1 or i[0] == 0 or b[i[0] - 1] != g:
                fail(n, f'{fn}: the statement right before the dispatch is not {g!r}')
        at(U, NOIPA + 'bool guard_root_domain(Service* s) { return s == &g_root && serviceIsDomain(s); }', n)
        if body(U, NOIPA + 'bool guard_obj(Service* s) {', n) != [
                '    return serviceIsDomainSubservice(s) && s->session == g_root.session && serviceIsDomain(&g_root);']:
            fail(n, 'guard_obj body')
        cv = body(U, NOIPA + 'Result root_convert_domain(Service* root) {', n)
        if cv[:2] != ['    if (root != &g_root || !serviceIsActive(root) || !root->own_handle || root->object_id) return REFUSED_NOT_DOMAIN;',
                      '    Result rc = serviceConvertToDomain(root);']:
            fail(n, 'root_convert_domain must refuse all but our owned plain root session, then convert')
        if count(U, 'serviceConvertToDomain(') != 1 or count(U, 'root_convert_domain(') != 2:
            fail(n, 'one conversion')
        at(U, '    if (R_FAILED(rc) || g_root.object_id == 0) {', n)
        co = body(U, NOIPA + 'void close_obj(const char* what, Service* s) {', n)
        if co[0] != '    if (!guard_obj(s) || !serviceIsDomainSubservice(s)) return;':
            fail(n, 'close_obj must start with the guard')
        for k in SRC:
            if k != 'usbhs2.c' and any('serviceDispatch' in l or 'serviceClose' in l for l in SRC[k]):
                fail(n, f'{k} dispatches IPC')
        if any(NO_RAW_IPC.search(l) for k in SRC for l in SRC[k]):
            fail(n, 'hand-built IPC / clone / non-domain subservice in source')
    got = {f: sum(1 for i in ins if callee(i) == 'svcSendSyncRequest') for f, ins in F.items()}
    got = {f: c for f, c in got.items() if c}
    if got != SENDS:
        fail(n, f'svcSendSyncRequest sites per function {got} (want {SENDS})')
    proven = [dominated(F, fn, w[4], 'bool', n, w[3]) for fn, w in WRAPPERS.items()]
    proven.append(dominated(F, 'close_obj', 'guard_obj', 'bool', n, 1))
    # root cmd 0 request words (as usbbotprobe check 8): HIPC header 0x16 data words, copy handle 0xffff8001
    # one request form per wrapper: exactly one "SFCI" header built (the domain form; libounce's non-domain form is
    # compiled away by the inline serviceIsDomain[Subservice] re-check), and for root cmd 0 the domain words
    for fn in list(WRAPPERS) + ['close_obj']:
        k = sfci(F[fn])
        if k > 1:
            fail(n, f'{fn}: {k} CMIF request headers built (want 1: the domain form only)')
        one_form(F[fn], fn, n)
    c0 = '\n'.join(f'{i["mn"]}\t{i["ops"]}' for i in F['root_cmd0_domain'])
    if (not re.search(r'movk\tx\d+, #0x16, lsl #32', c0) or re.search(r'#0x12, lsl #32', c0)
            or not re.search(r'movk\tw\d+, #0x38, lsl #16', c0) or not re.search(r'mov\t(x\d+), #0x2\n(?:.*\n)*?movk\t\1, #0x8001, lsl #32\n(?:.*\n)*?movk\t\1, #0xffff, lsl #48', c0)):
        fail(n, 'root_cmd0_domain: not the domain form only (HIPC 0x16 data words, domain header 0x00380001, copy '
                '0xffff8001; no 0x12-word non-domain form)')
    print(f'check 5: {sum(SENDS.values())} sends in usbhs2.o, per function pinned; every dispatch right after its guard '
          f'line (source); machine code: every send unreachable without the guard call and from its false edge in '
          f'{len(proven)} functions ({", ".join(p.split(":")[0] for p in proven)}); guards pinned; only the domain request form compiled '
          f'(every object_id branch on a path to a send is a refusal); root cmd 0 = HIPC 0x16 words + domain header 0x00380001 + copy 0xffff8001, no 0x12-word '
          f'form; one conversion of our own plain session; no hand-built IPC')


# ---------------------------------------------------------------- check 6
def check6(F):
    n = 6
    if SRCPIN:    # source pins (USBFS2_NO_SOURCE_PINS=1 skips them: machine-code checks alone)
        b = body(U, NOIPA + 'Result ep_cmd0_bind(Ep* e) {', n)
        want = ['    if (e->bind_sent || g_bind_sends >= MAX_BINDS) return REFUSED_SECOND_BIND;',
                '    if (!e->open_sent || e->attach_no != g_attaches || !serviceIsActive(&e->s)) return REFUSED_SECOND_BIND;',
                '    if (!bind_buffers_ok(e)) return REFUSED_MEMORY;', '    e->bind_sent = true;', '    g_bind_sends++;',
                '    const BindIn in = {.data_size = e->dsize, .report_size = EP_PAGE, .data_addr = (u64)(uintptr_t)e->dpage};']
        if b[:6] != want:
            fail(n, 'ep_cmd0_bind must start: once-guard, current-attach object guard, memory guard, set bind_sent, '
                    'count, raw {dsize, 0x1000, data}')
        if (count(U, 'bind_sent') != 3 or count(U, 'g_bind_sends') != 3 or count(U, 'ep_cmd0_bind(') != 2
                or count(U, 'bind_buffers_ok(') != 2 or count(U, 'MAX_BINDS') != 2 or count(U, 'bind_sent = false') != 0):
            fail(n, 'bind_sent / g_bind_sends / ep_cmd0_bind / bind_buffers_ok / MAX_BINDS counts')
        at(U, '#define MAX_BINDS (2 * USBHS2_MAX_ATTACHES)', n)
        # v4: USBHS2_MAX_ATTACHES 32 (check 12)
        ua = body(U, 'int uhs2_attach(void) {', n)
        pair = ['    if (!out_object_ok("client cmd2", rc, &g_iface)) return -1;',
                '    g_attaches++;    // counted once an interface is held (reviewer c1): a "no drive" attempt does not use one up']
        if not any(ua[i:i + 2] == pair for i in range(len(ua))) or count(U, 'g_attaches++') != 1:
            fail(n, 'g_attaches counted right after the acquired interface is accepted, once')
        at(U, '#define DOUT_OFFSET 0                            // OUT (4.3.0): the WRITE(10) data-out phase at +0 (<= BOT_MAX_WRITE)', n)
        at(U, '#define CBW_OFFSET BOT_MAX_WRITE                 // OUT (4.3.0): the 31-byte CBW on the page after it (+0x4000)', n)
        at(U, '#define OUT_DATA_SIZE (BOT_MAX_WRITE + EP_PAGE)  // 0x5000 (4.3.0, as usbmwprobe 1.0.2 flew it; was 0x2000)', n)
        at(U, '#define WRITE_URBS (BOT_MAX_WRITE / EP_PAGE)     // 4 URBs of one page for a 16 KiB WRITE(10)', n)
        at(U, '#define IN_DATA_SIZE (BOT_MAX_READ + EP_PAGE)    // 0x5000 (4.2.0, as usbmprobe flew it; was 0x2000)', n)
        at(U, '#define CSW_OFFSET BOT_MAX_READ                  // IN: data phase at +0 (<= BOT_MAX_READ), CSW on the page after', n)
        g = body(U, NOIPA + 'bool bind_buffers_ok(Ep* e) {', n)
        rules = ['    if (!e->tm_made || e->tm.handle == INVALID_HANDLE || e->tm.size != EP_PAGE || e->tm.perm != Perm_Rw) return false;',
                 '    if (e->dsize != (e == &g_in ? IN_DATA_SIZE : OUT_DATA_SIZE)) return false;',
                 '    if (!query_page(e->name, "data", e->dpage, &d) || !query_page(e->name, "report", e->rpage, &r)) return false;',
                 '    const int dv = bot_mem_check(&d, (uintptr_t)e->dpage, e->dsize, 1);',
                 '    const int rv = bot_mem_check(&r, (uintptr_t)e->rpage, EP_PAGE, 0);',
                 '    const int ov = bot_ranges_overlap((uintptr_t)e->dpage, e->dsize, (uintptr_t)e->rpage, EP_PAGE);',
                 '    return dv == BOT_OK && rv == BOT_OK && !ov;']
        if [l for l in g if l in rules] != rules or g[-1] != rules[-1]:
            fail(n, 'bind_buffers_ok rules')
        qp = body(U, 'static bool query_page(const char* ep, const char* what, const void* p, BotMemInfo* out) {', n)
        for l in ('    Result rc = svcQueryMemory(&mi, &pi, (u64)(uintptr_t)p);',
                  '    *out = (BotMemInfo){.addr = mi.addr, .size = mi.size, .type = mi.type, .attr = mi.attr, .perm = mi.perm};',
                  '    return R_SUCCEEDED(rc);'):
            at(qp, l, n, 'query_page: ')
        es = body(U, NOIPA + 'bool ep_setup(Ep* e, u32 dsize) {', n)
        for l in ('    e->dpage = aligned_alloc(EP_PAGE, dsize);', '    e->rpage = aligned_alloc(EP_PAGE, EP_PAGE);',
                  '    Result rc = tmemCreateFromMemory(&e->tm, e->rpage, EP_PAGE, Perm_Rw);', '    rc = ep_cmd0_bind(e);',
                  '        g_latched = true;    // never another bind in this process, not even on a new endpoint object'):
            at(es, l, n, 'ep_setup: ')
        if count(U, 'ep_setup(') != 3 or count(U, '    if (ok) ok = ep_setup(&g_out, OUT_DATA_SIZE) && ep_setup(&g_in, IN_DATA_SIZE);') != 1:
            fail(n, 'ep_setup called once per endpoint per attach')
        if count(U, 'ep_reset(') != 3 or count(U, 'g_latched') != 8:
            fail(n, 'ep_reset (only in uhs2_attach, before OpenEndpoint) / g_latched counts')
        at(U, '    if (g_latched || g_attaches >= USBHS2_MAX_ATTACHES) {', n)
        at(U, '#define MAX_PROFILE_CALLS (4 * USBHS2_MAX_ATTACHES)', n)
        assigns = sorted(l.strip() for l in U if re.search(r'\b[dr]page\s*=[^=]', l))
        if assigns != ['e->dpage = aligned_alloc(EP_PAGE, dsize);', 'e->dpage = e->rpage = NULL;', 'e->dpage = e->rpage = NULL;',
                       'e->rpage = aligned_alloc(EP_PAGE, EP_PAGE);']:
            fail(n, f'data/report buffer assignments: {assigns} (only aligned_alloc, or NULL after release)')
    a = dominated(F, 'ep_cmd0_bind', 'bind_buffers_ok', 'bool', n, 1)
    print(f'check 6: BindBuffer at most once per endpoint object (bind_sent set before the send, never cleared), at most '
          f'MAX_BINDS per process, never after a failed bind/tmem/memory guard (g_latched); memory guard pinned '
          f'(svcQueryMemory of both buffers: heap, RW, data attr 0, inside block, no shared page, one-page Perm_Rw tmem); '
          f'OUT data 0x5000 (data-out +0, CBW page +0x4000), IN 0x5000; machine code: the send is unreachable without bind_buffers_ok\'s true edge ({a})')


# ---------------------------------------------------------------- check 7
TEMPLATES = {'bot_cb_test_unit_ready': '000000000000', 'bot_cb_request_sense': '030000001200',
             'bot_cb_inquiry': '120000002400', 'bot_cb_read_capacity10': '25000000000000000000',
             'bot_cb_sync_cache10': '35000000000000000000'}


def check7(F):
    n = 7
    if SRCPIN:    # source pins (USBFS2_NO_SOURCE_PINS=1 skips them: machine-code checks alone)
        botc, both = SRC['bot.c'], SRC['bot.h']
        at(botc, 'static const uint8_t kScsiAllowed[7] = {0x00, 0x03, 0x12, 0x25, 0x28, 0x2a, 0x35};', n, 'bot.c: ')
        if count(botc, 'kScsiAllowed') != 3 or any('kScsiAllowed' in l for k in SRC if k != 'bot.c' for l in SRC[k]):
            fail(n, 'kScsiAllowed only in bot.c: definition, load, sizeof')
        cb = body(botc, '__attribute__((noipa)) int bot_check_cbw(const uint8_t* cbw, uint32_t block) {', n)
        if cb[:3] != ['    if (!cbw) return BOT_REFUSED_ARGS;', '    const uint8_t* cb = cbw + 15;',
                      '    if (!opcode_allowed(cb[0])) return BOT_REFUSED_OPCODE;']:
            fail(n, 'bot_check_cbw does not start with the allow-list refusal')
        # 4.3.0: the library's length rule (READ(10) / WRITE(10) <= 16 KiB) is the #ifndef BOT_NO_WRITE16 branch; the
        # #else branch is the probes' (as flown); the library build never defines BOT_NO_WRITE16
        k = [i for i, x in enumerate(cb) if x.startswith('#ifndef BOT_NO_WRITE16')]
        if len(k) != 1 or cb[k[0] + 1:k[0] + 5] != [
                '    if (len > (cb[0] == 0x28 ? BOT_MAX_READ : cb[0] == 0x2a ? BOT_MAX_WRITE : BOT_MAX_DATA)) return BOT_REFUSED_DATA_LENGTH;',
                '#else                    // the probes (as flown)',
                '    if (len > (cb[0] == 0x28 ? BOT_MAX_READ : BOT_MAX_DATA)) return BOT_REFUSED_DATA_LENGTH;', '#endif']:
            fail(n, 'bot_check_cbw: the data length rule (library: READ(10) / WRITE(10) <= 16 KiB, else <= 4 KiB)')
        if 'BOT_NO_WRITE16' in open('Makefile').read() or any(re.search(r'#\s*define\s+BOT_NO_WRITE16', l) for k2 in SRC for l in SRC[k2]):
            fail(n, 'the library must be built without BOT_NO_WRITE16')
        for l in ('    if (lun != 0) return BOT_REFUSED_LUN;',
                  '    if (len > (cb[0] == 0x28 ? BOT_MAX_READ : BOT_MAX_DATA)) return BOT_REFUSED_DATA_LENGTH;',
                  '    if (flags != (cb[0] == 0x2a ? BOT_FLAG_DATA_OUT : len ? BOT_FLAG_DATA_IN : BOT_FLAG_NO_DATA)) return BOT_REFUSED_DIRECTION;',
                  '        return BOT_REFUSED_NO_FORM;'):
            at(cb, l, n, 'bot_check_cbw: ')
        # READ(10) and WRITE(10): the same rules, each once per case
        for l in ('        if (!bot_block_ok(block)) return BOT_REFUSED_BLOCK;',
                  '        if (count == 0 || len != count * block) return BOT_REFUSED_DATA_LENGTH;',
                  '        return (cb[1] == 0 && cb[6] == 0 && cb[9] == 0) ? BOT_OK : BOT_REFUSED_FIELDS;'):
            if count(cb, l) != 2:
                fail(n, f'bot_check_cbw: {l.strip()!r} must appear exactly twice (READ(10), WRITE(10))')
        k = [i for i, x in enumerate(cb) if x.startswith('    case 0x35:')]
        if len(k) != 1 or cb[k[0] + 1:k[0] + 3] != ['        if (len != 0) return BOT_REFUSED_DATA_LENGTH;',
                                                    '        return all_zero(cb + 1, 9) ? BOT_OK : BOT_REFUSED_FIELDS;']:
            fail(n, 'SYNCHRONIZE CACHE(10): no data, every CDB byte after the opcode 0')
        if [c.split()[1].rstrip(':{').rstrip(':') for c in cb if re.match(r'^\s*case\s', c)] != [
                '0x00', '0x03', '0x12', '0x25', '0x28', '0x2a', '0x35']:
            fail(n, 'bot_check_cbw cases')
        for d in ('#define BOT_FLAG_NO_DATA 0x00', '#define BOT_FLAG_DATA_IN 0x80', '#define BOT_FLAG_DATA_OUT 0x00',
                  '#define BOT_CBW_LEN 31', '#define BOT_CSW_LEN 13', '#define BOT_MAX_DATA 0x1000', '#define BOT_MAX_READ 0x4000',
                  '#define BOT_MAX_WRITE 0x4000'):
            at([l.split('//')[0].rstrip() for l in both], d, n, 'bot.h: ')
        r10 = body(botc, 'int bot_build_read10(uint8_t* out, uint32_t tag, uint32_t lba, uint16_t count, uint32_t block) {', n)
        if r10 != ['    const uint8_t cb[10] = {0x28, 0x00, (uint8_t)(lba >> 24), (uint8_t)(lba >> 16), (uint8_t)(lba >> 8), (uint8_t)lba,',
                   '                            0x00, (uint8_t)(count >> 8), (uint8_t)count, 0x00};',
                   '    return bot_build_cbw(out, tag, (uint32_t)count * block, BOT_FLAG_DATA_IN, cb, sizeof(cb), block);']:
            fail(n, 'bot_build_read10 is not READ(10) data-in with byte 1 zero')
        w10 = body(botc, 'int bot_build_write10(uint8_t* out, uint32_t tag, uint32_t lba, uint16_t count, uint32_t block) {', n)
        if w10 != ['    const uint8_t cb[10] = {0x2a, 0x00, (uint8_t)(lba >> 24), (uint8_t)(lba >> 16), (uint8_t)(lba >> 8), (uint8_t)lba,',
                   '                            0x00, (uint8_t)(count >> 8), (uint8_t)count, 0x00};',
                   '    return bot_build_cbw(out, tag, (uint32_t)count * block, BOT_FLAG_DATA_OUT, cb, sizeof(cb), block);']:
            fail(n, 'bot_build_write10 is not WRITE(10) data-out with byte 1 (WRPROTECT/DPO/FUA) zero')
        dl = body(botc, 'uint32_t bot_cbw_dout_len(const uint8_t* cbw, uint32_t block) {', n)
        if dl != ['    if (!cbw || bot_check_cbw(cbw, block) != BOT_OK || cbw[15] != 0x2a || cbw[12] != BOT_FLAG_DATA_OUT) return 0;',
                  '    return rd32le(cbw + 8);']:
            fail(n, 'bot_cbw_dout_len: the length only of an accepted WRITE(10) CBW')
        if count(both + botc, '#define BOT_MAX_DATA') != 1 or count(SRC['blk.c'] + U, '#define BOT_MAX_DATA') != 0:
            fail(n, 'BOT_MAX_DATA defined once, in bot.h, as 0x1000')
        bh = open('source/blk.h').read()
        for l in ('#define BLK_MAX_XFER BOT_MAX_DATA', '#define BLK_LINE_BYTES 0x1000            // cache line: one page (= BLK_MAX_XFER)',
                  '_Static_assert(BLK_LINE_BYTES <= BLK_MAX_XFER, "a cache line is one READ(10)");'):
            if bh.count(l) != 1:
                fail(n, f'blk.h: {l!r}')
        blkc = SRC['blk.c']
        if count(blkc, '    if (count == 0 || count * b->block > BLK_MAX_XFER || lba + count > b->blocks || lba + count > BLK_MAX_BLOCKS_10)') != 1:
            fail(n, 'blk.c: write10 caps a command at BLK_MAX_XFER')
        w = body(blkc, 'static int write10(Blk* b, uint64_t lba, uint32_t count, const uint8_t* src) {', n)
        if w[2:9] != ['#ifndef BOT_NO_WRITE16    // 4.3.0: or exactly BLK_MAX_WRITE through send_data16',
                      '    if (count == 0 || lba + count > b->blocks || lba + count > BLK_MAX_BLOCKS_10 ||',
                      '        (count * b->block > BLK_MAX_XFER && (count * b->block != BLK_MAX_WRITE || !b->t.send_data16)))',
                      '#else',
                      '    if (count == 0 || count * b->block > BLK_MAX_XFER || lba + count > b->blocks || lba + count > BLK_MAX_BLOCKS_10)',
                      '#endif', '        return BLK_RANGE;']:
            fail(n, 'blk.c: write10 caps a command at BLK_MAX_XFER, or exactly BLK_MAX_WRITE through send_data16')
        if bh.count('#define BLK_MAX_WRITE BOT_MAX_WRITE') != 1 or count(blkc, 'b->t.send_data16(') != 1 or count(
                blkc, '        if (big ? (len != BLK_MAX_WRITE || !b->t.send_data16 || '
                      'TIMED_STAGE(data, b->t.send_data16(b->t.ctx, src, len)) != 0)') != 1:
            fail(n, 'blk: a data-out phase > BLK_MAX_XFER only as a WRITE(10) of BLK_MAX_WRITE through send_data16')
        if count(blkc, '    if (count * b->block > BLK_MAX_XFER && (count * b->block != BLK_MAX_READ || !b->t.recv_data16)) return BLK_RANGE;') != 1:
            fail(n, 'blk.c: read10 caps a command at BLK_MAX_XFER, or exactly BLK_MAX_READ through recv_data16')
        if count(blkc, '    const uint32_t bs = b->block, max = BLK_MAX_XFER / bs;') != 1 or count(blkc, '        const uint32_t max = BLK_MAX_XFER / bs, big = BLK_MAX_READ / bs;') != 1:
            fail(n, 'blk.c: large writes split at BLK_MAX_XFER, large reads at BLK_MAX_READ (4-URB) or BLK_MAX_XFER')
        if bh.count('#define BLK_MAX_READ BOT_MAX_READ') != 1 or count(blkc, '        const int big = len > BLK_MAX_XFER;') != 2:
            fail(n, 'blk: a data phase > BLK_MAX_XFER only as a READ(10) of BLK_MAX_READ through recv_data16')
        b4 = body(U, NOIPA + 'Result ep_cmd2_batch_in4(void) {', n)
        for l in ('    const u32 sizes[READ_URBS] = {EP_PAGE, EP_PAGE, EP_PAGE, EP_PAGE};', '    const BatchIn in = {.offset = 0, .unk = 0};',
                  '    if (g_cbw_op != 0x28 || bot_cbw_dout_len(g_out.dpage + CBW_OFFSET, g_cbw_block) != 0 ||',
                  '        bot_check_cbw(g_out.dpage + CBW_OFFSET, g_cbw_block) != BOT_OK)',
                  '    const u32 cbw_len = rd32(g_out.dpage + CBW_OFFSET + 8);    // dCBWDataTransferLength', '    if (cbw_len != BOT_MAX_READ) {'):
            at(b4, l, n, 'ep_cmd2_batch_in4: ')
        # 4.3.0: the 4-URB OUT send (the dispatch line = the probe's / the other batch sends', check 5)
        o4 = body(U, NOIPA + 'Result ep_cmd2_batch_out4(void) {', n)
        if o4[:16] != ['    Ep* e = &g_out;',
                       '    if (!e->bound || e->event == INVALID_HANDLE || e->outstanding || e->dsize != OUT_DATA_SIZE || !g_dout16_armed)',
                       '        return REFUSED_LOCAL;', '    g_dout16_armed = false;    // once, whatever happens next',
                       '    if (g_cbw_op != 0x2a || bot_check_cbw(g_out.dpage + CBW_OFFSET, g_cbw_block) != BOT_OK) return REFUSED_LOCAL;',
                       '    const u32 cbw_len = bot_cbw_dout_len(g_out.dpage + CBW_OFFSET, g_cbw_block);',
                       '    if (cbw_len != BOT_MAX_WRITE) {',
                       '        ulog(0, "4-URB OUT batch refused: the CBW announces %u bytes, not %u", cbw_len, (u32)BOT_MAX_WRITE);',
                       '        return REFUSED_LOCAL;', '    }', '    armDCacheFlush(g_out.dpage + DOUT_OFFSET, BOT_MAX_WRITE);',
                       '    const BatchIn in = {.offset = DOUT_OFFSET, .unk = 0};',
                       '    const u32 sizes[WRITE_URBS] = {EP_PAGE, EP_PAGE, EP_PAGE, EP_PAGE};', '    u32 xid = 0;',
                       '    ulog(2, "pre OUT ep cmd2 BatchBufferAsync offset=0 unk=0 sizes={4096,4096,4096,4096}");',
                       '    if (!guard_obj(&e->s) || !serviceIsDomainSubservice(&e->s)) return REFUSED_NOT_DOMAIN;']:
            fail(n, 'ep_cmd2_batch_out4: state + once-arm, bot_check_cbw on the CBW, exactly 0x4000 announced, 4 x 0x1000 at +0')
        if count(U, 'ep_cmd2_batch_out4()') != 1:
            fail(n, 'one 4-URB OUT batch call (t_send_data16)')
        sw = body(U, 'static int t_send_data16(void* ctx, const uint8_t* data, uint32_t len) {', n)
        for l in ('                if (rd32(raw + 4) != 0 || rd64(raw + 0x10) != EP_PAGE || a < base || off % EP_PAGE || u >= WRITE_URBS ||',
                  '            if (k != WRITE_URBS || bad || have != (1u << WRITE_URBS) - 1) {',
                  '        if (refused(rc)) {    // refused HERE: no single-URB fallback either',
                  '            return wmulti_off("the 4-URB write batch was refused locally"), -1;'):
            at(sw, l, n, 't_send_data16: ')
        if count(U, 'ep_cmd2_batch_in4()') != 1 or open('source/usbhs2.c').read().count('#define READ_URBS (BOT_MAX_READ / EP_PAGE)') != 1:
            fail(n, 'one 4-URB batch call (t_recv_data16); READ_URBS = BOT_MAX_READ / EP_PAGE')
        rd = body(U, 'static int t_recv_data16(void* ctx, uint32_t len, const uint8_t** data, uint32_t* got) {', n)
        for l in ('                if (rd32(raw + 4) != 0 || rd64(raw + 0x10) != EP_PAGE || a < base || off % EP_PAGE || u >= READ_URBS ||',
                  '            if (k != READ_URBS || bad || have != (1u << READ_URBS) - 1) {'):
            at(rd, l, n, 't_recv_data16: ')
        bi = body(U, NOIPA + 'Result ep_cmd2_batch_in(u32 offset, u32 size) {', n)
        at(bi, '    if (!(offset % EP_PAGE == 0 && offset < BOT_MAX_READ && size > 0 && size <= BOT_MAX_DATA) &&', n, 'ep_cmd2_batch_in: ')
        at(bi, '        !(offset == CSW_OFFSET && size == BOT_CSW_LEN))', n, 'ep_cmd2_batch_in: ')
        at(U, '    if (!g_attached || !g_in.bound || len == 0 || len > BOT_MAX_DATA) return -1;', n)
        at(U, '#define SYNC_WAIT_NS 60000000000ULL                // the CSW of SYNCHRONIZE CACHE(10): a drive may flush its whole cache', n)
        at(U, '    const u64 wait = g_cbw_op == 0x35 ? SYNC_WAIT_NS : DATA_WAIT_NS;    // SYNCHRONIZE CACHE(10): up to 60 s', n)
        at(U, '    g_cbw_op = cbw[15];', n)
        if 'XFER' in open('Makefile').read():
            fail(n, 'Makefile: no 64 KiB variant in the read-write build')
    cap = section_hex(f'{BUILD}/bot.o', '.rodata.bot_max_xfer')
    if cap != '00100000':
        fail(n, f'.rodata.bot_max_xfer in bot.o is {cap} (want 00100000: one-page transfer cap)')
    raw = section_hex(f'{BUILD}/bot.o', '.rodata.kScsiAllowed')
    if raw != '00031225282a35':
        fail(n, f'.rodata.kScsiAllowed in bot.o is {raw}')
    FB = functions(run([PREFIX + 'objdump', '-dr', f'{BUILD}/bot.o']))
    refs = sorted({f for f, ins in FB.items() for i in ins if i['rel'] and i['rel'][1] == '.rodata.kScsiAllowed'})
    if refs != ['bot_check_cbw']:
        fail(n, f'.rodata.kScsiAllowed referenced by {refs}')
    if [i for i in FB['bot_check_cbw'] if callee(i) or i['mn'] in ('bl', 'blr', 'br')]:
        fail(n, 'bot_check_cbw calls something')
    for name, want in TEMPLATES.items():
        if section_hex(f'{BUILD}/bot.o', '.rodata.' + name) != want:
            fail(n, f'{name} bytes in bot.o')
    # the OUT send: only the CBW bot_check_cbw accepts, or the data-out phase that CBW announces; nothing else is ever
    # written to the OUT buffer
    if SRCPIN:    # source pins (USBFS2_NO_SOURCE_PINS=1 skips them: machine-code checks alone)
        bo = body(U, NOIPA + 'Result ep_cmd2_batch_out(u32 offset, u32 size, u32 block) {', n)
        want = ['    Ep* e = &g_out;', '    if (!e->bound || e->event == INVALID_HANDLE || e->outstanding) return REFUSED_LOCAL;',
                '    const int v = bot_check_cbw(g_out.dpage + CBW_OFFSET, block);', '    if (v != BOT_OK) return REFUSED_LOCAL;',
                '    if (!(offset == CBW_OFFSET && size == BOT_CBW_LEN && !g_dout_armed && !g_dout16_armed && g_dout16_piece < 0) &&',
                '        !(offset == DOUT_OFFSET && g_dout_armed && size != 0 && size <= BOT_MAX_DATA &&',
                '          size == bot_cbw_dout_len(g_out.dpage + CBW_OFFSET, block)) &&',
                '        !(g_dout16_piece >= 0 && g_dout16_piece < WRITE_URBS && offset == DOUT_OFFSET + (u32)g_dout16_piece * EP_PAGE &&',
                '          size == EP_PAGE && bot_cbw_dout_len(g_out.dpage + CBW_OFFSET, block) == BOT_MAX_WRITE))',
                '        return REFUSED_LOCAL;', '    armDCacheFlush(g_out.dpage + offset, size);',
                '    const BatchIn in = {.offset = offset, .unk = 0};', '    const u32 sizes[1] = {size};']
        if bo[:len(want)] != want:
            fail(n, 'ep_cmd2_batch_out must start: endpoint state, bot_check_cbw on the CBW bytes, then exactly the CBW or '
                    'the armed data-out phase of the announced length')
        if count(U, 'ep_cmd2_batch_out(') != 2 or count(U, 'bot_check_cbw(') != 3:    # + the 4-URB read / write pre-checks
            fail(n, 'one OUT send wrapper with one caller; bot_check_cbw in usbhs2.c: the OUT send + the 4-URB read / write pre-checks')
        arm = sorted(l.strip() for l in U if re.search(r'\bg_dout_armed\s*=[^=]', l))
        if arm != ['g_dout_armed = dl != 0 && dl <= BOT_MAX_DATA;    // a WRITE(10): its data-out phase may follow, once',
                   'g_dout_armed = false;', 'g_dout_armed = false;', 'g_dout_armed = false;', 'g_dout_armed = false;']:
            fail(n, f'g_dout_armed assignments: {arm} (armed only right after a WRITE(10) CBW went out)')
        arm16 = sorted(l.strip() for l in U if re.search(r'\bg_dout16_(armed|piece)\s*=[^=]', l))
        if arm16 != ['for (g_dout16_piece = 0; g_dout16_piece < WRITE_URBS; g_dout16_piece++) {',
                     'g_dout16_armed = dl == BOT_MAX_WRITE;            // 4.3.0: a 16 KiB WRITE(10): its 4-URB data-out may follow, once',
                     'g_dout16_armed = false, g_dout16_piece = -1;', 'g_dout16_armed = false, g_dout16_piece = -1;',
                     'g_dout16_armed = false;', 'g_dout16_armed = false;', 'g_dout16_armed = false;    // once, whatever happens next',
                     'g_dout16_piece = -1;', 'if (reap(&g_out, "stale", &res, &id, &n) != 0) return g_dout16_armed = false, wmulti_off("a stale OUT report"), -1;',
                     'return g_dout16_piece = -1, -1;',
                     'static int g_dout16_piece = -1;        // 4.3.0: the server refused that batch: the next of its four 4 KiB pieces (0..3), -1 none']:
            fail(n, f'g_dout16 assignments: {arm16} (armed only right after a 16 KiB WRITE(10) CBW went out; pieces only after a refused batch)')
        sc = body(U, 'static int t_send_cbw(void* ctx, const uint8_t* cbw, uint32_t block) {', n)
        if sc[:3] != ['    (void)ctx;', '    g_dout_armed = false;', '    g_dout16_armed = false, g_dout16_piece = -1;'] or sc[-5:] != [
                '    if (!xfer(&g_out, CBW_OFFSET, BOT_CBW_LEN, block, CBW_WAIT_NS, "CBW", &got) || got != BOT_CBW_LEN) return -1;',
                '    const u32 dl = bot_cbw_dout_len(g_out.dpage + CBW_OFFSET, block);',
                '    g_dout_armed = dl != 0 && dl <= BOT_MAX_DATA;    // a WRITE(10): its data-out phase may follow, once',
                '    g_dout16_armed = dl == BOT_MAX_WRITE;            // 4.3.0: a 16 KiB WRITE(10): its 4-URB data-out may follow, once',
                '    return 0;']:
            fail(n, 't_send_cbw: disarm first, arm only after the CBW transfer succeeded')
        sd = body(U, 'static int t_send_data(void* ctx, const uint8_t* data, uint32_t len) {', n)
        if '    g_dout_armed = false;' not in sd[sd.index('    memcpy(g_out.dpage + DOUT_OFFSET, data, len);'):]:
            fail(n, 't_send_data: disarmed after the one data-out send')
        writes = sorted(l.strip() for l in U if re.search(r'(memcpy|memset)\((g_out\.dpage|e->dpage)', l))
        if writes != ['memcpy(g_out.dpage + CBW_OFFSET, cbw, BOT_CBW_LEN);', 'memcpy(g_out.dpage + DOUT_OFFSET, data, BOT_MAX_WRITE);',
                      'memcpy(g_out.dpage + DOUT_OFFSET, data, len);', 'memset(e->dpage, 0, dsize);']:
            fail(n, f'writes to the OUT/data buffers: {writes}')
        if any(re.search(r'g_out\.dpage\s*\[|e->dpage\s*\[', l) for l in U):
            fail(n, 'indexed write into a data buffer')
    d = dominated(F, 'ep_cmd2_batch_out', 'bot_check_cbw', 'zero', n, 1)
    d4 = dominated(F, 'ep_cmd2_batch_out4', 'bot_check_cbw', 'zero', n, 1)
    # blk.c: every CBW comes from bot.c
    if SRCPIN:    # source pins (USBFS2_NO_SOURCE_PINS=1 skips them: machine-code checks alone)
        blk = SRC['blk.c']
        if any(re.search(r'0x43425355|"USBC"|cbw\[[0-9]+\]\s*=', l) for k in ('blk.c', 'usbhs2.c', 'usbfs2.c', 'vfs.c') for l in SRC[k]):
            fail(n, 'a CBW is assembled outside bot.c')
        if count(blk, 'bot_build_cbw(') != 2 or count(blk, 'bot_build_read10(') != 1 or count(blk, 'bot_build_write10(') != 1:
            fail(n, 'blk.c builders: request_sense + simple (bot_build_cbw), read10 (bot_build_read10), write10 (bot_build_write10)')
        calls = sorted(l.strip() for l in blk if 'scsi_exec(b, ' in l)
        if calls != ['const int r = scsi_exec(b, "READ(10)", cbw, len, dst, &got, NULL, NULL);',
                     'const int r = scsi_exec(b, "WRITE(10)", cbw, len, NULL, &got, src, &residue);',
                     'if (scsi_exec(b, "REQUEST SENSE", cbw, 18, s, &got, NULL, NULL) != SCSI_PASS || got < 18) return -1;',
                     'return scsi_exec(b, name, cbw, len, dst, got, NULL, NULL);']:
            fail(n, f'blk.c: the only data-out scsi_exec is WRITE(10): {calls}')
        if count(blk, 'b->t.send_data(b->t.ctx, src, len)') != 2:    # the library branch + the probes' #else branch
            fail(n, 'blk.c: one data-out send')
    print(f'check 7: SCSI allow-list 00031225282a35 pinned in bot.c and bot.o (read only by bot_check_cbw, first refusal); '
          f'WRITE(10) the only data-out command (flags 0x00, byte 1/group/control 0, len == count x block <= 0x1000), '
          f'SYNCHRONIZE CACHE(10) all-zero CDB, no data; cap 0x1000 in bot.h/blk.h/blk.c/usbhs2.c and bot.o = {cap}; 5 fixed '
          f'CDBs pinned; the OUT send carries only the CBW bot_check_cbw accepted or the data-out phase it announces, '
          f'armed once per WRITE(10) CBW ({d}, {d4}: unreachable unless BOT_OK); 4.3.0 16 KiB WRITE(10) = one 4-URB OUT '
          f'batch of exactly 0x4000 announced; OUT buffer written only by the CBW copy, the '
          f'data-out copy and the zero fill; no CBW assembled outside bot.c')


# ---------------------------------------------------------------- check 8
FF_FUNCS = ('change_bitmap check_fs chk_share create_chain dir_alloc dir_clear dir_find dir_next dir_read dir_register '
            'dir_remove dir_sdi f_close f_closedir f_getfree fill_first_frag fill_last_frag f_lseek f_mkdir f_mount '
            'follow_path f_open f_opendir f_read f_readdir f_rename f_stat f_sync f_truncate f_unlink f_write get_fat '
            'get_fileinfo get_ldnumber inc_share init_alloc_info ld_64 load_xdir mount_volume move_window put_fat put_utf '
            'remove_chain store_xdir sync_fs validate')


def check8():
    n = 8
    conf = [l.split('/*')[0].strip() for l in SRC['ffconf.h']]
    for d in ('#define FF_FS_READONLY\t0', '#define FF_USE_MKFS\t\t0', '#define FF_USE_EXPAND\t0', '#define FF_USE_CHMOD\t0',
              '#define FF_USE_LABEL\t0', '#define FF_USE_FORWARD\t0', '#define FF_USE_STRFUNC\t0', '#define FF_FS_REENTRANT\t0',
              '#define FF_USE_TRIM\t\t0', '#define FF_MULTI_PARTITION\t0', '#define FF_FS_LOCK\t\t16', '#define FF_USE_FIND\t\t0'):
        if conf.count(d.strip()) != 1:
            fail(n, f'source/ffconf.h: {d!r} not present exactly once')
    if os.path.exists('third_party/fatfs/ffconf.h'):
        fail(n, 'third_party/fatfs/ffconf.h exists (ff.h would include it instead of source/ffconf.h)')
    prov = open('third_party/fatfs/PROVENANCE.txt').read()
    for f in ('ff.c', 'ff.h', 'ffunicode.c', 'diskio.h', 'LICENSE.txt'):
        h = hashlib.sha256(open('third_party/fatfs/' + f, 'rb').read()).hexdigest()
        if f'{h}  {f}' not in prov:
            fail(n, f'third_party/fatfs/{f} sha256 {h} not recorded in PROVENANCE.txt')
    got = sorted({re.sub(r'\.(constprop|isra|part)\.\d+', '', s) for s in syms(f'{BUILD}/ff.o', {'T', 't'})})
    if got != sorted(FF_FUNCS.split()):
        fail(n, f'ff.o functions {got} (want the pinned set: extra {sorted(set(got) - set(FF_FUNCS.split()))})')
    defs = sorted(o for o in LIB if 'disk_write' in syms(f'{BUILD}/{o}.o', {'T'}))
    refs = sorted(o for o in LIB if 'disk_write' in syms(f'{BUILD}/{o}.o', {'U'}))
    if defs != ['diskio'] or refs != ['ff']:
        fail(n, f'disk_write defined by {defs} (want diskio), referenced by {refs} (want ff)')
    at(SRC['diskio.c'], '_Static_assert(FF_FS_READONLY == 0, "usbfs2rw: the read-write FatFs configuration (source/ffconf.h)");', n)
    ffc = open('third_party/fatfs/ff.c', 'rb').read()
    if (b'#define FA_MODIFIED\t0x40\t' not in ffc or b'#define FA_DIRTY\t0x80\t' not in ffc or
            '#define VFS_FA_MODIFIED 0x40' not in SRC['vfs.c'] or '#define VFS_FA_DIRTY 0x80' not in SRC['vfs.c']):
        fail(n, 'vfs.c VFS_FA_MODIFIED / VFS_FA_DIRTY must equal ff.c FA_MODIFIED 0x40 / FA_DIRTY 0x80')
    print(f'check 8: FatFs R0.16 read-write (ffconf.h: no mkfs/expand/chmod/label/forward/strfunc/find/trim/multi-partition, '
          f'FF_FS_LOCK 16; static asserts in diskio.c), sources match PROVENANCE sha256; ff.o defines exactly the '
          f'{len(FF_FUNCS.split())} pinned functions (no f_mkfs/f_fdisk/f_setlabel/f_chmod/f_utime/f_expand); disk_write '
          f'defined only by diskio.o, called only by ff.o')


# ---------------------------------------------------------------- check 9
def check9():
    n = 9
    v = body(SRC['vfs.c'], 'int vfs_open(VfsFile* f, int vol, const char* path, int flags) {', n)
    if v[:4] != ['    memset(f, 0, sizeof(*f));', '    const int acc = flags & O_ACCMODE;',
                 '    if (acc != O_RDONLY && acc != O_WRONLY && acc != O_RDWR) return -EINVAL;',
                 '    if (acc == O_RDONLY && (flags & (O_CREAT | O_TRUNC | O_APPEND))) return -EINVAL;']:
        fail(n, 'vfs_open must check the access mode first')
    if (count(SRC['vfs.c'], 'f_open(') != 3 or count(SRC['vfs.c'], '    const FRESULT r = f_open(&fil, fp, FA_READ | FA_OPEN_EXISTING);') != 1
            or count(SRC['vfs.c'], '    FRESULT r = f_open(&fil, b, FA_WRITE | FA_OPEN_EXISTING);') != 1):
        fail(n, 'three f_open: vfs_open, the read-only one of vfs_first_cluster, the existing-file one of vfs_detach_twin')
    dt = body(SRC['vfs.c'], 'int vfs_detach_twin(int vol, const char* keep, const char* part) {', n)
    order = ['    if (ca == 0 || ca != cb) return -EINVAL;    // not a shared pair: never touched',
             '    FRESULT r = f_open(&fil, b, FA_WRITE | FA_OPEN_EXISTING);', '    fil.obj.sclust = 0;', '    fil.obj.objsize = 0;',
             '    r = f_close(&fil);', '    if (vfs_first_cluster(vol, part, &c2) || c2 != 0) return -EIO;',
             '    r = f_unlink(b);    // an empty file now: only its directory entry goes']
    if any(l not in dt for l in order) or [dt.index(l) for l in order] != sorted(dt.index(l) for l in order):
        fail(n, 'vfs_detach_twin: shared first cluster checked, entry detached (cluster 0, size 0), checked empty, THEN unlinked')
    vr = body(SRC['vfs.c'], 'int vfs_rename(int vol, const char* from, int vol2, const char* to) {', n)
    for l in ('    if (vol2 != vol) return -EXDEV;',
              '    if (exists(b, NULL) && !case_only(a, b)) return -EEXIST;    // never replaces an existing name'):
        at(vr, l, n, 'vfs_rename: ')
    # 5.4.0 (usbtool): the only exception is the same name in other ASCII letter case (the same FAT / exFAT entry)
    co = body(SRC['vfs.c'], 'static int case_only(const char* a, const char* b) {', n)
    for l in ('        if (x != y) return 0;', '        diff |= *a != *b;', '        if (!*a) return diff;'):
        at(co, l, n, 'case_only: ')
    ws = body(SRC['vfs.c'], 'long long vfs_seek(VfsFile* f, long long off, int whence) {', n)
    at(ws, '    if (f->writable && (unsigned long long)(base + off) > f_size(&f->fil)) return -EINVAL;    // no allocate-on-seek', n,
       'vfs_seek: ')
    d = SRC['devoptab.c']
    for op in ('link', 'chmod', 'fchmod', 'utimes', 'symlink'):
        ls = [l for l in d if l.startswith(f'static int d_{op}(')]
        if len(ls) != 1 or not ls[0].endswith('return notsup(r); }'):
            fail(n, f'devoptab d_{op} must only return ENOTSUP')
    for op, call in (('write', 'vfs_write((VfsFile*)fd, ptr, len)'), ('unlink', 'vfs_unlink(vol_of(r, a), a)'),
                     ('mkdir', 'vfs_mkdir(vol_of(r, a), a)'), ('rmdir', 'vfs_rmdir(vol_of(r, a), a)'),
                     ('ftruncate', 'vfs_ftruncate((VfsFile*)fd, (long long)l)'), ('fsync', 'vfs_fsync((VfsFile*)fd)'),
                     ('rename', 'vfs_rename(va, a, vb, b)')):
        if count(d, call) != 1:
            fail(n, f'devoptab d_{op} must call {call}')
    for f in ('.write_r = d_write,', '.unlink_r = d_unlink,', '.rename_r = d_rename,', '.mkdir_r = d_mkdir,',
              '.ftruncate_r = d_ftruncate,', '.rmdir_r = d_rmdir,', '.chmod_r = d_chmod,', '.fchmod_r = d_fchmod,',
              '.utimes_r = d_utimes,', '.link_r = d_link,', '.symlink_r = d_symlink,', '.fsync_r = d_fsync,'):
        if count(d, f) != 1:
            fail(n, f'devoptab table entry {f!r}')
    if count(d, 'usbfs2_lock();') != count(d, 'usbfs2_unlock();') or count(d, 'usbfs2_lock();') < 18:
        fail(n, 'every devoptab op holds the usbfs2 lock')
    print('check 9: vfs_open checks the access mode first (O_RDONLY + O_CREAT/O_TRUNC/O_APPEND refused); rename stays on '
          'one volume and never replaces; no allocate-on-seek; devoptab write/unlink/rename/mkdir/rmdir/ftruncate/fsync '
          '-> vfs.c under the lock, link/symlink/chmod/fchmod/utimes -> ENOTSUP')


# ---------------------------------------------------------------- check 10
def check10():
    n = 10
    dk = SRC['diskio.c']
    ip = body(dk, 'static int in_part(const Drive* d, LBA_t sector, UINT count) {', n)
    if ip != ['    return count != 0 && (uint64_t)sector < d->count && count <= d->count - sector;']:
        fail(n, 'diskio in_part: inside the partition, no overflow')
    dw = body(dk, 'DRESULT disk_write(BYTE pdrv, const BYTE* buff, LBA_t sector, UINT count) {', n)
    if dw != ['    Drive* d = drive(pdrv);', '    if (!d) return RES_NOTRDY;', '    if (d->blk->write_failed) return RES_WRPRT;',
              '    if (!buff || !in_part(d, sector, count)) return RES_PARERR;',
              '    const int rc = blk_write(d->blk, d->start + sector, count, buff);',
              '    return rc == BLK_OK ? RES_OK : rc == BLK_DEAD ? RES_NOTRDY : RES_ERROR;']:
        fail(n, 'disk_write: drive, write_failed latch, partition bounds, then blk_write at start + sector')
    dr = body(dk, 'DRESULT disk_read(BYTE pdrv, BYTE* buff, LBA_t sector, UINT count) {', n)
    at(dr, '    if (!buff || !in_part(d, sector, count)) return RES_PARERR;', n, 'disk_read: ')
    if count(dk, 'blk_write(') != 1 or count(dk, 'blk_read(') != 1 or any('CTRL_TRIM:' in l for l in dk):
        fail(n, 'diskio: one blk_write, one blk_read, no TRIM case')
    st = body(dk, 'DSTATUS disk_status(BYTE pdrv) {', n)
    at(st, '    return d->blk->write_failed ? STA_PROTECT : 0;', n, 'disk_status: ')
    bw = body(SRC['blk.c'], 'int blk_write(Blk* b, uint64_t lba, uint32_t count, const void* src) {', n)
    for l in ('    if (b->dead) return BLK_DEAD;', '    if (b->write_failed) return BLK_EIO;',
              '    if (!src || lba >= b->blocks || count > b->blocks - lba || lba + count > BLK_MAX_BLOCKS_10) return BLK_RANGE;',
              '    drop_lines(b, lba, count);'):
        at(bw, l, n, 'blk_write: ')
    if bw.index('    drop_lines(b, lba, count);') > bw.index('        const int rc = write10(b, lba, n, in);'):
        fail(n, 'blk_write drops cache lines before writing')
    w10 = body(SRC['blk.c'], 'static int write10(Blk* b, uint64_t lba, uint32_t count, const uint8_t* src) {', n)
    at(w10, '    b->write_failed = 1;', n, 'write10: ')
    at(w10, '    if (b->write_failed) return BLK_EIO;', n, 'write10: ')
    print('check 10: diskio range-checks every read and write against the mounted partition (in_part) before blk.c; a '
          'failed WRITE(10) latches write_failed (blk: no further WRITE(10); diskio: RES_WRPRT, STA_PROTECT); no TRIM; '
          'blk_write drops overlapping cache lines first')


# ---------------------------------------------------------------- check 11
def check11():
    n = 11
    if not SRCPIN:    # mutants.sh @host: the host tests (hotplug_test's fake server) must kill teardown-order mutants
        print('check 11: skipped (USBFS2_NO_SOURCE_PINS)')
        return
    want = ['    ulog(1, "teardown: interface");', '    ep_cancel_outstanding(&g_out);', '    ep_cancel_outstanding(&g_in);',
            '    close_obj("OUT endpoint", &g_out.s);', '    close_obj("IN endpoint", &g_in.s);', '    ep_release(&g_out);',
            '    ep_release(&g_in);', '    close_obj("interface", &g_iface);', '    close_event("OUT completion", &g_out.event);',
            '    close_event("IN completion", &g_in.event);']
    if body(U, NOIPA + 'void teardown_iface(void) {', n) != want:
        fail(n, 'teardown_iface order')
    if body(U, NOIPA + 'void teardown_session(void) {', n) != [
            '    ulog(1, "teardown: session");', '    close_event("client state", &g_state_event);',
            '    close_obj("client", &g_client);', '    close_root(&g_root);']:
        fail(n, 'teardown_session order')
    if body(U, 'void uhs2_close(void) {', n) != ['    uhs2_detach();', '    if (!g_open) return;', '    teardown_session();',
                                                 '    g_open = false;']:
        fail(n, 'uhs2_close: detach first, then the session')
    if count(U, 'teardown_session()') != 1 or count(U, 'teardown_iface()') != 1:
        fail(n, 'teardown_session only from uhs2_close; teardown_iface only from uhs2_detach')
    rel = body(U, NOIPA + 'void ep_release(Ep* e) {', n)
    if rel.index('    if (e->outstanding) {') > rel.index('    free(e->rpage);'):
        fail(n, 'ep_release frees before checking outstanding')
    um = body(SRC['usbfs2.c'], 'static int unmount_locked(const char* why) {', n)
    order = ['    for (int i = 0; i < g_ms.nvol; i++) usbfs2_dev_remove(g_ms.vol[i].vol);',
             '    ms_unmount(&g_ms);    // vfs_unmount syncs and closes every file still open',
             '        rc = blk_sync(&g_blk) == BLK_OK && !g_blk.write_failed ? 0 : -1;', '    blk_kill(&g_blk, why);',
             '    uhs2_detach();']
    idx = [um.index(l) if l in um else -1 for l in order]
    if -1 in idx or idx != sorted(idx) or 'uhs2_close();' in ' '.join(um) or count(um, '    uhs2_detach();') != 1:
        fail(n, 'unmount: devices removed, files synced + closed, SYNCHRONIZE CACHE, blk killed, interface released '
                '(the client session stays open)')
    vu = body(SRC['vfs.c'], 'void vfs_unmount(int vol) {', n)
    if '            const FRESULT r = f_close(&f->fil);' not in vu:
        fail(n, 'vfs_unmount syncs + closes the open files of the volume')
    print('check 11: teardown: cancel outstanding OUT/IN, Close OUT/IN endpoints, THEN tmemClose + free (kept when a '
          'transfer is unconfirmed), Close interface, endpoint events; session (only at exit): state event, client, '
          'root; unmount = devices removed, open files synced + closed, ONE SYNCHRONIZE CACHE(10), interface released, '
          'client session kept')


# ---------------------------------------------------------------- check 12
def calls_from(F, roots):
    """Every function reachable through direct calls (machine code) from roots, the roots included."""
    seen, todo = set(), list(roots)
    while todo:
        f = todo.pop()
        if f in seen or f not in F:
            continue
        seen.add(f)
        todo.extend(c for c in (callee(i) for i in F[f]) if c)
    return seen


def check12(F):
    n = 12
    h = open('source/usbhs2.h').read()
    if SRCPIN and (h.count('#define USBHS2_MAX_ATTACHES 32   // v4 hot-swap: interfaces acquired per process (HOTPLUG.md); every one is closed again') != 1
            or h.count('#define USBHS2_ATTACH_GAP_MS 1000    // v4: at least this long between two attach attempts') != 1):
        fail(n, 'usbhs2.h: USBHS2_MAX_ATTACHES 32 and USBHS2_ATTACH_GAP_MS 1000')
    if SRCPIN:
        ua = body(U, 'int uhs2_attach(void) {', n)
        head = ['    if (!g_open || g_attached) return -1;', '    if (g_latched || g_attaches >= USBHS2_MAX_ATTACHES) {']
        if ua[:2] != head:
            fail(n, 'uhs2_attach must start with the attached / latched / bound refusal')
        for l in ('    if (!gap_passed()) {', '    g_last_try_tick = armGetSystemTick();',
                  '    if (!ep_reset(&g_out, "OUT") || !ep_reset(&g_in, "IN") || serviceIsActive(&g_iface)) {',
                  '    if (g_pick.id == g_last_detached_id) {', '    g_out.attach_no = g_in.attach_no = g_attaches;'):
            at(ua, l, n, 'uhs2_attach: ')
        k = {l: ua.index(l) for l in ('    if (!gap_passed()) {', '    g_last_try_tick = armGetSystemTick();',
                                      '    Result rc = client_cmd1_profile(&g_client);', '    if (g_pick.id == g_last_detached_id) {',
                                      '    rc = client_cmd2_acquire(&g_client, &g_iface);')}
        if list(k.values()) != sorted(k.values()):
            fail(n, 'uhs2_attach order: gap check, attempt time, Query, same-id refusal, THEN Acquire')
        i = ua.index('    if (g_pick.id == g_last_detached_id) {')
        if '        return -1;' not in ua[i:i + 5]:
            fail(n, 'the same-id refusal returns before AcquireInterface')
        if body(U, 'static bool gap_passed(void) {', n) != [
                '    return g_last_try_tick == 0 || armTicksToNs(armGetSystemTick() - g_last_try_tick) >= USBHS2_ATTACH_GAP_MS * 1000000ULL;']:
            fail(n, 'gap_passed body')
        if body(U, 'int uhs2_attach_due(void) {', n) != [
                '    state_poll();',
                '    if (!g_open || g_attached || g_latched || g_attaches >= USBHS2_MAX_ATTACHES || !g_state_attach || !gap_passed())',
                '        return 0;', '    g_state_attach = false;', '    return 1;']:
            fail(n, 'uhs2_attach_due body')
        if body(U, 'static void state_poll(void) {', n) != [
                '    if (g_state_event == INVALID_HANDLE) return;',
                '    if (R_FAILED(svcWaitSynchronizationSingle(g_state_event, 0))) return;',
                '    svcResetSignal(g_state_event);', '    g_state_blk = g_state_attach = true;']:
            fail(n, 'state_poll latches the state event for both consumers')
        if body(U, 'int uhs2_state_changed(void) {', n) != ['    state_poll();', '    const bool c = g_state_blk;',
                                                          '    g_state_blk = false;', '    return c;']:
            fail(n, 'uhs2_state_changed consumes only the blk latch')
        if count(U, 'close_event("client state"') != 1 or count(U, 'close_event(') != 4:
            fail(n, 'the client state event is closed only in teardown_session (never on the open path)')
        uo = body(U, 'int uhs2_open(void) {', n)
        k = [i for i, l in enumerate(uo) if 'svcResetSignal(g_state_event)' in l]
        if len(k) != 1 or uo[k[0] - 1] != '        if (R_SUCCEEDED(rc)) {':
            fail(n, 'uhs2_open clears the state event only when its wait returned signalled')
        if count(U, 'g_state_attach = false') != 1 or count(U, 'g_state_blk = false') != 1:
            fail(n, 'each latch is cleared by its own consumer only')
        if body(U, 'static bool ep_reset(Ep* e, const char* name) {', n) != [
                '    if (serviceIsActive(&e->s) || e->event != INVALID_HANDLE || e->tm_made) return false;',
                '    *e = (Ep){.name = name, .event = INVALID_HANDLE};', '    return true;']:
            fail(n, 'ep_reset refuses while the old endpoint object, its event or its tmem is open')
        if body(U, 'void uhs2_detach(void) {', n) != ['    if (!g_attached) return;', '    teardown_iface();',
                                                    '    g_last_detached_id = g_pick.id;', '    g_attached = false;']:
            fail(n, 'uhs2_detach: teardown_iface, remember the released id; the session stays')
        if count(U, 'g_last_detached_id') != 3 or count(U, 'attach_no') != 4:
            fail(n, 'g_last_detached_id / attach_no use counts')
        if count(U, 'close_obj("client", &g_client);') != 1 or count(U, 'close_root(&g_root);') != 3:
            fail(n, 'the client is closed only in teardown_session; the root only there and on a failed open')
        u2 = SRC['usbfs2.c']
        for fn in ('static int mount_locked(void) {', 'static int unmount_locked(const char* why) {', 'int usbfs2_poll(void) {',
                   'int usbfs2_mount(void) {', 'int usbfs2_unmount(void) {'):
            if any('uhs2_close' in l or 'uhs2_open' in l for l in body(u2, fn, n)):
                fail(n, f'usbfs2.c {fn.split("(")[0].split()[-1]} must not close or reopen the usb:hs session')
        if count(u2, 'uhs2_close()') != 1 or 'uhs2_close();' not in ' '.join(body(u2, 'void usbfs2_exit(void) {', n)):
            fail(n, 'uhs2_close only from usbfs2_exit')
        pb = body(u2, 'int usbfs2_poll(void) {', n)
        for l in ('            (void)blk_probe(&g_blk);', '    } else if (g_inited && uhs2_attach_due()) {',
                  '        changed = mount_locked() >= 0;'):
            at(pb, l, n, 'usbfs2_poll: ')
        bp = body(SRC['blk.c'], 'int blk_probe(Blk* b) {', n)
        if bp[:3] != ['    if (b->dead) return BLK_DEAD;', '    uint32_t got;',
                      '    const int r = simple(b, "TEST UNIT READY", bot_cb_test_unit_ready, 6, 0, NULL, &got);']:
            fail(n, 'blk_probe: one TEST UNIT READY, nothing once dead')
    # machine code: the re-attach / detach / poll-side entry points never reach the session teardown
    bad = {'teardown_session', 'close_root', 'uhs2_close', 'smGetServiceWrapper', 'root_convert_domain', 'root_cmd0_domain',
           'client_cmd0_event'}
    for root in ('uhs2_attach', 'uhs2_detach', 'uhs2_attach_due', 'uhs2_state_changed'):
        if root not in F:
            fail(n, f'{root} not found in usbhs2.o')
        r = calls_from(F, [root]) & bad
        if r:
            fail(n, f'{root} reaches {sorted(r)} (machine code): the re-attach path must keep the client / root session')
    if 'teardown_session' not in calls_from(F, ['uhs2_close']):
        fail(n, 'uhs2_close does not reach teardown_session (instrument broken)')
    print(f'check 12: hot-swap: at most 32 interfaces per process, attempts >= 1000 ms apart, never the interface id '
          f'released last, a bind only on an endpoint object of the current attach (once), no new attach while an old '
          f'object is open; state event latched per consumer; idle TEST UNIT READY probe; machine code: uhs2_attach / '
          f'uhs2_detach / uhs2_attach_due / uhs2_state_changed never reach teardown_session / close_root / uhs2_close / '
          f'a new session (uhs2_close does)')


def main():
    dis = run([PREFIX + 'objdump', '-dr', f'{BUILD}/usbhs2.o'])
    F = functions(dis)
    check1()
    check2()
    check3(dis)
    check4()
    check5(F, dis)
    check6(F)
    check7(F)
    check8()
    check9()
    check10()
    check11()
    check12(F)
    print(f'lib: {BUILD}/libusbfs2rw.a sha256 {hashlib.sha256(open(BUILD + "/libusbfs2rw.a", "rb").read()).hexdigest()}')


main()
