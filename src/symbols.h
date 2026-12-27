/* Copyright (c) 2026 hors<horsicq@gmail.com>. SPDX-License-Identifier: MIT */
#ifndef CXDEBUGGER_SYMBOLS_H
#define CXDEBUGGER_SYMBOLS_H
#include "snapshot.h"

#define CX_SYMBOL_DIRS 64
typedef struct {
    int automatic, elf, dwarf, lines, offsets, demangle;
    char paths[8192];
} cx_symbol_options;

struct xxdebug;
typedef struct cx_symbol_image {
    struct xxsym_module *module;
    uint64_t base, size, mapped_size, code, generation;
    uint64_t mapping_id; /* Stable across symbol reloads, distinct across module reloads. */
    unsigned sources;
    uint32_t load_id; /* PE loader instance, independent of symbol generation. */
    char path[4096];
    int attempted, seen, unloaded, pe;
    struct cx_symbol_image *next;
} cx_symbol_image;

typedef struct {
    cx_symbol_options options;
    cx_symbol_image main;
    int manual;
    uint64_t generation;
} cx_symbols;

typedef struct {
    uint64_t base, size, code, generation, mapping_id;
    int loaded, can_load;
    const char *status;
    char path[4096];
} cx_module_row;

typedef struct {
    uint64_t address, size;
    char *name;
    char *raw_name; /* Owned linker name, NULL if identical to the display name. */
    const char *type;
    int addressable, executable;
} cx_symbol_entry;

typedef struct {
    uint64_t base, generation;
    size_t count, capacity;
    cx_symbol_entry *entries;
    int incomplete;
} cx_symbol_list;

cx_symbol_list *cx_symbols_enumerate(cx_symbols *s, uint64_t base);
void cx_symbol_list_free(cx_symbol_list *list);
cx_module_row *cx_symbols_rows(const cx_symbols *s, size_t *count);
int cx_symbols_toggle(cx_symbols *s, uint64_t base, int enable);
void cx_symbols_add(cx_symbols *s, const char *path, uint64_t base, uint64_t size);
void cx_symbols_remove(cx_symbols *s, uint64_t base);
void cx_symbols_sync_guest(cx_symbols *s, struct xxdebug *debugger);
void cx_symbols_image(cx_symbols *s, const char *path, uint64_t base);
void cx_symbols_configure(cx_symbols *s, const cx_symbol_options *options, int manual);
/* Owned snapshot data. Never retain pointers into a provider after a stop. */
typedef struct {
    char data[16384];
    size_t used;
} cx_source_paths;

typedef struct {
    uint32_t source_ref, source_line; /* one-based path offset, zero if unavailable */
    char module[80], function[192], source[144], offset[24];
} cx_location_detail;

void cx_symbols_location(cx_symbols *s, uint64_t pc, int caller, char out[CX_PREVIEW_SIZE], cx_location_detail *detail, cx_source_paths *paths);
const char *cx_symbols_guest_label(cx_symbols *s, uint64_t address, char out[CX_COMMENT_SIZE]);
void cx_symbols_sync_native(cx_symbols *s, struct xxdebug *debugger);
void cx_symbols_console_name(cx_symbols *s, uint64_t address, int qualified, char out[CX_PREVIEW_SIZE]);
void cx_symbols_name(cx_symbols *s, uint64_t address, char out[CX_PREVIEW_SIZE]);
void cx_symbols_annotate(cx_symbols *s, struct xxdebug *debugger, cxdebugger_snapshot *snapshot);
#endif
