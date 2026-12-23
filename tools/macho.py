#!/usr/bin/env python3
"""macho.py - self-contained Mach-O parser (32/64-bit, thin or fat).

Mach-O parser for 32-bit ARM iOS binaries (fat or thin, PIE or non-PIE):
function_starts() falls back to the symbol table when LC_FUNCTION_STARTS is absent, and
_stub_target() decodes the 12-byte non-PIC __symbol_stub4 stubs of a non-PIE image.

No third-party dependencies.  Usage as a library:

    from macho import MachO, ObjC, CxxRTTI, cfstrings, demangle
    m = MachO.open('binary')           # picks the armv7/armv6 slice of a fat file
    m.segments, m.sections, m.dylibs, m.binds(), m.lazy_binds(), m.weak_binds(), m.rebases(), m.exports()
    m.symbols, m.indirect_symbols, m.stubs(), m.pointer_sections()
    m.entry (dict), m.encryption, m.function_starts(), m.data_in_code()
    oc = ObjC(m); oc.classes, oc.categories, oc.protocols, oc.selrefs, oc.classrefs, oc.superrefs
    rt = CxxRTTI(m); rt.typeinfos, rt.vtables

As a CLI:  python macho.py <binary> [--loadcmds] [--imports] [--objc] [--json out.json]
"""
import struct
import sys
import json
import re

# --------------------------------------------------------------------------- constants

MH_MAGIC, MH_CIGAM, MH_MAGIC_64, MH_CIGAM_64 = 0xFEEDFACE, 0xCEFAEDFE, 0xFEEDFACF, 0xCFFAEDFE
FAT_MAGIC = 0xCAFEBABE
CPU_TYPE_ARM, CPU_TYPE_ARM64 = 12, 0x0100000C
CPU_NAMES = {7: 'x86', 0x01000007: 'x86_64', 12: 'arm', 0x0100000C: 'arm64'}
ARM_SUBTYPES = {5: 'armv4t', 6: 'armv6', 7: 'armv5tej', 8: 'xscale', 9: 'armv7', 10: 'armv7f',
                11: 'armv7s', 12: 'armv7k', 14: 'armv6m', 15: 'armv7m', 16: 'armv7em'}
FILETYPES = {1: 'MH_OBJECT', 2: 'MH_EXECUTE', 6: 'MH_DYLIB', 7: 'MH_DYLINKER', 8: 'MH_BUNDLE', 0xA: 'MH_DSYM'}
MH_FLAGS = {0x1: 'NOUNDEFS', 0x2: 'INCRLINK', 0x4: 'DYLDLINK', 0x8: 'BINDATLOAD', 0x10: 'PREBOUND',
            0x20: 'SPLIT_SEGS', 0x80: 'TWOLEVEL', 0x100: 'FORCE_FLAT', 0x200: 'NOMULTIDEFS',
            0x800: 'PREBINDABLE', 0x8000: 'WEAK_DEFINES', 0x10000: 'BINDS_TO_WEAK',
            0x20000: 'ALLOW_STACK_EXECUTION', 0x40000: 'ROOT_SAFE', 0x80000: 'SETUID_SAFE',
            0x100000: 'NO_REEXPORTED_DYLIBS', 0x200000: 'PIE', 0x400000: 'DEAD_STRIPPABLE_DYLIB',
            0x800000: 'HAS_TLV_DESCRIPTORS', 0x1000000: 'NO_HEAP_EXECUTION', 0x2000000: 'APP_EXTENSION_SAFE'}

LC_REQ_DYLD = 0x80000000
LC = {
    0x1: 'LC_SEGMENT', 0x2: 'LC_SYMTAB', 0x4: 'LC_THREAD', 0x5: 'LC_UNIXTHREAD', 0xB: 'LC_DYSYMTAB',
    0xC: 'LC_LOAD_DYLIB', 0xD: 'LC_ID_DYLIB', 0xE: 'LC_LOAD_DYLINKER', 0xF: 'LC_ID_DYLINKER',
    0x10: 'LC_PREBOUND_DYLIB', 0x11: 'LC_ROUTINES', 0x12: 'LC_SUB_FRAMEWORK', 0x14: 'LC_SUB_CLIENT',
    0x16: 'LC_TWOLEVEL_HINTS', 0x17: 'LC_PREBIND_CKSUM', 0x18 | LC_REQ_DYLD: 'LC_LOAD_WEAK_DYLIB',
    0x19: 'LC_SEGMENT_64', 0x1B: 'LC_UUID', 0x1C | LC_REQ_DYLD: 'LC_RPATH', 0x1D: 'LC_CODE_SIGNATURE',
    0x1E: 'LC_SEGMENT_SPLIT_INFO', 0x1F | LC_REQ_DYLD: 'LC_REEXPORT_DYLIB', 0x20: 'LC_LAZY_LOAD_DYLIB',
    0x21: 'LC_ENCRYPTION_INFO', 0x22: 'LC_DYLD_INFO', 0x22 | LC_REQ_DYLD: 'LC_DYLD_INFO_ONLY',
    0x23 | LC_REQ_DYLD: 'LC_LOAD_UPWARD_DYLIB', 0x24: 'LC_VERSION_MIN_MACOSX', 0x25: 'LC_VERSION_MIN_IPHONEOS',
    0x26: 'LC_FUNCTION_STARTS', 0x27: 'LC_DYLD_ENVIRONMENT', 0x28 | LC_REQ_DYLD: 'LC_MAIN',
    0x29: 'LC_DATA_IN_CODE', 0x2A: 'LC_SOURCE_VERSION', 0x2B: 'LC_DYLIB_CODE_SIGN_DRS',
    0x2C: 'LC_ENCRYPTION_INFO_64', 0x2D: 'LC_LINKER_OPTION', 0x2E: 'LC_LINKER_OPTIMIZATION_HINT',
    0x2F: 'LC_VERSION_MIN_TVOS', 0x30: 'LC_VERSION_MIN_WATCHOS', 0x31: 'LC_NOTE', 0x32: 'LC_BUILD_VERSION',
    0x33 | LC_REQ_DYLD: 'LC_DYLD_EXPORTS_TRIE', 0x34 | LC_REQ_DYLD: 'LC_DYLD_CHAINED_FIXUPS',
}
DYLIB_CMDS = {'LC_LOAD_DYLIB', 'LC_LOAD_WEAK_DYLIB', 'LC_REEXPORT_DYLIB', 'LC_LAZY_LOAD_DYLIB',
              'LC_LOAD_UPWARD_DYLIB'}

SECTION_TYPES = {0: 'S_REGULAR', 1: 'S_ZEROFILL', 2: 'S_CSTRING_LITERALS', 3: 'S_4BYTE_LITERALS',
                 4: 'S_8BYTE_LITERALS', 5: 'S_LITERAL_POINTERS', 6: 'S_NON_LAZY_SYMBOL_POINTERS',
                 7: 'S_LAZY_SYMBOL_POINTERS', 8: 'S_SYMBOL_STUBS', 9: 'S_MOD_INIT_FUNC_POINTERS',
                 0xA: 'S_MOD_TERM_FUNC_POINTERS', 0xB: 'S_COALESCED', 0xC: 'S_GB_ZEROFILL',
                 0xD: 'S_INTERPOSING', 0xE: 'S_16BYTE_LITERALS', 0xF: 'S_DTRACE_DOF',
                 0x10: 'S_LAZY_DYLIB_SYMBOL_POINTERS', 0x11: 'S_THREAD_LOCAL_REGULAR',
                 0x12: 'S_THREAD_LOCAL_ZEROFILL', 0x13: 'S_THREAD_LOCAL_VARIABLES',
                 0x14: 'S_THREAD_LOCAL_VARIABLE_POINTERS', 0x15: 'S_THREAD_LOCAL_INIT_FUNCTION_POINTERS'}
S_ATTR = {0x80000000: 'PURE_INSTRUCTIONS', 0x40000000: 'NO_TOC', 0x20000000: 'STRIP_STATIC_SYMS',
          0x10000000: 'NO_DEAD_STRIP', 0x08000000: 'LIVE_SUPPORT', 0x04000000: 'SELF_MODIFYING_CODE',
          0x02000000: 'DEBUG', 0x00000400: 'SOME_INSTRUCTIONS', 0x00000200: 'EXT_RELOC',
          0x00000100: 'LOC_RELOC'}

INDIRECT_SYMBOL_LOCAL, INDIRECT_SYMBOL_ABS = 0x80000000, 0x40000000

