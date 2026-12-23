/*
 * Mach-O loader for 32-bit ARM iOS executables on PS Vita via kubridge.
 */
#include <psp2/kernel/sysmem.h>
#include <kubridge.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fs/vfs.h"
#include "imports.h"
#include "log.h"
#include "macho.h"

#define SCE_KERNEL_MEMBLOCK_TYPE_USER_RX 0x0C20D050
#define ALIGN(x, a) (((x) + ((a) - 1)) & ~((a) - 1))

enum {
	LC_SEGMENT = 0x1, LC_SYMTAB = 0x2, LC_UNIXTHREAD = 0x5, LC_DYSYMTAB = 0xb, LC_UUID = 0x1b, LC_FUNCTION_STARTS = 0x26,
	LC_DYLD_INFO = 0x22, LC_DYLD_INFO_ONLY = 0x80000022, LC_MAIN = 0x80000028,
};
enum { MH_PIE = 0x200000 };

/* the build the relocation table and the patches were made for (simpsons3_iphone_en 1.1.43) */
static const uint8_t expected_uuid[16] = {
	0x0b, 0x72, 0x13, 0x03, 0x7f, 0x71, 0xdf, 0x5f, 0x29, 0x76, 0xaa, 0x4f, 0x2b, 0x0e, 0x42, 0xcf,
};

/* re/relocs.bin (tools/reloc_scan.py): "RLC2", u32 link base, u32 slide, the
 * numbers of word, ARM movt and Thumb movt sites, then each list as ULEB128
 * deltas of ascending link addresses */
extern const unsigned char reloc_table[];
extern const unsigned int reloc_table_size;
enum { VM_PROT_EXECUTE = 4 };
enum { N_STAB = 0xe0, N_TYPE = 0x0e, N_SECT = 0x0e, N_ARM_THUMB_DEF = 0x0008 };

typedef struct {
	char name[17];
	uint32_t vmaddr, vmsize, fileoff, filesize, initprot;
	uint32_t sect_off, nsects;   /* section headers in the file */
	uint8_t *mem;                /* where its bytes are prepared (heap copy for __TEXT) */
	SceUID block;
} segment;

typedef struct { const char *name; uint32_t offset; } export_entry;
typedef struct { uint32_t addr; const char *name; } sym_entry;

macho_image g_image;

static uint8_t *file;                /* the load commands, then __LINKEDIT at its file offset */
static size_t file_size;
static uint8_t *cmds;                /* the load commands (section headers) */
static uint32_t linkedit_off, linkedit_size;
static FILE *image_file;
static segment segs[8];
static int nsegs;
static uint32_t dyld[10];            /* rebase off/size, bind, weak, lazy, export */
static uint32_t symoff, nsyms, stroff, strsize, fstarts_off, fstarts_size;
static uint32_t indsym_off, nindsyms, extrel_off, nextrel;   /* LC_DYSYMTAB (classic binding) */
static int have_dyld_info;
static uint64_t main_entryoff;
static int have_main, have_uuid;
static uint32_t mh_flags, main_sym;  /* main_sym: _main from the symbol table, Thumb bit set */
static uint32_t thread_pc;           /* LC_UNIXTHREAD: crt1's start */
static uint8_t uuid[16];
static export_entry *exports;
static int nexports;
static sym_entry *syms;              /* defined nlist symbols + function starts, by address */
static int nsymsorted;

/* ---- helpers --------------------------------------------------------- */

static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

static uint32_t uleb(const uint8_t **p, const uint8_t *end)
{
	uint64_t v = 0;
	int shift = 0;
	while (*p < end) {
		uint8_t b = *(*p)++;
		if (shift < 64)
			v |= (uint64_t)(b & 0x7f) << shift;
		shift += 7;
		if (!(b & 0x80))
			break;
	}
	return (uint32_t)v;   /* modulo 2^32 */
}

static int32_t sleb(const uint8_t **p, const uint8_t *end)
{
	int64_t v = 0;
	int shift = 0;
	uint8_t b = 0;
	while (*p < end) {
		b = *(*p)++;
		if (shift < 64)
			v |= (int64_t)(b & 0x7f) << shift;
		shift += 7;
		if (!(b & 0x80))
			break;
	}
	if (shift < 64 && (b & 0x40))
		v |= -((int64_t)1 << shift);
	return (int32_t)v;
}

/* Pointer to the prepared bytes of link address `va`, or NULL. */
static uint8_t *at(uint32_t va, uint32_t len)
{
	for (int i = 0; i < nsegs; i++) {
		segment *s = &segs[i];
		if (s->mem && va >= s->vmaddr && va + len <= s->vmaddr + s->vmsize)
			return s->mem + (va - s->vmaddr);
	}
	return NULL;
}

