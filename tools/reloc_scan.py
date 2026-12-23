#!/usr/bin/env python3
"""reloc_scan.py - the offline relocation table of the non-PIE simpsons3_iphone_en.

The Simpsons Arcade 1.1.43 (iOS 3.0 SDK) is a thin armv6 MH_EXECUTE with no MH_PIE,
link base 0x1000, no LC_DYLD_INFO (classic binding: indirect symbol table and
external relocations) and no local relocations. Its game code (ARM) was built
non-PIC: literal pools hold absolute addresses; EA's libraries (Thumb) are PIC.
The Vita loads the image at link address + SLIDE, so every absolute in-image
address must move by the slide; this tool lists those words (re/relocs.bin,
read by src/macho.c). Sites the classic binder writes are left out.

Sources: __mod_init_func, the Objective-C 2.0 metadata walk, C++ vtables and
typeinfo (by symbol), __cfstring, the local __nl_symbol_ptr slots, the stubs'
lazy-pointer words, the code literal pools (classified by how each loaded value
is used, see code_scan) and a guarded scan of the remaining data words.
Generates re/relocs.bin for non-PIE iOS ARM binaries.

Usage: python tools/reloc_scan.py [path/to/simpsons3_iphone_en]
"""
import os
import sys
import struct
import collections

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import macho  # the project's canonical Mach-O parser

try:
    import capstone
    from capstone import arm as cs_arm
    HAVE_CS = True
except Exception:
    HAVE_CS = False

DEFAULT_BIN = os.environ.get('SIMPSONS_BIN', 'simpsons3_iphone_en')
OUT_DIR = os.path.join(HERE, '..', 're')
LINK_BASE = 0x1000          # __TEXT vmaddr (mach header)
SLIDE = 0x98000000          # src/macho.c's SLIDE: link address + SLIDE = Vita address
IMG_LO = 0x1000
IMG_HI = 0xe3000            # end of __DATA (link-edit excluded; pointers never target it)
STR_SECTS = {'__cstring', '__objc_methname', '__objc_methtype', '__objc_classname', '__ustring'}

# kinds emitted into the relocation table
K_DATA = 'DATA'     # site in the __DATA (RW) block, *u32 += slide
K_CODE = 'CODE'     # site in the __TEXT (RX) block, *u32 += slide (write via unrestricted memcpy)


class Img:
    """Thin link-address view over macho.MachO (file offsets <-> vmaddr, word reads)."""
    def __init__(self, path):
        self.m = macho.MachO.open(path)
        self.sects = [s for s in self.m.sections]
        self.byname = {}
        starts = []
        for s in self.sects:
            self.byname[(s.segname, s.sectname)] = s
            starts.append((s.addr, s))
        starts.sort()
        self._sect_starts = [a for a, _ in starts]
        self._sect_objs = [s for _, s in starts]
        # symbols
        self.sym_by_addr = collections.defaultdict(list)
        self.name2addr = {}
        self.func_thumb = {}          # even func start -> bool(thumb)
        self.data_syms = set()        # addresses of defined (non-text) symbols
        for s in self.m.symbols:
            if s['kind'] == 'STAB' or s['type'] & 0x0e != 0x0e or not s['name']:
                continue
            val, name = s['value'], s['name']
            self.sym_by_addr[val].append(name)
            self.name2addr.setdefault(name, val)
            if s['sect'] == 1:  # __text
                self.func_thumb[val] = bool(s['desc'] & 8)
            else:
                self.data_syms.add(val)
        fs = self.m.function_starts() or []
        for a in fs:
            self.func_thumb.setdefault(a & ~1, None)   # mode unknown unless a symbol says so
        self.func_starts = set(self.func_thumb)
        self.code_entries = set()     # filled by CodeMap: entries without a symbol

    def sect_of(self, va):
        import bisect
        i = bisect.bisect_right(self._sect_starts, va) - 1
        if i >= 0:
            s = self._sect_objs[i]
            if s.addr <= va < s.addr + s.size:
                return s
        return None

    def off(self, va):
        for s in self.sects:
            if s.flags & 0xff == 1:  # zerofill, no file bytes
                continue
            if s.addr <= va < s.addr + s.size:
                return s.offset + (va - s.addr)
        return None

    def u32(self, va):
        o = self.off(va)
        return struct.unpack_from('<I', self.m.raw, o)[0] if o is not None else None

    def u8(self, va):
        o = self.off(va)
        return self.m.raw[o] if o is not None else None

    def in_image(self, v):
        return v is not None and IMG_LO <= v < IMG_HI


