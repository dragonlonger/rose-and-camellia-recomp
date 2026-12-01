// NSO loading, relocation, and symbol resolution.
#include <stdlib.h>
#include <string.h>

#include "rt.h"

Module g_modules[4];
int g_nmodules;

enum { DT_NULL = 0, DT_PLTRELSZ = 2, DT_HASH = 4, DT_STRTAB = 5, DT_SYMTAB = 6, DT_RELA = 7, DT_RELASZ = 8,
       DT_JMPREL = 23, DT_INIT_ARRAY = 25, DT_FINI_ARRAY = 26, DT_INIT_ARRAYSZ = 27, DT_FINI_ARRAYSZ = 28 };
enum { R_ABS64 = 257, R_GLOB_DAT = 1025, R_JUMP_SLOT = 1026, R_RELATIVE = 1027 };

typedef struct { uint32_t name; uint8_t info, other; uint16_t shndx; uint64_t value, size; } Elf64Sym;
typedef struct { uint64_t off, info; int64_t addend; } Elf64Rela;

size_t rt_lz4_decompress(const uint8_t *src, size_t srclen, uint8_t *dst, size_t dstlen) {  // (LZ4 block; also shader_prep.c)
    const uint8_t *s = src, *se = src + srclen;
    uint8_t *d = dst, *de = dst + dstlen;
    while (s < se) {
        uint8_t tok = *s++;
        size_t lit = tok >> 4;
        if (lit == 15) { uint8_t b; do { b = *s++; lit += b; } while (b == 255); }
        if (d + lit > de || s + lit > se) break;
        memcpy(d, s, lit);
        d += lit; s += lit;
        if (s >= se) break;
        size_t off = s[0] | (s[1] << 8);
        s += 2;
        size_t ml = tok & 15;
        if (ml == 15) { uint8_t b; do { b = *s++; ml += b; } while (b == 255); }
        ml += 4;
        uint8_t *m = d - off;
        if (m < dst || d + ml > de) break;
        while (ml--) *d++ = *m++;
    }
    return d - dst;
}

static uint8_t *read_file(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    *len = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *p = malloc(*len);
    fread(p, 1, *len, f);
    fclose(f);
    return p;
}

static void load_nso(Module *m, const char *path, uint64_t base) {
    size_t len;
    uint8_t *raw = read_file(path, &len);
    if (!raw || memcmp(raw, "NSO0", 4)) FATAL("cannot load %s\n", path);
    uint32_t flags = *(uint32_t *)(raw + 0xC);
    uint32_t seg[3][3];  // file_off, mem_off, size
    for (int i = 0; i < 3; i++) memcpy(seg[i], raw + 0x10 + i * 0x10, 12);
    uint32_t bss = *(uint32_t *)(raw + 0x3C);
    uint64_t size = (seg[2][1] + seg[2][2] + bss + 0x3FFF) & ~0x3FFFull;
    plat_commit(base, size);  // inside the guest window: zero-filled, read/write
    for (int i = 0; i < 3; i++) {
        uint32_t csize = *(uint32_t *)(raw + 0x60 + i * 4);
        uint8_t *dst = (uint8_t *)base + seg[i][1];
        if (flags & (1 << i)) {
            size_t got = rt_lz4_decompress(raw + seg[i][0], csize, dst, seg[i][2]);
            if (got != seg[i][2]) FATAL("lz4 %s seg %d: %zu != %u\n", path, i, got, seg[i][2]);
        } else {
            memcpy(dst, raw + seg[i][0], seg[i][2]);
        }
    }
    free(raw);
    m->base = base;
    m->size = size;
    m->text_off = seg[0][1]; m->text_size = seg[0][2];
    m->ro_off = seg[1][1];   m->ro_size = seg[1][2];
    m->data_off = seg[2][1]; m->data_size = seg[2][2] + bss;

    uint32_t mod0 = *(uint32_t *)(base + 4);
    uint64_t mod = base + mod0;
    m->dynamic = mod + *(int32_t *)(mod + 4);
    for (uint64_t *d = (uint64_t *)m->dynamic; d[0] != DT_NULL; d += 2) {
        switch (d[0]) {
        case DT_SYMTAB: m->symtab = base + d[1]; break;
        case DT_STRTAB: m->strtab = base + d[1]; break;
        case DT_HASH: m->nsyms = *(uint32_t *)(base + d[1] + 4); break;
        case 12: m->init = base + d[1]; break;  // DT_INIT
        case 13: m->fini = base + d[1]; break;  // DT_FINI
        case DT_INIT_ARRAY: m->init_array = base + d[1]; break;
        case DT_INIT_ARRAYSZ: m->init_array_sz = d[1]; break;
        case DT_FINI_ARRAY: m->fini_array = base + d[1]; break;
        case DT_FINI_ARRAYSZ: m->fini_array_sz = d[1]; break;
        }
    }
    LOG("loaded %-5s at %llx size %llx syms %llu\n", m->name, base, size, m->nsyms);
}