static int export_cmp(const void *a, const void *b)
{
	return strcmp(((const export_entry *)a)->name, ((const export_entry *)b)->name);
}

static int sym_cmp(const void *a, const void *b)
{
	uint32_t x = ((const sym_entry *)a)->addr, y = ((const sym_entry *)b)->addr;
	return x < y ? -1 : x > y;
}

/* ---- export trie ----------------------------------------------------- */

static void trie_walk(const uint8_t *base, const uint8_t *end, const uint8_t *node, char *prefix, int plen, int cap)
{
	if (node < base || node >= end)
		return;
	const uint8_t *p = node;
	uint32_t tsize = uleb(&p, end);
	const uint8_t *children = p + tsize;
	if (tsize) {
		uint32_t flags = uleb(&p, end);
		if (!(flags & 0x08)) {   /* not a re-export */
			uint32_t off = uleb(&p, end);
			if (nexports % 1024 == 0)
				exports = realloc(exports, (nexports + 1024) * sizeof(*exports));
			exports[nexports].name = strdup(prefix);
			exports[nexports].offset = off;
			nexports++;
		}
	}
	if (children >= end)
		return;
	p = children;
	uint8_t count = *p++;
	for (int i = 0; i < count && p < end; i++) {
		const char *edge = (const char *)p;
		size_t elen = strnlen(edge, end - p);
		p += elen + 1;
		uint32_t child = uleb(&p, end);
		if (plen + (int)elen < cap) {
			memcpy(prefix + plen, edge, elen + 1);
			trie_walk(base, end, base + child, prefix, plen + (int)elen, cap);
			prefix[plen] = 0;
		}
	}
}

static uint32_t export_offset(const char *name, int *found)
{
	export_entry key = { name, 0 };
	export_entry *e = nexports ? bsearch(&key, exports, nexports, sizeof(*exports), export_cmp) : NULL;
	*found = e != NULL;
	return e ? e->offset : 0;
}

/* ---- binds ----------------------------------------------------------- */

enum { BIND_KIND_NORMAL, BIND_KIND_LAZY, BIND_KIND_WEAK };

/* dyld's lazy binder: every lazy pointer is bound here at load, so the game
 * never calls it */
static void stub_binder_trap(void)
{
	tlog("!! dyld_stub_binder called: a lazy pointer was not bound at load");
	import_report();
}

static void bind_one(uint32_t va, const char *name, int32_t addend, int ordinal, int kind)
{
	uint8_t *p = at(va, 4);
	if (!p) {
		tlog("macho: bind of %s outside the image (0x%08x)", name, (unsigned)va);
		return;
	}
	uintptr_t value = 0;
	int self = 0;
	if (kind == BIND_KIND_WEAK || ordinal <= 0) {
		int found;
		uint32_t off = export_offset(name, &found);
		if (found) {
			value = segs[1].vmaddr + g_image.slide + off;   /* mach header = start of __TEXT */
			self = 1;
		}
	}
	if (!self)
		value = import_lookup(name);
	if (!value && strcmp(name, "dyld_stub_binder") == 0)
		value = (uintptr_t)stub_binder_trap;
	if (!value) {
		if (kind == BIND_KIND_WEAK)
			return;   /* a weak definition with nothing to override it: keep the image's own */
		g_image.unresolved++;
		tlog("macho: unresolved bind %s (ordinal %d)", name, ordinal);
		return;
	}
	value += addend;
	memcpy(p, &value, 4);
	if (self)
		g_image.self_binds++;
	if (kind == BIND_KIND_LAZY)
		g_image.lazy_binds++;
	else if (kind == BIND_KIND_WEAK)
		g_image.weak_binds++;
	else
		g_image.binds++;
}

