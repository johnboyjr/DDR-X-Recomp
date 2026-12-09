#!/usr/bin/env python3
"""DDR X recompiler: turns the game's PS2 program (SLUS_217.67, from the player's
own disc) into C code that builds with our runtime (rt/). Nothing of the game is
shipped with this tool; it reads the player's file.

Usage: python3 recomp.py SLUS_217.67 out_dir
(DATA00.BIN-DATA02.BIN next to SLUS_217.67 are recompiled too: see section 5, OVERLAYS)

How it works, step by step:
  1. CODE RANGES  - where EE code is in the ELF (measured for SLUS-21767 v1.01).
  2. DISCOVERY    - function starts: entry, jal targets, code addresses built with
                    lui/addiu, code addresses stored in data, prologues after returns,
                    and branch targets that leave a function (fixpoint).
  3. JUMP TABLES  - 'jr reg' fed by a table load becomes a C switch.
  4. EMIT         - one C function per game function. MIPS delay slots are handled by
                    working out the branch condition first, then running the slot.
"""
import struct, sys, os

R = ['zero','at','v0','v1','a0','a1','a2','a3','t0','t1','t2','t3','t4','t5','t6','t7',
     's0','s1','s2','s3','s4','s5','s6','s7','t8','t9','k0','k1','gp','sp','fp','ra']

# ---------------------------------------------------------------- 1. CODE RANGES
# Measured in SLUS_217.67: EE code 0x100000-0x34E000; VU microcode (not EE code)
# 0x34E000-0x35E000; kernel-mode helpers 0x35E000-0x360200; start-up (constructor) code at 0x3E8000-0x3E8504; its pointer list follows at 0x3E8510.
CODE_RANGES = [(0x100008, 0x34E000), (0x35E000, 0x360200), (0x3E8000, 0x3E8504)]

# is this address inside one of the code ranges
def in_code(a):
    return any(s <= a < e for s, e in CODE_RANGES)

# the game's program file: its loadable segments, read by address
class Elf:
    def __init__(self, path):
        d = open(path, 'rb').read()
        phoff, = struct.unpack_from('<I', d, 28); phnum, = struct.unpack_from('<H', d, 44)
        self.entry, = struct.unpack_from('<I', d, 24)
        self.segs = []
        for i in range(phnum):
            t, off, va, pa, fs, ms, fl, al = struct.unpack_from('<8I', d, phoff + 32*i)
            if t == 1 and fs: self.segs.append((va, d[off:off+fs], ms))
        self.data = d
    # the 32-bit word at a game address, None if the file has nothing there
    def u32(self, a):
        for va, b, ms in self.segs:
            if va <= a and a + 4 <= va + len(b): return struct.unpack_from('<I', b, a - va)[0]
        return None

# a 16-bit immediate as a signed number
def sx16(v): return v - 0x10000 if v & 0x8000 else v

# ---------------------------------------------------------------- 2. DISCOVERY
# every (address, instruction word) in the code ranges
def words(e):
    for s, t in CODE_RANGES:
        for a in range(s, t, 4):
            w = e.u32(a)
            if w is not None: yield a, w

CALLS = ('jal', 'bal', 'ball')                    # transfers that are calls: the target is a function, execution goes on at pc + 8
# Before (found by a code review): bal / ball were emitted as a branch that also set ra -
# leaving the function made it a tail call and returned, so the caller's code after the call
# never ran. DDR X has none (checked: SLUS_217.67 and DATA00-02.BIN, 0 BGEZAL / BLTZAL /
# BGEZALL / BLTZALL in all code ranges), so its generated code is unchanged; this is for
# correctness only.
def branch_target(w, pc):
    """Return (kind, target) for a control transfer instruction, else None.
    kind: 'b' conditional branch, 'bl' branch likely, 'j' jump, 'jal' call,
    'bal' / 'ball' conditional call (BGEZAL / BLTZAL, likely forms; BAL = BGEZAL $zero):
    a call like jal - the callee returns to pc + 8 - only taken when the condition holds."""
    op = w >> 26; rs = (w >> 21) & 31; rt = (w >> 16) & 31
    off = (pc + 4 + (sx16(w & 0xffff) << 2)) & 0xffffffff
    if op == 1:
        if rt in (0, 1): return ('b', off)
        if rt in (2, 3): return ('bl', off)
        if rt in (16, 17): return ('bal', off)
        if rt in (18, 19): return ('ball', off)
    if op in (4, 5, 6, 7): return ('b', off)
    if op in (20, 21, 22, 23): return ('bl', off)
    if op == 2: return ('j', ((pc + 4) & 0xf0000000) | ((w & 0x3ffffff) << 2))
    if op == 3: return ('jal', ((pc + 4) & 0xf0000000) | ((w & 0x3ffffff) << 2))
    if op in (16, 17, 18) and rs == 8:          # bc0x / bc1x / bc2x
        return ('bl' if rt & 2 else 'b', off)
    return None

