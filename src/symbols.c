/* Copyright (c) 2026 hors<horsicq@gmail.com>. SPDX-License-Identifier: MIT */
#include "symbols.h"
#include <xxsymbols/xxsym_query.h>
#include <inttypes.h>
#include <stdlib.h>
#include <xxdebug/xxdebug.h>
#include <stdio.h>
#include <string.h>

static void unload(cx_symbols *s)
{
    cx_symbol_image *image = &s->main;
    while (image) {
        cx_symbol_image *next = image->next;
        if (image->module) xxsym_module_release(image->module);
        if (image != &s->main) free(image);
        image = next;
    }
    s->main.next = NULL;
    s->main.module = NULL;
    s->main.attempted = s->main.unloaded = 0;
    s->main.code = s->main.generation = 0;
    s->main.size = s->main.mapped_size = s->main.sources = 0;
}

void cx_symbols_image(cx_symbols *s, const char *path, uint64_t base)
{
    unload(s);
    s->main.base = base;
    s->main.mapping_id = ++s->generation;
    s->main.pe = 0;
    s->manual = 0;
    snprintf(s->main.path, sizeof(s->main.path), "%s", path ? path : "");
}

void cx_symbols_configure(cx_symbols *s, const cx_symbol_options *options, int manual)
{
    unload(s);
    s->options = *options;
    s->manual = manual;
}

static void load(cx_symbol_image *s, const cx_symbol_options *options)
{
    s->attempted = 1;
    xxsym_module_options o;
    xxsym_module_default_options(&o);
    o.source_mask = (s->pe || options->elf ? XXSYM_SOURCE_BIT(XXSYM_SOURCE_SYMTAB) : 0) |
                    (options->dwarf ? XXSYM_SOURCE_BIT(XXSYM_SOURCE_DWARF) | XXSYM_SOURCE_BIT(XXSYM_SOURCE_UNWIND) : 0);
    if (!o.source_mask) return;
    o.allow_symbol_server = false;
    o.enable_demangle = options->demangle;
    char paths[sizeof(options->paths)], *next = NULL;
    const char *dirs[CX_SYMBOL_DIRS];
    strcpy(paths, options->paths);
    for (char *dir = strtok_r(paths, "\n", &next); dir && o.debug_search_path_count < CX_SYMBOL_DIRS; dir = strtok_r(NULL, "\n", &next))
        if (*dir == '/') dirs[o.debug_search_path_count++] = dir;
    o.debug_search_paths = dirs;
    if (xxsym_module_open_file(s->path, &o, &s->module) != XXSYM_OK) return;
    xxsym_module_info info = {0};
    if (xxsym_module_get_info(s->module, &info) == XXSYM_OK) {
        s->sources = info.source_mask & ~XXSYM_SOURCE_BIT(XXSYM_SOURCE_UNWIND);
        if (info.image_size) s->size = info.image_size;
        if (!s->base) s->base = info.preferred_base;
    }
}

int cx_symbols_toggle(cx_symbols *s, uint64_t base, int enable)
{
    for (cx_symbol_image *m = &s->main; m; m = m->next) {
        if (m->base != base) continue;
        if (m->module) xxsym_module_release(m->module);
        m->module = NULL;
        m->sources = 0;
        m->generation = 0;
        m->attempted = 0;
        m->unloaded = !enable;
        m->size = m->mapped_size;
        if (enable) load(m, &s->options);
        return !enable || (m->module && m->sources);
    }
    return 0;
}

static void discard(cx_symbol_image **slot)
{
    cx_symbol_image *image = *slot;
    *slot = image->next;
    if (image->module) xxsym_module_release(image->module);
    free(image);
}

void cx_symbols_remove(cx_symbols *s, uint64_t base)
{
    for (cx_symbol_image **p = &s->main.next; *p; p = &(*p)->next)
        if ((*p)->base == base) {
            discard(p);
            return;
        }
}