static void run_binds(uint32_t off, uint32_t size, int kind)
{
	if (!size)
		return;
	const uint8_t *p = file + off, *end = file + off + size;
	const char *name = "";
	int ordinal = 0;
	int32_t addend = 0;
	uint32_t va = 0;
	while (p < end) {
		uint8_t b = *p++, op = b & 0xf0, imm = b & 0x0f;
		switch (op) {
		case 0x00: /* DONE: ends a record in the lazy stream, the stream otherwise */
			if (kind != BIND_KIND_LAZY)
				return;
			break;
		case 0x10: ordinal = imm; break;
		case 0x20: ordinal = (int)uleb(&p, end); break;
		case 0x30: ordinal = imm ? (int)(int8_t)(0xf0 | imm) : 0; break;
		case 0x40:
			name = (const char *)p;
			p += strnlen(name, end - p) + 1;
			break;
		case 0x50: break;   /* type: always pointer */
		case 0x60: addend = sleb(&p, end); break;
		case 0x70: va = segs[imm].vmaddr + uleb(&p, end); break;
		case 0x80: va += uleb(&p, end); break;
		case 0x90: bind_one(va, name, addend, ordinal, kind); va += 4; break;
		case 0xa0: bind_one(va, name, addend, ordinal, kind); va += 4 + uleb(&p, end); break;
		case 0xb0: bind_one(va, name, addend, ordinal, kind); va += 4 + imm * 4; break;
		case 0xc0: {
			uint32_t count = uleb(&p, end), skip = uleb(&p, end);
			for (uint32_t i = 0; i < count; i++) {
				bind_one(va, name, addend, ordinal, kind);
				va += 4 + skip;
			}
			break;
		}
		default:
			tlog("macho: unknown bind opcode 0x%02x", b);
			return;
		}
	}
}

/* ---- classic binding (no LC_DYLD_INFO) ---------------------------------- */

enum { INDIRECT_SYMBOL_LOCAL = 0x80000000u, INDIRECT_SYMBOL_ABS = 0x40000000u };
enum { S_NON_LAZY_SYMBOL_POINTERS = 6, S_LAZY_SYMBOL_POINTERS = 7 };

/* Bind the word at `va` to nlist symbol `idx` plus `addend`. */
static void classic_bind(uint32_t va, uint32_t idx, int32_t addend, int kind)
{
	if (idx >= nsyms) {
		tlog("macho: bind of symbol %u (of %u) at 0x%08x", (unsigned)idx, (unsigned)nsyms, (unsigned)va);
		return;
	}
	const uint8_t *e = file + symoff + idx * 12;
	uint32_t strx = rd32(e), value = rd32(e + 8);
	uint8_t type = e[4];
	uint16_t desc = (uint16_t)(e[6] | (e[7] << 8));
	const char *name = strx < strsize ? (const char *)file + stroff + strx : "";
	if ((type & N_TYPE) == N_SECT) {   /* defined here: a C++ weak definition (std::min<float>, ...) */
		uint8_t *p = at(va, 4);
		if (!p)
			return;
		uint32_t v = value + (uint32_t)g_image.slide + ((desc & N_ARM_THUMB_DEF) ? 1 : 0) + (uint32_t)addend;
		memcpy(p, &v, 4);
		g_image.self_binds++;
		g_image.binds++;
		return;
	}
	bind_one(va, name, addend, (desc >> 8) & 0xff, kind);
}

static void run_classic_binds(void)
{
	const uint32_t *ind = (const uint32_t *)(file + indsym_off);
	for (int i = 0; i < nsegs; i++) {
		for (uint32_t k = 0; k < segs[i].nsects; k++) {
			const uint8_t *h = cmds + segs[i].sect_off + k * 68;
			uint32_t type = rd32(h + 56) & 0xff;
			if (type != S_NON_LAZY_SYMBOL_POINTERS && type != S_LAZY_SYMBOL_POINTERS)
				continue;
			uint32_t addr = rd32(h + 32), size = rd32(h + 36), first = rd32(h + 60);
			for (uint32_t n = 0; n < size / 4 && first + n < nindsyms; n++) {
				uint32_t idx = ind[first + n];
				if (idx & (INDIRECT_SYMBOL_LOCAL | INDIRECT_SYMBOL_ABS))
					continue;   /* a local address: the relocation table slides it */
				classic_bind(addr + 4 * n, idx, 0, type == S_LAZY_SYMBOL_POINTERS ? BIND_KIND_LAZY : BIND_KIND_NORMAL);
			}
		}
	}
	/* external relocations: r_address from the first segment (__PAGEZERO, 0),
	 * all ARM_RELOC_VANILLA 4-byte words, extern, the word in the file as addend */
	int odd = 0;
	for (uint32_t k = 0; k < nextrel; k++) {
		const uint8_t *r = file + extrel_off + 8 * k;
		uint32_t va = rd32(r), info = rd32(r + 4);
		uint32_t symnum = info & 0xffffff, pcrel = (info >> 24) & 1, length = (info >> 25) & 3;
		uint32_t ext = (info >> 27) & 1, type = info >> 28;
		uint8_t *p = at(va, 4);
		if (!ext || pcrel || length != 2 || type != 0 || !p) {
			odd++;
			continue;
		}
		classic_bind(va, symnum, (int32_t)rd32(p), BIND_KIND_NORMAL);
	}
	if (odd)
		tlog("macho: %d external relocations of an unexpected kind skipped", odd);
}