BIND_TYPES = {1: 'POINTER', 2: 'TEXT_ABSOLUTE32', 3: 'TEXT_PCREL32'}
REBASE_TYPES = {1: 'POINTER', 2: 'TEXT_ABSOLUTE32', 3: 'TEXT_PCREL32'}
BIND_SPECIAL_DYLIB = {0: 'SELF', -1: 'MAIN_EXECUTABLE', -2: 'FLAT_LOOKUP', -3: 'WEAK_LOOKUP'}

DICE_KINDS = {1: 'DATA', 2: 'JUMP_TABLE8', 3: 'JUMP_TABLE16', 4: 'JUMP_TABLE32', 5: 'ABS_JUMP_TABLE32'}

N_STAB, N_PEXT, N_TYPE, N_EXT = 0xE0, 0x10, 0x0E, 0x01
N_TYPES = {0x0: 'UNDF', 0x2: 'ABS', 0xE: 'SECT', 0xC: 'PBUD', 0xA: 'INDR'}
N_ARM_THUMB_DEF, N_WEAK_REF, N_WEAK_DEF = 0x0008, 0x0040, 0x0080


def uleb128(buf, off):
    result = shift = 0
    while True:
        b = buf[off]
        off += 1
        result |= (b & 0x7F) << shift
        shift += 7
        if not b & 0x80:
            return result, off


def sleb128(buf, off):
    result = shift = 0
    while True:
        b = buf[off]
        off += 1
        result |= (b & 0x7F) << shift
        shift += 7
        if not b & 0x80:
            if b & 0x40:
                result -= 1 << shift
            return result, off


def flag_names(value, table):
    return [n for bit, n in table.items() if value & bit]


def dylib_short(path):
    """'/System/Library/Frameworks/UIKit.framework/UIKit' -> 'UIKit'; '/usr/lib/libz.1.dylib' -> 'libz.1.dylib'"""
    return path.rsplit('/', 1)[-1]


# --------------------------------------------------------------------------- data classes

class Section:
    __slots__ = ('sectname', 'segname', 'addr', 'size', 'offset', 'align', 'reloff', 'nreloc',
                 'flags', 'reserved1', 'reserved2', 'reserved3', 'index')

    def __init__(self, **kw):
        for k, v in kw.items():
            setattr(self, k, v)

    @property
    def type(self):
        return self.flags & 0xFF

    @property
    def type_name(self):
        return SECTION_TYPES.get(self.type, hex(self.type))

    @property
    def attrs(self):
        return flag_names(self.flags & 0xFFFFFF00, S_ATTR)

    @property
    def end(self):
        return self.addr + self.size

    @property
    def fullname(self):
        return f'{self.segname},{self.sectname}'

    def to_dict(self):
        return {'index': self.index, 'segname': self.segname, 'sectname': self.sectname, 'addr': self.addr,
                'size': self.size, 'offset': self.offset, 'align': 1 << self.align, 'type': self.type_name,
                'attrs': self.attrs, 'reserved1': self.reserved1, 'reserved2': self.reserved2,
                'nreloc': self.nreloc}


class Segment:
    __slots__ = ('name', 'vmaddr', 'vmsize', 'fileoff', 'filesize', 'maxprot', 'initprot', 'flags',
                 'sections', 'index')

    def __init__(self, **kw):
        for k, v in kw.items():
            setattr(self, k, v)

    @staticmethod
    def prot(p):
        return ('r' if p & 1 else '-') + ('w' if p & 2 else '-') + ('x' if p & 4 else '-')

    def to_dict(self):
        return {'index': self.index, 'name': self.name, 'vmaddr': self.vmaddr, 'vmsize': self.vmsize,
                'fileoff': self.fileoff, 'filesize': self.filesize, 'maxprot': self.prot(self.maxprot),
                'initprot': self.prot(self.initprot), 'flags': self.flags,
                'sections': [s.sectname for s in self.sections]}


# --------------------------------------------------------------------------- Mach-O