def find_jump_tables(e):
    """'jr rX' where rX was loaded from a table: lui/addiu base, sltiu bound.
    Returns {jr_pc: [targets]}."""
    tables = {}
    for pc, w in words(e):
        if (w & 0xfc1fffff) != 0x00000008: continue
        rx = (w >> 21) & 31
        if rx == 31: continue
        base = None; count = None; lw_reg = None
        # walk back up to 16 instructions
        regs_hi = {}
        seq = [(pc - 4*i, e.u32(pc - 4*i)) for i in range(16, 0, -1)]
        for a, x in seq:
            op = x >> 26; s = (x >> 21) & 31; t = (x >> 16) & 31
            if op == 15: regs_hi[t] = (x & 0xffff) << 16
            elif op == 9 and s in regs_hi: regs_hi[t] = (regs_hi[s] + sx16(x & 0xffff)) & 0xffffffff; base = regs_hi[t]
            elif op == 11: count = x & 0xffff                       # sltiu at,reg,N
            elif op == 35 and t == rx: lw_reg = s
        if base is None: continue
        tg = []
        n = count if count else 512
        for i in range(n):
            v = e.u32(base + 4*i)
            if v is None or not in_code(v) or v & 3: break
            tg.append(v)
        if tg:
            tables[pc] = (base, tg)
            if count: JT_BOUNDED.add(pc)
    return tables
JT_BOUNDED = set()   # switches whose size came from their sltiu bound (the others are guessed)

EXTRA_STARTS = set()   # main-program functions that only the overlays call (section 5)

# Find where every function starts (the list in the header, step 2). Returns the sorted starts and the jump tables. drop_false: leave out "starts" that are only reached by a branch from inside the function before them.
def discover(e, drop_false=True):
    starts = {e.entry} | set(a for a in EXTRA_STARTS if in_code(a))
    jt = find_jump_tables(e)
    jt_targets = set(t for b, tg in jt.values() for t in tg)
    jt_bases = {}
    for b, tg in jt.values(): jt_bases[b] = len(tg)
    for pc, w in words(e):
        bt = branch_target(w, pc)
        if bt and bt[0] in CALLS and in_code(bt[1]): starts.add(bt[1])
    # code addresses built with lui + addiu/ori (callbacks, thread entries)
    hi = {}
    for pc, w in words(e):
        op = w >> 26; s = (w >> 21) & 31; t = (w >> 16) & 31
        if op == 15: hi[t] = (pc, (w & 0xffff) << 16)
        elif op in (9, 13) and s in hi and pc - hi[s][0] < 0x100:
            v = (hi[s][1] + (sx16(w & 0xffff) if op == 9 else (w & 0xffff))) & 0xffffffff
            if in_code(v) and not v & 3 and v not in jt_targets: starts.add(v)
    # code addresses stored in data (function pointer tables), skipping jump tables
    skip = set()
    for b, n in jt_bases.items():
        for i in range(n): skip.add(b + 4*i)
    for va, b, ms in e.segs:
        for o in range(0, len(b) - 3, 4):
            a = va + o
            if in_code(a) or a in skip: continue
            v = struct.unpack_from('<I', b, o)[0]
            if in_code(v) and not v & 3 and v not in jt_targets:
                starts.add(v)
    # prologue right after a return (+ optional nop padding)
    for pc, w in words(e):
        if w == 0x03e00008:
            a = pc + 8
            while e.u32(a) == 0 and in_code(a + 4): a += 4
            x = e.u32(a)
            if x is not None and (x & 0xffff8000) == 0x27bd8000 and in_code(a): starts.add(a)
    starts = set(s for s in starts if in_code(s))
    # A "start" found only as a pointer-like value (lui/addiu pair or a data word) that is
    # not a jal target and has no stack-frame prologue, and that lies inside the range a
    # switch jumps over, is a false start: it would split the function in the middle of its
    # switch and turn the later cases into separate "functions" (wrong registers and stack).
    # This broke the 3D dancer loader (0x18B550, a false start at 0x18B670): Butterfly and
    # other 3D-stage songs hung on "1st STAGE".
    jal_t = set()
    for pc, w in words(e):
        bt = branch_target(w, pc)
        if bt and bt[0] in CALLS: jal_t.add(bt[1])
    # does a function prologue start here ("addiu sp,sp,-N")
    def prologue(a):
        x = e.u32(a); return x is not None and (x & 0xffff8000) == 0x27bd8000
    def after_return(a):              # right after 'jr ra' + delay slot (+ nop padding): a real boundary
        b = a - 8
        while b > 0 and e.u32(b + 4) == 0 and e.u32(b) == 0: b -= 4
        return e.u32(b) == 0x03e00008
    for pc, (b, tg) in (jt.items() if drop_false else ()):
        if pc not in JT_BOUNDED: continue
        lo, hi = min([pc] + tg), max(tg)
        if hi - lo > 0x2000: continue
        for s in [s for s in starts if lo < s <= hi]:
            if s not in jal_t and s != e.entry and not prologue(s) and not after_return(s): starts.discard(s)
    # fixpoint: branches leaving their function make new starts
    while True:
        ss = sorted(starts); added = False
        nxt = {ss[i]: (ss[i+1] if i + 1 < len(ss) else range_end(ss[i])) for i in range(len(ss))}
        for f in ss:
            for pc in range(f, min(nxt[f], range_end(f)), 4):
                w = e.u32(pc); bt = branch_target(w, pc) if w is not None else None
                if bt and bt[0] not in CALLS and in_code(bt[1]) and not (f <= bt[1] < nxt[f]):
                    if bt[1] not in starts: starts.add(bt[1]); added = True
                # switch-table cases that land outside this function become starts too
                if pc in jt:
                    for t in jt[pc][1]:
                        if not (f <= t < nxt[f]) and t not in starts: starts.add(t); added = True
        if not added: break
    return sorted(starts), jt