static void mapped_image(cx_symbols *s, const char *path, uint64_t base, uint64_t end, uint64_t code, uint32_t load_id)
{
    if (end <= base) return;
    if (base == s->main.base) {
        s->main.mapped_size = end - base;
        s->main.code = code;
        return;
    }
    for (cx_symbol_image *m = s->main.next; m; m = m->next)
        if (m->base == base && m->load_id == load_id && !strcmp(m->path, path)) {
            m->mapped_size = end - base;
            if (code) m->code = code;
            m->seen = 1;
            return;
        }
    cx_symbol_image *m = calloc(1, sizeof(*m));
    if (!m) return;
    snprintf(m->path, sizeof(m->path), "%s", path);
    m->base = base;
    m->pe = s->main.pe;
    m->load_id = load_id;
    m->mapping_id = ++s->generation;
    m->code = code;
    m->size = m->mapped_size = end - base;
    m->seen = 1;
    m->next = s->main.next;
    s->main.next = m;
}

static void mapped(void *user, const char *path, uint64_t base, uint64_t end, uint64_t code)
{
    mapped_image(user, path, base, end, code, 0);
}

void cx_symbols_add(cx_symbols *s, const char *path, uint64_t base, uint64_t size)
{
    if (!path || !*path || !s->options.automatic || (!s->options.elf && !s->options.dwarf)) return;
    mapped(s, path, base, base + size, 0);
    for (cx_symbol_image *m = s->main.next; m; m = m->next)
        if (m->base == base && !strcmp(m->path, path) && !m->attempted && !m->unloaded) {
            load(m, &s->options);
            return;
        }
}

static void guest_image(void *user, const char *path, uint64_t base, uint64_t end, uint64_t code)
{
    cx_symbols *s = user;
    if (!s->main.seen) {
        if (s->main.base != base || strcmp(s->main.path, path)) cx_symbols_image(s, path, base);
        s->main.seen = 1;
    }
    mapped(s, path, base, end, code);
}

static void guest_pe_image(void *user, const char *path, uint64_t base, uint64_t end, uint64_t code, uint32_t load_id)
{
    cx_symbols *s = user;
    if (!load_id) {
        guest_image(s, path, base, end, code);
        s->main.pe = 1;
    } else {
        /* A single Step Over may unload and reload the same file at the
         * same address. Leave the old instance unseen for the sweep. */
        mapped_image(s, path, base, end, code, load_id);
    }
}

void cx_symbols_sync_guest(cx_symbols *s, xxdebug *debugger)
{
    for (cx_symbol_image *m = &s->main; m; m = m->next) m->seen = 0;
    if (!xxdebug_visit_emulated_elf_modules(debugger, guest_image, s) && !xxdebug_visit_emulated_pe_modules_ex(debugger, guest_pe_image, s)) {
        if (*s->main.path) cx_symbols_image(s, NULL, 0);
        return;
    }
    cx_symbol_image **slot = &s->main.next;
    while (*slot) {
        if (!(*slot)->seen) discard(slot);
        else slot = &(*slot)->next;
    }
}

/* Reconcile at visible stops even when syscall event tracing is off. Open
 * the symbol provider only for modules referenced by the current views. */
void cx_symbols_sync_native(cx_symbols *s, xxdebug *debugger)
{
    for (cx_symbol_image *m = s->main.next; m; m = m->next) m->seen = 0;
    if (!xxdebug_visit_linux_modules_ex(debugger, mapped, s)) return;
    cx_symbol_image **slot = &s->main.next;
    while (*slot) {
        if (!(*slot)->seen) discard(slot);
        else slot = &(*slot)->next;
    }
}

/* Clip individual components before joining them. A long demangled name
 * must leave room for its displacement and the pointed-to string. */
static void label_part(char *out, const char *text, size_t limit)
{
    size_t n = strnlen(text, limit + 1);
    int clipped = n > limit;
    if (clipped) {
        n = limit >= 3 ? limit - 3 : 0;
        while (n && ((unsigned char)text[n] & 0xc0) == 0x80) --n;
    }
    memcpy(out, text, n);
    out[n] = 0;
    cxdebugger_clean_label(out);
    if (clipped && limit >= 3) strcpy(out + n, "...");
}

static const char *image_file(const cx_symbol_image *image)
{
    const char *slash = strrchr(image->path, '/');
    return slash ? slash + 1 : image->path;
}

enum annotation_kind { SYMBOL_NAME, SHORT_NAME, QUALIFIED_NAME, CODE_LOCATION, POINTER_VALUE, FRAME_LOCATION };

