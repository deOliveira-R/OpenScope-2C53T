#!/usr/bin/env python3
"""check_zero_wait.py - the hot code is in the zero-wait flash (OpenScope, flash census 2026-11-25).

With EOPB0=0xFE the AT32F403A reads only its first 128 KB of flash with no wait states; past it every
fetch waits. Measured: canvas_runs.o linked past that line made a live Y-T frame 37 ms instead of 23.6 ms.
ld/zero_wait_groups.ld puts the hot code first, in three ordered groups (per pixel; per record and ISR;
per frame), and at32f403a_app.ld ASSERTs each group's end. That catches a group that grew too big, not a
hot function the list does not name (a new helper in a new file links wherever the link order puts it).
This script reads the built ELF and its map and fails when:
  1. a group's end (_ezw_pixel, _ezw_record, _ezw_frame) is past the boundary (_flash_zw_end, read from
     the ELF, not typed again here);
  2. a function reachable from the roots below ends past the boundary, or is not inside the groups (it
     is fast only by link order, until something grows before it). The call graph is the disassembly's
     direct branches, the function addresses in literal pools, and the const function-pointer tables named
     in FUNCTION_TABLES (an edge from each function that loads the table to every function in it). Every
     address is resolved through the functions' extents, not objdump's label: a branch into the middle of
     another function (libgcc's __aeabi_ui2d into __adddf3) is a reference to it, and a direct branch from a
     reached function to flash that no function covers fails. The walk
     does not enter the functions in STOP (cold paths reachable from hot code: fatal errors, creation,
     enumeration, calibration), each with its reason;
  3. read-only data a reached function loads (and the data that data points to) is not inside the
     groups, unless DATA_LEFT_OUT names it with its reason;
  4. a section name in the group list places no input section of its object inside the groups (renamed,
     inlined away, or present only as a compiler clone such as NAME.isra.0, which only a NAME.* pattern
     takes), an object listed whole places nothing there, or a name in STOP or DATA_LEFT_OUT is not in the
     image. A section goes to the first statement that matches it, as in ld, so a name listed twice fails too.
  5. the group list is not the one the reach gives. Below its hand-written head the list is generated
     (--write-groups, `make zw-groups`): per class the input sections that hold a reached function, or one
     KEPT names, then the ones that hold its hot data; so nothing cold is placed and nobody keeps the list
     by hand. What is hot is said here: ROOTS, STOP, KEPT, DATA_LEFT_OUT.
Each failure names the function, its object, its class and the chain from its root. A function's class is
the hottest root class that reaches it.
It prints the groups' ends and the margin left to the boundary.
Exit: 0 ok, 1 a check failed, 2 usage.
"""
import argparse, bisect, collections, fnmatch, os, re, struct, subprocess, sys

# The roots of each class (census section 2), hottest first.
ROOTS = collections.OrderedDict([
    ('per pixel', (                       # every pixel or column of a frame
        'yt_paint_column', 'yt_paint_base', 'fft_paint_column', 'xy_paint', 'waterfall_blit',
        'cursor_layer_paint', 'canvas_draw_columns')),
    ('per record and ISR', (              # every record (acquisition task) and every interrupt
        'fpga_acq_task', 'EXINT0_IRQHandler', 'EXINT3_IRQHandler', 'USART2_IRQHandler',
        'USBFS_L_CAN1_RX0_IRQHandler', 'TMR3_GLOBAL_IRQHandler', 'SysTick_Handler', 'PendSV_Handler',
        'SVC_Handler', 'vTaskSwitchContext',
        'bus_poll')),                     # Bus: the read of its core's FIFO, per word (the rest of its turn: STOP)
    ('per frame', (                       # every display frame (20 a second) and the strip's refresh
        'display_frame',                  # the display loop's pass (main.c), and what it reaches by pointer:
        'draw_scope_live_frame', 'draw_scope_screen', 'draw_xy_screen', 'draw_fft_screen',
        'draw_waterfall_screen', 'draw_split_screen', 'scope_ui_strip_refresh',
        'scope_ui_cursor_row_refresh', 'scope_view_tick', 'scope_render')),
])
GROUP_START = '_ezw_start'
GROUP_END = {'per pixel': '_ezw_pixel', 'per record and ISR': '_ezw_record', 'per frame': '_ezw_frame'}
BOUNDARY = '_flash_zw_end'

# Const tables of function pointers the frame dispatches through.
FUNCTION_TABLES = ('yt_overlays', 'yt_base', 'k_renderers', 'k_half_draw')

