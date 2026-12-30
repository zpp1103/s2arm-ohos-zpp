#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 S2Arm contributors
"""Unicorn execution tests + 5 negative controls for OHOS x18_leaf_rename.

Usage: python3 test_rewrite_x18_leaf.py <s2a-rewrite-bin> <out-dir>
Requires capstone and unicorn.
"""
from pathlib import Path
import os, re, struct, subprocess, sys
from capstone import Cs, CS_ARCH_ARM64, CS_MODE_ARM
from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_ARM
from unicorn.arm64_const import *

if len(sys.argv) != 3:
    sys.exit(f"Usage: {sys.argv[0]} <s2a-rewrite-bin> <out-dir>")
rewriter = Path(sys.argv[1])
out = Path(sys.argv[2])
out.mkdir(parents=True, exist_ok=True)

# ARM64 instruction encoders
def u32(v): return struct.pack('<I', v & 0xffffffff)
def NOP(): return 0xd503201f
def RET(): return 0xd65f03c0
def B(off_bytes): return 0x14000000 | ((off_bytes >> 2) & 0x3ffffff)
def BL(off_bytes): return 0x94000000 | ((off_bytes >> 2) & 0x3ffffff)
def BNE(off_bytes): return 0x54000001 | (((off_bytes >> 2) & 0x7ffff) << 5)
def MOVZ_W(rd, imm): return 0x52800000 | ((imm & 0xffff) << 5) | rd
def ADD_X_IMM(rd, rn, imm): return 0x91000000 | ((imm & 0xfff) << 10) | (rn << 5) | rd
def SUBS_W_IMM(rd, rn, imm): return 0x71000000 | ((imm & 0xfff) << 10) | (rn << 5) | rd
def ADD_X_REG(rd, rn, rm): return 0x8b000000 | (rm << 16) | (rn << 5) | rd
def LDRB_IMM(rt, rn, imm): return 0x39400000 | ((imm & 0xfff) << 10) | (rn << 5) | rt
def LSL_X_16(rd, rn): return 0xd370bd00 | (rn << 5) | rd
def ORR_X_REG(rd, rn, rm): return 0xaa000000 | (rm << 16) | (rn << 5) | rd
def UBFX_X_16_16(rd, rn): return 0xd3507c00 | (rn << 5) | rd
def AND_X_FFFF(rd, rn): return 0x92403c00 | (rn << 5) | rd

# Build a synthetic NSO0 containing 5 distinct functions with clear ret/udf boundaries:
# fn0 @ 0x100: Pure leaf adler32-like loop (4 bytes/iter) using w18/x18, free x3..x7/x10..x15 -> MUST RENAME
# fn1 @ 0x200: Non-leaf function with BL to helper @ 0x280 -> MUST NOT RENAME
# fn2 @ 0x300: Entry-live x18 leaf (reads x18 before write: add x0, x18, #7; ret) -> MUST NOT RENAME
# fn3 @ 0x400: Saturated leaf using ALL of x3..x7 and x9..x15 plus w18 -> MUST NOT RENAME
# fn4 @ 0x500: External branch into mid of fn5 @ 0x540 (b 0x544)
# fn5 @ 0x540: Leaf with mid-entry target at 0x544 (mov w18, #1; add x0, x18, #5; ret) -> MUST NOT RENAME

code = bytearray(0x1000)
def put_fn(off, insns):
    for i, w in enumerate(insns):
        struct.pack_into('<I', code, off + 4 * i, w)

# fn0 @ 0x100: adler32_4(x0=init_adler, x1=buf, w2=n_4byte_blocks)
# Uses x0, x1, x2, x8(s2), x9(s1), x18(byte tmp). x3..x7, x10..x15 all free!
# Includes early-return branch (cbz x1, ret_one) that never touches x18 (matching real zlib adler32!).
fn0 = [
    0xb4000281,            # +0x00: cbz x1, +0x50 (early return without touching x18)
    UBFX_X_16_16(8, 0),    # +0x04: s2 = (adler >> 16) & 0xffff
    AND_X_FFFF(9, 0),      # +0x08: s1 = adler & 0xffff
    # loop @ +0x0c:
    LDRB_IMM(18, 1, 0),    # +0x0c: ldrb w18, [x1, #0]
    ADD_X_REG(9, 9, 18),   # +0x10: add x9, x9, x18
    ADD_X_REG(8, 8, 9),    # +0x14: add x8, x8, x9
    LDRB_IMM(18, 1, 1),    # +0x18: ldrb w18, [x1, #1]
    ADD_X_REG(9, 9, 18),   # +0x1c: add x9, x9, x18
    ADD_X_REG(8, 8, 9),    # +0x20: add x8, x8, x9
    LDRB_IMM(18, 1, 2),    # +0x24: ldrb w18, [x1, #2]
    ADD_X_REG(9, 9, 18),   # +0x28: add x9, x9, x18
    ADD_X_REG(8, 8, 9),    # +0x2c: add x8, x8, x9
    LDRB_IMM(18, 1, 3),    # +0x30: ldrb w18, [x1, #3]
    ADD_X_REG(9, 9, 18),   # +0x34: add x9, x9, x18
    ADD_X_REG(8, 8, 9),    # +0x38: add x8, x8, x9
    ADD_X_IMM(1, 1, 4),    # +0x3c: add x1, x1, #4
    SUBS_W_IMM(2, 2, 1),   # +0x40: subs w2, w2, #1
    BNE(-0x38),            # +0x44: b.ne +0x0c
    LSL_X_16(8, 8),        # +0x48: lsl x8, x8, #16
    ORR_X_REG(0, 8, 9),    # +0x4c: orr x0, x8, x9
    RET(),                 # +0x50: ret (also early-return target: returns x0 unchanged!)
]
put_fn(0x100, fn0)