static void format_annotation(char *out, const char *file, const char *name, const char *offset, const char *source, unsigned line)
{
    char module[49], symbol[CX_PREVIEW_SIZE], preview[CX_PREVIEW_SIZE], location[CX_PREVIEW_SIZE], number[16] = "";
    label_part(module, file, sizeof(module) - 1);
    if (*source) snprintf(number, sizeof(number), ":%u", line);
    const char *separator = *module && (*name || *source) ? "!" : "";
    const char *gap = *name && *source ? "  " : "";
    /* Count separators and numeric suffixes first. Keep a readable part
     * of both names even when a string already occupies the whole cell. */
    size_t fixed = strlen(module) + strlen(separator) + strlen(offset) + strlen(gap) + strlen(number) + (*out ? 2 : 0);
    size_t reserve = *name ? 24 : 0;
    size_t minimum = reserve + (*source ? 16 : 0);
    if (fixed + minimum >= CX_PREVIEW_SIZE) return;
    size_t available = CX_PREVIEW_SIZE - 1 - fixed;
    label_part(preview, out, available - minimum);
    available -= strlen(preview);
    label_part(location, source, available - reserve);
    label_part(symbol, name, available - strlen(location));
    char combined[4 * CX_PREVIEW_SIZE + 96];
    snprintf(combined, sizeof(combined), "%s%s%s%s%s%s%s%s%s", module, separator, symbol, offset, gap, location,
             number, *preview ? "  " : "", preview);
    label_part(out, combined, CX_PREVIEW_SIZE - 1);
}

/* Many threads and recursive frames can share a file. Keep snapshots
 * independently copyable and never offer a truncated path to the UI. */
static uint32_t remember_source(cx_source_paths *paths, const char *file)
{
    if (!paths) return 0;
    for (size_t i = 0; i < paths->used; i += strlen(paths->data + i) + 1)
        if (!strcmp(paths->data + i, file)) return (uint32_t)i + 1;
    size_t start = paths->used, size = strlen(file) + 1;
    if (size > sizeof(paths->data) - start) return 0;
    memcpy(paths->data + start, file, size);
    paths->used += size;
    return (uint32_t)start + 1;
}

static void annotate(cx_symbols *state, uint64_t address, char *out, enum annotation_kind kind, cx_location_detail *detail, cx_source_paths *paths)
{
    cx_symbol_image *s;
    for (s = state->main.next; s; s = s->next)
        if (address >= s->base && address - s->base < s->size) break;
    if (!s) s = &state->main;
    if (address < s->base) return;
    if (!s->attempted && !s->unloaded && (state->options.automatic || state->manual)) load(s, &state->options);
    if (!s->module) return;
    uint64_t rva = address - s->base;
    if (s->size && rva >= s->size) return;
    xxsym_symbol_info symbol = {0};
    xxsym_line_info line = {0};
    const char *name = "";
    char offset[24] = "";
    const char *location = "";
    xxsym_status status = xxsym_module_resolve_address(s->module, rva, NULL, &symbol);
    if ((status == XXSYM_OK || status == XXSYM_E_AMBIGUOUS) &&
        (!symbol.displacement || symbol.displacement < symbol.size)) {
        const char *text = state->options.demangle && symbol.demangled_name && *symbol.demangled_name ? symbol.demangled_name : symbol.name;
        if (!text || !*text) text = symbol.raw_name;
        if (text && *text) {
            name = text;
            if (symbol.displacement && state->options.offsets)
                snprintf(offset, sizeof(offset), "+0x%" PRIX64, symbol.displacement);
        }
    }
    /* The Disasm line-label preference must not hide a frame's source. */
    if ((kind == FRAME_LOCATION || (kind == CODE_LOCATION && state->options.lines)) && state->options.dwarf &&
        xxsym_module_addr_to_line(s->module, rva, &line) == XXSYM_OK && line.file && line.line && !line.is_hidden) {
        const char *slash = strrchr(line.file, '/');
        location = slash ? slash + 1 : line.file;
    }
    if (!*name && !*location) {
        /* Leave a standalone string intact for the Copy string action. */
        if (kind != POINTER_VALUE || *out || !state->options.offsets || rva >= s->mapped_size) return;
        snprintf(offset, sizeof(offset), "+0x%" PRIX64, rva);
    }
    int module = kind == QUALIFIED_NAME || kind == FRAME_LOCATION || s != &state->main || (!*name && !*location);
    const char *file = module && kind != SHORT_NAME ? image_file(s) : "";
    if (detail) {
        label_part(detail->module, file, sizeof(detail->module) - 1);
        label_part(detail->function, name, sizeof(detail->function) - 1);
        if (*name && state->options.offsets)
            snprintf(detail->offset, sizeof(detail->offset), "+0x%" PRIX64, symbol.displacement);
        if (*location) {
            detail->source_ref = remember_source(paths, line.file);
            detail->source_line = line.line;
            label_part(detail->source, location, sizeof(detail->source) - 16);
            size_t used = strlen(detail->source);
            snprintf(detail->source + used, sizeof(detail->source) - used, ":%u", (unsigned)line.line);
        }
    }
    format_annotation(out, file, name, offset, location, line.line);
}