# Reachable from hot code, but not hot: the walk stops here.
STOP = {
    'fault_assert':                  'configASSERT and fatal checks: runs once, then the unit restarts',
    'fault_crash':                   'the crash path: runs once, then the unit restarts',
    'vApplicationMallocFailedHook':  'fatal: the heap is exhausted',
    'vApplicationStackOverflowHook': 'fatal: a task overran its stack',
    'pvPortMalloc':                  'allocation: task and queue creation',
    'heap_take':                     "the FPGA design decoder's block, once per upload (drivers/heap_opt.h)",
    'heap_take_optional':            "an optional user's block at its first use: X-Y, the mask, the CAN readout (drivers/heap_opt.h)",
    '_malloc_r':                     "nano-printf grows a buffer only for a growable string, never sniprintf's",
    '_realloc_r':                    "nano-printf grows a buffer only for a growable string, never sniprintf's",
    '_free_r':                       "nano-printf grows a buffer only for a growable string, never sniprintf's",
    'xQueueCreateMutex':             'creation, once per object',
    'xQueueGenericCreate':           'creation, once per object',
    'usbd_core_setup_handler':       'USB enumeration and control requests, at plug-in',
    'usbd_reset_handler':            'USB bus reset, at plug-in',
    'dfu_jump_to_bootloader':        'leaves the application',
    'dfu_restart_app':               'leaves the application',
    'ilcal_window':                  'interleave calibration capture, only while it runs',
    'mask_pf_teach_begin':           'mask teaching starts, per user action',
    'can_bus_analyse':               'CAN decoding: only with the CAN screen on, at its own rate',
    'can_scope_screen_line':         'CAN decoding: only with the CAN screen on, at its own rate',
    '__kernel_rem_pio2f':            'cosf/sinf past 2^7*pi/2 only; the hot callers (scope_freq, the FFT window) stay within 2*pi',
    # The display loop's pass (display_frame) compares every frame what the bars and the screen show (their
    # epochs and keys: hot) and paints them only when that changed; these painters are not per frame. (The
    # mask's pass/fail slot is: its epoch moves with every judged record while a mask is testing, so it is hot.)
    'draw_status_bar':               'the top bar: once a second and when a slot it shows changed',
    'draw_info_bar':                 'the bottom bar: when what it shows changed',
    'redraw_all':                    'the whole screen: on a command (a key, a change of view), never per frame',
    'gallery_ui_capture_run':        'a screenshot: the SAVE key',
    'lcd_panel_recover':             'the panel reset itself: once per event',
    'ui_popup_overlay_cancel':       'a popup dropped: on a change of mode or page',
    'fpga_meter_link_set':           "the meter link switched: when the screen's want changed",
    # The acquisition task's loop tests which design is in (hot) and gives the Bus instrument its turn here, once
    # per FPGA_BUS_POLL_MS: requests, the waveform, the deep capture. Its per-word part is the root bus_poll.
    'fpga_bus_service':              "the Bus instrument's turn: once per poll period, never with the scope",
    'bus_apply':                     "Bus: the decoder restarted, on a request or after a word out of step",
}

# Placed in a group although no root reaches them, each with its reason.
KEPT = {
    'fpga_bus_reader_enter': ('per record and ISR', "the Bus ring's reader side: its readers hold the ring against the acquisition task's feed"),
    'fpga_bus_reader_at':    ('per record and ISR', "the Bus ring's reader side"),
    'fpga_bus_reader_leave': ('per record and ISR', "the Bus ring's reader side"),
    'fpga_bus_take':         ('per record and ISR', "the Bus ring's reader side"),
}

# Hot read-only data deliberately left in the slow flash.
DATA_LEFT_OUT = {
    'prop_table':   'the property table (4.7 KB): each prop_get call reads one entry',
    'font_large':   'the popup title font (4.4 KB): only while a popup is up',
    'stock_tables': "the generator's wave tables (1.6 KB): read only to draw the status bar's small wave icon",
}

FLASH = (0x08000000, 0x08100000)    # the AT32F403A's internal flash, 1 MB

# ELF32 (the System V ABI): section and symbol types, and the size of a symbol table entry.
SHT_PROGBITS, SHT_SYMTAB = 1, 2
STT_NOTYPE, STT_OBJECT, STT_FUNC = 0, 1, 2
SHN_ABS = 0xFFF1
SYM_SIZE = 16


def run(*cmd):
    return subprocess.run(cmd, capture_output=True, text=True, check=True).stdout


