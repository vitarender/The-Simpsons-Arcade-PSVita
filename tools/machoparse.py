"""Minimal 32-bit Mach-O parser (armv6/armv7).

Self-contained (no lief/macholib). Parses:
  - header, load commands, segments/sections
  - LC_SYMTAB / LC_DYSYMTAB (nlist, indirect symbols)
  - LC_DYLD_INFO(_ONLY): rebase, bind, weak bind, lazy bind, export trie
  - dylib load commands, LC_MAIN / LC_UNIXTHREAD, LC_ENCRYPTION_INFO
  - Objective-C 2.0 metadata: classlist, catlist, selrefs, classrefs

Usage as a script:
    python machoparse.py [path/to/simpsons3_iphone_en]
"""
import struct
import sys
import os

DEFAULT_BIN = os.environ.get('SIMPSONS_BIN', 'simpsons3_iphone_en')

LC_NAMES = {
    0x1: 'LC_SEGMENT', 0x2: 'LC_SYMTAB', 0x5: 'LC_UNIXTHREAD', 0xb: 'LC_DYSYMTAB',
    0xc: 'LC_LOAD_DYLIB', 0xd: 'LC_ID_DYLIB', 0xe: 'LC_LOAD_DYLINKER', 0x1b: 'LC_UUID',
    0x1d: 'LC_CODE_SIGNATURE', 0x21: 'LC_ENCRYPTION_INFO', 0x22: 'LC_DYLD_INFO',
    0x80000022: 'LC_DYLD_INFO_ONLY', 0x80000018: 'LC_LOAD_WEAK_DYLIB', 0x25: 'LC_VERSION_MIN_IPHONEOS',
    0x26: 'LC_FUNCTION_STARTS', 0x80000028: 'LC_MAIN', 0x29: 'LC_DATA_IN_CODE',
    0x2a: 'LC_SOURCE_VERSION', 0x2b: 'LC_DYLIB_CODE_SIGN_DRS', 0x8000001c: 'LC_RPATH',
    0x8000001f: 'LC_REEXPORT_DYLIB', 0x24: 'LC_VERSION_MIN_MACOSX',
}


def uleb(buf, p):
    r = 0
    s = 0
    while True:
        b = buf[p]
        p += 1
        r |= (b & 0x7f) << s
        s += 7
        if not b & 0x80:
            return r, p


def sleb(buf, p):
    r = 0
    s = 0
    while True:
        b = buf[p]
        p += 1
        r |= (b & 0x7f) << s
        s += 7
        if not b & 0x80:
            if b & 0x40:
                r -= 1 << s
            return r, p


def cstr(buf, p):
    e = buf.index(b'\0', p)
    return buf[p:e].decode('utf-8', 'replace'), e + 1


class Section:
    def __init__(self, raw):
        (sn, sg, self.addr, self.size, self.offset, self.align, self.reloff, self.nreloc,
         self.flags, self.r1, self.r2) = struct.unpack('<16s16s9I', raw)
        self.sectname = sn.rstrip(b'\0').decode()
        self.segname = sg.rstrip(b'\0').decode()

    @property
    def type(self):
        return self.flags & 0xff

    def __repr__(self):
        return '%s,%s addr=%08x size=%08x off=%08x flags=%08x' % (
            self.segname, self.sectname, self.addr, self.size, self.offset, self.flags)


class Segment:
    def __init__(self, raw):
        (sn, self.vmaddr, self.vmsize, self.fileoff, self.filesize, self.maxprot, self.initprot,
         self.nsects, self.flags) = struct.unpack('<16s8I', raw[8:56])
        self.name = sn.rstrip(b'\0').decode()
        self.sections = [Section(raw[56 + i * 68:56 + (i + 1) * 68]) for i in range(self.nsects)]


