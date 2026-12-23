#!/usr/bin/env python3
"""Generate the import table and the HLE class tables of the Vita loader
from re/imports.txt and src/**/*.def.

Every symbol the game imports (../re/imports.txt) gets an entry:

  functions  an ARM stub that loads its adapter into r12 and jumps to
             import_entry (src/abi.S); the adapter reads the guest's word list
             and calls the host implementation named in a .def file, or logs
             the import as missing and returns 0 when there is none;
  data       a host object: the block described in a .def file (size and
             initial words), the address of a host symbol (X lines), or a
             zeroed 64-byte block. The Objective-C runtime resolves the class
             symbols (_OBJC_CLASS_$_...) itself, before this table.

HLE classes and methods (C and M lines) become hle_classes[] and
hle_methods[]; a method's IMP is a stub like an import's, whose adapter
unpacks (self, _cmd, arguments) from the word list.

.def syntax (one per line, '#' starts a comment; several files are merged):

  F <name> <ret> <args> <host> [nolock]
                                     imported function; <args> is one letter
                                     per argument ('-' for none, '.' as the
                                     last letter for variadic: the host gets a
                                     const uint32_t * at the remaining words).
                                     nolock: the stub goes to
                                     import_entry_nolock (src/abi.S), which
                                     runs the adapter without the HLE lock:
                                     for pure functions and thread-safe ones
  D <name> <bytes> [words...]        imported data block; words are hex or
                                     decimal integers, or f:<float>
  X <name> <host-symbol>             imported data: the address of a host object
  C <class> <superclass|-> [protocol,...]
                                     HLE class (instance size: the superclass's,
                                     4 for a root; HLE state lives in the object
                                     header, objc.h)
  M <class> <+|-><selector> <ret> <args> <host> [nolock]
                                     HLE method; the host function gets
                                     (id self, SEL _cmd, arguments...). The class
                                     may also be one the image defines. nolock
                                     as for F lines (a method that blocks, such
                                     as -[NSRecursiveLock lock])
  I <function>                       void function(void) the runtime calls once,
                                     after the HLE classes exist and before the
                                     image is loaded (constants such as
                                     NSGenericException, bound with X lines)

Type letters: v void, i int32, I uint32, c int8 (BOOL), C uint8, s int16,
S uint16, p pointer, L size_t, @ id, : SEL, K Class, q int64, Q uint64,
f float, d double; structs by value: P CGPoint, Z CGSize, R CGRect,
N NSRange, T CGAffineTransform, E UIEdgeInsets. A struct result goes through
the hidden pointer in the first word (objc_msgSend_stret for methods).

usage: gen_imports.py imports.txt out.c out.S file.def...
"""
import re
import struct
import sys

# int/unsigned rather than int32_t: newlib's int32_t is `long` on ARM, which
# would not match the int prototypes of the host functions (both are 32-bit)
T32 = {'i': 'int', 'I': 'unsigned int', 'c': 'signed char', 'C': 'unsigned char', 's': 'short', 'S': 'unsigned short',
       'p': 'void *', 'L': 'size_t', '@': 'id', ':': 'SEL', 'K': 'Class'}
T64 = {'q': 'int64_t', 'Q': 'uint64_t'}
STRUCTS = {'P': ('CGPoint', 2, '{CGPoint=ff}'), 'Z': ('CGSize', 2, '{CGSize=ff}'),
           'R': ('CGRect', 4, '{CGRect={CGPoint=ff}{CGSize=ff}}'), 'N': ('NSRange', 2, '{_NSRange=II}'),
           'T': ('CGAffineTransform', 6, '{CGAffineTransform=ffffff}'),
           'E': ('UIEdgeInsets', 4, '{UIEdgeInsets=ffff}')}
CTYPE = dict(T32, **T64, f='float', d='double', v='void', **{k: v[0] for k, v in STRUCTS.items()})
ENCODING = {'v': 'v', 'i': 'i', 'I': 'I', 'c': 'c', 'C': 'C', 's': 's', 'S': 'S', 'p': '^v', 'L': 'L',
            '@': '@', ':': ':', 'K': '#', 'q': 'q', 'Q': 'Q', 'f': 'f', 'd': 'd',
            **{k: v[2] for k, v in STRUCTS.items()}}