# the end of the code range an address is in (a function can't run past it)
def range_end(a):
    for s, t in CODE_RANGES:
        if s <= a < t: return t
    return a

# ---------------------------------------------------------------- 4. EMIT
# C text for a CPU register (r0 is always 0)
def r(n): return '0' if n == 0 else f'c->r[{n}]'

# Writes the C for one program (the main ELF or an overlay): starts = its function starts, jt = its jump tables, prefix = the C name prefix (F_ main program, O<id>_ overlays)
class Emit:
    def __init__(self, e, starts, jt, prefix='F_'):
        self.e = e; self.starts = starts; self.sset = set(starts); self.jt = jt; self.prefix = prefix

    # C name of the function at a game address
    def fn_name(self, a): return f'{self.prefix}{a:08X}'

    # the C lines for the function from f to end: a label for every branch target inside it, one line per instruction, branches (with their delay slot) through cti()
    def body(self, f, end):
        e = self.e
        labels = set(); dslabels = set()
        for pc in range(f, end, 4):
            w = e.u32(pc); bt = branch_target(w, pc)
            if bt and bt[0] not in CALLS and f <= bt[1] < end: labels.add(bt[1])
            if pc in self.jt:
                for t in self.jt[pc][1]:
                    if f <= t < end: labels.add(t)
        # delay-slot addresses that are also targets
        for pc in range(f, end, 4):
            w = e.u32(pc)
            if is_cti(w) and (pc + 4) in labels: dslabels.add(pc + 4)
        out = []
        pc = f
        while pc < end:
            w = e.u32(pc)
            if pc in labels and pc not in dslabels: out.append(f'L_{pc:08X}:;')
            if is_cti(w) and pc + 4 < end + 4:
                out.extend(self.cti(f, end, pc, w, labels, pc + 4 in dslabels))
                pc += 8
                if pc - 4 in dslabels:
                    pass
                continue
            out.append('  ' + self.insn(pc, w))
            pc += 4
        # ran off the end: continue into the next function
        out.append(f'  {self.fn_name(end)}(c); return;' if end in self.sset else '  rt_fell_off(c, 0x%08X); return;' % end)
        return out, labels

    def goto(self, f, end, t, labels, pc=None):
        # backward jumps inside a function poll for interrupts (busy-wait loops)
        if f <= t < end: return (f'{{ RT_POLLAT(c, 0x{t:08X}u); goto L_{t:08X}; }}' if pc is not None and t <= pc else f'goto L_{t:08X};')
        if t in self.sset: return f'{{ {self.fn_name(t)}(c); return; }}'
        return f'{{ rt_call(c, 0x{t:08X}u); return; }}'

    # C for a branch / jump / call at pc together with its delay slot. The condition is worked out first, then the slot runs, then the jump is taken ("likely" branches run the slot only when taken); hooks from overrides.txt are applied here
    def cti(self, f, end, pc, w, labels, ds_is_label):
        e = self.e
        ds = e.u32(pc + 4); dsx = self.insn(pc + 4, ds)
        op = w >> 26; rs = (w >> 21) & 31; rt = (w >> 16) & 31; rd = (w >> 11) & 31; fn = w & 63
        o = [f'  /* {pc:08X} */']
        nxt = pc + 8
        after = []
        if ds_is_label:
            # someone jumps straight into this delay slot: run it, then go on at pc+8
            after = [f'  goto L_{nxt:08X}_n;', f'L_{pc+4:08X}:;', '  ' + dsx, f'L_{nxt:08X}_n:;']
        # ---- jumps
        if op == 2:
            return o + ['  ' + dsx, '  ' + self.goto(f, end, branch_target(w, pc)[1], labels, pc)] + after
        if op == 3:
            t = branch_target(w, pc)[1]
            call = self.fn_name(t) + '(c);' if t in self.sset else f'rt_call(c, 0x{t:08X}u);'
            return o + [f'  c->r[31] = 0x{nxt:08X}u;', '  ' + dsx, '  ' + call] + after
        if op == 0 and fn == 8:      # jr
            if rs == 31:   # return to caller (the C call that got us here)
                return o + ['  ' + dsx, '  return;'] + after
            if pc in self.jt:
                base, tg = self.jt[pc]
                cases = ' '.join(f'case 0x{t:08X}u: goto L_{t:08X};' for t in sorted(set(tg)) if f <= t < end)
                return o + [f'  {{ u32 _t = (u32){r(rs)};', '  ' + dsx,
                            f'  switch (_t) {{ {cases} default: rt_call(c, _t); return; }} }}'] + after
            return o + [f'  {{ u32 _t = (u32){r(rs)};', '  ' + dsx, '  rt_call(c, _t); return; }'] + after
        if op == 0 and fn == 9:      # jalr
            return o + [f'  {{ u32 _t = (u32){r(rs)};', (f'  c->r[{rd}] = 0x{nxt:08X}u;' if rd else ''), '  ' + dsx,
                        '  rt_call(c, _t); }'] + after
        # ---- conditional branches
        bt = branch_target(w, pc)
        kind, t = bt
        cond = self.cond(w)
        if pc in BRANCH_HOOKS: cond = f'rt_br_{BRANCH_HOOKS[pc]}(c, {cond})'   # overrides.txt 'branch' line
        link = ''
        if kind in ('bal', 'ball'):                       # a conditional call: link, delay slot, call when taken, then on at pc + 8
            if f <= t < end and t != f:                   # (a call into the middle of its own function can't be a C call)
                raise ValueError(f'{pc:08X}: conditional call to {t:08X} inside its own function - not supported')
            call = f'{self.fn_name(t)}(c);' if t in self.sset else f'rt_call(c, 0x{t:08X}u);'
            link = f'c->r[31] = 0x{nxt:08X}u;'
            if kind == 'bal':
                return o + [f'  {{ int _c = {cond}; {link}', '  ' + dsx, f'  if (_c) {call} }}'] + after
            return o + [f'  if ({cond}) {{ {link}', '  ' + dsx, f'  {call} }}'] + after
        g = self.goto(f, end, t, labels, pc)
        if kind == 'b':
            return o + [f'  {{ int _c = {cond}; {link}', '  ' + dsx, f'  if (_c) {g} }}'] + after
        else:  # likely: slot runs only when taken
            return o + [f'  if ({cond}) {{ {link}', '  ' + dsx, f'  {g} }}'] + after

    # the C condition of a conditional branch instruction
    def cond(self, w):
        op = w >> 26; rs = (w >> 21) & 31; rt = (w >> 16) & 31
        S = lambda n: f'(s64){r(n)}'
        if op in (4, 20): return f'({r(rs)} == {r(rt)})'
        if op in (5, 21): return f'({r(rs)} != {r(rt)})'
        if op in (6, 22): return f'({S(rs)} <= 0)'
        if op in (7, 23): return f'({S(rs)} > 0)'
        if op == 1:
            if rt in (0, 2, 16, 18): return f'({S(rs)} < 0)'
            return f'({S(rs)} >= 0)'
        if op == 16: return '(rt_cpcond0(c) ' + ('!= 0)' if rt & 1 else '== 0)')
        if op == 17: return '((c->fcr31 >> 23) & 1' + (')' if rt & 1 else ' ^ 1)')
        if op == 18: return '(rt_cpcond2(c) ' + ('!= 0)' if rt & 1 else '== 0)')
        raise ValueError(hex(w))

    # ---------------- ordinary instructions
    def insn(self, pc, w):
        op = w >> 26; rs = (w >> 21) & 31; rt = (w >> 16) & 31; rd = (w >> 11) & 31; sa = (w >> 6) & 31; fn = w & 63
        imm = w & 0xffff; si = sx16(imm)
        S32 = lambda x: f'(u64)(s64)(s32)({x})'
        # "register n = v;" (writes to r0 are dropped, but v is still evaluated)
        def set_(n, v):
            return f'{r(n)} = {v};' if n else f'(void)({v});'
        A = f'(u32)({r(rs)} + {si})' if rs else f'(u32){si & 0xffffffff}u'
        if w == 0: return ';'
        if op == 0:
            if fn == 0: return set_(rd, S32(f'(u32){r(rt)} << {sa}'))
            if fn == 2: return set_(rd, S32(f'(u32){r(rt)} >> {sa}'))
            if fn == 3: return set_(rd, S32(f'(s32){r(rt)} >> {sa}'))
            if fn == 4: return set_(rd, S32(f'(u32){r(rt)} << ({r(rs)} & 31)'))
            if fn == 6: return set_(rd, S32(f'(u32){r(rt)} >> ({r(rs)} & 31)'))
            if fn == 7: return set_(rd, S32(f'(s32){r(rt)} >> ({r(rs)} & 31)'))
            if fn == 10: return f'if ({r(rt)} == 0) {set_(rd, r(rs))}'
            if fn == 11: return f'if ({r(rt)} != 0) {set_(rd, r(rs))}'
            if fn == 12: return f'rt_syscall(c, 0x{pc:08X}u);'
            if fn == 13: return f'rt_break(c, 0x{pc:08X}u);'
            if fn == 15: return ';'
            if fn == 16: return set_(rd, 'c->hi')
            if fn == 17: return f'c->hi = {r(rs)};'
            if fn == 18: return set_(rd, 'c->lo')
            if fn == 19: return f'c->lo = {r(rs)};'
            if fn == 20: return set_(rd, f'{r(rt)} << ({r(rs)} & 63)')
            if fn == 22: return set_(rd, f'{r(rt)} >> ({r(rs)} & 63)')
            if fn == 23: return set_(rd, f'(u64)((s64){r(rt)} >> ({r(rs)} & 63))')
            if fn == 24: return f'{{ s64 _p = (s64)(s32){r(rs)} * (s64)(s32){r(rt)}; c->lo = (u64)(s64)(s32)_p; c->hi = (u64)(s64)(s32)(_p >> 32); {set_(rd, "c->lo") if rd else ""} }}'
            if fn == 25: return f'{{ u64 _p = (u64)(u32){r(rs)} * (u64)(u32){r(rt)}; c->lo = (u64)(s64)(s32)_p; c->hi = (u64)(s64)(s32)(_p >> 32); {set_(rd, "c->lo") if rd else ""} }}'
            if fn == 26: return f'rt_div(c, (s32){r(rs)}, (s32){r(rt)}, 0);'
            if fn == 27: return f'rt_divu(c, (u32){r(rs)}, (u32){r(rt)}, 0);'
            if fn == 32 or fn == 33: return set_(rd, S32(f'(u32){r(rs)} + (u32){r(rt)}'))
            if fn == 34 or fn == 35: return set_(rd, S32(f'(u32){r(rs)} - (u32){r(rt)}'))
            if fn == 36: return set_(rd, f'{r(rs)} & {r(rt)}')
            if fn == 37: return set_(rd, f'{r(rs)} | {r(rt)}')
            if fn == 38: return set_(rd, f'{r(rs)} ^ {r(rt)}')
            if fn == 39: return set_(rd, f'~({r(rs)} | {r(rt)})')
            if fn == 40: return set_(rd, 'c->sa')                       # mfsa
            if fn == 41: return f'c->sa = (u32){r(rs)};'                # mtsa
            if fn == 42: return set_(rd, f'((s64){r(rs)} < (s64){r(rt)})')
            if fn == 43: return set_(rd, f'((u64){r(rs)} < (u64){r(rt)})')
            if fn in (44, 45): return set_(rd, f'{r(rs)} + {r(rt)}')
            if fn in (46, 47): return set_(rd, f'{r(rs)} - {r(rt)}')
            if 48 <= fn <= 54: return ';  /* trap: ignored */'
            if fn == 56: return set_(rd, f'{r(rt)} << {sa}')
            if fn == 58: return set_(rd, f'{r(rt)} >> {sa}')
            if fn == 59: return set_(rd, f'(u64)((s64){r(rt)} >> {sa})')
            if fn == 60: return set_(rd, f'{r(rt)} << {sa + 32}')
            if fn == 62: return set_(rd, f'{r(rt)} >> {sa + 32}')
            if fn == 63: return set_(rd, f'(u64)((s64){r(rt)} >> {sa + 32})')
        if op == 1:
            # MTSAB / MTSAH: the shift amount is (rs XOR imm), not rs + imm (EE manual; PCSX2 does
            # the same). DDR X's copy loop at 0014CB00 uses "mtsab t7, 1" with t7 = 1: shift 0, not 2.
            if rt == 24: return f'c->sa = ((u32){r(rs)} ^ (u32){si}) & 15;'      # mtsab
            if rt == 25: return f'c->sa = (((u32){r(rs)} ^ (u32){si}) & 7) * 2;' # mtsah
        if op in (8, 9): return set_(rt, S32(f'(u32){r(rs)} + {si}'))
        if op == 10: return set_(rt, f'((s64){r(rs)} < (s64){si})')
        if op == 11: return set_(rt, f'((u64){r(rs)} < (u64)(s64){si})')
        if op == 12: return set_(rt, f'{r(rs)} & 0x{imm:x}u')
        if op == 13: return set_(rt, f'{r(rs)} | 0x{imm:x}u')
        if op == 14: return set_(rt, f'{r(rs)} ^ 0x{imm:x}u')
        if op == 15: return set_(rt, S32(f'0x{imm << 16:x}u'))
        if op in (24, 25): return set_(rt, f'{r(rs)} + (u64)(s64){si}')
        # loads
        if op == 32: return set_(rt, f'(u64)(s64)(s8)MR8({A})')
        if op == 33: return set_(rt, f'(u64)(s64)(s16)MR16({A})')
        if op == 35 and pc in READ_HOOKS: return set_(rt, f'(u64)(s64)(s32)rt_read_{READ_HOOKS[pc]}({A}, MR32({A}))')   # overrides.txt 'read' line
        if op == 35: return set_(rt, f'(u64)(s64)(s32)MR32({A})')
        if op == 36 and pc in READ_HOOKS: return set_(rt, f'(u64)rt_read_{READ_HOOKS[pc]}({A}, MR8({A}))')   # overrides.txt 'read' line
        if op == 36: return set_(rt, f'(u64)MR8({A})')
        if op == 37: return set_(rt, f'(u64)MR16({A})')
        if op == 39: return set_(rt, f'(u64)MR32({A})')
        if op == 55: return set_(rt, f'MR64({A})')
        if op == 30: return f'rt_lq(c, {rt}, {A});'
        if op == 34: return f'rt_lwl(c, {rt}, {A});'
        if op == 38: return f'rt_lwr(c, {rt}, {A});'
        if op == 26: return f'rt_ldl(c, {rt}, {A});'
        if op == 27: return f'rt_ldr(c, {rt}, {A});'
        # stores
        if op == 40: return f'MW8({A}, (u8){r(rt)});'
        if op == 41: return f'MW16({A}, (u16){r(rt)});'
        if op == 43: return f'MW32({A}, (u32){r(rt)});'
        if op == 63: return f'MW64({A}, {r(rt)});'
        if op == 31: return f'rt_sq(c, {rt}, {A});'
        if op == 42: return f'rt_swl(c, {rt}, {A});'
        if op == 46: return f'rt_swr(c, {rt}, {A});'
        if op == 44: return f'rt_sdl(c, {rt}, {A});'
        if op == 45: return f'rt_sdr(c, {rt}, {A});'
        if op in (47, 51): return ';  /* cache / pref */'
        if op == 49: return f'c->fi[{rt}] = MR32({A});'                 # lwc1
        if op == 57: return f'MW32({A}, c->fi[{rt}]);'                  # swc1
        if op == 54: return f'rt_lqc2(c, {rt}, {A});'
        if op == 62: return f'rt_sqc2(c, {rt}, {A});'
        if op == 16: return f'rt_cop0(c, 0x{w:08X}u, 0x{pc:08X}u);'
        if op == 17: return self.cop1(w)
        if op == 18:
            if rs == 1: return f'rt_qmfc2(c, {rt}, {rd});'
            if rs == 5: return f'rt_qmtc2(c, {rt}, {rd});'
            if rs == 2: return f'rt_cfc2(c, {rt}, {rd});'
            if rs == 6: return f'rt_ctc2(c, {rt}, {rd});'
            return f'rt_vu0(c, 0x{w:08X}u);'
        if op == 28:
            if fn == 16: return set_(rd, 'c->hi1')
            if fn == 18: return set_(rd, 'c->lo1')
            if fn == 17: return f'c->hi1 = {r(rs)};'
            if fn == 19: return f'c->lo1 = {r(rs)};'
            if fn == 24: return f'{{ s64 _p = (s64)(s32){r(rs)} * (s64)(s32){r(rt)}; c->lo1 = (u64)(s64)(s32)_p; c->hi1 = (u64)(s64)(s32)(_p >> 32); {set_(rd, "c->lo1") if rd else ""} }}'
            if fn == 25: return f'{{ u64 _p = (u64)(u32){r(rs)} * (u64)(u32){r(rt)}; c->lo1 = (u64)(s64)(s32)_p; c->hi1 = (u64)(s64)(s32)(_p >> 32); {set_(rd, "c->lo1") if rd else ""} }}'
            if fn == 26: return f'rt_div(c, (s32){r(rs)}, (s32){r(rt)}, 1);'
            if fn == 27: return f'rt_divu(c, (u32){r(rs)}, (u32){r(rt)}, 1);'
            return f'rt_mmi(c, 0x{w:08X}u);'
        return f'rt_unknown(c, 0x{w:08X}u, 0x{pc:08X}u);'

    # C for a floating-point (COP1) instruction: moves, arithmetic with the PS2's clamping, compares, conversions
    def cop1(self, w):
        rs = (w >> 21) & 31; ft = (w >> 16) & 31; fs = (w >> 11) & 31; fd = (w >> 6) & 31; fn = w & 63
        F = lambda n: f'c->f[{n}]'
        if rs == 0: return f'{r(ft)} = (u64)(s64)(s32)c->fi[{fs}];' if ft else ';'
        if rs == 4: return f'c->fi[{fs}] = (u32){r(ft)};'
        if rs == 2: return f'{r(ft)} = (u64)(s64)(s32)(({fs} == 31) ? c->fcr31 : 0x2e30u);' if ft else ';'
        if rs == 6: return f'if ({fs} == 31) c->fcr31 = (u32){r(ft)};'
        if rs == 20 and fn == 32: return f'{F(fd)} = (float)(s32)c->fi[{fs}];'
        if rs == 16:
            if fn == 0: return f'{F(fd)} = fclamp({F(fs)} + {F(ft)});'
            if fn == 1: return f'{F(fd)} = fclamp({F(fs)} - {F(ft)});'
            if fn == 2: return f'{F(fd)} = fclamp({F(fs)} * {F(ft)});'
            if fn == 3: return f'{F(fd)} = rt_fdiv(c, {F(fs)}, {F(ft)});'
            if fn == 4: return f'{F(fd)} = sqrtf(fabsf({F(ft)}));'
            if fn == 5: return f'{F(fd)} = fabsf({F(fs)});'
            if fn == 6: return f'{F(fd)} = {F(fs)};'
            if fn == 7: return f'{F(fd)} = -{F(fs)};'
            if fn == 22: return f'{F(fd)} = rt_fdiv(c, {F(fs)}, sqrtf(fabsf({F(ft)})));'
            if fn == 24: return f'c->facc = fclamp({F(fs)} + {F(ft)});'
            if fn == 25: return f'c->facc = fclamp({F(fs)} - {F(ft)});'
            if fn == 26: return f'c->facc = fclamp({F(fs)} * {F(ft)});'
            if fn == 28: return f'{F(fd)} = fclamp(c->facc + {F(fs)} * {F(ft)});'
            if fn == 29: return f'{F(fd)} = fclamp(c->facc - {F(fs)} * {F(ft)});'
            if fn == 30: return f'c->facc = fclamp(c->facc + {F(fs)} * {F(ft)});'
            if fn == 31: return f'c->facc = fclamp(c->facc - {F(fs)} * {F(ft)});'
            if fn == 36: return f'c->fi[{fd}] = (u32)rt_cvtw({F(fs)});'
            if fn == 40: return f'{F(fd)} = fmaxf({F(fs)}, {F(ft)});'
            if fn == 41: return f'{F(fd)} = fminf({F(fs)}, {F(ft)});'
            if fn == 48: return 'c->fcr31 &= ~(1u << 23);'
            if fn == 50: return f'SETFC({F(fs)} == {F(ft)});'
            if fn == 52: return f'SETFC({F(fs)} < {F(ft)});'
            if fn == 54: return f'SETFC({F(fs)} <= {F(ft)});'
        return f'rt_unknown(c, 0x{w:08X}u, 0);'