static Elf64Sym *sym(Module *m, uint64_t i) { return (Elf64Sym *)m->symtab + i; }
static const char *symname(Module *m, Elf64Sym *s) { return (const char *)(m->strtab + s->name); }

uint64_t loader_find_symbol(const char *name) {
    for (int mi = 0; mi < g_nmodules; mi++) {
        Module *m = &g_modules[mi];
        for (uint64_t i = 1; i < m->nsyms; i++) {
            Elf64Sym *s = sym(m, i);
            if (s->shndx && !strcmp(symname(m, s), name)) return m->base + s->value;
        }
    }
    return 0;
}

const char *loader_symbol_at(uint64_t addr, uint64_t *offset) {
    const char *best = NULL;
    uint64_t best_addr = 0;
    for (int mi = 0; mi < g_nmodules; mi++) {
        Module *m = &g_modules[mi];
        if (addr < m->base || addr >= m->base + m->size) continue;
        for (uint64_t i = 1; i < m->nsyms; i++) {
            Elf64Sym *s = sym(m, i);
            uint64_t a = m->base + s->value;
            if (s->shndx && (s->info & 0xF) == 2 && a <= addr && a > best_addr) {
                best = symname(m, s);
                best_addr = a;
            }
        }
    }
    if (offset) *offset = addr - best_addr;
    return best;
}

static uint64_t resolve(Module *m, uint32_t symidx) {
    Elf64Sym *s = sym(m, symidx);
    const char *name = symname(m, s);
    if (s->shndx) {
        // Main may replace a default-visible weak definition from the SDK. In
        // particular, its operator new and delete must use the same allocator.
        if ((s->info >> 4) == 2 && (s->other & 3) == 0) {
            for (int i = 0; i < g_nmodules; i++) {
                Module *candidate = &g_modules[i];
                if (candidate == m) continue;
                for (uint64_t j = 1; j < candidate->nsyms; j++) {
                    Elf64Sym *def = sym(candidate, j);
                    if (def->shndx && (def->info >> 4) == 1 && (def->other & 3) == 0 &&
                        !strcmp(name, symname(candidate, def)))
                        return candidate->base + def->value;
                }
            }
        }
        return m->base + s->value;
    }
    // The game uses the host decoder through its imports. The guest SDK's own
    // components still share their original object representation.
    if (m != &g_modules[0] && (!strncmp(name, "_ZN5movie", 9) || !strncmp(name, "_ZNK5movie", 10))) {
        uint64_t address = loader_find_symbol(name);
        if (address) return address;
    }
    HostFn impl = hle_lookup_impl(name);
    if (impl) return hle_register(name, impl);  // host implementation wins over the guest SDK's
    uint64_t a = loader_find_symbol(name);
    if (a) return a;
    if ((s->info >> 4) == 2) return 0;  // weak undefined
    LOG("[loader] %s imports %s: no implementation (a call stops there)\n", m->name, name);
    return hle_register(name, NULL);
}

static void relocate(Module *m) {
    uint64_t rela = 0, relasz = 0, jmprel = 0, pltsz = 0;
    for (uint64_t *d = (uint64_t *)m->dynamic; d[0] != DT_NULL; d += 2) {
        if (d[0] == DT_RELA) rela = m->base + d[1];
        if (d[0] == DT_RELASZ) relasz = d[1];
        if (d[0] == DT_JMPREL) jmprel = m->base + d[1];
        if (d[0] == DT_PLTRELSZ) pltsz = d[1];
    }
    int unresolved = 0;
    for (int pass = 0; pass < 2; pass++) {
        Elf64Rela *r = (Elf64Rela *)(pass ? jmprel : rela);
        uint64_t n = (pass ? pltsz : relasz) / sizeof(Elf64Rela);
        for (uint64_t i = 0; i < n; i++) {
            uint64_t *where = (uint64_t *)(m->base + r[i].off);
            uint32_t type = (uint32_t)r[i].info, si = r[i].info >> 32;
            switch (type) {
            case R_RELATIVE: *where = m->base + r[i].addend; break;
            case R_ABS64:
            case R_GLOB_DAT:
            case R_JUMP_SLOT: {
                uint64_t s = resolve(m, si);
                *where = s ? s + r[i].addend : 0;
                if (s >= HLE_BASE && s < HLE_BASE + HLE_SIZE) unresolved++;
                break;
            }
            default: FATAL("%s: reloc type %u\n", m->name, type);
            }
        }
    }
    LOG("relocated %-5s (%d imports bound to host stubs)\n", m->name, unresolved);
}