class Image:
    """The ELF's functions and read-only data, keyed by address (a static name can repeat across files)."""

    def __init__(self, elf, mapfile, objdump):
        self.elf = elf
        self._elf()
        self._extents()
        self._graph(run(objdump, '-d', '--no-show-raw-insn', elf).splitlines())
        self._map(open(mapfile))

    def _elf(self):
        """The loaded sections and the symbol table. A symbol's ELF type says function or data (nm's
        letter does not: data placed in .text reads as code)."""
        raw = open(self.elf, 'rb').read()
        shoff, = struct.unpack_from('<I', raw, 0x20)
        shentsize, shnum = struct.unpack_from('<HH', raw, 0x2E)
        sh = [struct.unpack_from('<IIIIIIIIII', raw, shoff + i * shentsize) for i in range(shnum)]
        self.raw = raw
        self.secs = [(s[3], s[4], s[5]) for s in sh if s[1] == SHT_PROGBITS and s[3]]
        rows = []
        for s in sh:
            if s[1] != SHT_SYMTAB:
                continue
            strtab = sh[s[6]]
            for off in range(s[4], s[4] + s[5], SYM_SIZE):
                name, value, size, info, _, shndx = struct.unpack_from('<IIIBBH', raw, off)
                end = raw.index(b'\0', strtab[4] + name)
                rows.append((value, size, info & 0xF, shndx, raw[strtab[4] + name:end].decode()))
        self.addr = collections.defaultdict(list)  # name -> addresses (Thumb bit off)
        self.func = {}                     # address -> (name, size)
        self.data = {}                     # address -> (name, size), read-only data in flash
        self.marks = {}                    # linker symbols: name -> address
        placed = sorted({r[0] & ~1 for r in rows if r[2] in (STT_FUNC, STT_OBJECT)})
        for value, size, typ, shndx, name in rows:
            if typ == STT_NOTYPE and name.startswith('_') and (shndx == SHN_ABS or not size):
                self.marks[name] = value   # _flash_zw_end, _ezw_*, _etext
                continue
            a = value & ~1 if typ == STT_FUNC else value
            if not FLASH[0] <= a < FLASH[1]:
                continue
            if typ == STT_FUNC:
                if not size:               # an assembly function without .size: up to the next symbol
                    i = bisect.bisect_right(placed, a)
                    size = (placed[i] - a) if i < len(placed) else 0
                if size:
                    self.func.setdefault(a, (name, size))
                    self.addr[name].append(a)
            elif typ == STT_OBJECT and size:
                self.data.setdefault(a, (name, size))
                self.addr[name].append(a)
        self.data_at = sorted(self.data)

    def _extents(self):
        """The functions by start, to find the one an address is in. libgcc's assembly entry points overlap:
        __aeabi_dsub's declared extent begins a few instructions before __adddf3's and ends where it ends (it
        falls through into it), and the same holds for the other float entry pairs (fsub/fadd, l2d/ul2d,
        gedf2/ledf2/cmpdf2, ...). An address belongs to the innermost function that covers it, the one with
        the latest start, since that is the entry whose body it is; and an outer entry reaches every entry
        that starts inside its extent, which it runs into. objdump prints such a shared tail under the inner
        entry's name only, so without that edge the outer entry would lose it."""
        self.func_at = sorted(self.func)
        self.longest = max((s for _, s in self.func.values()), default=0)
        self.nested = collections.defaultdict(set)    # outer entry -> entries starting inside it
        for a in self.func_at:
            i = bisect.bisect_right(self.func_at, a)
            while i < len(self.func_at) and self.func_at[i] < a + self.func[a][1]:
                self.nested[a].add(self.func_at[i])
                i += 1

    def function_at(self, v):
        """The start of the innermost function whose extent covers address v, or None."""
        i = bisect.bisect_right(self.func_at, v) - 1
        while i >= 0 and self.func_at[i] + self.longest > v:
            a = self.func_at[i]
            if v < a + self.func[a][1]:
                return a
            i -= 1
        return None

    def read(self, addr, n):
        for a, o, s in self.secs:
            if a <= addr and addr + n <= a + s:
                return self.raw[o + addr - a:o + addr - a + n]
        return b''

    def data_containing(self, v):
        i = bisect.bisect_right(self.data_at, v) - 1
        if i >= 0 and self.data_at[i] <= v < self.data_at[i] + self.data[self.data_at[i]][1]:
            return self.data_at[i]
        return None

    def words(self, addr):
        s = self.data[addr][1]
        b = self.read(addr, s - s % 4)
        return [struct.unpack_from('<I', b, i)[0] for i in range(0, len(b), 4)]

    def _graph(self, lines):
        """The edges, from the disassembly's lines. Each instruction belongs to the function that covers its
        address and each target to the function that covers it (function_at): objdump's <name+offset> label
        names the nearest symbol, which can be another entry or a linker mark (main straddles _flash_zw_end)."""
        self.calls = collections.defaultdict(set)   # function -> functions it calls or takes
        self.loads = collections.defaultdict(set)   # function -> data it loads
        self.lost = collections.defaultdict(set)    # function -> flash branch targets no function covers
        insn = re.compile(r'^\s*([0-9a-f]+):\s+(.*)$')
        word = re.compile(r'\.word\s+0x([0-9a-f]+)')
        branch = re.compile(r'^(?:b|bl|blx|b\.[wn]|b[a-z]{2}(?:\.[wn])?|cbn?z)\s+(?:\w+,\s*)?([0-9a-f]+) <')
        for line in lines:
            m = insn.match(line)
            if not m:
                continue
            cur = self.function_at(int(m.group(1), 16))
            if cur is None:
                continue
            ins = m.group(2).strip()
            m = word.match(ins)
            if m:
                v = int(m.group(1), 16)
                f = self.function_at(v & ~1) if v & 1 else None
                if f is not None:
                    if f != cur:
                        self.calls[cur].add(f)
                else:
                    d = self.data_containing(v)
                    if d is not None:
                        self.loads[cur].add(d)
                continue
            m = branch.match(ins)
            if m:
                t = int(m.group(1), 16)
                f = self.function_at(t)
                if f is None:
                    if FLASH[0] <= t < FLASH[1]:
                        self.lost[cur].add(t)
                elif f != cur:
                    self.calls[cur].add(f)
        for a, inner in self.nested.items():
            self.calls[a] |= inner
        for t in FUNCTION_TABLES:
            for ta in self.addr.get(t, ()):
                targets = {w & ~1 for w in self.words(ta) if w & 1 and (w & ~1) in self.func}
                for f, ds in self.loads.items():
                    if ta in ds:
                        self.calls[f] |= targets

    def _map(self, lines):
        """Input sections of the map: (start, size, object, section) for .text* and .rodata*."""
        self.inputs = []
        self.archive = {}                  # a library member's object -> its archive
        pend = None
        sec_only = re.compile(r'^ (\.(?:text|rodata)\S*)\s*$')
        full = re.compile(r'^ (\.(?:text|rodata)\S*)?\s+0x([0-9a-f]{8,16})\s+0x([0-9a-f]+)\s+(\S+)\s*$')
        for line in lines:
            line = line.rstrip('\n')
            m = sec_only.match(line)
            if m:
                pend = m.group(1)
                continue
            m = full.match(line)
            if m and (m.group(1) or pend):
                obj = m.group(4)
                am = re.match(r'(.*)\((.+\.o)\)$', obj)
                if am:
                    self.archive[am.group(2)] = os.path.basename(am.group(1))
                self.inputs.append((int(m.group(2), 16), int(m.group(3), 16),
                                    am.group(2) if am else os.path.basename(obj), m.group(1) or pend))
            pend = None
        self.inputs.sort()
        self.input_at = [i[0] for i in self.inputs]

    def object_of(self, addr):
        i = bisect.bisect_right(self.input_at, addr) - 1
        if i >= 0 and self.inputs[i][0] <= addr < self.inputs[i][0] + self.inputs[i][1]:
            return self.inputs[i][2]
        return '?'

    def name(self, a):
        return (self.func.get(a) or self.data.get(a))[0]

    def size(self, a):
        return (self.func.get(a) or self.data.get(a))[1]

    def describe(self, a):
        return '%s (%s)' % (self.name(a), self.object_of(a))