# is this instruction a branch, jump or call (something with a delay slot)
def is_cti(w):
    if w is None: return False
    op = w >> 26; fn = w & 63; rs = (w >> 21) & 31; rt = (w >> 16) & 31
    if op == 0 and fn in (8, 9): return True
    if op == 1 and rt in (0, 1, 2, 3, 16, 17, 18, 19): return True
    if op in (2, 3, 4, 5, 6, 7, 20, 21, 22, 23): return True
    if op in (16, 17, 18) and rs == 8: return True
    return False

ENTER_HOOKS = {}    # function address -> name: rt_enter_<name>(c) runs first (overrides.txt 'enter')
BRANCH_HOOKS = {}   # pc -> name: this conditional branch is taken when rt_br_<name>(c, game's condition) says so (overrides.txt 'branch')
READ_HOOKS = {}   # pc -> name: this load (lbu or lw) goes through rt_read_<name>(address, value) (overrides.txt 'read')

def load_overrides():
    """overrides.txt: game functions replaced by the runtime, and single byte loads passed
    through the runtime ('read' lines; see the file)."""
    ov = {}
    p = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'overrides.txt')
    if os.path.exists(p):
        for line in open(p):
            line = line.split('#')[0].split()
            if len(line) >= 3 and line[1] == 'read': READ_HOOKS[int(line[0], 16)] = line[2]
            elif len(line) >= 3 and line[1] == 'branch': BRANCH_HOOKS[int(line[0], 16)] = line[2]
            elif len(line) >= 3 and line[1] == 'enter': ENTER_HOOKS[int(line[0], 16)] = line[2]
            elif len(line) >= 2: ov[int(line[0], 16)] = line[1]
    return ov