class MachO:
    def __init__(self, path=DEFAULT_BIN):
        self.path = path
        self.data = open(path, 'rb').read()
        d = self.data
        (self.magic, self.cputype, self.cpusubtype, self.filetype, self.ncmds, self.sizeofcmds,
         self.flags) = struct.unpack_from('<7I', d, 0)
        assert self.magic == 0xfeedface, 'not a thin 32-bit LE Mach-O'
        self.cmds = []
        self.segments = []
        self.dylibs = []          # (cmdname, path, cur, compat)
        self.symtab = None
        self.dysymtab = None
        self.dyld_info = None
        self.entry = None
        self.encryption = None
        self.misc = {}
        p = 28
        for _ in range(self.ncmds):
            cmd, size = struct.unpack_from('<II', d, p)
            raw = d[p:p + size]
            name = LC_NAMES.get(cmd, 'LC_0x%x' % cmd)
            self.cmds.append((p, cmd, name, size))
            if cmd == 0x1:
                self.segments.append(Segment(raw))
            elif cmd in (0xc, 0x80000018, 0xd, 0x8000001f):
                off, ts, cur, compat = struct.unpack_from('<4I', raw, 8)
                self.dylibs.append((name, raw[off:].split(b'\0')[0].decode(), cur, compat))
            elif cmd == 0x2:
                self.symtab = struct.unpack_from('<4I', raw, 8)
            elif cmd == 0xb:
                self.dysymtab = struct.unpack_from('<18I', raw, 8)
            elif cmd in (0x22, 0x80000022):
                self.dyld_info = struct.unpack_from('<10I', raw, 8)
            elif cmd == 0x80000028:
                self.entry = ('LC_MAIN', struct.unpack_from('<QQ', raw, 8))
            elif cmd == 0x5:
                flavor, count = struct.unpack_from('<II', raw, 8)
                regs = struct.unpack_from('<%dI' % count, raw, 16)
                self.entry = ('LC_UNIXTHREAD', regs[15])
            elif cmd == 0x21:
                self.encryption = struct.unpack_from('<3I', raw, 8)
            elif cmd == 0x25:
                v, sdk = struct.unpack_from('<II', raw, 8)
                self.misc['version_min'] = (v, sdk)
            elif cmd == 0x1b:
                self.misc['uuid'] = raw[8:24].hex()
            elif cmd == 0xe:
                off = struct.unpack_from('<I', raw, 8)[0]
                self.misc['dylinker'] = raw[off:].split(b'\0')[0].decode()
            elif cmd in (0x26, 0x29, 0x1d, 0x2b):
                self.misc[name] = struct.unpack_from('<II', raw, 8)
            p += size
        self.sections = [s for seg in self.segments for s in seg.sections]
        self._syms = None
        self._binds = None

    # ---------------- address helpers ----------------
    @property
    def text_vmaddr(self):
        """vmaddr of __TEXT (= address of the mach header; export-trie offsets are relative to it)."""
        for seg in self.segments:
            if seg.name == '__TEXT':
                return seg.vmaddr
        return 0

    def stub_section(self):
        """The S_SYMBOL_STUBS section (__symbolstub1 in clang PIE images, __symbol_stub4 in older non-PIE images)."""
        for s in self.sections:
            if s.type == 8 and s.segname == '__TEXT':
                return s
        return None

    def function_starts(self):
        """Function start addresses with the Thumb bit set as ld64 encodes it.

        Uses LC_FUNCTION_STARTS when present; otherwise the N_SECT symbols inside __text
        (Thumb when n_desc has N_ARM_THUMB_DEF) plus every Objective-C method IMP (low bit = Thumb)."""
        if 'LC_FUNCTION_STARTS' in self.misc:
            off, size = self.misc['LC_FUNCTION_STARTS']
            p, end, addr, out = off, off + size, self.text_vmaddr, []
            while p < end:
                v, p = uleb(self.data, p)
                if v == 0:
                    break
                addr += v
                out.append(addr)
            return out
        text = self.sect('__TEXT', '__text')
        starts = {}
        for i, name, ntype, nsect, ndesc, nval in self.symbols():
            if ntype & 0xe0 or (ntype & 0x0e) != 0x0e:      # skip STAB and non-N_SECT entries
                continue
            a = nval & ~1
            if text.addr <= a < text.addr + text.size:
                starts[a] = starts.get(a, False) or bool(ndesc & 0x0008) or bool(nval & 1)
        try:
            for c in self.objc_classes():
                for n, t, imp in c['methods'] + c['class_methods']:
                    if imp and text.addr <= (imp & ~1) < text.addr + text.size:
                        starts[imp & ~1] = starts.get(imp & ~1, False) or bool(imp & 1)
            for c in self.objc_categories():
                for n, t, imp in c['methods'] + c['class_methods']:
                    if imp and text.addr <= (imp & ~1) < text.addr + text.size:
                        starts[imp & ~1] = starts.get(imp & ~1, False) or bool(imp & 1)
        except Exception:
            pass
        return sorted(a | (1 if th else 0) for a, th in starts.items())

    def data_in_code(self):
        """LC_DATA_IN_CODE ranges [(start, end, kind)]; empty when the command is absent."""
        if 'LC_DATA_IN_CODE' not in self.misc:
            return []
        off, size = self.misc['LC_DATA_IN_CODE']
        base = self.text_vmaddr
        res = []
        for i in range(0, size, 8):
            o, ln, kind = struct.unpack_from('<IHH', self.data, off + i)
            res.append((base + o, base + o + ln, kind))
        return res

    def sect(self, segname, sectname):
        for s in self.sections:
            if s.sectname == sectname and (segname is None or s.segname == segname):
                return s
        return None

    def sect_for_addr(self, a):
        for s in self.sections:
            if s.addr <= a < s.addr + s.size:
                return s
        return None

    def off(self, addr):
        for seg in self.segments:
            if seg.vmaddr <= addr < seg.vmaddr + seg.filesize:
                return addr - seg.vmaddr + seg.fileoff
        return None

    def u32(self, addr):
        o = self.off(addr)
        if o is None:
            return None
        return struct.unpack_from('<I', self.data, o)[0]

    def cstr_at(self, addr):
        if addr is None:
            return None
        o = self.off(addr)
        if o is None:
            return None
        return cstr(self.data, o)[0]

    def sect_bytes(self, s):
        if s.type == 1:  # S_ZEROFILL
            return b''
        return self.data[s.offset:s.offset + s.size]

    # ---------------- symbols ----------------
    def symbols(self):
        """list of (index, name, n_type, n_sect, n_desc, n_value)"""
        if self._syms is None:
            symoff, nsyms, stroff, strsize = self.symtab
            out = []
            for i in range(nsyms):
                n_strx, n_type, n_sect, n_desc, n_value = struct.unpack_from('<IBBhI', self.data, symoff + i * 12)
                name = cstr(self.data, stroff + n_strx)[0] if n_strx else ''
                out.append((i, name, n_type, n_sect, n_desc & 0xffff, n_value))
            self._syms = out
        return self._syms

    def indirect_symbols(self):
        """dict address -> (symbol name, section) for pointer / stub sections."""
        ds = self.dysymtab
        indoff, nind = ds[12], ds[13]
        ind = struct.unpack_from('<%dI' % nind, self.data, indoff)
        syms = self.symbols()
        res = {}
        for s in self.sections:
            t = s.type
            if t in (6, 7, 8):  # NON_LAZY, LAZY, SYMBOL_STUBS
                esz = 4 if t in (6, 7) else s.r2
                n = s.size // esz if esz else 0
                for k in range(n):
                    idx = ind[s.r1 + k]
                    if idx & 0xc0000000 or idx >= len(syms):  # INDIRECT_SYMBOL_LOCAL / _ABS
                        nm = '<LOCAL/ABS 0x%x>' % idx
                    else:
                        nm = syms[idx][1]
                    res[s.addr + k * esz] = (nm, s.sectname)
        return res

    # ---------------- dyld info ----------------
    def _run_bind(self, off, size, lazy=False, kind='bind'):
        d = self.data
        p = off
        end = off + size
        out = []
        ordinal = 0
        sym = None
        flags = 0
        typ = 1
        addend = 0
        seg = 0
        segoff = 0
        while p < end:
            b = d[p]
            p += 1
            op = b & 0xf0
            imm = b & 0x0f
            if op == 0x00:
                if not lazy:
                    break
                continue
            elif op == 0x10:
                ordinal = imm
            elif op == 0x20:
                ordinal, p = uleb(d, p)
            elif op == 0x30:
                ordinal = (imm | 0xf0) - 0x100 if imm else 0
            elif op == 0x40:
                flags = imm
                sym, p = cstr(d, p)
            elif op == 0x50:
                typ = imm
            elif op == 0x60:
                addend, p = sleb(d, p)
            elif op == 0x70:
                seg = imm
                segoff, p = uleb(d, p)
            elif op == 0x80:
                v, p = uleb(d, p)
                segoff = (segoff + v) & 0xffffffff
            elif op == 0x90:
                out.append((self.segments[seg].vmaddr + segoff, sym, ordinal, typ, addend, flags, kind))
                segoff += 4
            elif op == 0xa0:
                out.append((self.segments[seg].vmaddr + segoff, sym, ordinal, typ, addend, flags, kind))
                v, p = uleb(d, p)
                segoff = (segoff + 4 + v) & 0xffffffff
            elif op == 0xb0:
                out.append((self.segments[seg].vmaddr + segoff, sym, ordinal, typ, addend, flags, kind))
                segoff += 4 + imm * 4
            elif op == 0xc0:
                cnt, p = uleb(d, p)
                skip, p = uleb(d, p)
                for _ in range(cnt):
                    out.append((self.segments[seg].vmaddr + segoff, sym, ordinal, typ, addend, flags, kind))
                    segoff += 4 + skip
            else:
                raise ValueError('bad bind opcode %02x at %x' % (b, p - 1))
        return out

    def classic_binds(self):
        """Bind records of an image without LC_DYLD_INFO (iOS 3 SDK and older), in the
        same form as binds(): every lazy pointer ('lazy'), the non-lazy pointers that name
        a symbol and the external relocations ('bind'; addend = the word in the file).
        A symbol the image defines itself (C++ weak definitions) gets ordinal 0."""
        syms = self.symbols()
        ds = self.dysymtab
        ind = struct.unpack_from('<%dI' % ds[13], self.data, ds[12])
        res = []

        def rec(addr, idx, kind, addend):
            name, ntype, ndesc = syms[idx][1], syms[idx][2], syms[idx][4]
            ordinal = (ndesc >> 8) & 0xff if (ntype & 0x0e) == 0 else 0
            res.append((addr, name, ordinal, 1, addend, 0, kind))
        for s in self.sections:
            if s.type in (6, 7):
                for k in range(s.size // 4):
                    idx = ind[s.r1 + k]
                    if idx & 0xc0000000:
                        continue
                    rec(s.addr + 4 * k, idx, 'lazy' if s.type == 7 else 'bind', 0)
        for k in range(ds[15]):
            r_address, info = struct.unpack_from('<iI', self.data, ds[14] + 8 * k)
            off = self.file_offset(r_address)
            addend = struct.unpack_from('<i', self.data, off)[0] if off is not None else 0
            rec(r_address, info & 0xffffff, 'bind', addend)
        return res

    def file_offset(self, addr):
        for s in self.sections:
            if s.type != 1 and s.addr <= addr < s.addr + s.size:
                return s.offset + addr - s.addr
        return None

    def binds(self):
        """all bind records: (addr, symbol, dylib_ordinal, type, addend, flags, kind)"""
        if self._binds is None and self.dyld_info is None:
            self._binds = self.classic_binds()
        if self._binds is None:
            di = self.dyld_info
            res = []
            if di[3]:
                res += self._run_bind(di[2], di[3], kind='bind')
            if di[5]:
                res += self._run_bind(di[4], di[5], kind='weak')
            if di[7]:
                res += self._run_bind(di[6], di[7], lazy=True, kind='lazy')
            self._binds = res
        return self._binds

    def bind_map(self):
        m = {}
        for b in self.binds():
            if b[6] != 'weak' or b[0] not in m:
                m[b[0]] = b
        return m

    def rebases(self):
        di = self.dyld_info
        d = self.data
        p, end = di[0], di[0] + di[1]
        seg = 0
        segoff = 0
        out = []
        while p < end:
            b = d[p]
            p += 1
            op, imm = b & 0xf0, b & 0x0f
            if op == 0x00:
                break
            elif op == 0x10:
                pass
            elif op == 0x20:
                seg = imm
                segoff, p = uleb(d, p)
            elif op == 0x30:
                v, p = uleb(d, p)
                segoff += v
            elif op == 0x40:
                segoff += imm * 4
            elif op == 0x50:
                for _ in range(imm):
                    out.append(self.segments[seg].vmaddr + segoff)
                    segoff += 4
            elif op == 0x60:
                cnt, p = uleb(d, p)
                for _ in range(cnt):
                    out.append(self.segments[seg].vmaddr + segoff)
                    segoff += 4
            elif op == 0x70:
                out.append(self.segments[seg].vmaddr + segoff)
                v, p = uleb(d, p)
                segoff += 4 + v
            elif op == 0x80:
                cnt, p = uleb(d, p)
                skip, p = uleb(d, p)
                for _ in range(cnt):
                    out.append(self.segments[seg].vmaddr + segoff)
                    segoff += 4 + skip
            else:
                raise ValueError('bad rebase opcode %02x' % b)
        return out

    def exports(self):
        di = self.dyld_info
        if di is None:
            # no export trie: the external symbols the image defines (address - __TEXT)
            out = []
            for i, name, ntype, nsect, ndesc, nval in self.symbols():
                if (ntype & 0xef) == 0x0f:
                    out.append((name, 0, nval - self.text_vmaddr))
            return out
        if not di[9]:
            return []
        base = di[8]
        d = self.data
        out = []

        def walk(node, prefix):
            p = base + node
            tsize, p = uleb(d, p)
            if tsize:
                flags, q = uleb(d, p)
                addr, q = uleb(d, q)
                out.append((prefix, flags, addr))
            p += tsize
            nchild = d[p]
            p += 1
            for _ in range(nchild):
                s, p = cstr(d, p)
                child, p = uleb(d, p)
                walk(child, prefix + s)
        walk(0, '')
        return out

    def dylib_name(self, ordinal):
        if ordinal == 0:
            return '<self>'
        if ordinal == -1:
            return '<main executable>'
        if ordinal == -2:
            return '<flat lookup>'
        if 1 <= ordinal <= len(self.dylibs):
            return self.dylibs[ordinal - 1][1]
        return '<ordinal %d>' % ordinal

    # ---------------- Objective-C ----------------
    def _ptr_or_bind(self, addr, bmap):
        if addr in bmap:
            return ('import', bmap[addr][1])
        return ('ptr', self.u32(addr))

    def _methods(self, mlist):
        if not mlist:
            return []
        entsize, count = self.u32(mlist) & 0xfffc, self.u32(mlist + 4)
        res = []
        for i in range(count):
            m = mlist + 8 + i * entsize
            res.append((self.cstr_at(self.u32(m)), self.cstr_at(self.u32(m + 4)), self.u32(m + 8)))
        return res

    def _ivars(self, ilist):
        if not ilist:
            return []
        entsize, count = self.u32(ilist), self.u32(ilist + 4)
        res = []
        for i in range(count):
            e = ilist + 8 + i * entsize
            offp, namep, typep, align, size = struct.unpack_from('<5I', self.data, self.off(e))
            res.append((self.cstr_at(namep), self.cstr_at(typep), size))
        return res

    def _protos_names(self, plist):
        if not plist:
            return []
        n = self.u32(plist)
        return [self.cstr_at(self.u32(self.u32(plist + 4 + 4 * i) + 4)) for i in range(n)]

    def _props(self, plist):
        if not plist:
            return []
        entsize, count = self.u32(plist), self.u32(plist + 4)
        return [(self.cstr_at(self.u32(plist + 8 + i * entsize)), self.cstr_at(self.u32(plist + 12 + i * entsize)))
                for i in range(count)]

    def _class(self, caddr, bmap):
        isa = self._ptr_or_bind(caddr, bmap)
        sup = self._ptr_or_bind(caddr + 4, bmap)
        data = self.u32(caddr + 16) & ~3
        flags, istart, isize, ivl, namep, meths, protos, ivars, wivl, props = \
            struct.unpack_from('<10I', self.data, self.off(data))
        return {
            'addr': caddr, 'isa': isa, 'super': sup, 'flags': flags, 'size': isize,
            'name': self.cstr_at(namep), 'methods': self._methods(meths),
            'protocols': self._protos_names(protos), 'ivars': self._ivars(ivars),
            'props': self._props(props),
        }

    def _class_name_at(self, caddr):
        ro = self.u32(caddr + 16) & ~3
        return self.cstr_at(self.u32(ro + 16))

    def objc_classes(self):
        bmap = self.bind_map()
        s = self.sect('__DATA', '__objc_classlist')
        out = []
        if not s:
            return out
        for i in range(s.size // 4):
            caddr = self.u32(s.addr + 4 * i)
            c = self._class(caddr, bmap)
            if c['super'][0] == 'import':
                c['super_name'] = c['super'][1].replace('_OBJC_CLASS_$_', '')
            elif c['super'][1]:
                c['super_name'] = self._class_name_at(c['super'][1])
            else:
                c['super_name'] = None
            if c['isa'][0] == 'ptr' and c['isa'][1]:
                c['class_methods'] = self._class(c['isa'][1], bmap)['methods']
            else:
                c['class_methods'] = []
            out.append(c)
        return out

    def objc_categories(self):
        bmap = self.bind_map()
        s = self.sect('__DATA', '__objc_catlist')
        out = []
        if not s:
            return out
        for i in range(s.size // 4):
            ca = self.u32(s.addr + 4 * i)
            cls = self._ptr_or_bind(ca + 4, bmap)
            cname = cls[1].replace('_OBJC_CLASS_$_', '') if cls[0] == 'import' else self._class_name_at(cls[1])
            out.append({'name': self.cstr_at(self.u32(ca)), 'class': cname,
                        'methods': self._methods(self.u32(ca + 8)),
                        'class_methods': self._methods(self.u32(ca + 12))})
        return out

    def objc_selrefs(self):
        s = self.sect('__DATA', '__objc_selrefs')
        if not s:
            return []
        return [(s.addr + 4 * i, self.cstr_at(self.u32(s.addr + 4 * i))) for i in range(s.size // 4)]

    def objc_classrefs(self):
        bmap = self.bind_map()
        out = []
        for nm in ('__objc_classrefs', '__objc_superrefs'):
            s = self.sect('__DATA', nm)
            if not s:
                continue
            for i in range(s.size // 4):
                a = s.addr + 4 * i
                r = self._ptr_or_bind(a, bmap)
                if r[0] == 'import':
                    out.append((a, nm, r[1].replace('_OBJC_CLASS_$_', ''), True))
                else:
                    out.append((a, nm, self._class_name_at(r[1]), False))
        return out


def summary(m):
    print('file  : %s (%d bytes)' % (m.path, len(m.data)))
    print('header: cputype=%d subtype=%d filetype=%d ncmds=%d sizeofcmds=%d flags=%08x' % (
        m.cputype, m.cpusubtype, m.filetype, m.ncmds, m.sizeofcmds, m.flags))
    for off, cmd, name, size in m.cmds:
        print('  @%04x %-24s size=%d' % (off, name, size))
    for seg in m.segments:
        print('segment %-12s vm=%08x-%08x file=%08x+%08x prot=%d/%d' % (
            seg.name, seg.vmaddr, seg.vmaddr + seg.vmsize, seg.fileoff, seg.filesize, seg.maxprot, seg.initprot))
        for s in seg.sections:
            print('   ', s)
    for dl in m.dylibs:
        print('%-20s %s cur=%x compat=%x' % dl)
    print('entry', m.entry)
    print('encryption (cryptoff,cryptsize,cryptid)', m.encryption)
    print('dyld_info', m.dyld_info)
    print('symtab', m.symtab, 'dysymtab', m.dysymtab)
    print('misc', m.misc)


if __name__ == '__main__':
    summary(MachO(sys.argv[1] if len(sys.argv) > 1 else DEFAULT_BIN))