def valid_code_target(im, v):
    """v (with Thumb bit) names a real function entry with the right ARM/Thumb mode.
    Entries found by the CodeMap pre-pass (static functions without a symbol) count
    too when the value is exact, Thumb bit included, and not a round integer."""
    a = v & ~1
    if a not in im.func_starts:
        return v in im.code_entries and not _rnd(v)
    th = im.func_thumb.get(a)
    if th is None:
        return True            # mode unknown (function-starts only) - accept
    return bool(v & 1) == th


def valid_str_target(im, v):
    s = im.sect_of(v)
    if not s or s.sectname not in STR_SECTS:
        return False
    return v == s.addr or im.u8(v - 1) == 0        # at a string start


def valid_ptr_target(im, v):
    """A value that looks like a genuine pointer (not a bare integer)."""
    if not im.in_image(v):
        return False
    s = im.sect_of(v)
    if s is None:
        return False
    if s.segname == '__TEXT' and s.sectname == '__text':
        return valid_code_target(im, v)
    if s.sectname in STR_SECTS:
        return valid_str_target(im, v)
    if v in im.data_syms:
        return True
    # inside a data/const/objc section at any offset: plausible interior pointer
    return s.segname == '__DATA' or (s.segname == '__TEXT' and s.sectname in
                                     ('__const', '__gcc_except_tab', '__cfstring'))


# ---------------------------------------------------------------- objc field walk
def objc_pointer_sites(im):
    """Exact Objective-C 2.0 (32-bit) metadata walk -> set of pointer-field vaddrs."""
    ptr = set()
    seen = {k: set() for k in ('cls', 'ro', 'ml', 'il', 'pl', 'proto', 'protol')}

    def P(site):
        ptr.add(site)
        return im.u32(site)

    def ok(v):
        return im.in_image(v)

    def method_list(a):
        if not ok(a) or a in seen['ml']:
            return
        seen['ml'].add(a)
        ent = im.u32(a) & ~3
        cnt = im.u32(a + 4)
        if ent != 12:
            return
        for k in range(cnt):
            e = a + 8 + 12 * k
            P(e); P(e + 4); P(e + 8)

    def ivar_list(a):
        if not ok(a) or a in seen['il']:
            return
        seen['il'].add(a)
        if im.u32(a) != 20:
            return
        cnt = im.u32(a + 4)
        for k in range(cnt):
            e = a + 8 + 20 * k
            P(e); P(e + 4); P(e + 8)   # offset-var ptr, name, type; the offset *value* is an int, not relocated

    def prop_list(a):
        if not ok(a) or a in seen['pl']:
            return
        seen['pl'].add(a)
        if im.u32(a) != 8:
            return
        cnt = im.u32(a + 4)
        for k in range(cnt):
            e = a + 8 + 8 * k
            P(e); P(e + 4)

    def proto_list(a):
        if not ok(a) or a in seen['protol']:
            return
        seen['protol'].add(a)
        cnt = im.u32(a)
        for k in range(cnt):
            protocol(P(a + 4 + 4 * k))

    def protocol(a):
        if not ok(a) or a in seen['proto']:
            return
        seen['proto'].add(a)
        P(a); P(a + 4)
        proto_list(P(a + 8))
        for i in range(4):
            method_list(P(a + 12 + 4 * i))
        prop_list(P(a + 28))
        size = im.u32(a + 32)
        if size and size > 40:
            P(a + 40)

    def ro(a):
        if not ok(a) or a in seen['ro']:
            return
        seen['ro'].add(a)
        P(a + 12); P(a + 16)
        method_list(P(a + 20))
        proto_list(P(a + 24))
        ivar_list(P(a + 28))
        P(a + 32)
        prop_list(P(a + 36))

    def cls(a):
        if not ok(a) or a in seen['cls']:
            return
        s = im.sect_of(a)
        if not s or s.sectname != '__objc_data':
            return
        seen['cls'].add(a)
        isa = P(a); sup = P(a + 4); P(a + 8); P(a + 12)
        ro(P(a + 16))
        cls(isa); cls(sup)

    def section_words(seg, sect):
        s = im.byname.get((seg, sect))
        return range(s.addr, s.addr + s.size, 4) if s else ()

    for sect in ('__objc_classlist', '__objc_nlclslist'):
        for a in section_words('__DATA', sect):
            cls(P(a))
    for a in section_words('__DATA', '__objc_protolist'):
        protocol(P(a))
    for sect in ('__objc_catlist', '__objc_nlcatlist'):
        for a in section_words('__DATA', sect):
            v = P(a)
            if ok(v):
                P(v); cls(P(v + 4)); method_list(P(v + 8)); method_list(P(v + 12))
                proto_list(P(v + 16)); prop_list(P(v + 20))
    for sect in ('__objc_selrefs', '__objc_classrefs', '__objc_superrefs', '__objc_protorefs'):
        for a in section_words('__DATA', sect):
            v = P(a)
            if sect in ('__objc_classrefs', '__objc_superrefs'):
                cls(v)
    return ptr


