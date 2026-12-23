"""Dump imported symbols grouped by dylib (from dyld bind / weak / lazy-bind opcodes,
cross-checked with the undefined symbols in LC_SYMTAB), plus exports and indirect stubs.

Export addresses use the image's __TEXT vmaddr (e.g. 0x1000 for non-PIE images). Weak-bind records
have no dylib ordinal and are listed under <self> (e.g. GCC's coalesced C++
weak definitions: 795 symbols, 790 defined inside the image, 5 resolved from libstdc++:
operator new/new[]/delete/delete[] and the std::basic_streambuf<char> vtable).

Usage: python imports.py [binary] [outdir]
Writes <outdir>/imports.txt (default outdir = ../re)
"""
import os
import sys
from collections import defaultdict
from machoparse import MachO, DEFAULT_BIN

HERE = os.path.dirname(os.path.abspath(__file__))


def main():
    path = sys.argv[1] if len(sys.argv) > 1 else DEFAULT_BIN
    outdir = sys.argv[2] if len(sys.argv) > 2 else os.path.join(HERE, '..', 're')
    os.makedirs(outdir, exist_ok=True)
    m = MachO(path)
    binds = m.binds()
    by_lib = defaultdict(lambda: defaultdict(list))
    for addr, sym, ordn, typ, addend, flags, kind in binds:
        by_lib[m.dylib_name(ordn)][sym].append((addr, kind, addend))

    # undefined symbols from nlist (N_UNDF|N_EXT); library ordinal in high byte of n_desc
    undef = {}
    for i, name, ntype, nsect, ndesc, nval in m.symbols():
        if (ntype & 0x0e) == 0 and (ntype & 1):
            undef[name] = (ndesc >> 8) & 0xff
    bound = {sym for lib in by_lib.values() for sym in lib}
    stubs = m.indirect_symbols()

    lines = []
    lines.append('# imports of %s' % os.path.basename(path))
    lines.append('# bind records: %d (bind=%d weak=%d lazy=%d); distinct symbols: %d; undefined nlist symbols: %d' % (
        len(binds), sum(b[6] == 'bind' for b in binds), sum(b[6] == 'weak' for b in binds),
        sum(b[6] == 'lazy' for b in binds), len(bound), len(undef)))
    missing = sorted(set(undef) - bound)
    lines.append('# undefined in nlist but never bound: %d %s' % (len(missing), ' '.join(missing[:50])))
    lines.append('')
    for lib in sorted(by_lib, key=lambda l: l.lower()):
        syms = by_lib[lib]
        lines.append('== %s  (%d symbols)' % (lib, len(syms)))
        for sym in sorted(syms):
            recs = syms[sym]
            kinds = ','.join(sorted({r[1] for r in recs}))
            addrs = ' '.join('%08x%s' % (r[0], ('+%d' % r[2]) if r[2] else '') for r in recs[:6])
            more = ' (+%d more)' % (len(recs) - 6) if len(recs) > 6 else ''
            lines.append('  %-60s %-10s %s%s' % (sym, kinds, addrs, more))
        lines.append('')

    lines.append('== exports (export trie; address = __TEXT vmaddr + offset)')
    for name, flags, addr in m.exports():
        lines.append('  %08x %x %s' % (addr + m.text_vmaddr, flags, name))
    lines.append('')
    lines.append('== indirect symbol table (stub / pointer slots)')
    for a in sorted(stubs):
        lines.append('  %08x %-16s %s' % (a, stubs[a][1], stubs[a][0]))
    open(os.path.join(outdir, 'imports.txt'), 'w', encoding='utf-8').write('\n'.join(lines) + '\n')
    print('wrote', os.path.join(outdir, 'imports.txt'), len(lines), 'lines')
    for lib in sorted(by_lib, key=lambda l: l.lower()):
        print('%5d  %s' % (len(by_lib[lib]), lib))


if __name__ == '__main__':
    main()