# bound (non-lazy) imports that are functions, not data
BOUND_FUNCS = re.compile(r'^(__Znwm|__Znam|__ZdlPv|__ZdaPv|___cxa_\w+|___gxx_personality_\w+|___objc_personality_\w+)$')


def parse_imports(path):
    """[(name, lib, kind)] in file order."""
    out, lib = [], None
    for line in open(path, encoding='utf-8'):
        if line.startswith('== '):
            lib = line[3:].split('  (')[0].strip()
            if lib.startswith('exports') or lib.startswith('indirect'):
                lib = None
            continue
        m = re.match(r'^  (_\S+)\s+(\S+)\s', line)
        if lib and m:
            out.append((m.group(1), lib, m.group(2)))
    return out


def check_letters(ret, args):
    if len(ret) != 1:
        raise ValueError('the result must be one letter')
    for ch in ret + args.rstrip('.'):
        if ch not in CTYPE:
            raise ValueError(f'unknown type letter {ch!r}')
    if '.' in args[:-1]:
        raise ValueError("'.' must be the last argument letter")


class Defs:
    def __init__(self):
        self.funcs, self.data, self.aliases = {}, {}, {}
        self.nolock = set()    # names of the F lines with the nolock flag
        self.classes = []      # (name, super or None, [protocols], where)
        self.methods = []      # (class, meta, selector, ret, args, host, where)
        self.inits = []        # function names
        self.where = {}

    def parse(self, path):
        for n, raw in enumerate(open(path, encoding='utf-8'), 1):
            line = raw.split('#', 1)[0].strip()
            if not line:
                continue
            f = line.split()
            where = f'{path}:{n}'
            try:
                if f[0] in ('F', 'D', 'X') and f[1] in self.where:
                    raise ValueError(f'{f[1]} is already defined at {self.where[f[1]]}')
                if f[0] == 'F':
                    _, name, ret, args, host, *flags = f
                    if flags not in ([], ['nolock']):
                        raise ValueError(f'unknown flags {flags}')
                    args = '' if args == '-' else args
                    check_letters(ret, args)
                    self.funcs[name] = (ret, args, host)
                    if flags:
                        self.nolock.add(name)
                    self.where[name] = where
                elif f[0] == 'D':
                    words = []
                    for w in f[3:]:
                        words.append(struct.unpack('<I', struct.pack('<f', float(w[2:])))[0] if w.startswith('f:') else int(w, 0))
                    self.data[f[1]] = (int(f[2], 0), words)
                    self.where[f[1]] = where
                elif f[0] == 'X':
                    _, name, sym = f
                    self.aliases[name] = sym
                    self.where[name] = where
                elif f[0] == 'C':
                    name, sup = f[1], f[2]
                    protos = f[3].split(',') if len(f) > 3 else []
                    if any(c[0] == name for c in self.classes):
                        raise ValueError(f'class {name} is already defined')
                    self.classes.append((name, None if sup == '-' else sup, protos, where))
                elif f[0] == 'I':
                    _, fn = f
                    if fn in self.inits:
                        raise ValueError(f'init function {fn} is listed twice')
                    self.inits.append(fn)
                elif f[0] == 'M':
                    _, cls, sel, ret, args, host, *flags = f
                    if flags not in ([], ['nolock']):
                        raise ValueError(f'unknown flags {flags}')
                    if sel[0] not in '+-' or len(sel) < 2:
                        raise ValueError("the selector must start with '+' or '-'")
                    args = '' if args == '-' else args
                    check_letters(ret, args)
                    key = (cls, sel)
                    if key in self.where:
                        raise ValueError(f'{sel[0]}[{cls} {sel[1:]}] is already defined at {self.where[key]}')
                    self.where[key] = where
                    self.methods.append((cls, sel[0] == '+', sel[1:], ret, args, host, where, bool(flags)))
                else:
                    raise ValueError('unknown line kind ' + f[0])
            except (ValueError, IndexError) as e:
                sys.exit(f'{where}: {e}: {raw.rstrip()}')


def arg_exprs(args, k):
    """C expressions of the host arguments, read from the word list w from word k on."""
    exprs = []
    for ch in args:
        if ch == '.':
            exprs.append(f'w + {k}')
            break
        if ch in T64:
            exprs.append(f'({T64[ch]})U64({k})')
            k += 2
        elif ch == 'd':
            exprs.append(f'u2d(U64({k}))')
            k += 2
        elif ch == 'f':
            exprs.append(f'u2f(w[{k}])')
            k += 1
        elif ch == 'p':
            exprs.append(f'(void *)(uintptr_t)w[{k}]')
            k += 1
        elif ch in STRUCTS:
            name, n, _ = STRUCTS[ch]
            exprs.append(f'*(const {name} *)(w + {k})')
            k += n
        else:
            exprs.append(f'({T32[ch]})w[{k}]')
            k += 1
    return exprs