# ---------------------------------------------------------------- C++ rtti / vtables
def cxx_pointer_sites(im):
    """Pointer fields of __ZTV* vtables and __ZTI* typeinfo, found via their symbols."""
    ptr = set()
    const = im.byname.get(('__DATA', '__const'))
    for s in im.m.symbols:
        if s['kind'] == 'STAB' or not s['name']:
            continue
        nm = s['name']
        a = s['value']
        if nm.startswith('__ZTV'):
            # vtable: [0]=top-offset(0), [1]=typeinfo, [2..]=virtual fns, until next symbol
            i = 1
            while True:
                site = a + 4 * i
                sc = im.sect_of(site)
                if not sc or sc.sectname != '__const':
                    break
                if i >= 2 and (a + 4 * i) in im.data_syms and (a + 4 * i) != a:
                    break   # ran into the next vtable/typeinfo symbol
                v = im.u32(site)
                if v is None:
                    break
                if i == 1:
                    if im.in_image(v):
                        ptr.add(site)      # typeinfo pointer
                    i += 1
                    continue
                if v == 0:
                    i += 1
                    # trailing zeros / pure-virtual (bind): keep scanning a little
                    if i > 2 and all(im.u32(a + 4 * (i + k)) in (0, None) for k in range(0, 3)):
                        break
                    continue
                if valid_code_target(im, v) or im.in_image(v):
                    ptr.add(site)
                    i += 1
                else:
                    break
        elif nm.startswith('__ZTI'):
            # typeinfo: [0]=isa(bind), [1]=type-name ptr, [2..]=base-class ptrs / flags
            for i in range(1, 8):
                site = a + 4 * i
                sc = im.sect_of(site)
                if not sc or sc.sectname != '__const':
                    break
                if i >= 1 and site in im.data_syms and site != a:
                    break
                v = im.u32(site)
                if im.in_image(v) and (valid_str_target(im, v) or valid_ptr_target(im, v)):
                    ptr.add(site)
    return ptr


# ---------------------------------------------------------------- cfstrings
def cfstring_sites(im):
    s = im.byname.get(('__DATA', '__cfstring'))
    out = set()
    if not s:
        return out
    for a in range(s.addr, s.addr + s.size, 16):
        out.add(a + 8)        # char* field; isa (a+0) is a bind
    return out


# ---------------------------------------------------------------- code map (pre-pass)
def _rnd(v):
    """Round/low value: an integer, not a plausible code label."""
    return v < 0x4000 or (v & 0xffff) == 0