void cx_symbols_location(cx_symbols *s, uint64_t pc, int caller, char out[CX_PREVIEW_SIZE], cx_location_detail *detail, cx_source_paths *paths)
{
    /* Resolve callers at the call site for source lines. A raw module
     * offset must still correspond to the PC shown and copied in the UI. */
    uint64_t address = pc - (caller && pc);
    memset(detail, 0, sizeof(*detail));
    out[0] = 0;
    if (*s->main.path && (s->options.elf || s->options.dwarf)) annotate(s, address, out, FRAME_LOCATION, detail, paths);
    if (*out) return;
    /* Even with lookup disabled, identify the owning image in context windows. */
    for (cx_symbol_image *m = &s->main; m; m = m->next) {
        if (address < m->base || address - m->base >= m->mapped_size || !*m->path) continue;
        char offset[24];
        snprintf(offset, sizeof(offset), "+0x%" PRIX64, pc - m->base);
        label_part(detail->module, image_file(m), sizeof(detail->module) - 1);
        if (s->options.offsets) strcpy(detail->offset, offset);
        format_annotation(out, image_file(m), "", offset, "", 0);
        break;
    }
}

const char *cx_symbols_guest_label(cx_symbols *s, uint64_t address, char out[CX_COMMENT_SIZE])
{
    /* Resolve only explicitly loaded PE symbols. A preview must not open
     * files or resurrect a module after Unload symbols. */
    if (!s->main.pe) return NULL;
    for (cx_symbol_image *m = &s->main; m; m = m->next) {
        if (!m->module || m->unloaded || address < m->base || address - m->base >= m->mapped_size) continue;
        xxsym_symbol_info symbol = {0};
        xxsym_status status = xxsym_module_resolve_address(m->module, address - m->base, NULL, &symbol);
        if ((status != XXSYM_OK && status != XXSYM_E_AMBIGUOUS) ||
            (symbol.displacement && symbol.displacement >= symbol.size)) return NULL;
        const char *name = s->options.demangle && symbol.demangled_name && *symbol.demangled_name ? symbol.demangled_name : symbol.name;
        if (!name || !*name) name = symbol.raw_name;
        if (!name || !*name) return NULL;
        char module[64], offset[24] = "";
        label_part(module, image_file(m), sizeof(module) - 1);
        if (symbol.displacement && s->options.offsets)
            snprintf(offset, sizeof(offset), "+0x%" PRIX64, symbol.displacement);
        size_t used = strlen(module);
        memcpy(out, module, used);
        out[used++] = '!';
        cxdebugger_symbol_label(out + used, CX_COMMENT_SIZE - used - strlen(offset), name);
        strcat(out, offset);
        return out;
    }
    return NULL;
}

void cx_symbols_console_name(cx_symbols *s, uint64_t address, int qualified, char out[CX_PREVIEW_SIZE])
{
    out[0] = 0;
    annotate(s, address, out, qualified ? QUALIFIED_NAME : SHORT_NAME, NULL, NULL);
}