# ---------------------------------------------------------------- 5. OVERLAYS
# Three small extra programs sit next to SLUS_217.67 on the disc: DATA00.BIN (Options),
# DATA01.BIN (Information) and DATA02.BIN (Workout Mode). The game loads one at a time to
# the same address when that menu item is picked (loader: 0x1BEF00 -> 0x100B10 -> 0x100BD0).
# Header, read from the files (little-endian words): +0 'MWo3', +4 id (1..3), +8 load
# address (0xA8A000), +12 code size, +16 data size, +20 bss size, +24/+28 start-up list,
# +32 name; code starts at +0x40. Each overlay is recompiled like the main program, with
# its own function names (O<id>_<address>); the runtime picks the table by the id found in
# memory at the load address (rt.c, rt_call).
OVERLAY_FILES = ('DATA00.BIN', 'DATA01.BIN', 'DATA02.BIN')
# one DATAxx.BIN overlay, read like an Elf (same u32 interface) so discovery and Emit work on it unchanged
class Overlay:
    def __init__(self, path):
        d = open(path, 'rb').read()
        magic, self.id, self.base, self.text, self.dsize, self.bss = struct.unpack_from('<6I', d, 0)
        if magic != 0x336F574D: raise ValueError(path + ': not an MWo3 overlay')
        self.segs = [(self.base, d, len(d) + self.bss)]
        self.entry = self.base + 0x40
        self.code = (self.base + 0x40, self.base + 0x40 + self.text)
    u32 = Elf.u32