class CodeMap:
    """Pre-pass over __text shared by every scan.

    The symbol table has no entries for the static functions of the bundled
    MascotCapsule library (it ships with its local symbols stripped), so one symbol's
    range often holds several functions with literal pools between them. capstone stops
    at the first undecodable word, which hid the code after it. This pass sweeps every
    range linearly, skipping literal-pool words and inline switch tables, and records:
      data_words: words in __text that are data (pc-relative load targets, inline
                  `ldr pc,[pc,idx,lsl#2]` tables);
      entries:    code entry points not in the symbol table, as pointer values (Thumb
                  bit set for Thumb): `push {..,lr}` prologues, the first instruction
                  after an unconditional terminator, and `bl`/`blx` targets.
    Data tables of the 3D engine hold pointers to those static functions."""

    def __init__(self, im):
        self.im = im
        self.data_words = set()
        self.entries = set()
        self.ok = HAVE_CS
        if not HAVE_CS:
            return
        self.md_a = capstone.Cs(capstone.CS_ARCH_ARM, capstone.CS_MODE_ARM); self.md_a.detail = True
        self.md_t = capstone.Cs(capstone.CS_ARCH_ARM, capstone.CS_MODE_THUMB); self.md_t.detail = True
        self.t = t = im.byname[('__TEXT', '__text')]
        self.starts = sorted(a for a in im.func_starts if t.addr <= a < t.addr + t.size)
        self._scan()

    def ranges(self):
        """(start, end, thumb) for every symbol range of __text."""
        t = self.t
        for i, a in enumerate(self.starts):
            end = self.starts[i + 1] if i + 1 < len(self.starts) else t.addr + t.size
            yield a, end, int(bool(self.im.func_thumb.get(a)))

    def sweep(self, a, end, th):
        """Linear sweep of [a, end) that skips known data words and resumes after an
        undecodable word instead of stopping."""
        md = self.md_t if th else self.md_a
        step = 2 if th else 4
        dw = self.data_words
        code = self.im.m.raw[self.im.off(a):self.im.off(a) + (end - a)]
        n = len(code)
        off = 0
        while off < n:
            while off < n and (a + off) in dw:
                off += 4
            if off >= n:
                break
            hit = None
            for ins in md.disasm(code[off:], a + off):
                if ins.address in dw or (ins.size == 4 and (ins.address + 2) in dw):
                    hit = ins.address        # junk decode of a literal (or of padding before it)
                    break
                yield ins
                off = ins.address + ins.size - a
            if hit is not None:
                off = hit - a
                if hit not in dw:
                    off += 2                  # Thumb padding halfword before a literal
            elif off < n:
                off += step

    @staticmethod
    def pc_literal(ins, th):
        """(word address, size) of the literal a pc-relative load reads, else None."""
        m = ins.mnemonic
        if not (m.startswith('ldr') or m.startswith('vldr')):
            return None
        ops = ins.operands
        for o in ops:
            if o.type == cs_arm.ARM_OP_MEM and o.mem.base == cs_arm.ARM_REG_PC and o.mem.index == 0:
                pcv = ((ins.address + 4) & ~3) if th else ins.address + 8
                la = pcv + o.mem.disp
                wide = m.startswith('ldrd') or (m.startswith('vldr') and ops[0].type == cs_arm.ARM_OP_REG
                                                and ins.reg_name(ops[0].reg).startswith('d'))
                return la & ~3, 8 if wide else 4
        return None

    def table_words(self, base, limit):
        """Entry sites of a jump/dispatch table at `base`: words pointing into __text,
        allowing <=2 zero (default) gaps; capped by `limit`."""
        t = self.t
        out = []
        gap = 0
        for k in range(limit):
            site = base + 4 * k
            v = self.im.u32(site)
            if v is None:
                break
            if t.addr <= v < t.addr + t.size:
                out.append(site); gap = 0
            elif v == 0:
                gap += 1
                if gap > 2 and out:
                    break
            else:
                break
        return out

    def _scan(self):
        PC, LR, SP = cs_arm.ARM_REG_PC, cs_arm.ARM_REG_LR, cs_arm.ARM_REG_SP
        REG, IMM, MEM = cs_arm.ARM_OP_REG, cs_arm.ARM_OP_IMM, cs_arm.ARM_OP_MEM
        t = self.t
        for a, end, th in self.ranges():
            prev_term = False
            last_cmp = None
            for ins in self.sweep(a, end, th):
                m = ins.mnemonic
                ops = ins.operands
                lit = self.pc_literal(ins, th)
                if lit:
                    la, size = lit
                    self.data_words.add(la)
                    if size == 8:
                        self.data_words.add(la + 4)
                if prev_term and ins.address != a:
                    self.entries.add(ins.address | th)
                # prologue: push {..., lr} / stmdb sp!, {..., lr}
                if (m in ('push', 'push.w') or (m in ('stmdb', 'stmfd', 'stmdb.w') and ops
                                                and ops[0].type == REG and ops[0].reg == SP)) \
                        and any(o.type == REG and o.reg == LR for o in ops):
                    self.entries.add(ins.address | th)
                # direct calls
                if m in ('bl', 'blx') and ops and ops[0].type == IMM:
                    tgt = ops[0].imm
                    if t.addr <= tgt < t.addr + t.size:
                        self.entries.add(tgt | (th ^ (m == 'blx')))
                # inline ARM switch table follows `ldr pc,[pc,idx,lsl#2]`
                if (m.startswith('ldr') and ops and ops[0].type == REG and ops[0].reg == PC
                        and len(ops) > 1 and ops[1].type == MEM
                        and ops[1].mem.base == PC and ops[1].mem.index != 0):
                    lim = (last_cmp + 2) if last_cmp is not None else 256
                    self.data_words.update(self.table_words(ins.address + 8, lim))
                last_cmp = ops[-1].imm if (m.startswith('cmp') and ops and ops[-1].type == IMM) else None
                prev_term = self.is_terminator(ins)

    @staticmethod
    def is_terminator(ins):
        """Unconditional end of a basic block (no fall-through)."""
        m = ins.mnemonic
        ops = ins.operands
        PC = cs_arm.ARM_REG_PC
        if m in ('b', 'b.w', 'bx'):
            return True
        if m in ('pop', 'pop.w', 'ldm', 'ldm.w', 'ldmia', 'ldmia.w', 'ldmfd') and \
                any(o.type == cs_arm.ARM_OP_REG and o.reg == PC for o in ops):
            return True
        if m in ('ldr', 'ldr.w', 'mov', 'mov.w') and ops and ops[0].type == cs_arm.ARM_OP_REG \
                and ops[0].reg == PC:
            return True
        return False