# fn1 @ 0x200: non-leaf with BL to 0x280
# Save x30 on stack around BL: stp x29, x30, [sp, #-16]! ; movz w18, #9 ; bl 0x280 ; add x0, x0, x18 ; ldp x29, x30, [sp], #16 ; ret
fn1 = [
    0xa9bf7bfd,            # +0x00: stp x29, x30, [sp, #-16]!
    MOVZ_W(18, 9),         # +0x04: movz w18, #9
    BL(0x78),              # +0x08: bl 0x280
    ADD_X_REG(0, 0, 18),   # +0x0c: add x0, x0, x18
    0xa8c17bfd,            # +0x10: ldp x29, x30, [sp], #16
    RET(),                 # +0x14: ret
]
put_fn(0x200, fn1)
put_fn(0x280, [ADD_X_IMM(0, 0, 100), RET()])

# fn2 @ 0x300: entry-live x18 leaf
put_fn(0x300, [ADD_X_IMM(0, 18, 7), RET()])

# fn3 @ 0x400: saturated leaf using ALL of x3..x7 and x9..x15 plus w18
fn3 = [MOVZ_W(18, 42)]
for r in (3, 4, 5, 6, 7, 9, 10, 11, 12, 13, 14, 15):
    fn3.append(MOVZ_W(r, r))
fn3.append(ADD_X_REG(0, 0, 18))
for r in (3, 4, 5, 6, 7, 9, 10, 11, 12, 13, 14, 15):
    fn3.append(ADD_X_REG(0, 0, r))
fn3.append(RET())
put_fn(0x400, fn3)

# fn4 @ 0x500: jumps into mid of fn5 @ 0x544
put_fn(0x500, [B(0x44)])
# fn5 @ 0x540: Leaf with mid-entry target at 0x544 (mov w18, #1; add x0, x18, #5; ret) -> MUST NOT RENAME
put_fn(0x540, [MOVZ_W(18, 1), ADD_X_IMM(0, 18, 5), RET()])
# fn6 @ 0x580: Write-only x18 setter leaf (like selftest F_X18_WRITE: mov w18, #77; ret) -> MUST NOT RENAME
put_fn(0x580, [MOVZ_W(18, 77), RET()])

# Wrap as valid uncompressed NSO0 (text=0x1000, ro=0x1000..0x2000, data=0x2000..0x3000)
# Put MOD0 at 0x1000 with a real .eh_frame_hdr + .eh_frame covering each function (matching real Switch NSOs).
struct.pack_into('<II', code, 0, B(0x100), 0x1000)
ro = bytearray(0x1000)
eh, ef = 0x100, 0x200
fdes = [
    (0x100, len(fn0) * 4),
    (0x200, len(fn1) * 4),
    (0x280, 8),
    (0x300, 8),
    (0x400, len(fn3) * 4),
    (0x500, 4),
    (0x540, 12),
    (0x580, 8),
]
struct.pack_into('<4siiiiii', ro, 0, b'MOD0', 0x40, 0, 0, eh, eh + 12 + len(fdes) * 8, 0)
cie = struct.pack('<II', 0x14, 0) + b'\x01zR\0\x04\x78\x1e\x01\x1b' + bytes(7)
ro[ef:ef + 0x18] = cie
# .eh_frame_hdr: version=1, eh_frame_ptr_enc=0x1b (pcrel sdata4), fde_count_enc=0x03 (udata4), table_enc=0x3b (datarel sdata4)
struct.pack_into('<BBBBiI', ro, eh, 1, 0x1b, 0x03, 0x3b, ef - (eh + 4), len(fdes))
for idx, (fstart, flen) in enumerate(fdes):
    fde_off = ef + 0x18 + idx * 0x14
    fde_vaddr = 0x1000 + fde_off
    # FDE: length=0x10, CIE_pointer=fde_off+4-ef, initial_location=pcrel, address_range=flen
    struct.pack_into('<IIii', ro, fde_off, 0x10, (fde_off + 4) - ef, fstart - (fde_vaddr + 8), flen)
    # Binary search table entry in .eh_frame_hdr (datarel relative to 0x1000+eh)
    struct.pack_into('<ii', ro, eh + 12 + idx * 8, fstart - (0x1000 + eh), fde_off - eh)