def recompile_overlay(path, out):
    """Returns (id, base, end, [(address, name)], file name)."""
    global CODE_RANGES
    o = Overlay(path)
    saved, saved_b = CODE_RANGES, set(JT_BOUNDED)
    CODE_RANGES = [o.code]; JT_BOUNDED.clear()
    try:
        starts, jt = discover(o)
        em = Emit(o, starts, jt, prefix=f'O{o.id}_')
        name = f'ovl_{o.id}.c'
        with open(os.path.join(out, name), 'w') as f:
            f.write(f'/* generated by recomp.py from the player\'s own {os.path.basename(path)} (overlay {o.id}) */\n#include "funcs.h"\n')
            for a in starts: f.write(f'static void {em.fn_name(a)}(Ctx *c);\n')
            for i, a in enumerate(starts):
                end = starts[i + 1] if i + 1 < len(starts) else o.code[1]
                lines, _ = em.body(a, end)
                f.write(f'\nstatic void {em.fn_name(a)}(Ctx *c) {{\n' + '\n'.join(lines) + '\n}\n')
            f.write(f'\nconst FnEntry rt_ovl{o.id}_table[] = {{\n')
            for a in starts: f.write(f'  {{0x{a:08X}u, {em.fn_name(a)}}},\n')
            f.write(f'}};\nconst int rt_ovl{o.id}_count = {len(starts)};\n')
        print(f'overlay {o.id} ({os.path.basename(path)}): {len(starts)} functions, {len(jt)} jump tables')
        return o.id, o.base, o.code[1], name
    finally:
        CODE_RANGES = saved; JT_BOUNDED.clear(); JT_BOUNDED.update(saved_b)

