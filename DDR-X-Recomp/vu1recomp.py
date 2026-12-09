#!/usr/bin/env python3
"""VU1 recompiler for the DDR X recomp (our code; no game data inside).

The PS2's 3D unit (VU1) runs small programs that the game uploads. Until now we
interpreted them one instruction at a time, which was most of the cost of the 3D
stages. PCSX2 compiles them to machine code instead; this does the same ahead of
time: while you play, the runtime saves each VU1 routine it runs (the code a job
can reach from where it starts) into the vu1progs folder (from your own disc, it stays on your PC), and build.bat runs
this script to turn them into C (gen/vu1gen.h), which vu1.c includes.

The generated code does exactly what the interpreter in rt/vu1.c does, pair by
pair (same rounding, clamping, flag and branch-delay rules); it only skips the
work of decoding each instruction again every time it runs. test/vubench.c
checks that against recorded VU1 jobs.

Usage: python vu1recomp.py <vu1progs folder> <output vu1gen.h>
"""
import os, struct, sys

def fnv64(data):
    """same 64-bit hash as vu1_code_hash() in vu1.c (over 64-bit words)"""
    h = 0xCBF29CE484222325
    for (w,) in struct.iter_unpack('<Q', data):
        h = ((h ^ w) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h

# upper fast-path table (same as up_class in vu1.c)
K = [0,0,0,0, 1,1,1,1, 2,2,2,2, 3,3,3,3, 4,4,4,4, 5,5,5,5, 6,6,6,6,
     6,4,6,5, 0,2,0,2, 1,3,1,3, 0,2,6,4, 1,3,-1,5]
TS = [0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0,
      1,2,2,2, 1,1,2,2, 1,1,2,2, 3,3,3,3, 3,3,3,3]
K2 = [0,0,0,0, 1,1,1,1, 2,2,2,2, 3,3,3,3, -1,-1,-1,-1, -1,-1,-1,-1, 6,6,6,6,
      6,-1,6,-1, 0,2,0,2, 1,3,1,3, 0,2,6,-1, 1,3,-1,-1]
TS2 = [0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0,
       1,0,2,0, 1,1,2,2, 1,1,2,2, 3,3,3,0, 3,3,0,0]

# for an upper (float) instruction: which fast-path form it is, where its second operand comes from, and whether it writes the accumulator - the same sorting as dec_fill in rt/vu1.c
def up_class(w):
    fn = w & 63
    if fn < 0x30:
        return K[fn], TS[fn], 0
    if fn >= 0x3C:
        op2 = ((w >> 4) & 0x7C) | (w & 3)
        if op2 < 0x30:
            return K2[op2], TS2[op2], 1
    return -1, 0, 0

# is the upper half a NOP
def is_up_nop(w):
    fn = w & 63; op2 = ((w >> 4) & 0x7C) | (w & 3)
    return fn >= 0x3C and op2 in (0x2B, 0x2F)

# does the lower half do nothing (a NOP, or the pair's I bit says the lower word is a number, not an instruction)
def is_lo_nop(up, lo):
    if up >> 31: return True                      # I bit: lower word is data
    return (lo >> 31) and (lo & 63) >= 0x3C and ((((lo >> 4) & 0x7C) | (lo & 3)) == 0x30) and not ((lo >> 16) & 31)

def mac_used(code):
    """same rule as scan_code() in vu1.c"""
    for pc in range(0, 0x4000, 8):
        lo, up = struct.unpack_from('<II', code, pc)
        if up & 0x80000000: continue
        op = lo >> 25
        if not (lo >> 31) and op in (0x18, 0x1A, 0x1B): return True
    return False

# an 11-bit branch offset as a signed number
def imm11(w):
    v = w & 0x7FF
    return v - 0x800 if v & 0x400 else v

BRANCH_OPS = {0x20, 0x21, 0x24, 0x25, 0x28, 0x29, 0x2C, 0x2D, 0x2E, 0x2F}

def lower_c(lo, pc):
    """C for one lower instruction. Returns (code, kind): kind 'b' = may branch
    (code sets tk/bt), '' otherwise. Unlisted ops call the interpreter's lower()."""
    it = (lo >> 16) & 31; is_ = (lo >> 11) & 31; id_ = (lo >> 6) & 31
    ft, fs = it, is_
    d4 = (lo >> 21) & 15
    I15, S15, D15 = it & 15, is_ & 15, id_ & 15
    if lo >> 31:
        fn = lo & 63
        if fn < 0x3C:
            if fn == 0x30: return (f'VI[{D15}] = (u16)(VI[{S15}] + VI[{I15}]);' if id_ else ''), ''
            if fn == 0x31: return (f'VI[{D15}] = (u16)(VI[{S15}] - VI[{I15}]);' if id_ else ''), ''
            if fn == 0x32:
                imm5 = ((lo << 21) & 0xFFFFFFFF); imm5 = (imm5 - (1 << 32) if imm5 & 0x80000000 else imm5) >> 27
                return (f'VI[{I15}] = (u16)(VI[{S15}] + ({imm5}));' if it else ''), ''
            if fn == 0x34: return (f'VI[{D15}] = VI[{S15}] & VI[{I15}];' if id_ else ''), ''
            if fn == 0x35: return (f'VI[{D15}] = VI[{S15}] | VI[{I15}];' if id_ else ''), ''
            return f'lower(0x{lo:08X}u, 0x{pc:04X}, &bt);', ''
        op2 = ((lo >> 4) & 0x7C) | (lo & 3)
        if op2 == 0x30: return (f'wmask(&vf[{ft}], LD(&vf[{fs}]), {d4});' if ft else ''), ''
        if op2 == 0x34:
            c = f'{{ V4 *m = MEM(VI[{S15}]); ' + (f'wmask(&vf[{ft}], LD(m), {d4}); ' if ft else '') + (f'VI[{S15}]++; ' if S15 else '') + '}'
            return c, ''
        if op2 == 0x35:
            return f'{{ V4 *m = MEM(VI[{I15}]); wmask(m, LD(&vf[{fs}]), {d4}); ' + (f'VI[{I15}]++; ' if I15 else '') + '}', ''
        if op2 == 0x3D:
            if not ft: return '', ''
            return ' '.join(f'vf[{ft}].s[{i}] = (s16)VI[{S15}];' for i in range(4) if d4 & (8 >> i)), ''
        if op2 == 0x3C: return (f'VI[{I15}] = vf[{fs}].u[{(lo >> 21) & 3}] & 0xFFFF;' if I15 else ''), ''
        if op2 == 0x6C: return f'xgkick(VI[{S15}]);', ''
        if op2 in (0x3B, 0x7B): return '', ''                       # WAITQ / WAITP
        return f'lower(0x{lo:08X}u, 0x{pc:04X}, &bt);', ''
    op = lo >> 25; im = imm11(lo)
    if op == 0x00:
        return (f'{{ V4 *m = MEM(VI[{S15}] + ({im})); wmask(&vf[{ft}], LD(m), {d4}); }}' if ft else ''), ''
    if op == 0x01:
        return f'{{ V4 *m = MEM(VI[{I15}] + ({im})); wmask(m, LD(&vf[{fs}]), {d4}); }}', ''
    if op == 0x04:
        if not I15: return '', ''
        lanes = [i for i in range(4) if d4 & (8 >> i)]
        if not lanes: return '', ''
        return f'{{ V4 *m = MEM(VI[{S15}] + ({im})); VI[{I15}] = m->u[{lanes[-1]}] & 0xFFFF; }}', ''
    if op == 0x05:
        lanes = [i for i in range(4) if d4 & (8 >> i)]
        return f'{{ V4 *m = MEM(VI[{S15}] + ({im})); ' + ' '.join(f'm->u[{i}] = VI[{I15}];' for i in lanes) + ' }', ''
    if op == 0x08:
        u = ((lo >> 10) & 0x7800) | (lo & 0x7FF)
        return (f'VI[{I15}] = (u16)(VI[{S15}] + {u});' if I15 else ''), ''
    if op == 0x09:
        u = ((lo >> 10) & 0x7800) | (lo & 0x7FF)
        return (f'VI[{I15}] = (u16)(VI[{S15}] - {u});' if I15 else ''), ''
    tgt = (pc + 8 + im * 8) & 0xFFFFFFFF
    if op == 0x20: return f'tk = 1; bt = 0x{tgt:X}u;', 'b'
    if op == 0x21: return (f'VI[{I15}] = {(pc + 16) // 8}; ' if I15 else '') + f'tk = 1; bt = 0x{tgt:X}u;', 'b'
    if op == 0x24: return f'tk = 1; bt = VI[{S15}] * 8;', 'b'
    if op == 0x25: return f'{{ u32 t = VI[{S15}] * 8; ' + (f'VI[{I15}] = {(pc + 16) // 8}; ' if I15 else '') + 'tk = 1; bt = t; }', 'b'
    conds = {0x28: f'VI[{I15}] == VI[{S15}]', 0x29: f'VI[{I15}] != VI[{S15}]',
             0x2C: f'(s16)VI[{S15}] < 0', 0x2D: f'(s16)VI[{S15}] > 0',
             0x2E: f'(s16)VI[{S15}] <= 0', 0x2F: f'(s16)VI[{S15}] >= 0'}
    if op in conds: return f'bt = 0x{tgt:X}u; tk = {conds[op]};', 'b'
    return f'tk = lower(0x{lo:08X}u, 0x{pc:04X}, &bt);', 'b'

def upper_c(up, macu):
    """(compute code, commit code) for the upper instruction"""
    if is_up_nop(up): return '', ''
    k, ts, ao = up_class(up)
    if k < 0:
        return f'UpRes u; upper(0x{up:08X}u, &u);', 'upper_commit(&u);'
    ft = (up >> 16) & 31; fs = (up >> 11) & 31; fd = (up >> 6) & 31; bc = up & 3; d4 = (up >> 21) & 15
    T = {0: f'bcast(LD(&vf[{ft}]), {bc})', 1: '_mm_set1_ps(Q)', 2: '_mm_set1_ps(I)', 3: f'LD(&vf[{ft}])'}[ts]
    S = f'LD(&vf[{fs}])'
    R = {0: f'_mm_add_ps({S}, {T})', 1: f'_mm_sub_ps({S}, {T})',
         2: f'_mm_add_ps(LD(&acc), _mm_mul_ps({S}, {T}))', 3: f'_mm_sub_ps(LD(&acc), _mm_mul_ps({S}, {T}))',
         4: f'_mm_max_ps({S}, {T})', 5: f'_mm_min_ps({S}, {T})', 6: f'_mm_mul_ps({S}, {T})'}[k]
    comp = f'__m128 uv = sclamp({R});'
    # VF00 as destination: the result is dropped but the MAC flags are still set (as upper_commit)
    if ao: commit = f'wmask(&acc, uv, {d4});'
    elif fd: commit = f'wmask(&vf[{fd}], uv, {d4});'
    else: commit = ''
    commit += f' if (mac_used) mac = mac_of(uv, {d4});'
    return comp, commit

def region_hash(entry, pairs):
    """same as vu1_reach_hash() in vu1.c"""
    M = 0xFFFFFFFFFFFFFFFF; P = 0x100000001B3
    h = 0xCBF29CE484222325
    h = ((h ^ entry) * P) & M
    for idx, lo, up in pairs:
        w = lo | (up << 32)
        h = ((h ^ idx) * P) & M
        h = ((h ^ w) * P) & M
    return h

def gen_region(entry, pairs, name):
    """C for one traced routine: the pairs a job starting at `entry` can reach. A pc outside
    them hands over to the interpreter (VU1_EXIT) with the pending-branch and end-bit state."""
    have = {idx: (lo, up) for idx, lo, up in pairs}
    out = [f'static void {name}(u32 pc) {{   /* compiled VU1 routine (entry {entry * 8:04X}); same results as the interpreter */',
           '    int eb = 0, bp = 0; u32 bt = 0, pbt = 0; int tk = 0; (void)tk; (void)bt;',
           '    for (;;) switch (pc & 0x3FF8) {']
    idxs = sorted(have)
    for k, n in enumerate(idxs):
        lo, up = have[n]; pc = n * 8
        prevp = (n - 1) & 0x7FF
        prev_branch = prevp in have and not (have[prevp][1] >> 31) and lower_c(have[prevp][0], prevp * 8)[1] == 'b'
        comp, commit = upper_c(up, None)
        body = []
        if up >> 31:
            body.append(f'{{ u32 iv = 0x{lo:08X}u; memcpy(&I, &iv, 4); }}')
        body.append(comp)
        kind = ''
        if not is_lo_nop(up, lo):
            lc, kind = lower_c(lo, pc)
            if kind == 'b': body.append('tk = 0;')
            body.append(lc)
        body.append(commit)
        if kind == 'b': body.append('if (tk) { pbt = bt; bp = 2; }')
        body.append('VI[0] = 0;')
        if 'upper(' in comp or 'lower(' in ''.join(body):
            body.append('vf[0].f[0] = vf[0].f[1] = vf[0].f[2] = 0; vf[0].f[3] = 1.0f;')
        body.append(f'if (eb) {{ rt_vu1_pc = 0x{pc + 8:X}; return; }}')
        if up & 0x40000000: body.append('eb = 1;')
        if kind == 'b' or prev_branch:
            body.append('if (bp && --bp == 0) { pc = pbt; continue; }')
        nxt = (n + 1) & 0x7FF
        if not (k + 1 < len(idxs) and idxs[k + 1] == nxt):
            body.append(f'pc = 0x{nxt * 8:X}; continue;')     # next pair is not the next case: jump (or hand over)
        body = [b for b in body if b]
        out.append(f'    case 0x{pc:04X}: {{ ' + ' '.join(body) + ' }')
    out.append('    default: VU1_EXIT(pc & 0x3FF8, eb, bp, pbt); }')
    out.append('}')
    return '\n'.join(out)

# vu1recomp.py vu1progs_dir out.h: every saved VU1 program (.vur, written by the game while it runs, on the player's PC only) becomes one C function, listed in vu1gen_table with a hash of the code it was made from
def main():
    src, dst = sys.argv[1], sys.argv[2]
    files = sorted(f for f in os.listdir(src) if f.endswith('.vur')) if os.path.isdir(src) else []
    regions = {}
    for f in files:
        data = open(os.path.join(src, f), 'rb').read()
        if len(data) < 12: continue
        magic, entry, n = struct.unpack_from('<III', data, 0)
        if magic != 0x31525556 or len(data) != 12 + n * 12: continue
        pairs = [struct.unpack_from('<III', data, 12 + i * 12) for i in range(n)]
        regions[region_hash(entry, pairs)] = (entry, pairs)
    parts = ['/* generated by vu1recomp.py from the VU1 routines in vu1progs/ - do not edit */', '#define VU1GEN 1']
    table = []
    for h in sorted(regions)[:512]:
        entry, pairs = regions[h]
        name = f'vu1g_{h:016x}'
        parts.append(gen_region(entry, pairs, name))
        table.append(f'    {{ 0x{h:016X}ull, {name} }},')
    parts.append('static const struct { u64 hash; void (*fn)(u32); } vu1gen_table[] = {')
    parts += table
    parts.append('    { 0, 0 } };')
    text = '\n'.join(parts) + '\n'
    old = open(dst).read() if os.path.exists(dst) else None
    if old != text:
        open(dst, 'w').write(text)
    print(f'    VU1 routines compiled: {len(regions)}')

if __name__ == '__main__':
    main()