void cx_symbols_name(cx_symbols *s, uint64_t address, char out[CX_PREVIEW_SIZE])
{
    out[0] = 0;
    if (*s->main.path && (s->options.elf || s->options.dwarf)) annotate(s, address, out, SYMBOL_NAME, NULL, NULL);
}

void cx_symbols_annotate(cx_symbols *s, xxdebug *debugger, cxdebugger_snapshot *snapshot)
{
    if (!snapshot->valid || !*s->main.path) return;
    cx_symbols_sync_native(s, debugger);
    if (!s->options.elf && !s->options.dwarf) return;
    if (!s->main.attempted && !s->main.unloaded && (s->options.automatic || s->manual)) load(&s->main, &s->options);
    annotate(s, snapshot->target.pc, snapshot->previews.pc_symbol, CODE_LOCATION, NULL, NULL);
    for (size_t i = 0; i < snapshot->instruction_count; ++i)
        annotate(s, snapshot->instructions[i].address, snapshot->previews.code[i], CODE_LOCATION, NULL, NULL);
    const xxwidgets_debugger_cpu_snapshot *cpu = &snapshot->target.cpu;
    size_t count = cpu->arch == XXWIDGETS_DEBUGGER_ARCH_X86_64 ? 16 : cpu->arch == XXWIDGETS_DEBUGGER_ARCH_X86_32 ? 8 : 0;
    size_t word = xxwidgets_debugger_arch_word_size(cpu->arch);
    if (!count || !word) return;
    for (size_t i = 0; i < count; ++i)
        annotate(s, cpu->regs.x86.gpr[i], snapshot->previews.registers[i], POINTER_VALUE, NULL, NULL);
    for (size_t i = 0; i < snapshot->stack_size / word; ++i) {
        uint64_t pointer = 0;
        for (size_t j = word; j; --j) pointer = (pointer << 8) | snapshot->stack[i * word + j - 1];
        annotate(s, pointer, snapshot->previews.stack[i], POINTER_VALUE, NULL, NULL);
    }
}

static const char *symbol_status(const cx_symbols *s, const cx_symbol_image *m)
{
    if (m->unloaded) return "Unloaded";
    if (!m->pe && ((!m->attempted && !s->options.automatic && !s->manual) || (!s->options.elf && !s->options.dwarf))) return "Disabled";
    if (!m->attempted) return "On demand";
    if (!m->module || !m->sources) return "Unavailable";
    if (m->pe) return "Loaded (PE)";
    if (m->sources & XXSYM_SOURCE_BIT(XXSYM_SOURCE_DWARF))
        return m->sources & XXSYM_SOURCE_BIT(XXSYM_SOURCE_SYMTAB) ? "Loaded (ELF + DWARF)" : "Loaded (DWARF)";
    return "Loaded (ELF)";
}

cx_module_row *cx_symbols_rows(const cx_symbols *s, size_t *count)
{
    size_t n = 0;
    *count = 0;
    if (!*s->main.path) return NULL;
    for (const cx_symbol_image *m = &s->main; m; m = m->next) ++n;
    cx_module_row *rows = calloc(n, sizeof(*rows));
    if (!rows) return NULL;
    for (const cx_symbol_image *m = &s->main; m; m = m->next) {
        cx_module_row *r = &rows[(*count)++];
        r->base = m->base;
        r->code = m->code;
        r->generation = m->generation;
        r->mapping_id = m->mapping_id;
        r->loaded = m->module && m->sources;
        r->can_load = !r->loaded && (m->pe || s->options.elf || s->options.dwarf);
        r->size = m->mapped_size;
        r->status = symbol_status(s, m);
        snprintf(r->path, sizeof(r->path), "%s", m->path);
    }
    return rows;
}

void cx_symbol_list_free(cx_symbol_list *list)
{
    if (!list) return;
    for (size_t i = 0; i < list->count; ++i) {
        free(list->entries[i].name);
        free(list->entries[i].raw_name);
    }
    free(list->entries);
    free(list);
}