def addresses(img, names):
    return {a for n in names for a in img.addr.get(n, ())}


def reach(img):
    """Class and parent of every reached function, hottest class first."""
    stop = addresses(img, STOP)
    cls, parent = {}, {}
    for c, roots in ROOTS.items():
        todo = sorted(addresses(img, roots))
        while todo:
            f = todo.pop()
            if f in cls or f in stop:
                continue
            cls[f] = c
            for g in sorted(img.calls.get(f, ())):
                if g not in cls and g not in stop:
                    parent.setdefault(g, f)
                    todo.append(g)
    return cls, parent


def hot_data(img, cls):
    """Read-only data loaded by reached functions, and the data whose start it holds (a pointer)."""
    left = addresses(img, DATA_LEFT_OUT)
    hot = {}
    todo = [(d, cls[f]) for f in cls for d in img.loads.get(f, ())]
    while todo:
        d, c = todo.pop()
        if d in hot or d in left:
            continue
        hot[d] = c
        for w in img.words(d):
            if w in img.data and w != d:
                todo.append((w, c))
    return hot


def chain(img, parent, f):
    out = [f]
    while parent.get(out[-1]) is not None:
        out.append(parent[out[-1]])
    return ' <- '.join(img.name(a) for a in out)


# A statement of the group list: *[/ or ARCHIVE:]OBJECT.o(PATTERN ...), across as many lines as it takes.
STATEMENT = re.compile(r'\*(?:/|[\w.]+\.a:)([\w.+-]+\.o)\(([^)]*)\)')
WHOLE = ('.text', '.text*')       # the patterns that take an object whole