data = bytearray(0x1000)

hdr = bytearray(0x100)
hdr[0:4] = b'NSO0'
struct.pack_into('<III', hdr, 0x10, 0x100, 0x0, len(code))
struct.pack_into('<III', hdr, 0x20, 0x100 + len(code), 0x1000, len(ro))
struct.pack_into('<III', hdr, 0x30, 0x100 + len(code) + len(ro), 0x2000, len(data))
hdr[0x40:0x50] = bytes.fromhex('112233445566778899aabbccddeeff00')
struct.pack_into('<III', hdr, 0x60, len(code), len(ro), len(data))

nso = out / 'leaf_test.nso'
nso.write_bytes(bytes(hdr) + bytes(code) + bytes(ro) + bytes(data))

def run_rw(name, target, extra_env=None):
    d = out / name
    d.mkdir(exist_ok=True)
    env = dict(os.environ, S2A_TARGET=target)
    if extra_env:
        env.update(extra_env)
    r = subprocess.run([str(rewriter), str(nso), str(d), 'main'], env=env, capture_output=True, text=True)
    log = r.stdout + r.stderr
    (d / 'rewrite.log').write_text(log, encoding='utf-8')
    assert r.returncode == 0, f"{name} failed rc={r.returncode}:\n{log}"
    return d, log

d_on, log_on = run_rw('ohos_on', 'ohos')
d_off, log_off = run_rw('ohos_off', 'ohos', {'S2A_REWRITE_X18_RENAME': '0'})
d_and, log_and = run_rw('android', 'android')
d_app, log_app = run_rw('apple', 'apple')

print("OHOS ON log:", log_on.strip())
print("OHOS OFF log:", log_off.strip())
assert "'x18_leaf_fn': 1" in log_on, f"Expected exactly 1 leaf fn renamed, got:\n{log_on}"
assert "'x18_leaf_rename': 8" in log_on, f"Expected 8 x18 insns renamed in fn0, got:\n{log_on}"
assert 'x18_leaf_fn' not in log_off, f"Negative control 1 failed (opt-out):\n{log_off}"
assert 'x18_leaf_fn' not in log_and, f"Android must be untouched:\n{log_and}"
assert 'x18_leaf_fn' not in log_app, f"Apple must be untouched:\n{log_app}"

# Verify fn0 has 0 branches to patch section and 0 hardware x18/w18 references in ohos_on!
blob_on = (d_on / 'main.patched.bin').read_bytes()
blob_off = (d_off / 'main.patched.bin').read_bytes()
cs = Cs(CS_ARCH_ARM64, CS_MODE_ARM)

def dis_range(blob, lo, hi):
    return list(cs.disasm(blob[lo:hi], lo))

fn0_on = dis_range(blob_on, 0x100, 0x154)
fn0_off = dis_range(blob_off, 0x100, 0x154)
assert all(not (i.mnemonic == 'b' and int(i.op_str.lstrip('#'), 16) >= 0x3000) for i in fn0_on), "fn0_on must have 0 patch branches!"
assert all('x18' not in i.op_str and 'w18' not in i.op_str for i in fn0_on), "fn0_on must never touch hw x18!"
assert sum(1 for i in fn0_off if i.mnemonic == 'b') == 8, "fn0_off must have 8 patch branches!"

# Negative controls 2..6 MUST remain patched with branches in ohos_on!
for label, off in [('fn1(non-leaf)', 0x204), ('fn2(entry-live)', 0x300), ('fn3(saturated)', 0x400), ('fn5(mid-entry)', 0x540), ('fn6(write-only)', 0x580)]:
    ins = dis_range(blob_on, off, off + 4)[0]
    assert ins.mnemonic == 'b', f"Negative control {label} at {hex(off)} was wrongly renamed: {ins.mnemonic} {ins.op_str}"