class MachO:
    def __init__(self, data, offset=0, name=''):
        self.raw = data
        self.base_off = offset            # offset of this slice inside a fat file
        self.name = name
        self.data = memoryview(data)[offset:]
        self._parse_header()
        self._parse_load_commands()

    # ---- construction
    @classmethod
    def open(cls, path, arch='armv7'):
        with open(path, 'rb') as f:
            data = f.read()
        magic = struct.unpack_from('>I', data, 0)[0]
        if magic == FAT_MAGIC:
            n = struct.unpack_from('>I', data, 4)[0]
            slices = []
            for i in range(n):
                ct, cs, off, size, align = struct.unpack_from('>5I', data, 8 + i * 20)
                sub = ARM_SUBTYPES.get(cs & 0xFFFFFF, str(cs)) if ct == CPU_TYPE_ARM else CPU_NAMES.get(ct, hex(ct))
                slices.append((sub, off, size))
            for sub, off, size in slices:
                if sub == arch:
                    return cls(data, off, path)
            return cls(data, slices[0][1], path)
        return cls(data, 0, path)

    # ---- primitive readers (file offsets relative to this slice)
    def u8(self, off):
        return self.data[off]

    def u16(self, off):
        return struct.unpack_from('<H', self.data, off)[0]

    def u32(self, off):
        return struct.unpack_from('<I', self.data, off)[0]

    def i32(self, off):
        return struct.unpack_from('<i', self.data, off)[0]

    def u64(self, off):
        return struct.unpack_from('<Q', self.data, off)[0]

    def cstr_at(self, off, maxlen=1 << 16):
        end = off
        lim = min(len(self.data), off + maxlen)
        d = self.data
        while end < lim and d[end] != 0:
            end += 1
        return bytes(d[off:end]).decode('utf-8', 'replace')

    # ---- header
    def _parse_header(self):
        magic = self.u32(0)
        if magic == MH_MAGIC:
            self.is64 = False
        elif magic == MH_MAGIC_64:
            self.is64 = True
        else:
            raise ValueError(f'not a little-endian Mach-O (magic {magic:#x})')
        self.cputype, self.cpusubtype, self.filetype, self.ncmds, self.sizeofcmds, self.flags = \
            struct.unpack_from('<iIIIII', self.data, 4)
        self.header_size = 32 if self.is64 else 28
        self.ptrsize = 8 if self.is64 else 4

    @property
    def arch(self):
        if self.cputype == CPU_TYPE_ARM:
            return ARM_SUBTYPES.get(self.cpusubtype & 0xFFFFFF, str(self.cpusubtype))
        return CPU_NAMES.get(self.cputype, hex(self.cputype))

    def header_dict(self):
        return {'magic': 'MH_MAGIC_64' if self.is64 else 'MH_MAGIC', 'cputype': self.cputype,
                'cpusubtype': self.cpusubtype, 'arch': self.arch,
                'filetype': FILETYPES.get(self.filetype, self.filetype), 'ncmds': self.ncmds,
                'sizeofcmds': self.sizeofcmds, 'flags': self.flags, 'flag_names': flag_names(self.flags, MH_FLAGS)}

    # ---- load commands
    def _parse_load_commands(self):
        self.load_commands = []
        self.segments, self.sections = [], []
        self.dylibs = []
        self.dyld_info = None
        self.symtab = self.dysymtab = None
        self.entry = None
        self.encryption = None
        self.uuid = None
        self.version_min = None
        self.source_version = None
        self.dylinker = None
        self.rpaths = []
        self.linkedit_data = {}
        off = self.header_size
        for i in range(self.ncmds):
            cmd, size = struct.unpack_from('<II', self.data, off)
            name = LC.get(cmd, f'LC_{cmd:#x}')
            lc = {'index': i, 'cmd': cmd, 'name': name, 'offset': off, 'size': size}
            self._parse_lc(lc, off)
            self.load_commands.append(lc)
            off += size
        # LC_MAIN's address needs segments, which may come after it
        if self.entry and self.entry['kind'] == 'LC_MAIN':
            self.entry['address'] = self.off2va(self.entry['entryoff'])

    def _parse_lc(self, lc, off):
        name = lc['name']
        d = self.data
        if name in ('LC_SEGMENT', 'LC_SEGMENT_64'):
            if name == 'LC_SEGMENT':
                segname, vmaddr, vmsize, fileoff, filesize, maxprot, initprot, nsects, flags = \
                    struct.unpack_from('<16s4I2iII', d, off + 8)
                soff, ssize = off + 56, 68
            else:
                segname, vmaddr, vmsize, fileoff, filesize, maxprot, initprot, nsects, flags = \
                    struct.unpack_from('<16s4Q2iII', d, off + 8)
                soff, ssize = off + 72, 80
            seg = Segment(name=segname.rstrip(b'\0').decode(), vmaddr=vmaddr, vmsize=vmsize, fileoff=fileoff,
                          filesize=filesize, maxprot=maxprot, initprot=initprot, flags=flags, sections=[],
                          index=len(self.segments))
            for j in range(nsects):
                o = soff + j * ssize
                if name == 'LC_SEGMENT':
                    sn, gn, addr, size, offset, align, reloff, nreloc, fl, r1, r2 = \
                        struct.unpack_from('<16s16s9I', d, o)
                    r3 = 0
                else:
                    sn, gn, addr, size, offset, align, reloff, nreloc, fl, r1, r2, r3 = \
                        struct.unpack_from('<16s16s2Q8I', d, o)
                sec = Section(sectname=sn.rstrip(b'\0').decode(), segname=gn.rstrip(b'\0').decode(), addr=addr,
                              size=size, offset=offset, align=align, reloff=reloff, nreloc=nreloc, flags=fl,
                              reserved1=r1, reserved2=r2, reserved3=r3, index=len(self.sections) + 1)
                seg.sections.append(sec)
                self.sections.append(sec)
            self.segments.append(seg)
            lc['segment'] = seg.name
        elif name in DYLIB_CMDS or name == 'LC_ID_DYLIB':
            stroff, ts, cur, compat = struct.unpack_from('<4I', d, off + 8)
            path = self.cstr_at(off + stroff)
            info = {'cmd': name, 'path': path, 'timestamp': ts, 'current_version': self._ver(cur),
                    'compat_version': self._ver(compat)}
            lc.update(info)
            if name != 'LC_ID_DYLIB':
                info['ordinal'] = len(self.dylibs) + 1
                self.dylibs.append(info)
        elif name in ('LC_DYLD_INFO', 'LC_DYLD_INFO_ONLY'):
            v = struct.unpack_from('<10I', d, off + 8)
            self.dyld_info = dict(zip(('rebase_off', 'rebase_size', 'bind_off', 'bind_size', 'weak_bind_off',
                                       'weak_bind_size', 'lazy_bind_off', 'lazy_bind_size', 'export_off',
                                       'export_size'), v))
            lc.update(self.dyld_info)
        elif name == 'LC_SYMTAB':
            symoff, nsyms, stroff, strsize = struct.unpack_from('<4I', d, off + 8)
            self.symtab = {'symoff': symoff, 'nsyms': nsyms, 'stroff': stroff, 'strsize': strsize}
            lc.update(self.symtab)
        elif name == 'LC_DYSYMTAB':
            v = struct.unpack_from('<18I', d, off + 8)
            keys = ('ilocalsym', 'nlocalsym', 'iextdefsym', 'nextdefsym', 'iundefsym', 'nundefsym', 'tocoff',
                    'ntoc', 'modtaboff', 'nmodtab', 'extrefsymoff', 'nextrefsyms', 'indirectsymoff',
                    'nindirectsyms', 'extreloff', 'nextrel', 'locreloff', 'nlocrel')
            self.dysymtab = dict(zip(keys, v))
            lc.update(self.dysymtab)
        elif name == 'LC_MAIN':
            entryoff, stacksize = struct.unpack_from('<QQ', d, off + 8)
            self.entry = {'kind': 'LC_MAIN', 'entryoff': entryoff, 'stacksize': stacksize}
            lc.update(self.entry)
        elif name in ('LC_UNIXTHREAD', 'LC_THREAD'):
            flavor, count = struct.unpack_from('<II', d, off + 8)
            regs = struct.unpack_from(f'<{count}I', d, off + 16)
            info = {'flavor': flavor, 'count': count}
            if self.cputype == CPU_TYPE_ARM and flavor == 1 and count >= 17:  # ARM_THREAD_STATE
                names = [f'r{i}' for i in range(13)] + ['sp', 'lr', 'pc', 'cpsr']
                info['state'] = dict(zip(names, regs[:17]))
                info['address'] = regs[15]
            lc.update(info)
            if name == 'LC_UNIXTHREAD':
                self.entry = {'kind': 'LC_UNIXTHREAD', **info}
        elif name in ('LC_ENCRYPTION_INFO', 'LC_ENCRYPTION_INFO_64'):
            cryptoff, cryptsize, cryptid = struct.unpack_from('<3I', d, off + 8)
            self.encryption = {'cmd': name, 'cryptoff': cryptoff, 'cryptsize': cryptsize, 'cryptid': cryptid,
                               'lc_offset': lc['offset']}
            lc.update(self.encryption)
        elif name in ('LC_FUNCTION_STARTS', 'LC_DATA_IN_CODE', 'LC_CODE_SIGNATURE', 'LC_SEGMENT_SPLIT_INFO',
                      'LC_DYLIB_CODE_SIGN_DRS', 'LC_LINKER_OPTIMIZATION_HINT', 'LC_DYLD_EXPORTS_TRIE',
                      'LC_DYLD_CHAINED_FIXUPS'):
            dataoff, datasize = struct.unpack_from('<II', d, off + 8)
            self.linkedit_data[name] = (dataoff, datasize)
            lc.update({'dataoff': dataoff, 'datasize': datasize})
        elif name == 'LC_UUID':
            u = bytes(d[off + 8:off + 24]).hex().upper()
            self.uuid = f'{u[:8]}-{u[8:12]}-{u[12:16]}-{u[16:20]}-{u[20:]}'
            lc['uuid'] = self.uuid
        elif name in ('LC_VERSION_MIN_IPHONEOS', 'LC_VERSION_MIN_MACOSX', 'LC_VERSION_MIN_TVOS',
                      'LC_VERSION_MIN_WATCHOS'):
            ver, sdk = struct.unpack_from('<II', d, off + 8)
            self.version_min = {'cmd': name, 'min': self._ver(ver), 'sdk': self._ver(sdk)}
            lc.update(self.version_min)
        elif name == 'LC_SOURCE_VERSION':
            v = self.u64(off + 8)
            parts = [v >> 40, (v >> 30) & 0x3FF, (v >> 20) & 0x3FF, (v >> 10) & 0x3FF, v & 0x3FF]
            self.source_version = '.'.join(map(str, parts))
            lc['version'] = self.source_version
        elif name in ('LC_LOAD_DYLINKER', 'LC_ID_DYLINKER', 'LC_DYLD_ENVIRONMENT'):
            self.dylinker = self.cstr_at(off + self.u32(off + 8))
            lc['path'] = self.dylinker
        elif name == 'LC_RPATH':
            p = self.cstr_at(off + self.u32(off + 8))
            self.rpaths.append(p)
            lc['path'] = p
        elif name == 'LC_LINKER_OPTION':
            n = self.u32(off + 8)
            opts, o = [], off + 12
            for _ in range(n):
                s = self.cstr_at(o)
                opts.append(s)
                o += len(s.encode()) + 1
            lc['options'] = opts

    @staticmethod
    def _ver(v):
        return f'{v >> 16}.{(v >> 8) & 0xFF}.{v & 0xFF}'

    # ---- address translation
    def va2off(self, va):
        for s in self.segments:
            if s.vmaddr <= va < s.vmaddr + s.filesize:
                return va - s.vmaddr + s.fileoff
        return None

    def off2va(self, off):
        for s in self.segments:
            if s.filesize and s.fileoff <= off < s.fileoff + s.filesize:
                return off - s.fileoff + s.vmaddr
        return None

    def segment_at(self, va):
        for s in self.segments:
            if s.vmaddr <= va < s.vmaddr + s.vmsize:
                return s
        return None

    def section_at(self, va):
        for s in self.sections:
            if s.addr <= va < s.addr + s.size:
                return s
        return None

    def section(self, segname, sectname):
        for s in self.sections:
            if s.segname == segname and s.sectname == sectname:
                return s
        return None

    def sections_named(self, sectname):
        return [s for s in self.sections if s.sectname == sectname]

    def read(self, va, n):
        off = self.va2off(va)
        if off is None:
            seg = self.segment_at(va)
            if seg is not None:        # zero-fill region
                return b'\0' * n
            raise ValueError(f'unmapped address {va:#x}')
        return bytes(self.data[off:off + n])

    def ptr(self, va):
        off = self.va2off(va)
        if off is None:
            return 0
        return self.u64(off) if self.is64 else self.u32(off)

    def word(self, va):
        off = self.va2off(va)
        return None if off is None else self.u32(off)

    def cstr(self, va, maxlen=1 << 16):
        off = self.va2off(va)
        if off is None:
            return None
        return self.cstr_at(off, maxlen)

    @property
    def text_segment(self):
        for s in self.segments:
            if s.name == '__TEXT':
                return s
        return next(s for s in self.segments if s.fileoff == 0 and s.filesize)

    # ---- dyld info opcode streams
    def rebases(self):
        """Decode the rebase opcode stream -> list of (address, type_name)."""
        if not self.dyld_info or not self.dyld_info['rebase_size']:
            return []
        o, n = self.dyld_info['rebase_off'], self.dyld_info['rebase_size']
        buf = bytes(self.data[o:o + n])
        out, off = [], 0
        rtype, seg, segoff = 1, 0, 0
        ps = self.ptrsize
        while off < len(buf):
            b = buf[off]
            off += 1
            op, imm = b & 0xF0, b & 0x0F
            if op == 0x00:          # DONE
                break
            elif op == 0x10:        # SET_TYPE_IMM
                rtype = imm
            elif op == 0x20:        # SET_SEGMENT_AND_OFFSET_ULEB
                seg = imm
                segoff, off = uleb128(buf, off)
            elif op == 0x30:        # ADD_ADDR_ULEB
                v, off = uleb128(buf, off)
                segoff = (segoff + v) & 0xFFFFFFFFFFFFFFFF
            elif op == 0x40:        # ADD_ADDR_IMM_SCALED
                segoff += imm * ps
            elif op == 0x50:        # DO_REBASE_IMM_TIMES
                for _ in range(imm):
                    out.append((self.segments[seg].vmaddr + segoff, REBASE_TYPES.get(rtype, rtype)))
                    segoff += ps
            elif op == 0x60:        # DO_REBASE_ULEB_TIMES
                cnt, off = uleb128(buf, off)
                for _ in range(cnt):
                    out.append((self.segments[seg].vmaddr + segoff, REBASE_TYPES.get(rtype, rtype)))
                    segoff += ps
            elif op == 0x70:        # DO_REBASE_ADD_ADDR_ULEB
                out.append((self.segments[seg].vmaddr + segoff, REBASE_TYPES.get(rtype, rtype)))
                v, off = uleb128(buf, off)
                segoff += v + ps
            elif op == 0x80:        # DO_REBASE_ULEB_TIMES_SKIPPING_ULEB
                cnt, off = uleb128(buf, off)
                skip, off = uleb128(buf, off)
                for _ in range(cnt):
                    out.append((self.segments[seg].vmaddr + segoff, REBASE_TYPES.get(rtype, rtype)))
                    segoff += skip + ps
            else:
                raise ValueError(f'bad rebase opcode {b:#x} at {off - 1}')
        return out

    def _bind_stream(self, kind):
        if not self.dyld_info:
            return []
        o, n = self.dyld_info[f'{kind}_off'], self.dyld_info[f'{kind}_size']
        if not n:
            return []
        buf = bytes(self.data[o:o + n])
        out, off = [], 0
        ordinal, sym, flags, btype, addend, seg, segoff = 0, '', 0, 1, 0, 0, 0
        ps = self.ptrsize
        mask = (1 << 64) - 1 if self.is64 else 0xFFFFFFFF
        lazy = kind == 'lazy_bind'
        entry_start = 0

        def emit():
            lib = (self.dylibs[ordinal - 1]['path'] if 0 < ordinal <= len(self.dylibs)
                   else BIND_SPECIAL_DYLIB.get(ordinal, f'ordinal{ordinal}'))
            out.append({'address': self.segments[seg].vmaddr + segoff, 'segment': self.segments[seg].name,
                        'ordinal': ordinal, 'library': lib, 'symbol': sym, 'type': BIND_TYPES.get(btype, btype),
                        'addend': addend, 'weak_import': bool(flags & 1), 'non_weak_definition': bool(flags & 8),
                        'kind': kind, 'stream_offset': entry_start})

        while off < len(buf):
            pos = off
            b = buf[off]
            off += 1
            op, imm = b & 0xF0, b & 0x0F
            if op == 0x00:                      # DONE
                if lazy:                        # in the lazy stream DONE terminates each entry
                    entry_start = off
                    continue
                break
            elif op == 0x10:                    # SET_DYLIB_ORDINAL_IMM
                ordinal = imm
            elif op == 0x20:                    # SET_DYLIB_ORDINAL_ULEB
                ordinal, off = uleb128(buf, off)
            elif op == 0x30:                    # SET_DYLIB_SPECIAL_IMM
                ordinal = 0 if imm == 0 else (imm | 0xF0) - 0x100
            elif op == 0x40:                    # SET_SYMBOL_TRAILING_FLAGS_IMM
                flags = imm
                e = buf.index(0, off)
                sym = buf[off:e].decode('utf-8', 'replace')
                off = e + 1
            elif op == 0x50:                    # SET_TYPE_IMM
                btype = imm
            elif op == 0x60:                    # SET_ADDEND_SLEB
                addend, off = sleb128(buf, off)
            elif op == 0x70:                    # SET_SEGMENT_AND_OFFSET_ULEB
                seg = imm
                segoff, off = uleb128(buf, off)
            elif op == 0x80:                    # ADD_ADDR_ULEB
                v, off = uleb128(buf, off)
                segoff = (segoff + v) & mask
            elif op == 0x90:                    # DO_BIND
                emit()
                segoff += ps
            elif op == 0xA0:                    # DO_BIND_ADD_ADDR_ULEB
                emit()
                v, off = uleb128(buf, off)
                segoff = (segoff + v + ps) & mask
            elif op == 0xB0:                    # DO_BIND_ADD_ADDR_IMM_SCALED
                emit()
                segoff += imm * ps + ps
            elif op == 0xC0:                    # DO_BIND_ULEB_TIMES_SKIPPING_ULEB
                cnt, off = uleb128(buf, off)
                skip, off = uleb128(buf, off)
                for _ in range(cnt):
                    emit()
                    segoff += skip + ps
            else:
                raise ValueError(f'bad bind opcode {b:#x} at {kind}+{pos}')
        return out

    def binds(self):
        return self._bind_stream('bind')

    def weak_binds(self):
        return self._bind_stream('weak_bind')

    def lazy_binds(self):
        return self._bind_stream('lazy_bind')

    def all_binds(self):
        return self.binds() + self.weak_binds() + self.lazy_binds()

    def exports(self):
        """Walk the export trie -> list of dicts (name, address, flags)."""
        if not self.dyld_info or not self.dyld_info['export_size']:
            return []
        start = self.dyld_info['export_off']
        buf = bytes(self.data[start:start + self.dyld_info['export_size']])
        out = []
        base = self.text_segment.vmaddr

        def walk(node, prefix):
            size, p = uleb128(buf, node)
            if size:
                flags, q = uleb128(buf, p)
                e = {'name': prefix, 'flags': flags}
                if flags & 0x08:                # REEXPORT
                    e['reexport_ordinal'], q = uleb128(buf, q)
                else:
                    off, q = uleb128(buf, q)
                    e['address'] = base + off
                    if flags & 0x10:            # STUB_AND_RESOLVER
                        e['resolver'], q = uleb128(buf, q)
                out.append(e)
            p += size
            nchild = buf[p]
            p += 1
            for _ in range(nchild):
                e = buf.index(0, p)
                edge = buf[p:e].decode()
                child, p = uleb128(buf, e + 1)
                walk(child, prefix + edge)

        walk(0, '')
        return out

    # ---- symbol tables
    @property
    def symbols(self):
        if hasattr(self, '_symbols'):
            return self._symbols
        syms = []
        if self.symtab:
            st = self.symtab
            esz = 16 if self.is64 else 12
            for i in range(st['nsyms']):
                o = st['symoff'] + i * esz
                if self.is64:
                    strx, ntype, nsect, ndesc, nvalue = struct.unpack_from('<IBBHQ', self.data, o)
                else:
                    strx, ntype, nsect, ndesc, nvalue = struct.unpack_from('<IBBHI', self.data, o)
                name = self.cstr_at(st['stroff'] + strx) if strx else ''
                s = {'index': i, 'name': name, 'type': ntype, 'sect': nsect, 'desc': ndesc, 'value': nvalue}
                if ntype & N_STAB:
                    s['kind'] = 'STAB'
                else:
                    s['kind'] = N_TYPES.get(ntype & N_TYPE, hex(ntype & N_TYPE))
                    s['ext'] = bool(ntype & N_EXT)
                    if s['kind'] == 'UNDF':
                        s['library_ordinal'] = (ndesc >> 8) & 0xFF
                    if ndesc & N_ARM_THUMB_DEF:
                        s['thumb'] = True
                syms.append(s)
        self._symbols = syms
        return syms

    @property
    def indirect_symbols(self):
        if hasattr(self, '_indirect'):
            return self._indirect
        res = []
        if self.dysymtab and self.dysymtab['nindirectsyms']:
            o = self.dysymtab['indirectsymoff']
            res = list(struct.unpack_from(f'<{self.dysymtab["nindirectsyms"]}I', self.data, o))
        self._indirect = res
        return res

    def _indirect_name(self, idx):
        if idx & INDIRECT_SYMBOL_LOCAL:
            return '<LOCAL>' if not idx & INDIRECT_SYMBOL_ABS else '<LOCAL|ABS>'
        if idx & INDIRECT_SYMBOL_ABS:
            return '<ABS>'
        return self.symbols[idx]['name'] if idx < len(self.symbols) else f'<bad {idx}>'

    def stubs(self):
        """S_SYMBOL_STUBS sections -> list of {address, size, symbol, section, lazy_ptr}."""
        out = []
        for s in self.sections:
            if s.type != 8 or not s.reserved2:
                continue
            n = s.size // s.reserved2
            for i in range(n):
                idx = self.indirect_symbols[s.reserved1 + i]
                out.append({'address': s.addr + i * s.reserved2, 'size': s.reserved2,
                            'symbol': self._indirect_name(idx), 'section': s.fullname})
        for st in out:
            st['lazy_ptr'] = self._stub_target(st)
        return out

    def _stub_target(self, st):
        """Decode an ARM stub to find which pointer slot it jumps through."""
        if self.cputype != CPU_TYPE_ARM:
            return None
        code = self.read(st['address'], st['size'])
        a = st['address']
        if st['size'] in (12, 16):
            # ldr ip,[pc,#4] | ldr ip,[pc]; add ip,pc,ip; ldr pc,[ip]; .long L_lazy - (L+12)
            w0, w1, w2 = struct.unpack_from('<3I', code, 0)
            # non-PIC __symbol_stub4: ldr ip,[pc]; ldr pc,[ip]; .long L_lazy (absolute)
            if st['size'] == 12 and w0 == 0xE59FC000 and w1 == 0xE59CF000:
                return w2
            if w1 == 0xE08FC00C and w2 == 0xE59CF000:
                lit_off = 12 if w0 == 0xE59FC004 else (8 if w0 == 0xE59FC000 else None)
                if lit_off is not None:
                    lit = struct.unpack_from('<I', self.read(a + lit_off, 4))[0]
                    return (a + 12 + lit) & 0xFFFFFFFF
        w = struct.unpack_from('<I', code, 0)[0]
        if st['size'] == 8 and w == 0xE51FF004:   # ldr pc,[pc,#-4]; .long ptr
            return struct.unpack_from('<I', code, 4)[0]
        if st['size'] == 4 and (w & 0xFF7FF000) == 0xE51FF000:   # __symbolstub1: ldr pc,[pc,#+-imm12]
            imm = w & 0xFFF
            return (a + 8 + (imm if w & 0x00800000 else -imm)) & 0xFFFFFFFF
        return None

    def pointer_sections(self):
        """Lazy / non-lazy symbol pointer sections -> list of {address, symbol, section, kind}."""
        out = []
        for s in self.sections:
            if s.type not in (6, 7, 0x10):
                continue
            n = s.size // self.ptrsize
            for i in range(n):
                idx = self.indirect_symbols[s.reserved1 + i]
                out.append({'address': s.addr + i * self.ptrsize, 'symbol': self._indirect_name(idx),
                            'section': s.fullname, 'kind': s.type_name})
        return out

    # ---- linkedit blobs
    def function_starts(self):
        """Decode LC_FUNCTION_STARTS.  Returns the addresses as encoded by ld64: on ARM the low bit is
        set for Thumb functions."""
        if 'LC_FUNCTION_STARTS' not in self.linkedit_data:
            # Older GCC/Xcode binaries have no LC_FUNCTION_STARTS: use the N_SECT symbols inside the
            # code sections (every ObjC method has one too); Thumb when n_desc has N_ARM_THUMB_DEF.
            code = [s for s in self.sections if s.segname == '__TEXT' and s.flags & 0x80000400 and s.type != 8]
            starts = {}
            for s in self.symbols:
                if s['kind'] != 'SECT':
                    continue
                a = s['value'] & ~1
                if any(c.addr <= a < c.end for c in code):
                    starts[a] = starts.get(a, False) or bool(s.get('thumb')) or bool(s['value'] & 1)
            return sorted(a | (1 if t else 0) for a, t in starts.items())
        off, size = self.linkedit_data['LC_FUNCTION_STARTS']
        buf = bytes(self.data[off:off + size])
        addr = self.text_segment.vmaddr
        out, p = [], 0
        while p < len(buf):
            delta, p = uleb128(buf, p)
            if delta == 0:
                break
            addr += delta
            out.append(addr)
        return out

    def data_in_code(self):
        """LC_DATA_IN_CODE -> list of (address, length, kind_name)."""
        if 'LC_DATA_IN_CODE' not in self.linkedit_data:
            return []
        off, size = self.linkedit_data['LC_DATA_IN_CODE']
        out = []
        for i in range(size // 8):
            o, ln, kind = struct.unpack_from('<IHH', self.data, off + i * 8)
            out.append((self.off2va(o), ln, DICE_KINDS.get(kind, kind)))
        return out

    # ---- convenience
    def summary(self):
        return {
            'file': self.name, 'size': len(self.data), 'header': self.header_dict(), 'uuid': self.uuid,
            'version_min': self.version_min, 'source_version': self.source_version, 'dylinker': self.dylinker,
            'entry': self.entry, 'encryption': self.encryption,
            'segments': [s.to_dict() for s in self.segments], 'sections': [s.to_dict() for s in self.sections],
            'dylibs': self.dylibs, 'rpaths': self.rpaths,
        }

    def bind_map(self):
        """address -> bind record (non-lazy + weak + lazy; non-lazy wins)."""
        if hasattr(self, '_bind_map'):
            return self._bind_map
        m = {}
        for b in self.lazy_binds() + self.weak_binds() + self.binds():
            m[b['address']] = b
        self._bind_map = m
        return m


# --------------------------------------------------------------------------- Objective-C 2 metadata

def strip_class_sym(sym):
    for p in ('_OBJC_CLASS_$_', '_OBJC_METACLASS_$_'):
        if sym.startswith(p):
            return sym[len(p):]
    return sym


class ObjC:
    """Decodes the __objc_* sections of a 32-bit (or 64-bit) ObjC2 image."""

    def __init__(self, m: MachO):
        self.m = m
        self.ps = m.ptrsize
        self.binds = m.bind_map()
        self._class_cache = {}
        self.classes = [self._class(p) for p in self._ptr_list('__objc_classlist')]
        self.categories = [self._category(p) for p in self._ptr_list('__objc_catlist')]
        self.protocols = [self._protocol(p) for p in self._ptr_list('__objc_protolist')]
        self.nlclasses = [self.class_name_at(p) for p in self._ptr_list('__objc_nlclslist')]
        self.nlcategories = [self._category(p)['name'] for p in self._ptr_list('__objc_nlcatlist')]
        self.selrefs = self._selrefs()
        self.classrefs = self._refs('__objc_classrefs')
        self.superrefs = self._refs('__objc_superrefs')
        self.protorefs = self._refs('__objc_protorefs')
        self.imageinfo = self._imageinfo()

    def _sec(self, name):
        for s in self.m.sections:
            if s.sectname == name and s.segname.startswith('__DATA'):
                return s
        return next((s for s in self.m.sections if s.sectname == name), None)

    def _ptr_list(self, name):
        s = self._sec(name)
        if not s:
            return []
        return [self.m.ptr(s.addr + i) for i in range(0, s.size, self.ps)]

    def _p(self, va):
        return self.m.ptr(va)

    def _bound(self, va):
        b = self.binds.get(va)
        return b['symbol'] if b else None

    def _str(self, va):
        return self.m.cstr(va) if va else None

    def class_name_at(self, cls_va):
        if not cls_va:
            return None
        ro = self._p(cls_va + 4 * self.ps) & ~3
        return self._str(self._p(ro + (16 if not self.m.is64 else 24)))

    def _ro(self, ro):
        """class_ro_t"""
        flags, istart, isize = struct.unpack_from('<3I', self.m.read(ro, 12))
        if self.m.is64:
            f = [self._p(ro + 16 + i * 8) for i in range(7)]
        else:
            f = [self._p(ro + 12 + i * 4) for i in range(7)]
        ivar_layout, name, base_methods, base_protocols, ivars, weak_layout, props = f
        return {'flags': flags, 'instance_start': istart, 'instance_size': isize, 'name': self._str(name),
                'methods_ptr': base_methods, 'protocols_ptr': base_protocols, 'ivars_ptr': ivars,
                'properties_ptr': props}

    def _methods(self, ml):
        if not ml:
            return []
        entflags, count = struct.unpack_from('<II', self.m.read(ml, 8))
        es = entflags & 0xFFFC
        out = []
        for i in range(count):
            o = ml + 8 + i * es
            name, types, imp = (self._p(o), self._p(o + self.ps), self._p(o + 2 * self.ps))
            out.append({'name': self._str(name), 'types': self._str(types), 'imp': imp,
                        'thumb': bool(imp & 1), 'imp_addr': imp & ~1})
        return out

    def _ivars(self, il):
        if not il:
            return []
        es, count = struct.unpack_from('<II', self.m.read(il, 8))
        out = []
        for i in range(count):
            o = il + 8 + i * es
            off_ptr, name, typ = self._p(o), self._p(o + self.ps), self._p(o + 2 * self.ps)
            align, size = struct.unpack_from('<II', self.m.read(o + 3 * self.ps, 8))
            offset = self.m.word(off_ptr) if off_ptr else None
            out.append({'name': self._str(name), 'type': self._str(typ), 'offset': offset, 'size': size,
                        'alignment': 1 << align if align < 32 else align, 'offset_ptr': off_ptr})
        return out

    def _props(self, pl):
        if not pl:
            return []
        es, count = struct.unpack_from('<II', self.m.read(pl, 8))
        return [{'name': self._str(self._p(pl + 8 + i * es)),
                 'attributes': self._str(self._p(pl + 8 + i * es + self.ps))} for i in range(count)]

    def _protolist(self, pl):
        if not pl:
            return []
        count = self._p(pl)
        names = []
        for i in range(count):
            slot = pl + self.ps + i * self.ps
            p = self._p(slot)
            names.append(self._str(self._p(p + self.ps)) if p else self._bound(slot))
        return names

    def _cls_ref_name(self, field_va):
        """Name of a class referenced by a pointer field (internal pointer or external bind)."""
        p = self._p(field_va)
        if p:
            return self.class_name_at(p), False
        sym = self._bound(field_va)
        if sym:
            return strip_class_sym(sym), True
        return None, None

    def _class(self, va):
        if va in self._class_cache:
            return self._class_cache[va]
        isa = self._p(va)
        sup_name, sup_ext = self._cls_ref_name(va + self.ps)
        data = self._p(va + 4 * self.ps)
        ro = self._ro(data & ~3)
        c = {'address': va, 'name': ro['name'], 'superclass': sup_name, 'superclass_external': sup_ext,
             'ro_address': data & ~3, 'flags': ro['flags'], 'instance_size': ro['instance_size'],
             'instance_methods': self._methods(ro['methods_ptr']), 'ivars': self._ivars(ro['ivars_ptr']),
             'properties': self._props(ro['properties_ptr']), 'protocols': self._protolist(ro['protocols_ptr']),
             'metaclass_address': isa, 'class_methods': [], 'class_properties': []}
        if isa:
            mro = self._ro(self._p(isa + 4 * self.ps) & ~3)
            c['class_methods'] = self._methods(mro['methods_ptr'])
            c['class_properties'] = self._props(mro['properties_ptr'])
        c['has_cxx_structors'] = bool(ro['flags'] & 4)
        c['is_root'] = bool(ro['flags'] & 2)
        self._class_cache[va] = c
        return c

    def _category(self, va):
        p = [self._p(va + i * self.ps) for i in range(6)]
        name, cls, imeth, cmeth, protos, props = p
        cls_name, ext = self._cls_ref_name(va + self.ps)
        return {'address': va, 'name': self._str(name), 'class': cls_name, 'class_external': ext,
                'instance_methods': self._methods(imeth), 'class_methods': self._methods(cmeth),
                'protocols': self._protolist(protos), 'properties': self._props(props)}

    def _protocol(self, va):
        p = [self._p(va + i * self.ps) for i in range(8)]
        isa, name, protos, im, cm, oim, ocm, props = p
        return {'address': va, 'name': self._str(name), 'protocols': self._protolist(protos),
                'instance_methods': [x['name'] for x in self._methods(im)],
                'class_methods': [x['name'] for x in self._methods(cm)],
                'optional_instance_methods': [x['name'] for x in self._methods(oim)],
                'optional_class_methods': [x['name'] for x in self._methods(ocm)],
                'properties': self._props(props)}

    def _selrefs(self):
        s = self._sec('__objc_selrefs')
        if not s:
            return []
        return [{'address': s.addr + i, 'selector': self._str(self._p(s.addr + i))} for i in range(0, s.size, self.ps)]

    def _refs(self, name):
        s = self._sec(name)
        if not s:
            return []
        out = []
        for a in range(s.addr, s.addr + s.size, self.ps):
            p = self._p(a)
            if p:
                if name == '__objc_protorefs':
                    nm = self._str(self._p(p + self.ps))
                else:
                    nm = self.class_name_at(p)
                out.append({'address': a, 'name': nm, 'external': False, 'target': p})
            else:
                sym = self._bound(a)
                out.append({'address': a, 'name': strip_class_sym(sym) if sym else None, 'external': True,
                            'symbol': sym, 'library': self.binds[a]['library'] if a in self.binds else None})
        return out

    def _imageinfo(self):
        s = self._sec('__objc_imageinfo')
        if not s:
            return None
        ver, flags = struct.unpack_from('<II', self.m.read(s.addr, 8))
        return {'version': ver, 'flags': flags, 'swift_version': (flags >> 8) & 0xFF,
                'gc': bool(flags & 2), 'is_simulated': bool(flags & 0x20)}

    def all_methods(self):
        """Yield (owner, kind, selector, imp) for every method implementation in the image."""
        for c in self.classes:
            for mth in c['instance_methods']:
                yield c['name'], '-', mth['name'], mth['imp']
            for mth in c['class_methods']:
                yield c['name'], '+', mth['name'], mth['imp']
        for cat in self.categories:
            owner = f"{cat['class']}({cat['name']})"
            for mth in cat['instance_methods']:
                yield owner, '-', mth['name'], mth['imp']
            for mth in cat['class_methods']:
                yield owner, '+', mth['name'], mth['imp']


def cfstrings(m: MachO):
    """Decode __DATA,__cfstring -> list of {address, string, utf16, data}."""
    out = []
    for s in m.sections_named('__cfstring'):
        esz = 4 * m.ptrsize
        for a in range(s.addr, s.addr + s.size, esz):
            flags = m.ptr(a + m.ptrsize)
            sp = m.ptr(a + 2 * m.ptrsize)
            ln = m.ptr(a + 3 * m.ptrsize)
            utf16 = flags == 0x7D0
            try:
                raw = m.read(sp, ln * 2 if utf16 else ln)
                st = raw.decode('utf-16-le' if utf16 else 'utf-8', 'replace')
            except ValueError:
                st = None
            out.append({'address': a, 'string': st, 'utf16': utf16, 'data': sp, 'length': ln})
    return out


# --------------------------------------------------------------------------- Itanium C++ ABI helpers

class _Demangler:
    """Small Itanium demangler: enough for RTTI type names (_ZTS payloads) and common function names.
    Returns None (via exceptions caught in demangle()) when something unsupported is met."""

    OPS = {'nw': 'new', 'na': 'new[]', 'dl': 'delete', 'da': 'delete[]', 'ps': '+', 'ng': '-', 'ad': '&',
           'de': '*', 'co': '~', 'pl': '+', 'mi': '-', 'ml': '*', 'dv': '/', 'rm': '%', 'an': '&', 'or': '|',
           'eo': '^', 'aS': '=', 'pL': '+=', 'mI': '-=', 'mL': '*=', 'dV': '/=', 'rM': '%=', 'aN': '&=',
           'oR': '|=', 'eO': '^=', 'ls': '<<', 'rs': '>>', 'lS': '<<=', 'rS': '>>=', 'eq': '==', 'ne': '!=',
           'lt': '<', 'gt': '>', 'le': '<=', 'ge': '>=', 'nt': '!', 'aa': '&&', 'oo': '||', 'pp': '++',
           'mm': '--', 'cm': ',', 'pm': '->*', 'pt': '->', 'cl': '()', 'ix': '[]', 'qu': '?'}
    BUILTIN = {'v': 'void', 'w': 'wchar_t', 'b': 'bool', 'c': 'char', 'a': 'signed char', 'h': 'unsigned char',
               's': 'short', 't': 'unsigned short', 'i': 'int', 'j': 'unsigned int', 'l': 'long',
               'm': 'unsigned long', 'x': 'long long', 'y': 'unsigned long long', 'n': '__int128',
               'o': 'unsigned __int128', 'f': 'float', 'd': 'double', 'e': 'long double', 'g': '__float128',
               'z': '...'}
    SUBST = {'St': 'std', 'Sa': 'std::allocator', 'Sb': 'std::basic_string', 'Ss': 'std::string',
             'Si': 'std::istream', 'So': 'std::ostream', 'Sd': 'std::iostream'}

    def __init__(self, s):
        self.s, self.p = s, 0
        self.subs = []
        self.tmpl = []
        self._cv = ''

    def peek(self, n=1):
        return self.s[self.p:self.p + n]

    def eat(self, t):
        if self.s.startswith(t, self.p):
            self.p += len(t)
            return True
        return False

    def number(self):
        st = self.p
        while self.p < len(self.s) and self.s[self.p].isdigit():
            self.p += 1
        if st == self.p:
            raise ValueError('number')
        return int(self.s[st:self.p])

    def source_name(self):
        n = self.number()
        r = self.s[self.p:self.p + n]
        if len(r) != n:
            raise ValueError('source_name')
        self.p += n
        if r.startswith('_GLOBAL__N'):
            r = '(anonymous namespace)'
        return r

    def seq_id(self):
        if self.eat('_'):
            return 0
        v = 0
        while self.peek() != '_':
            c = self.s[self.p]
            v = v * 36 + (int(c) if c.isdigit() else ord(c) - 55)
            self.p += 1
        self.p += 1
        return v + 1

    def substitution(self):
        two = self.peek(2)
        if two in self.SUBST:
            self.p += 2
            return self.SUBST[two]
        self.p += 1          # 'S'
        i = self.seq_id()
        if i >= len(self.subs):
            raise ValueError('subst')
        return self.subs[i]

    def unqualified(self, scope=''):
        c = self.peek()
        if c.isdigit():
            return self.source_name()
        base = re.sub(r'<.*>$', '', scope.rsplit('::', 1)[-1]) if scope else '?'
        if c == 'C' and self.peek(2) in ('C1', 'C2', 'C3'):
            self.p += 2
            return base
        if c == 'D' and self.peek(2) in ('D0', 'D1', 'D2'):
            self.p += 2
            return '~' + base
        two = self.peek(2)
        if two == 'cv':
            self.p += 2
            return 'operator ' + self.type()
        if two in self.OPS:
            self.p += 2
            return 'operator' + self.OPS[two]
        if c == 'L':
            self.p += 1
            return self.unqualified(scope)
        raise ValueError('unqualified')

    def template_args(self):
        self.eat('I')
        args = []
        while not self.eat('E'):
            if self.peek() == 'L':
                self.p += 1
                if self.eat('_Z'):
                    args.append(self.encoding())
                    self.eat('E')
                    continue
                t = self.type()
                st = self.p
                while self.s[self.p] != 'E':
                    self.p += 1
                v = self.s[st:self.p].replace('n', '-')
                self.p += 1
                args.append(('true' if v == '1' else 'false') if t == 'bool' else v)
            elif self.peek() == 'X':
                self.p += 1
                depth, st = 1, self.p
                while depth:
                    if self.s[self.p] == 'E':
                        depth -= 1
                    self.p += 1
                args.append(f'expr({self.s[st:self.p - 1]})')
            elif self.peek() == 'J':
                self.p += 1
                inner = []
                while not self.eat('E'):
                    inner.append(self.type())
                args.append(', '.join(inner))
            else:
                args.append(self.type())
        self.tmpl = args
        return '<' + ', '.join(args) + ('> ' if args and args[-1].endswith('>') else '>')

    def nested(self):
        self.eat('N')
        cv = ''
        while self.peek() in ('r', 'V', 'K'):
            cv += {'r': ' restrict', 'V': ' volatile', 'K': ' const'}[self.s[self.p]]
            self.p += 1
        cur = ''
        while not self.eat('E'):
            if self.peek() == 'S':
                cur = self.substitution()
                continue
            if self.peek() == 'I':
                cur = cur + self.template_args()
                if self.peek() != 'E':
                    self.subs.append(cur)
                continue
            if self.peek() == 'T':
                cur = self.template_param()
                self.subs.append(cur)
                continue
            u = self.unqualified(cur)
            cur = f'{cur}::{u}' if cur else u
            if self.peek() != 'E':
                self.subs.append(cur)
        self._cv = cv
        return cur

    def template_param(self):
        self.p += 1
        i = self.seq_id()
        return self.tmpl[i] if i < len(self.tmpl) else f'T{i}'

    def name(self):
        c = self.peek()
        if c == 'N':
            n = self.nested()
        elif c == 'Z':
            self.p += 1
            enc = self.encoding()
            self.eat('E')
            if self.eat('s'):
                return enc + '::string literal'
            return enc + '::' + self.name()
        elif c == 'S' and self.peek(2) != 'St':
            n = self.substitution()
        else:
            std = self.eat('St')
            n = self.unqualified()
            if std:
                n = 'std::' + n
            if self.peek() == 'I':
                self.subs.append(n)
        if self.peek() == 'I':
            n = n + self.template_args()
            self.subs.append(n)
        return n

    def type(self):
        c = self.peek()
        if c in self.BUILTIN:
            self.p += 1
            return self.BUILTIN[c]
        if c in 'PRO':
            self.p += 1
            r = self.type() + {'P': '*', 'R': '&', 'O': '&&'}[c]
            self.subs.append(r)
            return r
        if c in 'KVr':
            self.p += 1
            r = self.type() + {'K': ' const', 'V': ' volatile', 'r': ' restrict'}[c]
            self.subs.append(r)
            return r
        if c == 'F':
            self.p += 1
            self.eat('Y')
            ret = self.type()
            args = []
            while not self.eat('E'):
                args.append(self.type())
            r = f'{ret} ({", ".join(a for a in args if a != "void")})'
            self.subs.append(r)
            return r
        if c == 'A':
            self.p += 1
            dim = self.number() if self.peek().isdigit() else ''
            self.eat('_')
            r = f'{self.type()}[{dim}]'
            self.subs.append(r)
            return r
        if c == 'M':
            self.p += 1
            cls = self.type()
            mem = self.type()
            r = f'{mem} {cls}::*'
            self.subs.append(r)
            return r
        if c == 'T':
            t = self.template_param()
            self.subs.append(t)
            if self.peek() == 'I':
                t = t + self.template_args()
                self.subs.append(t)
            return t
        if c == 'D':
            two = self.peek(2)
            self.p += 2
            return {'Dn': 'decltype(nullptr)', 'Di': 'char32_t', 'Ds': 'char16_t', 'Da': 'auto',
                    'Dh': 'half', 'Df': 'decimal32'}.get(two, two)
        if c == 'u':
            self.p += 1
            return self.source_name()
        if c == 'S':
            if self.peek(2) == 'St':
                n = self.name()
                self.subs.append(n)
                return n
            n = self.substitution()
            if self.peek() == 'I':
                n = n + self.template_args()
                self.subs.append(n)
            return n
        n = self.name()
        if not (self.subs and self.subs[-1] == n):
            self.subs.append(n)
        return n

    def encoding(self):
        n = self.name()
        cv = self._cv
        if self.p >= len(self.s) or self.peek() in ('E', '.'):
            return n
        if self.tmpl and n.endswith('>') and not n.endswith('operator>'):
            self.type()      # return type of a template function
        args = []
        while self.p < len(self.s) and self.peek() not in ('E', '.'):
            args.append(self.type())
        if args == ['void']:
            args = []
        return f'{n}({", ".join(args)}){cv}'


def demangle(sym):
    """Demangle an Itanium symbol ('__Z...' or '_Z...') or a bare RTTI type string ('N3foo3barE').
    Returns None when the input is not understood."""
    if not sym:
        return None
    s = sym[1:] if sym.startswith('__Z') else sym
    special = {'_ZTV': 'vtable for ', '_ZTI': 'typeinfo for ', '_ZTS': 'typeinfo name for ', '_ZTT': 'VTT for ',
               '_ZThn': 'non-virtual thunk to ', '_ZTv': 'virtual thunk to ', '_ZGV': 'guard variable for '}
    try:
        if s.startswith('_Z'):
            for k, v in special.items():
                if s.startswith(k):
                    if k == '_ZThn':
                        d = _Demangler(s[5:])
                        d.number()
                        d.eat('_')
                        return v + d.encoding()
                    if k in ('_ZTV', '_ZTI', '_ZTS', '_ZTT'):
                        return v + _Demangler(s[4:]).type()
                    if k == '_ZGV':
                        return v + _Demangler(s[4:]).name()
            return _Demangler(s[2:]).encoding()
        d = _Demangler(s)
        r = d.type()
        return r if d.p == len(s) else None
    except (ValueError, IndexError, KeyError, RecursionError):
        return None


TYPEINFO_VTABLES = {
    '__ZTVN10__cxxabiv117__class_type_infoE': 'class',
    '__ZTVN10__cxxabiv120__si_class_type_infoE': 'si_class',
    '__ZTVN10__cxxabiv121__vmi_class_type_infoE': 'vmi_class',
    '__ZTVN10__cxxabiv119__pointer_type_infoE': 'pointer',
    '__ZTVN10__cxxabiv129__pointer_to_member_type_infoE': 'pointer_to_member',
    '__ZTVN10__cxxabiv116__enum_type_infoE': 'enum',
    '__ZTVN10__cxxabiv120__function_type_infoE': 'function',
    '__ZTVN10__cxxabiv117__array_type_infoE': 'array',
    '__ZTVN10__cxxabiv123__fundamental_type_infoE': 'fundamental',
}


class CxxRTTI:
    """Find Itanium typeinfo objects (via binds to the __cxxabiv1 typeinfo vtables, addend 8 on 32-bit)
    and the vtables whose typeinfo slot points at them."""

    def __init__(self, m: MachO):
        self.m = m
        ps = m.ptrsize
        self.typeinfos = {}
        binds = m.bind_map()
        for addr, b in binds.items():
            kind = TYPEINFO_VTABLES.get(b['symbol'])
            if not kind or b['kind'] == 'lazy_bind':
                continue
            name_ptr = m.ptr(addr + ps)
            raw = m.cstr(name_ptr) if name_ptr else None
            ti = {'address': addr, 'kind': kind, 'name_ptr': name_ptr, 'mangled': raw,
                  'name': demangle(raw) if raw else None, 'bases': [], 'vtable_addend': b['addend']}
            slots = []
            if kind == 'si_class':
                slots = [addr + 2 * ps]
                ti['bases'].append({'typeinfo': m.ptr(addr + 2 * ps), 'offset': 0, 'public': True,
                                    'virtual': False})
            elif kind == 'vmi_class':
                flags, count = m.word(addr + 2 * ps), m.word(addr + 2 * ps + 4)
                ti['vmi_flags'] = flags
                for i in range(min(count or 0, 64)):
                    o = addr + 2 * ps + 8 + i * 2 * ps
                    of = m.word(o + ps)
                    of = of - (1 << 32) if of & 0x80000000 else of
                    slots.append(o)
                    ti['bases'].append({'typeinfo': m.ptr(o), 'offset': of >> 8, 'virtual': bool(of & 1),
                                        'public': bool(of & 2)})
            elif kind == 'pointer':
                ti['pointee'] = m.ptr(addr + 3 * ps)
            ti['_slots'] = slots
            self.typeinfos[addr] = ti
        for ti in self.typeinfos.values():
            for base, slot in zip(ti['bases'], ti.pop('_slots')):
                tb = base['typeinfo']
                if tb in self.typeinfos:
                    base['name'] = self.typeinfos[tb]['name'] or self.typeinfos[tb]['mangled']
                elif slot in binds:
                    sym = binds[slot]['symbol']
                    base['name'] = demangle(sym) or sym
                    base['external_symbol'] = sym
                else:
                    base['name'] = None
        self.vtables = self._find_vtables()

    def _find_vtables(self):
        m, ps = self.m, self.m.ptrsize
        text = [s for s in m.sections if s.flags & 0x80000400 and s.segname == '__TEXT']
        binds = m.bind_map()

        def is_code(p):
            return any(s.addr <= (p & ~1) < s.end for s in text)

        out = []
        for s in m.sections:
            if not s.segname.startswith('__DATA') or s.type in (1, 6, 7, 0xC, 0x10):
                continue
            if s.sectname.startswith('__objc') or s.sectname == '__cfstring':
                continue
            for a in range(s.addr + ps, s.end - ps + 1, ps):
                tp = m.ptr(a)
                if tp not in self.typeinfos:
                    continue
                if a in self.typeinfos or (a - ps) in self.typeinfos:   # inside a typeinfo object
                    continue
                ott = m.ptr(a - ps)
                ott = ott - (1 << 32) if ott & 0x80000000 else ott
                if ott > 0 or ott < -0x10000 or (a - ps) in binds:
                    continue
                fns = []
                q = a + ps
                while q < s.end:
                    if q in self.typeinfos:          # a typeinfo object directly follows the vtable
                        break
                    if q in binds:
                        sym = binds[q]['symbol']
                        if sym in ('___cxa_pure_virtual', '___cxa_deleted_virtual') or (
                                sym.startswith('__Z') and not sym.startswith(('__ZTV', '__ZTI', '__ZTS'))):
                            fns.append({'slot': len(fns), 'address': q, 'target': None, 'symbol': sym})
                            q += ps
                            continue
                        break
                    v = m.ptr(q)
                    if not is_code(v) or v in self.typeinfos:
                        break
                    fns.append({'slot': len(fns), 'address': q, 'target': v})
                    q += ps
                out.append({'address': a - ps, 'address_point': a + ps, 'offset_to_top': ott,
                            'typeinfo': tp, 'class': self.typeinfos[tp]['name'] or self.typeinfos[tp]['mangled'],
                            'section': s.fullname, 'functions': fns})
        return out


# --------------------------------------------------------------------------- CLI

def main(argv):
    import argparse
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('binary')
    ap.add_argument('--loadcmds', action='store_true')
    ap.add_argument('--imports', action='store_true')
    ap.add_argument('--objc', action='store_true')
    ap.add_argument('--json')
    a = ap.parse_args(argv)
    m = MachO.open(a.binary)
    h = m.header_dict()
    print(f"{m.name}: {h['arch']} {h['filetype']} flags={'|'.join(h['flag_names'])} ncmds={h['ncmds']}")
    for s in m.segments:
        print(f'  {s.name:16} vm {s.vmaddr:#010x}+{s.vmsize:#x} file {s.fileoff:#x}+{s.filesize:#x} '
              f'{Segment.prot(s.initprot)}/{Segment.prot(s.maxprot)}')
        for c in s.sections:
            print(f'      {c.sectname:20} {c.addr:#010x}+{c.size:#08x} off {c.offset:#08x} {c.type_name}')
    if a.loadcmds:
        for lc in m.load_commands:
            extra = {k: v for k, v in lc.items() if k not in ('index', 'cmd', 'name', 'offset', 'size')}
            print(f"  [{lc['index']:2}] {lc['name']:24} @{lc['offset']:#06x} size {lc['size']:4} {extra}")
    if a.imports:
        for b in m.all_binds():
            print(f"  {b['kind']:9} {b['address']:#010x} {dylib_short(b['library']):28} {b['symbol']}"
                  f"{' +%d' % b['addend'] if b['addend'] else ''}")
    if a.objc:
        oc = ObjC(m)
        for c in oc.classes:
            print(f"  @interface {c['name']} : {c['superclass']}  ({len(c['instance_methods'])}- "
                  f"{len(c['class_methods'])}+ {len(c['ivars'])} ivars)")
    if a.json:
        with open(a.json, 'w') as f:
            json.dump(m.summary(), f, indent=1)


if __name__ == '__main__':
    main(sys.argv[1:])