static void run_rebases(uint32_t off, uint32_t size)
{
	const uint8_t *p = file + off, *end = file + off + size;
	uint32_t va = 0;
	while (p < end) {
		uint8_t b = *p++, op = b & 0xf0, imm = b & 0x0f;
		uint32_t count = 0, skip = 0;
		switch (op) {
		case 0x00: return;
		case 0x10: continue;   /* type: pointer or text absolute, both 32-bit adds */
		case 0x20: va = segs[imm].vmaddr + uleb(&p, end); continue;
		case 0x30: va += uleb(&p, end); continue;
		case 0x40: va += imm * 4; continue;
		case 0x50: count = imm; break;
		case 0x60: count = uleb(&p, end); break;
		case 0x70: count = 1; skip = uleb(&p, end); break;
		case 0x80: count = uleb(&p, end); skip = uleb(&p, end); break;
		default:
			tlog("macho: unknown rebase opcode 0x%02x", b);
			return;
		}
		for (uint32_t i = 0; i < count; i++) {
			uint8_t *q = at(va, 4);
			if (q) {
				uint32_t v = rd32(q) + (uint32_t)g_image.slide;
				memcpy(q, &v, 4);
				g_image.rebases++;
			} else {
				tlog("macho: rebase outside the image (0x%08x)", (unsigned)va);
			}
			va += 4 + skip;
		}
	}
}

/* ---- the relocation table (the image is not PIE) ------------------------ */

static int apply_relocs(char *err, size_t errlen)
{
	const uint8_t *t = reloc_table, *end = reloc_table + reloc_table_size;
	if (reloc_table_size < 24 || memcmp(t, "RLC2", 4) != 0 || rd32(t + 4) != segs[1].vmaddr || rd32(t + 8) != SLIDE) {
		snprintf(err, errlen, "The relocation table built into the port is damaged.");
		return -1;
	}
	uint32_t n[3] = { rd32(t + 12), rd32(t + 16), rd32(t + 20) };
	const uint8_t *p = t + 24;
	int bad = 0;
	uint32_t hi_add = SLIDE >> 16;
	for (int list = 0; list < 3; list++) {
		uint32_t va = 0;
		for (uint32_t i = 0; i < n[list]; i++) {
			va += uleb(&p, end);
			uint8_t *q = at(va, 4);
			if (!q) {
				bad++;
				continue;
			}
			uint32_t w = rd32(q);
			if (list == 0) {               /* an absolute address */
				w += SLIDE;
			} else if (list == 1) {        /* ARM movt: imm4 in bits 19:16, imm12 in 11:0 */
				uint32_t imm = (((w >> 4) & 0xf000) | (w & 0xfff)) + hi_add;
				w = (w & 0xfff0f000u) | ((imm & 0xf000) << 4) | (imm & 0xfff);
			} else {                       /* Thumb movt: hw1 holds i:imm4, hw2 imm3:imm8 */
				uint32_t hw1 = w & 0xffff, hw2 = w >> 16;
				uint32_t imm = ((hw1 & 0xf) << 12) | (((hw1 >> 10) & 1) << 11) | (((hw2 >> 12) & 7) << 8) | (hw2 & 0xff);
				imm = (imm + hi_add) & 0xffff;
				hw1 = (hw1 & 0xfbf0) | ((imm >> 12) & 0xf) | (((imm >> 11) & 1) << 10);
				hw2 = (hw2 & 0x8f00) | (((imm >> 8) & 7) << 12) | (imm & 0xff);
				w = hw1 | hw2 << 16;
			}
			memcpy(q, &w, 4);
			g_image.relocs++;
		}
	}
	if (bad)
		tlog("macho: %d relocation sites outside the image", bad);
	tlog("macho: relocated %u words, %u ARM movt, %u Thumb movt", (unsigned)n[0], (unsigned)n[1], (unsigned)n[2]);
	return 0;
}

/* ---- symbols for logs -------------------------------------------------- */