# ---------------------------------------------------------------- code scan (non-PIC literals + jump tables)

# ---------------------------------------------------------------- classic binding (no LC_DYLD_INFO)
def classic_bind_sites(im):
    """Sites the loader's classic binder writes (src/macho.c): every lazy pointer, the
    non-lazy pointers that name a symbol, and the external relocations. They are not
    slid: the binder stores the resolved address (plus the extrel's addend)."""
    m = im.m
    ind = m.indirect_symbols
    sites = set()
    for s in im.sects:
        t = s.flags & 0xff
        if t in (6, 7):            # S_NON_LAZY_SYMBOL_POINTERS, S_LAZY_SYMBOL_POINTERS
            for k in range(s.size // 4):
                idx = ind[s.reserved1 + k]
                if t == 7 or not idx & 0xc0000000:
                    sites.add(s.addr + 4 * k)
    ds = m.dysymtab
    for k in range(ds['nextrel']):
        r_address, info = struct.unpack_from('<iI', m.data, ds['extreloff'] + 8 * k)
        sites.add(r_address)
    return sites


def stub_sites(im):
    """__symbol_stub4: `ldr ip,[pc]; ldr pc,[ip]; .long lazy_ptr` - the third word is the
    absolute address of the stub's lazy pointer."""
    out = set()
    for s in im.sects:
        if (s.flags & 0xff) == 8 and s.reserved2 == 12:
            for a in range(s.addr, s.addr + s.size, 12):
                if im.u32(a) == 0xe59fc000 and im.u32(a + 4) == 0xe59cf000:
                    out.add(a + 8)
    return out


# ---------------------------------------------------------------- code scan with data flow
INT_OPS = ('cmp', 'cmn', 'tst', 'teq', 'mul', 'mla', 'mls', 'smull', 'umull', 'smlal', 'umlal',
           'smul', 'smla', 'lsl', 'lsr', 'asr', 'ror', 'and', 'orr', 'eor', 'bic', 'mvn',
           'sdiv', 'udiv', 'clz', 'usat', 'ssat', 'rev', 'uxt', 'sxt', 'vmov', 'fmsr', 'fmdrr',
           'vdup', 'mrc', 'mcr', 'rsb', 'rsc', 'sbc', 'adc')


def literal_use(insns, i, reg, th, at=None):
    """How the value a pc-relative load put in `reg` is used: 'pic' (added to pc),
    'ptr' (a memory base or a branch target), 'int' (arithmetic, compare with a
    constant, float move), 'store' / 'arg' (stored or passed on: either), or 'none'.
    Both ways of a conditional branch inside the function are followed (`at`: address
    -> index of insns), and an unconditional one; an address use on any path wins."""
    PC = cs_arm.ARM_REG_PC
    REG, MEM, IMM = cs_arm.ARM_OP_REG, cs_arm.ARM_OP_MEM, cs_arm.ARM_OP_IMM
    CLOBBER = {cs_arm.ARM_REG_R0, cs_arm.ARM_REG_R1, cs_arm.ARM_REG_R2, cs_arm.ARM_REG_R3,
               cs_arm.ARM_REG_R12, cs_arm.ARM_REG_LR}
    results = set()
    seen = set()
    budget = [160]
    visited = set()
    work = [(i + 1, frozenset([reg]))]
    while work and budget[0] > 0:
        j, tr = work.pop()
        tracked = set(tr)
        while j < len(insns) and budget[0] > 0:
            key = (j, frozenset(tracked))
            if key in visited:
                break
            visited.add(key)
            budget[0] -= 1
            u = insns[j]
            mn = u.mnemonic
            ops = u.operands
            rd, wr = u.regs_access()
            uses = tracked & set(rd)
            verdict = None
            if uses:
                if mn.startswith('add') and any(o.type == REG and o.reg == PC for o in ops):
                    verdict = 'pic'
                elif any(o.type == MEM and o.mem.base == PC and o.mem.index in uses for o in ops):
                    verdict = 'pic'
                elif any(o.type == MEM and o.mem.base in uses for o in ops):
                    verdict = 'ptr'
                elif mn.startswith(('ldm', 'stm', 'vldm', 'vstm')) and ops and ops[0].type == REG                         and ops[0].reg in uses:
                    verdict = 'ptr'
                elif mn in ('bx', 'blx') and ops and ops[0].type == REG and ops[0].reg in uses:
                    verdict = 'ptr'
                elif mn.startswith('mov') and ops and ops[0].type == REG and ops[0].reg == PC:
                    verdict = 'ptr'
                elif mn.startswith(('str', 'stm', 'push', 'vst')):
                    seen.add('store')
                elif mn in ('bl', 'blx'):
                    seen.add('arg')
                elif mn.startswith(('cmp', 'cmn', 'tst', 'teq')) and not any(o.type == IMM for o in ops):
                    seen.add('compare')       # with another register: pointers compare too
                elif mn.startswith(INT_OPS) or any(o.type == REG and o.shift.type != 0 and o.reg in uses
                                                  for o in ops):
                    verdict = 'int'
                elif mn.startswith(('mov', 'add', 'sub', 'cpy')) and ops and ops[0].type == REG:
                    tracked.add(ops[0].reg)   # a copy, or a derived value
                    j += 1
                    continue
                else:
                    seen.add('other:' + mn)
            if verdict:
                results.add(verdict)
                break
            if mn in ('bl', 'blx'):
                tracked -= CLOBBER
            for w in wr:
                tracked.discard(w)
            if not tracked:
                break
            # branches inside the function
            if u.id == cs_arm.ARM_INS_B and ops and ops[0].type == IMM and at is not None:
                k = at.get(ops[0].imm)
                cond = u.cc not in (cs_arm.ARM_CC_AL, cs_arm.ARM_CC_INVALID)
                if k is not None:
                    if cond:
                        work.append((k, frozenset(tracked)))
                    else:
                        j = k
                        continue
                elif not cond:
                    break
            elif CodeMap.is_terminator(u):
                break
            j += 1
    for v in ('pic', 'ptr', 'int'):
        if v in results:
            return v
    if 'store' in seen:
        return 'store'
    if 'arg' in seen:
        return 'arg'
    return 'none' if not seen else 'other'


def code_scan(im, cm, lsda_lo, lsda_hi, log):
    """Literal pools of every function. ARM code (the game, built non-PIC) loads absolute
    addresses from its pools; Thumb code (EA's libraries, PIC) adds pc to the loaded
    offsets. A literal is relocated when its value is in the image and the value's use
    or target says it is an address:
      used as a memory base / branch target           -> address (any in-image value)
      added to pc                                     -> PIC offset, never
      compared, multiplied, shifted, moved to VFP     -> integer, never
      stored or passed on (ambiguous)                 -> address only when it names a
           function start (right ARM/Thumb mode), a data symbol, a string start, an
           Objective-C / CFString / pointer-section slot, or the SjLj landing pad of
           the same function (a function that loads its LSDA address).
    Also `ldr pc,[pc,idx,lsl#2]` inline switch tables."""
    import bisect
    PC = cs_arm.ARM_REG_PC
    REG, MEM = cs_arm.ARM_OP_REG, cs_arm.ARM_OP_MEM
    sites = set()
    stats = collections.Counter()
    review = []
    t = im.byname[('__TEXT', '__text')]
    starts = sorted(a for a in im.func_starts if t.addr <= a < t.addr + t.size)
    for a, end, th in cm.ranges():
        insns = list(cm.sweep(a, end, th))
        at = {ins.address: k for k, ins in enumerate(insns)}
        loads = []
        has_lsda = False
        for i, ins in enumerate(insns):
            m = ins.mnemonic
            ops = ins.operands
            if (m.startswith('ldr') and not m.startswith(('ldrb', 'ldrh', 'ldrs', 'ldrd'))
                    and ops and ops[0].type == REG and len(ops) > 1 and ops[1].type == MEM
                    and ops[1].mem.base == PC and ops[1].mem.index == 0):
                if ops[0].reg == PC:
                    continue
                pcv = ((ins.address + 4) & ~3) if th else ins.address + 8
                la = pcv + ops[1].mem.disp
                v = im.u32(la)
                if v is None:
                    continue
                use = literal_use(insns, i, ops[0].reg, th, at)
                loads.append((la, v, use))
                if use != 'pic' and lsda_lo <= v < lsda_hi:
                    has_lsda = True
            if (m.startswith('ldr') and ops and ops[0].type == REG and ops[0].reg == PC
                    and len(ops) > 1 and ops[1].type == MEM and ops[1].mem.base == PC
                    and ops[1].mem.index != 0):
                for site in cm.table_words(ins.address + 8, 512):
                    sites.add(site)
                    stats['switch table word'] += 1
        uses_of = collections.defaultdict(set)
        for la, v, use in loads:
            uses_of[la].add(use)
        for la, v, use in loads:
            us = uses_of[la]
            # one literal word shared by several loads: an address use wins
            if 'ptr' in us:
                use = 'ptr'
            elif 'pic' in us:
                use = 'pic'
            if la in sites:
                continue
            if use == 'pic' or not im.in_image(v):
                stats['%s, not in image or pic' % use] += 1
                continue
            s = im.sect_of(v)
            in_text = s is not None and s.sectname == '__text'
            if use == 'int':
                stats['int'] += 1
                if in_text and (v & ~1) in im.func_thumb and bool(v & 1) == bool(im.func_thumb.get(v & ~1)) \
                        and not _rnd(v):
                    review.append(('int names a function', la, v))
                continue
            if use == 'ptr':
                sites.add(la)
                stats['ptr'] += 1
                continue
            # ambiguous: by the target
            ok = False
            why = ''
            if in_text:
                fi = bisect.bisect_right(starts, v & ~1) - 1
                fstart = starts[fi] if fi >= 0 else None
                fname = im.sym_by_addr.get(v & ~1, [''])[0]
                if valid_code_target(im, v) and (v & ~1) in im.func_starts                         and not fname.startswith('__GLOBAL__I_'):
                    # (code never takes a static initializer's address: WeaponObject::
                    # onThrown's unsetFlag(0x4060) names __GLOBAL__I_..LocaleManager)
                    ok, why = True, 'function'
                elif has_lsda and fstart == a and (v & 3) == 0 and not th:
                    ok, why = True, 'sjlj landing pad'
            elif s is not None:
                if s.sectname in STR_SECTS:
                    ok, why = valid_str_target(im, v), 'string'
                elif v in im.data_syms:
                    ok, why = True, 'data symbol'
                elif s.sectname.startswith('__objc') or s.sectname in ('__cfstring', '__nl_symbol_ptr',
                                                                       '__la_symbol_ptr', '__gcc_except_tab'):
                    ok, why = True, s.sectname
                elif s.segname == '__DATA' and not _rnd(v):
                    ok, why = True, 'inside ' + s.sectname
            if ok:
                sites.add(la)
                stats['%s -> %s' % (use, why)] += 1
                if (v & 0xff) == 0 and why != 'sjlj landing pad':
                    review.append(('accepted, round value', la, v))
            else:
                stats['%s rejected' % use] += 1
                review.append(('%s rejected' % use, la, v))
    for k, n in sorted(stats.items()):
        log('  code: %-40s %d' % (k, n))
    return sites, review


def data_heuristic(im, covered):
    """Aligned words of the data sections not covered by a structural source: an
    address only when its value is a valid target (valid_ptr_target).

    __TEXT,__const is left out: it holds the game's number tables, and some of
    their words look like addresses. All six such words of 1.1.43 were numbers:
    ResourceConstants::RESOURCE_FILESIZE_LIST (file sizes 0x5566c, 0xc73ac,
    0xd757c, 0x136ec), StripsLevelsConstants::STRIPS_LEVELS_SYMBOL_LOOKUPS and
    WaveConstants::WAVE_LOOKUPS (shorts 9, 14 and 13, 14: 0x000e0009,
    0x000e000d). Slid, the level table gave the Mansion's tileset 14 + 0x9800
    and the game crashed loading level 6."""
    accepted = set()
    rejected = []
    for seg, sect in (('__DATA', '__const'), ('__DATA', '__data'), ('__DATA', '__objc_const'),
                      ('__DATA', '__objc_data')):
        s = im.byname.get((seg, sect))
        if not s:
            continue
        for a in range(s.addr + ((-s.addr) & 3), s.addr + s.size - 3, 4):
            if a in covered:
                continue
            v = im.u32(a)
            if not im.in_image(v):
                continue
            if valid_ptr_target(im, v) and not (seg == '__TEXT' and _rnd(v)):
                accepted.add(a)
            else:
                rejected.append((a, v))
    return accepted, rejected


def main():
    path = sys.argv[1] if len(sys.argv) > 1 else DEFAULT_BIN
    im = Img(path)
    os.makedirs(OUT_DIR, exist_ok=True)
    report = []

    def log(s):
        print(s)
        report.append(s)
    cm = CodeMap(im)
    im.code_entries = set()     # every function has a symbol: no unnamed entries

    bind_sites = classic_bind_sites(im)
    prov = collections.OrderedDict()
    mi = im.byname.get(('__DATA', '__mod_init_func'))
    prov['mod_init_func'] = set(range(mi.addr, mi.addr + mi.size, 4)) if mi else set()
    mt = im.byname.get(('__DATA', '__mod_term_func'))
    prov['mod_term_func'] = set(range(mt.addr, mt.addr + mt.size, 4)) if mt else set()
    prov['objc_metadata'] = objc_pointer_sites(im)
    prov['cxx_vtable_typeinfo'] = cxx_pointer_sites(im)
    prov['cfstring'] = cfstring_sites(im)
    nlp = im.byname.get(('__DATA', '__nl_symbol_ptr'))
    prov['nl_symbol_ptr local'] = set(range(nlp.addr, nlp.addr + nlp.size, 4)) if nlp else set()
    prov['stub lazy pointer'] = stub_sites(im)
    exc = im.byname.get(('__DATA', '__gcc_except_tab'))
    code_sites, review = code_scan(im, cm, exc.addr, exc.addr + exc.size, log)
    prov['code literal'] = code_sites
    structural = set()
    for st in prov.values():
        structural |= st
    structural = {a for a in structural if a not in bind_sites and im.in_image(im.u32(a))}
    heur, rejected = data_heuristic(im, structural | bind_sites)
    prov['data heuristic'] = heur
    all_sites = {a for a in structural | heur if a not in bind_sites and im.in_image(im.u32(a))}

    def uleb(v):
        out = bytearray()
        while True:
            b = v & 0x7f
            v >>= 7
            out.append(b | (0x80 if v else 0))
            if not v:
                return bytes(out)
    words = sorted(all_sites)
    with open(os.path.join(OUT_DIR, 'relocs.bin'), 'wb') as f:
        f.write(b'RLC2')
        f.write(struct.pack('<5I', LINK_BASE, SLIDE, len(words), 0, 0))
        prev = 0
        for a in words:
            f.write(uleb(a - prev))
            prev = a
    site_prov = {}
    for lab, st in prov.items():
        for a in st:
            if a in all_sites:
                site_prov.setdefault(a, lab)
    with open(os.path.join(OUT_DIR, 'relocs.txt'), 'w') as f:
        f.write('# site       value       provenance            target-section\n')
        for a in words:
            v = im.u32(a)
            ts = im.sect_of(v)
            f.write('%#010x %#010x %-22s %s\n' % (a, v, site_prov.get(a, '?'),
                                                  ('%s,%s' % (ts.segname, ts.sectname)) if ts else '?'))
        f.write('\n# review: ambiguous literals left alone, integers that name a function\n')
        for why, la, v in review:
            ts = im.sect_of(v)
            f.write('# %-24s %#010x %#010x %s\n' % (why, la, v, ('%s,%s' % (ts.segname, ts.sectname)) if ts else '?'))
        f.write('\n# data words in range rejected as integers\n')
        for a, v in rejected:
            ts = im.sect_of(v)
            f.write('# %#010x %#010x %s\n' % (a, v, ('%s,%s' % (ts.segname, ts.sectname)) if ts else '?'))
    by = collections.Counter(site_prov.get(a, '?') for a in all_sites)
    for k, n in by.most_common():
        log('%6d  %s' % (n, k))
    log('relocation sites: %d (bind sites excluded: %d); review: %d; data rejected: %d' % (
        len(words), len(bind_sites), len(review), len(rejected)))
    with open(os.path.join(OUT_DIR, 'reloc_report.md'), 'w', encoding='utf-8') as f:
        f.write('# simpsons3_iphone_en relocation scan\n\n```\n' + '\n'.join(report) + '\n```\n')


if __name__ == '__main__':
    main()