def proto_args(args):
    return ', '.join('const uint32_t *va' if ch == '.' else CTYPE[ch] for ch in args) or 'void'


def adapter_body(ret, args, host):
    """Body of an adapter (with a struct result the arguments start at word 1)."""
    if ret in STRUCTS:
        call = f'{host}({", ".join(arg_exprs(args, 1))})'
        return f'{STRUCTS[ret][0]} r = {call}; memcpy((void *)(uintptr_t)w[0], &r, sizeof(r)); return w[0];'
    call = f'{host}({", ".join(arg_exprs(args, 0))})'
    body = {'v': f'{call}; return 0;', 'f': f'return f2u({call});', 'd': f'return d2u({call});',
            'p': f'return (uint32_t)(uintptr_t){call};'}.get(ret)
    if body is None:
        body = f'return (uint64_t){call};' if ret in T64 else f'return (uint32_t)({call});'
    return body


def stub(s, name, adapter, entry='import_entry'):
    s += [f'\t.global {name}', f'\t.type {name}, %function', f'{name}:',
          '\tldr\tr12, 1f', f'\tb\t{entry}', f'1:\t.word\t{adapter}']


def main():
    imports_txt, out_c, out_s = sys.argv[1:4]
    imports = parse_imports(imports_txt)
    d = Defs()
    for path in sys.argv[4:]:
        d.parse(path)
    funcs, data, aliases = d.funcs, d.data, d.aliases
    # The generic iOS HLE modules define more symbols than
    # this game imports: those definitions are skipped (the C code stays).
    names = {n for n, _, _ in imports}
    unused = [n for n in list(funcs) + list(data) + list(aliases) if n not in names]
    for n in unused:
        funcs.pop(n, None)
        data.pop(n, None)
        aliases.pop(n, None)

    c = ['/* generated by tools/gen_imports.py from ../re/imports.txt and the .def files; do not edit */',
         '#include <math.h>', '#include <stdint.h>', '#include <stdio.h>', '#include <stdlib.h>', '#include <string.h>',
         '#include "imports.h"', '#include "hle_types.h"', '',
         '#define U64(k) (((uint64_t)w[(k) + 1] << 32) | w[(k)])',
         'static inline float u2f(uint32_t u) { union { uint32_t u; float f; } c = { .u = u }; return c.f; }',
         'static inline double u2d(uint64_t u) { union { uint64_t u; double d; } c = { .u = u }; return c.d; }',
         'static inline uint32_t f2u(float f) { union { float f; uint32_t u; } c = { .f = f }; return c.u; }',
         'static inline uint64_t d2u(double d) { union { double d; uint64_t u; } c = { .d = d }; return c.u; }', '']
    s = ['/* generated by tools/gen_imports.py; do not edit */', '\t.syntax unified', '\t.arm', '\t.text', '\t.align 2']

    # prototypes of our own host functions (the standard ones come from the headers)
    protos = {}
    for name, (ret, args, host) in sorted(funcs.items()):
        if host.startswith(('ios_', 'hle_')):
            protos[host] = f'{CTYPE[ret]} {host}({proto_args(args)});'
    for cls, meta, sel, ret, args, host, where, _nolock in d.methods:
        p = f'{CTYPE[ret]} {host}({proto_args("@:" + args)});'
        if protos.get(host, p) != p:
            sys.exit(f'{where}: {host} is used with two different signatures')
        protos[host] = p
    c += sorted(protos.values())
    c += [f'void {fn}(void);' for fn in d.inits]
    for name, sym in sorted(aliases.items()):
        c.append(f'extern char {sym}[];')
    c.append('')

    table, stubs, nimpl, ndata = [], [], 0, 0
    for i, (name, lib, kind) in enumerate(imports):
        is_func = name in funcs or (name not in data and name not in aliases
                                    and ('lazy' in kind or BOUND_FUNCS.match(name)))
        if is_func:
            adapter = f'imp_a{i}'
            if name in funcs:
                nimpl += 1
                ret, args, host = funcs[name]
                c.append(f'uint64_t {adapter}(const uint32_t *w, uint32_t lr) {{ (void)w; (void)lr; '
                         f'if (import_trace_on) import_trace(0, {i}, w, lr); {adapter_body(ret, args, host)} }}')
            else:
                c.append(f'uint64_t {adapter}(const uint32_t *w, uint32_t lr) {{ return import_missing({i}, w, lr); }}')
            stubs.append(f'imp_s{i}')
            stub(s, f'imp_s{i}', adapter, 'import_entry_nolock' if name in d.nolock else 'import_entry')
            flags = 'IMPORT_FUNC' + (' | IMPORT_IMPLEMENTED' if name in funcs else '')
            table.append(f'\t{{ "{name}", (uintptr_t)imp_s{i}, {flags} }},')
        else:
            ndata += 1
            if name in aliases:
                table.append(f'\t{{ "{name}", (uintptr_t){aliases[name]}, IMPORT_DATA | IMPORT_IMPLEMENTED }},')
                continue
            size, words = data.get(name, (64, []))
            init = ', '.join(f'0x{w & 0xffffffff:08x}' for w in words) or '0'
            c.append(f'static uint32_t imp_d{i}[{max((size + 3) // 4, 1)}] __attribute__((aligned(8))) = {{ {init} }};')
            flags = 'IMPORT_DATA' + (' | IMPORT_IMPLEMENTED' if name in data else '')
            table.append(f'\t{{ "{name}", (uintptr_t)imp_d{i}, {flags} }},')

    # HLE methods: adapters get (self, _cmd, args...) or (result, self, _cmd, args...)
    mtable = []
    for j, (cls, meta, sel, ret, args, host, where, nolock) in enumerate(d.methods):
        adapter = f'mth_a{j}'
        c.append(f'uint64_t {adapter}(const uint32_t *w, uint32_t lr) {{ (void)lr; '
                 f'if (import_trace_on) import_trace(1, {j}, w, lr); {adapter_body(ret, "@:" + args, host)} }}')
        stubs.append(f'mth_s{j}')
        stub(s, f'mth_s{j}', adapter, 'import_entry_nolock' if nolock else 'import_entry')
        types = ENCODING[ret] + '@:' + ''.join(ENCODING[ch] for ch in args.rstrip('.'))
        size = STRUCTS[ret][1] * 4 if ret in STRUCTS else 0
        mtable.append(f'\t{{ "{cls}", "{sel}", {int(meta)}, (uintptr_t)mth_s{j}, "{types}", {size} }},')

    ctable = []
    for name, sup, protos_, where in d.classes:
        sup_s = f'"{sup}"' if sup else 'NULL'
        ctable.append(f'\t{{ "{name}", {sup_s}, "{",".join(protos_)}" }},')

    c.append('')
    c += [f'void {n}(void);' for n in stubs]
    c += ['', 'const import_def import_table[] = {'] + table + ['};', f'const int import_count = {len(imports)};',
          'const char *const import_libs[] = {'] + [f'\t"{lib}",' for _, lib, _ in imports] + ['};', '']
    c += ['const hle_class_def hle_classes[] = {'] + ctable + ['\t{ NULL, NULL, NULL }', '};',
          f'const int hle_class_count = {len(ctable)};', '']
    c += ['const hle_method_def hle_methods[] = {'] + mtable + ['\t{ NULL, NULL, 0, 0, NULL, 0 }', '};',
          f'const int hle_method_count = {len(mtable)};', '']
    c += ['const hle_init_fn hle_inits[] = {'] + [f'	{fn},' for fn in d.inits] + ['	NULL', '};',
          f'const int hle_init_count = {len(d.inits)};']
    c.append(f'/* {len(imports)} imports: {nimpl} functions implemented, {ndata} data; '
             f'{len(ctable)} HLE classes, {len(mtable)} HLE methods */')

    open(out_c, 'w', encoding='utf-8', newline='\n').write('\n'.join(c) + '\n')
    open(out_s, 'w', encoding='utf-8', newline='\n').write('\n'.join(s) + '\n')
    print(f'gen_imports: {len(imports)} imports ({nimpl} functions implemented, {ndata} data), '
          f'{len(ctable)} HLE classes, {len(mtable)} HLE methods; {len(unused)} definitions not imported by the game')


if __name__ == '__main__':
    main()