static void build_symbols(void)
{
	int cap = (int)nsyms + 16384;
	syms = malloc(cap * sizeof(*syms));
	nsymsorted = 0;
	if (symoff && stroff) {
		for (uint32_t i = 0; i < nsyms; i++) {
			const uint8_t *e = file + symoff + i * 12;
			uint32_t strx = rd32(e), value = rd32(e + 8);
			uint8_t type = e[4];
			uint16_t desc = (uint16_t)(e[6] | (e[7] << 8));
			if ((type & N_STAB) || (type & N_TYPE) != N_SECT || strx >= strsize)
				continue;
			const char *name = (const char *)file + stroff + strx;
			if (!*name)
				continue;
			if (strcmp(name, "_main") == 0)
				main_sym = value | ((desc & N_ARM_THUMB_DEF) ? 1 : 0);
			syms[nsymsorted].addr = value;
			syms[nsymsorted].name = name;
			nsymsorted++;
		}
	}
	if (fstarts_off) {
		const uint8_t *p = file + fstarts_off, *end = p + fstarts_size;
		uint32_t va = segs[1].vmaddr;
		while (p < end && nsymsorted < cap) {
			uint32_t d = uleb(&p, end);
			if (!d)
				break;
			va += d;
			syms[nsymsorted].addr = va & ~1u;
			syms[nsymsorted].name = NULL;   /* "sub_<addr>" */
			nsymsorted++;
		}
	}
	qsort(syms, nsymsorted, sizeof(*syms), sym_cmp);
}

const char *macho_describe(uintptr_t addr, char *buf, size_t len)
{
	uintptr_t link = addr - g_image.slide;
	if (!g_image.slide || link < segs[1].vmaddr || link >= segs[2].vmaddr + segs[2].vmsize) {
		snprintf(buf, len, "host 0x%08x", (unsigned)addr);
		return buf;
	}
	link &= ~1u;
	int lo = 0, hi = nsymsorted - 1, best = -1;
	while (lo <= hi) {
		int mid = (lo + hi) / 2;
		if (syms[mid].addr <= link) { best = mid; lo = mid + 1; } else hi = mid - 1;
	}
	/* prefer a named symbol at the same address over "sub_" */
	while (best > 0 && syms[best - 1].addr == syms[best].addr && !syms[best].name)
		best--;
	if (best < 0)
		snprintf(buf, len, "0x%x", (unsigned)link);
	else if (syms[best].name)
		snprintf(buf, len, "%s+0x%x", syms[best].name, (unsigned)(link - syms[best].addr));
	else
		snprintf(buf, len, "sub_%x+0x%x", (unsigned)syms[best].addr, (unsigned)(link - syms[best].addr));
	return buf;
}

uintptr_t macho_symbol(const char *name)
{
	int found;
	uint32_t off = export_offset(name, &found);
	if (found)
		return segs[1].vmaddr + g_image.slide + off;
	for (int i = 0; i < nsymsorted; i++)
		if (syms[i].name && strcmp(syms[i].name, name) == 0)
			return syms[i].addr + g_image.slide;
	return 0;
}

/* The 68-byte section header of "__SEG,__sect" in the file, or NULL
 * (+32 link address, +36 size, +64 reserved2 = stub size). */
static const uint8_t *section_header(const char *segsect)
{
	const char *comma = strchr(segsect, ',');
	if (!comma)
		return NULL;
	for (int i = 0; i < nsegs; i++) {
		if (strlen(segs[i].name) != (size_t)(comma - segsect) || strncmp(segs[i].name, segsect, comma - segsect) != 0)
			continue;
		for (uint32_t k = 0; k < segs[i].nsects; k++) {
			const uint8_t *h = cmds + segs[i].sect_off + k * 68;
			char sect[17] = { 0 };
			memcpy(sect, h, 16);
			if (strcmp(sect, comma + 1) == 0)
				return h;
		}
	}
	return NULL;
}

uintptr_t macho_section(const char *segsect, uint32_t *size)
{
	const uint8_t *h = section_header(segsect);
	if (!h)
		return 0;
	if (size)
		*size = rd32(h + 36);
	return rd32(h + 32) + g_image.slide;
}

/* Every lazy pointer must be bound at load: an unbound one still holds the
 * unslid address of its __stub_helper entry, and dyld's helper is never set
 * up. Such a pointer goes to the binder trap, which logs. */
static void check_lazy_pointers(void)
{
	const uint8_t *la = section_header("__DATA,__la_symbol_ptr"), *sh = section_header("__TEXT,__stub_helper");
	if (!la)
		la = section_header("__DATA,__lazy_symbol");   /* older iOS SDK section name */
	if (!la)
		return;
	uint32_t va = rd32(la + 32), size = rd32(la + 36), lo, hi;
	if (sh) {
		lo = rd32(sh + 32);
		hi = lo + rd32(sh + 36);
	} else {
		/* no __stub_helper (iOS 3 SDK): unbound pointers hold crt1's
		 * dyld_stub_binding_helper, inside __text */
		const uint8_t *tx = section_header("__TEXT,__text");
		if (!tx)
			return;
		lo = rd32(tx + 32);
		hi = lo + rd32(tx + 36);
	}
	uint32_t trap = (uint32_t)(uintptr_t)stub_binder_trap;
	int left = 0;
	for (uint32_t off = 0; off + 4 <= size; off += 4) {
		uint8_t *q = at(va + off, 4);
		uint32_t v = q ? rd32(q) & ~1u : 0;
		if (q && ((v >= lo && v < hi) || (v >= lo + g_image.slide && v < hi + g_image.slide))) {
			memcpy(q, &trap, 4);
			left++;
		}
	}
	if (left)
		tlog("macho: %d lazy pointers had no bind record (now the binder trap)", left);
}