# recomp.py SLUS_217.67 out_dir: discover, emit the C files (code_NNN.c, funcs table, ovl_N.c, ovl.c) and files.txt, the list build.bat compiles
def main():
    src, out = sys.argv[1], sys.argv[2]
    ov = load_overrides()
    os.makedirs(out, exist_ok=True)
    e = Elf(src)
    # functions of the main program that only an overlay calls (jal): make sure they exist
    odir = os.path.dirname(os.path.abspath(src))
    for n in OVERLAY_FILES:
        p = os.path.join(odir, n)
        if not os.path.exists(p): continue
        o = Overlay(p)
        for pc in range(o.code[0], o.code[1], 4):
            bt = branch_target(o.u32(pc), pc)
            if bt and bt[0] == 'jal' and in_code(bt[1]): EXTRA_STARTS.add(bt[1])
    starts, jt = discover(e)
    # Also keep every function start the old analysis found (without dropping false starts),
    # each with its old extent, so an address reached only by a pointer still has a function
    # (the copy inside its real function is what normal calls use).
    old, _ = discover(e, drop_false=False)
    kept = set(starts)
    nxt_new = {a: (starts[i+1] if i + 1 < len(starts) else None) for i, a in enumerate(starts)}
    nxt_old = {a: (old[i+1] if i + 1 < len(old) else None) for i, a in enumerate(old)}
    allf = sorted(set(starts) | set(old))
    # where the function starting at a ends: the next start, or the end of its code range
    def fn_end(a):
        n = nxt_new[a] if a in kept else nxt_old[a]
        return n if n is not None and n <= range_end(a) else range_end(a)
    em = Emit(e, allf, jt)
    print(f'{len(starts)} functions (+{len(allf) - len(starts)} extra entry points), {len(jt)} jump tables')
    starts = allf
    with open(os.path.join(out, 'funcs.h'), 'w') as h:
        h.write('/* generated by recomp.py from the player\'s own SLUS_217.67 */\n#pragma once\n#include "rt.h"\n')
        for a in starts: h.write(f'void {em.fn_name(a)}(Ctx *c);\n')
    per = 400; files = []
    for i in range(0, len(starts), per):
        name = f'code_{i // per:03d}.c'; files.append(name)
        with open(os.path.join(out, name), 'w') as f:
            f.write('#include "funcs.h"\n')
            for j, a in enumerate(starts[i:i+per]):
                end = fn_end(a)
                if a in ov:
                    lines = ['  return;  /* override (overrides.txt) */'] if ov[a] == 'return' else [f'  hle_{ov[a]}(c);  /* override (overrides.txt) */']
                    if ov[a] != 'return': f.write(f'void hle_{ov[a]}(Ctx *c);\n')
                else:
                    lines, _ = em.body(a, end)
                    if a in ENTER_HOOKS: lines.insert(0, f'  rt_enter_{ENTER_HOOKS[a]}(c);   /* overrides.txt enter */')
                f.write(f'\nvoid {em.fn_name(a)}(Ctx *c) {{\n' + '\n'.join(lines) + '\n}\n')
    with open(os.path.join(out, 'table.c'), 'w') as f:
        f.write('#include "funcs.h"\n/* address -> recompiled function, sorted for binary search */\n')
        f.write(f'const FnEntry rt_fn_table[] = {{\n')
        for a in starts: f.write(f'  {{0x{a:08X}u, {em.fn_name(a)}}},\n')
        f.write(f'}};\nconst int rt_fn_count = {len(starts)};\n')
        f.write(f'const u32 rt_entry = 0x{e.entry:08X}u;\n')
    # overlays: the DATA0x.BIN files next to SLUS_217.67 (same folder of the extracted disc)
    ovls = []
    for n in OVERLAY_FILES:
        p = os.path.join(odir, n)
        if os.path.exists(p): ovls.append(recompile_overlay(p, out))
        else: print(f'note: {n} not found next to {os.path.basename(src)} - its menu (Options / Information / Workout) will not open')
    with open(os.path.join(out, 'ovl.c'), 'w') as f:
        f.write('#include "funcs.h"\n/* overlays: id, address range, function table (see recomp.py section 5) */\n')
        for i, b, e_, n in ovls: f.write(f'extern const FnEntry rt_ovl{i}_table[]; extern const int rt_ovl{i}_count;\n')
        f.write('const OvlEntry rt_ovl_table[] = {\n')
        for i, b, e_, n in ovls: f.write(f'  {{{i}, 0x{b:08X}u, 0x{e_:08X}u, rt_ovl{i}_table, &rt_ovl{i}_count}},\n')
        f.write(f'  {{0, 0, 0, 0, 0}}\n}};\nconst int rt_ovl_count = {len(ovls)};\n')
    files += [n for i, b, e_, n in ovls] + ['ovl.c']
    with open(os.path.join(out, 'files.txt'), 'w') as f: f.write('\n'.join(files + ['table.c']))

if __name__ == '__main__':
    main()