static const char *kind_name(uint32_t kind)
{
    if (kind & XXSYM_SYM_TLS) return "TLS";
    if (kind & XXSYM_SYM_THUNK) return "Thunk";
    if (kind & XXSYM_SYM_FUNCTION) return "Function";
    if (kind & XXSYM_SYM_CONSTANT) return "Constant";
    if (kind & XXSYM_SYM_DATA) return "Data";
    if (kind & XXSYM_SYM_LABEL) return "Label";
    if (kind & XXSYM_SYM_EXPORT) return "Export";
    if (kind & XXSYM_SYM_PUBLIC) return "Public";
    return "Unknown";
}

typedef struct {
    cx_symbol_list *list;
    int demangle;
} enum_context;

static xxsym_status collect_entry(void *user, const xxsym_symbol_info *symbol)
{
    enum_context *ctx = user;
    cx_symbol_list *list = ctx->list;
    const char *name = ctx->demangle && symbol->demangled_name && *symbol->demangled_name ? symbol->demangled_name : symbol->name;
    if (!name || !*name) name = symbol->raw_name;
    if (!name || !*name || symbol->rva > UINT64_MAX - list->base) return XXSYM_OK;
    if (list->count == list->capacity) {
        size_t capacity = list->capacity ? list->capacity * 2 : 256;
        if (capacity < list->capacity || capacity > SIZE_MAX / sizeof(cx_symbol_entry)) return XXSYM_E_OUT_OF_MEMORY;
        cx_symbol_entry *entries = realloc(list->entries, capacity * sizeof(*entries));
        if (!entries) return XXSYM_E_OUT_OF_MEMORY;
        list->entries = entries;
        list->capacity = capacity;
    }
    cx_symbol_entry *e = &list->entries[list->count];
    e->name = strdup(name);
    if (!e->name) return XXSYM_E_OUT_OF_MEMORY;
    e->raw_name = NULL;
    if (symbol->raw_name && *symbol->raw_name && strcmp(name, symbol->raw_name)) {
        e->raw_name = strdup(symbol->raw_name);
        if (!e->raw_name) {
            free(e->name);
            return XXSYM_E_OUT_OF_MEMORY;
        }
    }
    e->address = list->base + symbol->rva;
    e->size = symbol->size;
    e->type = kind_name(symbol->kind);
    e->executable = (symbol->kind & (XXSYM_SYM_FUNCTION | XXSYM_SYM_THUNK | XXSYM_SYM_LABEL)) != 0;
    e->addressable = !(symbol->kind & (XXSYM_SYM_TLS | XXSYM_SYM_CONSTANT));
    ++list->count;
    return XXSYM_OK;
}

static int entry_order(const void *a, const void *b)
{
    const cx_symbol_entry *x = a, *y = b;
    if (x->address != y->address) return x->address < y->address ? -1 : 1;
    int cmp = strcmp(x->name, y->name);
    if (!cmp) cmp = strcmp(x->type, y->type);
    /* Different linker aliases can have the same address and C++ spelling. */
    return cmp ? cmp : strcmp(x->raw_name ? x->raw_name : x->name, y->raw_name ? y->raw_name : y->name);
}

cx_symbol_list *cx_symbols_enumerate(cx_symbols *s, uint64_t base)
{
    cx_symbol_image *m = &s->main;
    while (m && m->base != base) m = m->next;
    if (!m || (!m->pe && !s->options.elf && !s->options.dwarf)) return NULL;
    if (!m->module && !cx_symbols_toggle(s, base, 1)) return NULL;
    cx_symbol_list *list = calloc(1, sizeof(*list));
    if (!list) return NULL;
    if (!m->generation) m->generation = ++s->generation;
    list->generation = m->generation;
    list->base = base;
    enum_context ctx = {list, s->options.demangle};
    list->incomplete = xxsym_module_enum_symbols(m->module, NULL, collect_entry, &ctx) != XXSYM_OK;
    if (list->count > 1) qsort(list->entries, list->count, sizeof(cx_symbol_entry), entry_order);
    size_t n = 0;
    for (size_t i = 0; i < list->count; ++i) {
        cx_symbol_entry *e = &list->entries[i];
        if (n && !entry_order(&list->entries[n - 1], e)) {
            if (e->size > list->entries[n - 1].size) list->entries[n - 1].size = e->size;
            free(e->name);
            free(e->raw_name);
        } else list->entries[n++] = *e;
    }
    list->count = n;
    return list;
}