/* crt1's start (ARM): sets up argc/argv/envp/apple, then `blx main` and `b exit`.
 * The first BL/BLX with an immediate in its first instructions is main. */
static uint32_t main_from_start(void)
{
	if (!thread_pc || (thread_pc & 1))
		return 0;
	for (int i = 0; i < 24; i++) {
		const uint8_t *q = at(thread_pc + 4 * i, 4);
		if (!q)
			return 0;
		uint32_t ins = rd32(q), pc = thread_pc + 4 * i + 8;
		int32_t off = (int32_t)(ins << 8) >> 6;
		if ((ins & 0xfe000000) == 0xfa000000)       /* blx imm: to Thumb, H bit is bit 1 */
			return (pc + off + ((ins >> 23) & 2)) | 1;
		if ((ins & 0x0f000000) == 0x0b000000 && (ins >> 28) == 0xe)   /* bl imm (ARM) */
			return pc + off;
	}
	return 0;
}

/* ---- loading ----------------------------------------------------------- */

/* The 43 MB executable is not read whole. `file` first holds the load
 * commands (offset 0), then points before a buffer of __LINKEDIT (binds,
 * exports, symbols), so file + file offset works for what the loader reads
 * through it. The segments' bytes go straight to where they are prepared. */
static int read_file(const char *path, char *err, size_t errlen)
{
	image_file = fopen(path, "rb");
	if (!image_file) {
		snprintf(err, errlen, "Cannot open %s", path);
		return -1;
	}
	fseek(image_file, 0, SEEK_END);
	file_size = (size_t)ftell(image_file);
	fseek(image_file, 0, SEEK_SET);
	uint8_t head[32];
	if (fread(head, 1, sizeof(head), image_file) != sizeof(head) || rd32(head) != 0xfeedface) {
		snprintf(err, errlen, APP_EXECUTABLE " is not a 32-bit ARM Mach-O executable (magic 0x%08x). A fat (multi-architecture) "
		         "or still encrypted binary is not supported.", (unsigned)rd32(head));
		return -1;
	}
	uint32_t cmdsize = 28 + rd32(head + 20);
	file = malloc(cmdsize);
	fseek(image_file, 0, SEEK_SET);
	if (!file || fread(file, 1, cmdsize, image_file) != cmdsize) {
		snprintf(err, errlen, "Cannot read %s", path);
		return -1;
	}
	return 0;
}

static int read_range(void *dst, uint32_t off, uint32_t size)
{
	return fseek(image_file, off, SEEK_SET) == 0 && fread(dst, 1, size, image_file) == size ? 0 : -1;
}

/* __LINKEDIT into a buffer that `file` points before, so file + offset reaches it */
static int read_linkedit(char *err, size_t errlen)
{
	for (int i = 0; i < nsegs; i++)
		if (!strcmp(segs[i].name, "__LINKEDIT")) {
			linkedit_off = segs[i].fileoff;
			linkedit_size = segs[i].filesize;
		}
	uint8_t *buf = linkedit_size ? malloc(linkedit_size) : NULL;
	if (!buf || read_range(buf, linkedit_off, linkedit_size) < 0) {
		snprintf(err, errlen, "Cannot read the executable's link-edit data (%u bytes)", (unsigned)linkedit_size);
		return -1;
	}
	cmds = file;
	file = buf - linkedit_off;
	return 0;
}