# Execute ALL 5 functions in Unicorn on BOTH ohos_on and ohos_off and check exact results + hw x18 untouched!
def run_uc(blob, fixups_path, entry, x0_val, x1_val, x2_val, buf_bytes=None, k18_init=0x123400):
    hdr = dict(line[2:].strip().split('\t', 1) for line in fixups_path.read_text().splitlines() if line.startswith('# '))
    keyoff = int(hdr['KEY_PAGE_OFF'], 16)
    base, tp, table, sp, data_buf, ret_addr = 0x100000, 0x300800, 0x400800, 0x500800, 0x600000, 0x700000
    keys = [0, 7, 21, 32]
    slots = [k18_init, 0x24680, 0xabcdef, 0x800000]
    tsd_off = 0x48
    uc = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
    uc.mem_map(base, (len(blob) + 0x3fff) & ~0x3fff)
    uc.mem_write(base, blob)
    for a in (0x300000, 0x400000, 0x500000, 0x600000, 0x700000):
        uc.mem_map(a, 0x4000)
    if buf_bytes:
        uc.mem_write(data_buf, buf_bytes)
    uc.reg_write(UC_ARM64_REG_TPIDR_EL0, tp)
    uc.mem_write(tp + tsd_off, struct.pack('<Q', table))
    uc.mem_write(base + keyoff, struct.pack('<4Qq', *[(k + 1) * 8 for k in keys], tsd_off))
    for k, v in zip(keys, slots):
        uc.mem_write(table + k * 8, struct.pack('<Q', v))
    hw_x18_sentinel = 0xdeadbeefcafebabe
    uc.reg_write(UC_ARM64_REG_X18, hw_x18_sentinel)
    uc.reg_write(UC_ARM64_REG_SP, sp)
    uc.reg_write(UC_ARM64_REG_X30, ret_addr)
    uc.reg_write(UC_ARM64_REG_X0, x0_val)
    uc.reg_write(UC_ARM64_REG_X1, data_buf if buf_bytes else x1_val)
    uc.reg_write(UC_ARM64_REG_X2, x2_val)
    uc.emu_start(base + entry, ret_addr, count=20000)
    assert uc.reg_read(UC_ARM64_REG_PC) == ret_addr, f"Did not return cleanly from {hex(entry)}"
    assert uc.reg_read(UC_ARM64_REG_X18) == hw_x18_sentinel, f"Hardware x18 clobbered in {hex(entry)}!"
    assert uc.reg_read(UC_ARM64_REG_SP) == sp, f"SP corrupted in {hex(entry)}!"
    k18_after = struct.unpack('<Q', uc.mem_read(table + keys[0] * 8, 8))[0]
    return uc.reg_read(UC_ARM64_REG_X0), k18_after

# Reference adler32 (without mod 65521 for small input)
payload = b"Diablo3Adler32!!"  # 16 bytes = 4 blocks
s1, s2 = 1, 0
for b in payload:
    s1 += b; s2 += s1
want_adler = (s2 << 16) | s1

res_on, k18_on = run_uc(blob_on, d_on / 'main.fixups.tsv', 0x100, 1, 0, len(payload) // 4, payload)
res_off, k18_off = run_uc(blob_off, d_off / 'main.fixups.tsv', 0x100, 1, 0, len(payload) // 4, payload)
assert res_on == want_adler == res_off, (hex(res_on), hex(res_off), hex(want_adler))
assert k18_on == 0x123400, "Renamed leaf fn0 should not even touch TSD K18!"
# Also verify early-return path (x1 == 0 returns x0 unchanged)
res_early, _ = run_uc(blob_on, d_on / 'main.fixups.tsv', 0x100, 0x42, 0, 0, None)
assert res_early == 0x42, hex(res_early)

# fn1 (non-leaf): x0=5 -> +100 +9 = 114
r1_on, _ = run_uc(blob_on, d_on / 'main.fixups.tsv', 0x200, 5, 0, 0)
assert r1_on == 114, r1_on
# fn2 (entry-live): reads K18=0x123400 -> +7
r2_on, _ = run_uc(blob_on, d_on / 'main.fixups.tsv', 0x300, 0, 0, 0, k18_init=0x123400)
assert r2_on == 0x123407, hex(r2_on)
# fn3 (saturated): 0 + 42 + sum(3..7) + sum(9..15) = 42 + 25 + 84 = 151
r3_on, _ = run_uc(blob_on, d_on / 'main.fixups.tsv', 0x400, 0, 0, 0)
assert r3_on == 151, r3_on
# fn4 -> mid-entry of fn5 (reads K18=0x555 + 5 = 0x55a)
r4_on, _ = run_uc(blob_on, d_on / 'main.fixups.tsv', 0x500, 0, 0, 0, k18_init=0x555)
assert r4_on == 0x55a, hex(r4_on)
# fn6 (write-only setter): MUST update TSD K18 to 77!
_, k18_6 = run_uc(blob_on, d_on / 'main.fixups.tsv', 0x580, 0, 0, 0, k18_init=0x999)
assert k18_6 == 77, hex(k18_6)

print("ALL_X18_LEAF_RENAME_UNICORN_TESTS_PASS (1 positive + 6 negative controls verified)")