static void lookup_auto_module_symbol(Cpu *c) {
    const char *name = (const char *)(uintptr_t)c->x[0];
    c->x[0] = name ? loader_find_symbol(name) : 0;
}

typedef struct {
    uint64_t prev, next;
} RoList;

// Layout shared by this SDK's RoModule::Lookup and the original rtld.
typedef struct {
    RoList list;
    uint64_t relocation_info[2];
    uint64_t base, dynamic;
    uint64_t init_info[4];
    uint64_t buckets, chains, strtab, symtab;
    uint64_t extra_relocations[6];
    uint64_t chain_count, bucket_count;
    uint64_t reserved[3];
} RoStaticModule;

_Static_assert(offsetof(RoStaticModule, buckets) == 0x50, "RoModule buckets");
_Static_assert(offsetof(RoStaticModule, bucket_count) == 0xa8, "RoModule bucket count");

static void link_ro_static_list(RoList *head) {
    head->prev = head->next = (uintptr_t)head;
    RoStaticModule *records = hle_alloc(g_nmodules * sizeof *records);
    for (int i = 0; i < g_nmodules; i++) {
        const Module *m = &g_modules[i];
        RoStaticModule *r = &records[i];
        r->base = m->base;
        r->dynamic = m->dynamic;
        r->symtab = m->symtab;
        r->strtab = m->strtab;
        for (const uint64_t *d = (const uint64_t *)m->dynamic; d[0] != DT_NULL; d += 2) {
            if (d[0] != DT_HASH) continue;
            const uint32_t *hash = (const uint32_t *)(m->base + d[1]);
            r->bucket_count = hash[0];
            r->chain_count = hash[1];
            r->buckets = (uintptr_t)(hash + 2);
            r->chains = (uintptr_t)(hash + 2 + r->bucket_count);
            break;
        }
        r->list.prev = head->prev;
        r->list.next = (uintptr_t)head;
        ((RoList *)(uintptr_t)head->prev)->next = (uintptr_t)&r->list;
        head->prev = (uintptr_t)&r->list;
    }
}

static void link_ro_runtime(void) {
    struct RoState {
        RoList auto_list, manual_list;
        uint64_t manual_lookup;
        uint8_t debug;
    } *ro = hle_alloc(sizeof *ro);
    const uint64_t list = (uintptr_t)&ro->manual_list;
    ro->manual_list.prev = ro->manual_list.next = list;
    link_ro_static_list(&ro->auto_list);
    const struct { const char *name; uint64_t value; } links[] = {
        {"_ZN2nn2ro6detail15g_pAutoLoadListE", (uintptr_t)&ro->auto_list},
        {"_ZN2nn2ro6detail17g_pManualLoadListE", list},
        {"_ZN2nn2ro6detail14g_pRoDebugFlagE", (uint64_t)(uintptr_t)&ro->debug},
        {"_ZN2nn2ro6detail36g_pLookupGlobalManualFunctionPointerE", (uint64_t)(uintptr_t)&ro->manual_lookup},
        {"_ZN2nn2ro6detail34g_pLookupGlobalAutoFunctionPointerE",
         hle_register("<rtld lookup auto modules>", lookup_auto_module_symbol)},
    };
    for (unsigned i = 0; i < sizeof links / sizeof *links; i++) {
        uint64_t symbol = loader_find_symbol(links[i].name);
        if (!symbol) FATAL("missing SDK loader link %s\n", links[i].name);
        ST64(symbol, links[i].value);
    }
    LOG("[ro] linked SDK to the host loader's symbol lookup\n");
}

void loader_load(const char *exefs) {
    char path[1024];
    static const struct { const char *name; uint64_t base; } mods[] = {
        {"main", MAIN_BASE}, {"sdk", SDK_BASE}, {"subsdk0", SUBSDK0_BASE}};
    for (unsigned i = 0; i < sizeof mods / sizeof *mods; i++) {
        Module *m = &g_modules[g_nmodules++];
        m->name = mods[i].name;
        snprintf(path, sizeof path, "%s/%s", exefs, m->name);
        load_nso(m, path, mods[i].base);
    }
    for (int i = 0; i < g_nmodules; i++) relocate(&g_modules[i]);
    link_ro_runtime();
}