def statements(text):
    """The group list's statements in order: (object, patterns), comments removed. A statement may span
    lines; reading line by line saw only the ones that fit on one."""
    text = re.sub(r'/\*.*?\*/', '', text, flags=re.S)
    return [(m.group(1), m.group(2).split()) for m in STATEMENT.finditer(text)]


def unplaced(stmts, inputs, start, end):
    """The listed names that place nothing in the groups. Each input section the map puts in [start, end)
    goes to the first statement and pattern that match it (ld's rule: the first match takes it), with ld's
    wildcards (fnmatch's * ? [...]). So .text.NAME takes only the section of that name and a clone
    (.text.NAME.isra.0) only a pattern that matches it, such as .text.NAME.*. A statement that takes the
    object whole is one name; each of the other patterns is one."""
    took = collections.Counter()
    for s, n, obj, sec in inputs:
        if not (start <= s < end and n):
            continue
        for i, (o, pats) in enumerate(stmts):
            if o != obj:
                continue
            p = next((p for p in pats if fnmatch.fnmatchcase(sec, p)), None)
            if p is not None:
                took[(i, '' if p in WHOLE else p)] += 1
                break
    out = []
    for i, (o, pats) in enumerate(stmts):
        if any(p in WHOLE for p in pats) and not took[(i, '')]:
            out.append('%s (listed whole)' % o)
        out += ['%s(%s)' % (o, p) for p in pats if p not in WHOLE and not took[(i, p)]]
    return out


# The compiler's own numbering at the end of a section name (a clone: NAME.isra.0, NAME.part.0,
# NAME.constprop.0; a function's static table: NAME.0; a switch table: CSWTCH.12) changes with unrelated edits
# of the file, so the list names such a section NAME.* .
NUMBERED = re.compile(r'^(\.(?:text|rodata)\..+?)\.(?:(?:isra|part|constprop|cold)\.)?\d+$')
LIST_WIDTH = 118                    # the group list's line length


def kept(img):
    """KEPT's functions by address, with their class."""
    return {a: c for n, (c, _) in KEPT.items() for a in img.addr.get(n, ())}


def group_list(img, cls, hot):
    """The group list the reach gives: per class, hottest first, the input sections that hold a reached (or
    KEPT) function, then the ones that hold its hot read-only data, by object. A section goes to the hottest
    class that has something in it. Only what is reached is named, so nothing cold comes in with a hot
    neighbour, except in a library member or an assembly object, which are one section each."""
    def section(a):
        i = bisect.bisect_right(img.input_at, a) - 1
        if i >= 0 and img.inputs[i][0] <= a < img.inputs[i][0] + img.inputs[i][1]:
            return img.inputs[i]
        return None
    order = list(ROOTS)
    code = {c: collections.defaultdict(dict) for c in order}    # class -> object -> {pattern: bytes}
    data = {c: collections.defaultdict(dict) for c in order}
    seen = set()
    members = sorted(list(cls.items()) + list(kept(img).items()), key=lambda fc: (order.index(fc[1]), fc[0]))
    for where, items in ((code, members), (data, sorted(hot.items(), key=lambda dc: (order.index(dc[1]), dc[0])))):
        for a, c in items:
            s = section(a)
            if s is None or (s[2], s[3]) in seen:
                continue
            seen.add((s[2], s[3]))
            m = NUMBERED.match(s[3])
            pat = m.group(1) + '.*' if m else s[3]
            where[c][s[2]][pat] = where[c][s[2]].get(pat, 0) + s[1]
    def statement(obj, pats):
        head = '    *%s%s(' % ((img.archive[obj] + ':') if obj in img.archive else '/', obj)
        lines, line = [], head
        for p in sorted(pats):
            if len(line) + len(p) + 1 > LIST_WIDTH and line.strip() != head.strip():
                lines.append(line.rstrip())
                line = ' ' * len(head)
            line += p + ' '
        lines.append(line.rstrip() + ')')
        return '\n'.join(lines)
    out = []
    for c in order:
        out.append('')
        out.append('/* %s: %s' % (c[0].upper() + c[1:], ', '.join(ROOTS[c])))
        out[-1] = '\n * '.join(textwrap_wrap(out[-1])) + ' */'
        for obj, pats in sorted(code[c].items(), key=lambda op: (-sum(op[1].values()), op[0])):
            out.append(statement(obj, pats))
        for obj, pats in sorted(data[c].items()):
            out.append(statement(obj, pats))
        out.append('%s = .;' % GROUP_END[c])
    return '\n'.join(out) + '\n'