static int parse_commands(char *err, size_t errlen)
{
	uint32_t ncmds = rd32(file + 16);
	mh_flags = rd32(file + 24);
	const uint8_t *p = file + 28, *end = file + 28 + rd32(file + 20);
	for (uint32_t i = 0; i < ncmds && p + 8 <= end; i++) {
		uint32_t cmd = rd32(p), size = rd32(p + 4);
		if (size < 8 || p + size > end)
			break;
		switch (cmd) {
		case LC_SEGMENT:
			if (nsegs < 8) {
				segment *s = &segs[nsegs++];
				memset(s, 0, sizeof(*s));
				memcpy(s->name, p + 8, 16);
				s->vmaddr = rd32(p + 24);
				s->vmsize = rd32(p + 28);
				s->fileoff = rd32(p + 32);
				s->filesize = rd32(p + 36);
				s->initprot = rd32(p + 44);
				s->nsects = rd32(p + 48);
				s->sect_off = (uint32_t)(p + 56 - file);
			}
			break;
		case LC_DYLD_INFO:
		case LC_DYLD_INFO_ONLY:
			for (int k = 0; k < 10; k++)
				dyld[k] = rd32(p + 8 + 4 * k);
			have_dyld_info = 1;
			break;
		case LC_SYMTAB:
			symoff = rd32(p + 8); nsyms = rd32(p + 12); stroff = rd32(p + 16); strsize = rd32(p + 20);
			break;
		case LC_DYSYMTAB:
			indsym_off = rd32(p + 8 + 12 * 4); nindsyms = rd32(p + 8 + 13 * 4);
			extrel_off = rd32(p + 8 + 14 * 4); nextrel = rd32(p + 8 + 15 * 4);
			break;
		case LC_FUNCTION_STARTS:
			fstarts_off = rd32(p + 8); fstarts_size = rd32(p + 12);
			break;
		case LC_MAIN:
			memcpy(&main_entryoff, p + 8, 8);
			have_main = 1;
			break;
		case LC_UUID:
			if (size >= 24) {
				memcpy(uuid, p + 8, 16);
				have_uuid = 1;
			}
			break;
		case LC_UNIXTHREAD:   /* ARM thread state: flavor, count, r0-r15, cpsr; pc = crt1's start */
			if (size >= 16 + 16 * 4)
				thread_pc = rd32(p + 16 + 15 * 4);
			break;
		default:
			break;
		}
		p += size;
	}
	if (nsegs < 4 || strcmp(segs[1].name, "__TEXT") != 0 || strcmp(segs[2].name, "__DATA") != 0) {
		snprintf(err, errlen, APP_EXECUTABLE ": unexpected segments (expected __PAGEZERO, __TEXT, __DATA, __LINKEDIT)");
		return -1;
	}
	if (!have_dyld_info && (!indsym_off || !symoff)) {
		snprintf(err, errlen, APP_EXECUTABLE ": no LC_DYLD_INFO and no indirect symbol table");
		return -1;
	}
	if (!have_uuid || memcmp(uuid, expected_uuid, sizeof(uuid)) != 0) {
		char got[33] = "none";
		for (int i = 0; have_uuid && i < 16; i++)
			snprintf(got + 2 * i, 3, "%02x", uuid[i]);
		snprintf(err, errlen, "This " APP_EXECUTABLE " executable is not version 1.1.43 (Mach-O UUID %s). The port only works "
		         "with the 1.1.43 build it was made for.", got);
		return -1;
	}
	return 0;
}

static int map_segments(char *err, size_t errlen)
{
	g_image.slide = SLIDE;
	for (int i = 0; i < nsegs; i++) {
		segment *s = &segs[i];
		if (!s->vmsize || strcmp(s->name, "__PAGEZERO") == 0 || strcmp(s->name, "__LINKEDIT") == 0)
			continue;
		/* The kernel takes executable blocks only at 1 MiB boundaries: __TEXT
		 * (0x98004000) goes into a block from 0x98000000, the 16 KiB before it
		 * (__PAGEZERO's end) unused. Data blocks may start at any page. */
		int exec = (s->initprot & VM_PROT_EXECUTE) != 0;
		uint32_t start = s->vmaddr + g_image.slide;
		uint32_t base = exec ? start & ~0xfffffu : start, pad = start - base;
		uint32_t size = ALIGN(s->vmsize + pad, 0x1000);
		SceKernelAllocMemBlockKernelOpt opt;
		memset(&opt, 0, sizeof(opt));
		opt.size = sizeof(opt);
		opt.attr = 0x1;   /* HAS_VBASE */
		opt.field_C = (SceUInt32)base;
		s->block = kuKernelAllocMemBlock(exec ? "simpsons_rx" : "simpsons_rw",
		                                 exec ? SCE_KERNEL_MEMBLOCK_TYPE_USER_RX : SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, size, &opt);
		void *mem = NULL;
		if (s->block < 0 || sceKernelGetMemBlockBase(s->block, &mem) < 0 || (uintptr_t)mem != base) {
			snprintf(err, errlen, "kuKernelAllocMemBlock %s failed (0x%08X) at 0x%08X", s->name, (unsigned)s->block,
			         (unsigned)base);
			return -1;
		}
		mem = (uint8_t *)mem + pad;
		size = ALIGN(s->vmsize, 0x1000);
		/* executable blocks are prepared in a heap copy and copied in at the end */
		s->mem = exec ? calloc(1, size) : mem;
		if (!s->mem) {
			snprintf(err, errlen, "out of memory preparing %s (%u bytes)", s->name, (unsigned)size);
			return -1;
		}
		if (!exec)
			memset(s->mem, 0, size);
		if (s->filesize && read_range(s->mem, s->fileoff, s->filesize < s->vmsize ? s->filesize : s->vmsize) < 0) {
			snprintf(err, errlen, "Cannot read the executable's %s segment", s->name);
			return -1;
		}
		tlog("macho: %-8s 0x%06x-0x%06x -> 0x%08x (%s)", s->name, (unsigned)s->vmaddr, (unsigned)(s->vmaddr + s->vmsize),
		     (unsigned)(uintptr_t)mem, exec ? "rx" : "rw");
		if (strcmp(s->name, "__TEXT") == 0) {
			g_image.text_start = (uintptr_t)mem;
			g_image.text_end = (uintptr_t)mem + s->vmsize;
		} else if (strcmp(s->name, "__DATA") == 0) {
			g_image.data_start = (uintptr_t)mem;
			g_image.data_end = (uintptr_t)mem + s->vmsize;
		}
	}
	return 0;
}