def textwrap_wrap(text):
    import textwrap
    return textwrap.wrap(text, LIST_WIDTH - 3, break_long_words=False)


GENERATED_FROM = '%s = .;\n' % GROUP_START     # the group list file: its hand-written head ends with this line


def group_file(path, body):
    """The group list file's text with its generated part replaced by body."""
    text = open(path).read()
    i = text.index(GENERATED_FROM) + len(GENERATED_FROM)
    return text[:i] + body


def extent_bytes(img, fs):
    """Bytes the functions cover, an overlap (libgcc's nested entries, _extents) counted once."""
    total, reach_end = 0, 0
    for a in sorted(fs):
        e = a + img.size(a)
        total += max(0, e - max(a, reach_end))
        reach_end = max(reach_end, e)
    return total


def self_test():
    """The parse, the placement rule and the call graph on synthetic input (no ELF, no toolchain)."""
    bad = []

    def want(ok, what):
        if not ok:
            bad.append(what)

    # 1. statements span lines; comments go, also inside a statement
    text = ('/* *a.o(.text.commented) */\n'
            '    */a.o(.text.one .text.two\n'
            '          /* a note */ .text.three)\n'
            '    *libx.a:m.o(.text .text*)\n')
    want(statements(text) == [('a.o', ['.text.one', '.text.two', '.text.three']), ('m.o', ['.text', '.text*'])],
         'a statement across lines: %r' % statements(text))

    # 2. a name places a section only by an exact or wildcard match, the first statement takes it
    start, end = 0x1000, 0x2000
    inputs = [(0x1000, 8, 'a.o', '.text.one'), (0x1008, 8, 'a.o', '.text.clone.isra.0'),
              (0x1010, 8, 'm.o', '.text'), (0x1018, 0, 'a.o', '.text.empty'),
              (0x3000, 8, 'a.o', '.text.slow')]
    def names(group):
        return unplaced(statements(group), inputs, start, end)
    want(names('*/a.o(.text.one .text.clone.*) *libx.a:m.o(.text .text*)') == [], 'placed names: %r'
         % names('*/a.o(.text.one .text.clone.*) *libx.a:m.o(.text .text*)'))
    want(names('*/a.o(.text.one .text.clone)') == ['a.o(.text.clone)'], 'a clone takes only NAME.*')
    want(names('*/a.o(.text.one .text.gone)') == ['a.o(.text.gone)'], 'a stale name')
    want(names('*/a.o(.text.one .text.empty)') == ['a.o(.text.empty)'], 'an empty section places nothing')
    want(names('*/a.o(.text.one .text.slow)') == ['a.o(.text.slow)'], 'a section outside the groups')
    want(names('*/a.o(.text.one) */a.o(.text.one)') == ['a.o(.text.one)'], 'a name listed twice')
    want(names('*/z.o(.text .text*)') == ['z.o (listed whole)'], 'an object listed whole that places nothing')

    # 3. the call graph: libgcc's nested entries, a mid-function target, a label that names a linker mark
    img = Image.__new__(Image)
    img.func = {0x0801a418: ('__subdf3', 0x27a),         # falls through into __adddf3, same end
                0x0801a41c: ('__adddf3', 0x276),
                0x0801a694: ('__aeabi_ui2d', 0x1e),
                0x0801fe60: ('main', 0x40c),             # straddles _flash_zw_end (0x08020000)
                0x08001000: ('outer', 0x100),
                0x08001020: ('inner', 0x10),             # nearest start below 0x08001080, but ends before it
                0x08002000: ('caller', 0x40)}
    img.data, img.data_at, img.addr = {}, [], {}
    img._extents()
    img._graph([' 801a6a0:\tb.w\t801a554 <__adddf3+0x138>',
                ' 801a500:\tbne.n\t801a540 <__adddf3+0x124>',
                ' 8020010:\tb.n\t8020100 <_flash_zw_end+0x100>',
                ' 8002000:\tbl\t8001080 <inner+0x60>',
                ' 8002004:\tb.w\t8003000 <caller+0xfc0>',
                ' 8002008:\tbl\t20000100 <ram_fn>',
                ' 800200c:\t.word\t0x08001021'])
    want(img.function_at(0x0801a554) == 0x0801a41c, 'a shared tail belongs to the innermost entry')
    want(img.function_at(0x08001080) == 0x08001000, 'a target past the nearest function, inside an earlier one')
    want(img.calls[0x0801a694] == {0x0801a41c}, '__aeabi_ui2d into __adddf3+0x138: %r' % img.calls[0x0801a694])
    want(0x0801a41c in img.calls[0x0801a418], 'an outer entry reaches the entry it runs into')
    want(not img.calls[0x0801a41c] and not img.calls[0x0801fe60], 'a branch inside its own function is no edge')
    want(img.calls[0x08002000] == {0x08001000, 0x08001020}, 'mid-function call and literal: %r'
         % img.calls[0x08002000])
    want(img.lost == {0x08002000: {0x08003000}}, 'a flash target no function covers: %r' % dict(img.lost))
    want(extent_bytes(img, [0x0801a418, 0x0801a41c, 0x0801a694]) == 0x27a + 0x1e, 'nested bytes counted once')

    # 4. the generated list: the hottest class takes a section, a compiler-numbered name is NAME.*, a library
    #    member is named with its archive, data follows its class's code, KEPT is placed though unreached
    g = Image.__new__(Image)
    g.func = {0x100: ('pixel_fn', 8), 0x108: ('clone.isra.0', 8), 0x110: ('frame_fn', 8), 0x118: ('libfn', 8),
              0x120: ('cold_fn', 8), 0x128: ('kept_fn', 8)}
    g.data = {0x200: ('tab', 4), 0x204: ('CSWTCH.12', 4)}
    g.addr = {n: [a] for a, (n, _) in list(g.func.items()) + list(g.data.items())}
    g.inputs = [(0x100, 8, 'a.o', '.text.pixel_fn'), (0x108, 8, 'a.o', '.text.clone.isra.0'),
                (0x110, 8, 'b.o', '.text.frame_fn'), (0x118, 8, 'm.o', '.text'), (0x120, 8, 'a.o', '.text.cold_fn'),
                (0x128, 8, 'b.o', '.text.kept_fn'), (0x200, 4, 'a.o', '.rodata.tab'),
                (0x204, 4, 'b.o', '.rodata.CSWTCH.12')]
    g.input_at = [i[0] for i in g.inputs]
    g.archive = {'m.o': 'libx.a'}
    classes = list(ROOTS)
    saved = dict(KEPT)
    KEPT.clear()
    KEPT['kept_fn'] = (classes[1], 'self-test')
    text = group_list(g, {0x100: classes[0], 0x108: classes[2], 0x110: classes[2], 0x118: classes[2]},
                      {0x200: classes[0], 0x204: classes[2]})
    KEPT.clear()
    KEPT.update(saved)
    got = statements(text)
    want(got == [('a.o', ['.text.pixel_fn']), ('a.o', ['.rodata.tab']), ('b.o', ['.text.kept_fn']),
                 ('a.o', ['.text.clone.*']), ('b.o', ['.text.frame_fn']), ('m.o', ['.text']),
                 ('b.o', ['.rodata.CSWTCH.*'])], 'the generated list: %r' % got)
    want('*libx.a:m.o(.text)' in text and '*/a.o(.text.pixel_fn)' in text, 'archive and object prefixes')
    want('cold_fn' not in text, 'an unreached function is not placed')
    want([text.index(GROUP_END[c]) for c in classes] == sorted(text.index(GROUP_END[c]) for c in classes),
         "the groups' marks in class order")

    for b in bad:
        print('SELF-TEST FAIL  ' + b)
    print('check_zero_wait self-test: %s' % ('OK' if not bad else '%d failure(s)' % len(bad)))
    return 1 if bad else 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--elf')
    ap.add_argument('--map')
    ap.add_argument('--groups', help='the group list, ld/zero_wait_groups.ld')
    ap.add_argument('--objdump', default='arm-none-eabi-objdump')
    ap.add_argument('--self-test', action='store_true', help='test the checker itself on synthetic input')
    ap.add_argument('--write-groups', action='store_true',
                    help='write the group list the reach gives into --groups (then link again and check)')
    a = ap.parse_args()
    if a.self_test:
        return self_test()
    if not (a.elf and a.map and a.groups):
        ap.error('--elf, --map and --groups are required')
    img = Image(a.elf, a.map, a.objdump)
    for need in (BOUNDARY, GROUP_START) + tuple(GROUP_END.values()):
        if need not in img.marks:
            print('check_zero_wait: %s is not in %s (linked with ld/at32f403a_app.ld?)' % (need, a.elf))
            return 2
    zw = img.marks[BOUNDARY]
    fails = []

    # 1. the groups' ends
    print('zero-wait boundary 0x%08X; the groups start at 0x%08X' % (zw, img.marks[GROUP_START]))
    prev = img.marks[GROUP_START]
    for c, mark in GROUP_END.items():
        e = img.marks[mark]
        print('  %-19s ends 0x%08X (%s), %6d bytes' % (c, e, mark, e - prev))
        if e > zw:
            fails.append('group "%s" ends 0x%08X, past the boundary' % (c, e))
        prev = e
    print('  margin after the groups: %d bytes' % (zw - prev))

    # 2. reached functions
    for c, roots in ROOTS.items():
        for r in roots:
            if r not in img.addr:
                fails.append('root %s (%s) is not in the image' % (r, c))
    cls, parent = reach(img)
    if a.write_groups:
        text = group_file(a.groups, group_list(img, cls, hot_data(img, cls)))
        changed = text != open(a.groups).read()
        if changed:
            open(a.groups, 'w').write(text)
        print('check_zero_wait: %s %s' % (a.groups, 'written: link again, then check' if changed else 'is current'))
        return 0
    start = img.marks[GROUP_START]
    for f, c in sorted(cls.items()):
        for t in sorted(img.lost.get(f, ())):
            fails.append('%s: %s branches to 0x%08X, which no function covers; reached by %s'
                         % (c, img.describe(f), t, chain(img, parent, f)))
        if f + img.size(f) > zw:
            fails.append('%s: %s ends 0x%08X, past the boundary; reached by %s'
                         % (c, img.describe(f), f + img.size(f), chain(img, parent, f)))
        elif not start <= f < prev:
            fails.append('%s: %s is not in the groups (fast only by link order); reached by %s'
                         % (c, img.describe(f), chain(img, parent, f)))
    for c in ROOTS:
        print('  reached %-19s %6d bytes of code' % (c, extent_bytes(img, [f for f in cls if cls[f] == c])))

    # 3. hot read-only data
    hot = hot_data(img, cls)
    for d, c in sorted(hot.items()):
        if d + img.size(d) > zw:
            fails.append('%s data: %s, %d bytes, ends 0x%08X, past the boundary'
                         % (c, img.describe(d), img.size(d), d + img.size(d)))
        elif not start <= d < prev:
            fails.append('%s data: %s is not in the groups (fast only by link order)' % (c, img.describe(d)))
    print('  hot read-only data  %6d bytes; left out: %s'
          % (sum(img.size(d) for d in hot), ', '.join(sorted(DATA_LEFT_OUT))))

    # 4. the names are current
    stmts = statements(open(a.groups).read())
    for n in unplaced(stmts, img.inputs, start, prev):
        fails.append('the group list names %s, which places nothing in the groups (renamed, inlined, or a '
                     'clone only NAME.* takes?)' % n)
    for n in sorted(set(STOP) | set(DATA_LEFT_OUT) | set(KEPT)):
        if n not in img.addr:
            fails.append('%s is named in STOP, DATA_LEFT_OUT or KEPT but is not in the image' % n)
    if open(a.groups).read() != group_file(a.groups, group_list(img, cls, hot)):
        fails.append('the group list is not the one the reach gives (something cold is placed, or the order '
                     'differs): make zw-groups')

    for f in fails:
        print('FAIL: ' + f)
    print('check_zero_wait: %s' % ('OK' if not fails else '%d failure(s)' % len(fails)))
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())