int macho_load(const char *path, macho_image *img, char *err, size_t errlen)
{
	memset(&g_image, 0, sizeof(g_image));
	if (read_file(path, err, errlen) < 0 || parse_commands(err, errlen) < 0 || map_segments(err, errlen) < 0 ||
	    read_linkedit(err, errlen) < 0)
		return -1;
	fclose(image_file);
	image_file = NULL;

	if (dyld[9]) {
		char prefix[1024] = { 0 };
		trie_walk(file + dyld[8], file + dyld[8] + dyld[9], file + dyld[8], prefix, 0, sizeof(prefix));
		qsort(exports, nexports, sizeof(*exports), export_cmp);
	}
	build_symbols();   /* finds _main and its Thumb bit in the nlist entries */
	if (have_main)
		g_image.main_addr = (segs[1].vmaddr + (uint32_t)main_entryoff) | (main_sym & 1);
	else if (main_sym)
		g_image.main_addr = main_sym;
	else
		g_image.main_addr = main_from_start();
	if (!g_image.main_addr) {
		snprintf(err, errlen, APP_EXECUTABLE ": no LC_MAIN, no _main symbol and no call to main in start");
		return -1;
	}

	if (apply_relocs(err, errlen) < 0)
		return -1;
	if (have_dyld_info) {
		run_rebases(dyld[0], dyld[1]);
		run_binds(dyld[2], dyld[3], BIND_KIND_NORMAL);
		run_binds(dyld[6], dyld[7], BIND_KIND_LAZY);
		run_binds(dyld[4], dyld[5], BIND_KIND_WEAK);
	} else {
		run_classic_binds();
	}
	check_lazy_pointers();

	/* executable segments: copy the prepared bytes into their RX blocks */
	for (int i = 0; i < nsegs; i++) {
		segment *s = &segs[i];
		if (!s->mem || !(s->initprot & VM_PROT_EXECUTE))
			continue;
		uintptr_t dst = s->vmaddr + g_image.slide;
		kuKernelCpuUnrestrictedMemcpy((void *)dst, s->mem, ALIGN(s->vmsize, 0x1000));
		kuKernelFlushCaches((void *)dst, ALIGN(s->vmsize, 0x1000));
		free(s->mem);
		s->mem = NULL;
	}

	uint32_t isize = 0;
	g_image.init_funcs = (const uint32_t *)macho_section("__DATA,__mod_init_func", &isize);
	g_image.ninit = (int)(isize / 4);
	g_image.main_addr += g_image.slide;
	tlog("macho: %s; %d relocations, %d rebases", (mh_flags & MH_PIE) ? "PIE" : "not PIE", g_image.relocs, g_image.rebases);
	tlog("macho: %d exports, %d symbols; binds: %d normal, %d lazy, %d weak (%d to the image itself), %d unresolved",
	     nexports, nsymsorted, g_image.binds, g_image.lazy_binds, g_image.weak_binds, g_image.self_binds,
	     g_image.unresolved);
	char where[96];
	tlog("macho: main at %s (0x%08x), %d static initializers", macho_describe(g_image.main_addr, where, sizeof(where)),
	     (unsigned)g_image.main_addr, g_image.ninit);
	*img = g_image;
	return 0;
}
