/* SPDX-License-Identifier: MIT */
#include "breakpoint_store.h"
#include <glib.h>
#include <glib/gstdio.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

enum { MAX_POINTS = 16384, MAX_BYTES = 32 * 1024 * 1024 };

#ifdef __linux__
#include "linux_maps.h"
#include <elf.h>
#include <limits.h>
#include <unistd.h>
#include <sys/sysmacros.h>
#endif

typedef struct {
    guint64 start, end;
} Mapping;

typedef struct {
    GArray *mappings;
    GArray *data;
    GArray *writable;
    guint64 tls_distance, tls_size;
    GPtrArray *watches;
    guint64 base;
    char *path;
    gboolean existed;
    GPtrArray *libraries;
    char *directory;
    gboolean unloading;
    xxdebug *debugger;
    uint32_t entry[4], tls_entry;
    GArray *calls;
    GHashTable *allocations;
    gboolean heap_failed;
} Store;

static void close_store(void *handle);

static gboolean in_ranges(const GArray *ranges, guint64 address, guint64 size)
{
    for (guint i = 0; i < ranges->len; ++i) {
        Mapping m = g_array_index(ranges, Mapping, i);
        if (address >= m.start && address < m.end && size <= m.end - address) return TRUE;
    }
    return FALSE;
}

static gboolean data_watch(guint64 type)
{
    return type == XXDEBUG_BP_HW_WRITE || type == XXDEBUG_BP_HW_ACCESS || type == XXDEBUG_BP_HW_READ;
}

static gboolean owns_point(const Store *store, guint64 address, guint64 size, guint64 type)
{
    if (in_ranges(store->mappings, address, size)) return TRUE;
    return store->data && data_watch(type) && in_ranges(store->data, address, size);
}

/* The same COM image can have different linear addresses under each engine.
 * Bind the record to the bytes at launch, not the file found at shutdown. */
static char *project_name(const char *program, const char *source, int engine, int format)
{
    FILE *input = g_fopen(source, "rb");
    if (!input) return NULL;
    GChecksum *hash = g_checksum_new(G_CHECKSUM_SHA256);
#if GLIB_CHECK_VERSION(2, 58, 0)
    char *absolute = g_canonicalize_filename(program, NULL);
#else
    char *cwd = g_get_current_dir();
    char *absolute = g_path_is_absolute(program) ? g_strdup(program) : g_build_filename(cwd, program, NULL);
    g_free(cwd);
#endif
    g_checksum_update(hash, (const guchar *)absolute, strlen(absolute) + 1);
    g_free(absolute);
    guchar buffer[32768];
    size_t n;
    while ((n = fread(buffer, 1, sizeof(buffer), input)) != 0) g_checksum_update(hash, buffer, n);
    gboolean ok = !ferror(input);
    fclose(input);
    char *path = NULL;
    if (ok) {
        path = g_strdup_printf("%d-%d-%s.ini", engine, format, g_checksum_get_string(hash));
    }
    g_checksum_free(hash);
    return path;
}

static char *project_path(const char *program, const char *source, int engine, int format)
{
    char *name = project_name(program, source, engine, format);
    if (!name) return NULL;
    char *path = g_build_filename(g_get_user_config_dir(), "CXDebugger", "breakpoints", name, NULL);
    g_free(name);
    return path;
}

#ifdef __linux__
typedef struct {
    GStatBuf image;
    Store *store;
    guint64 limit;
} ImageScan;

static void collect_mapping(const cx_linux_region *row, void *user)
{
    ImageScan *scan = user;
    if (row->inode != scan->image.st_ino || row->device_major != major(scan->image.st_dev) ||
        row->device_minor != minor(scan->image.st_dev)) return;
    /* A loader reports a library as soon as its code is mapped. Later
     * data/RELRO segments may still be absent or remapped by the loader. */
    if (scan->limit && (row->start < scan->store->base || row->start >= scan->limit || row->perms[2] != 'x')) return;
    Mapping mapping = {row->start, row->end};
    g_array_append_val(scan->store->mappings, mapping);
    if (scan->store->writable && row->perms[1] == 'w')
        g_array_append_val(scan->store->writable, mapping);
    scan->store->base = MIN(scan->store->base, row->start);
}

/* The executable's static TLS block precedes FS on glibc x86-64.
 * Do not scan the TCB, the DTV or arbitrary library TLS. */
static void read_tls_layout(Store *store, const char *exe)
{
    FILE *f = g_fopen(exe, "rb");
    if (!f) return;
    Elf64_Ehdr h;
    if (fread(&h, sizeof(h), 1, f) == 1 && !memcmp(h.e_ident, ELFMAG, SELFMAG) &&
        h.e_ident[EI_CLASS] == ELFCLASS64 && h.e_ident[EI_DATA] == ELFDATA2LSB &&
        h.e_machine == EM_X86_64 && h.e_phentsize == sizeof(Elf64_Phdr) &&
        h.e_phnum <= 1024 && h.e_phoff <= G_MAXLONG && !fseek(f, (long)h.e_phoff, SEEK_SET)) {
        Elf64_Phdr ph;
        for (unsigned i = 0; i < h.e_phnum && fread(&ph, sizeof(ph), 1, f) == 1; ++i) {
            if (ph.p_type != PT_TLS || !ph.p_align || ph.p_align > 65536 ||
                (ph.p_align & (ph.p_align - 1)) || ph.p_memsz > 65536 || ph.p_memsz < 8) continue;
            guint64 mask = ph.p_align - 1, skew = ph.p_vaddr & mask;
            store->tls_distance = ((ph.p_memsz + skew + mask) & ~mask) - skew;
            store->tls_size = ph.p_memsz;
            break;
        }
    }
    fclose(f);
}

/* Snapshot at process creation. /proc may already be gone when saving.
 * Use the kernel's executable handle for both identity and contents. */
static char *native_project(Store *store, uint64_t pid)
{
    char exe[64];
    g_snprintf(exe, sizeof(exe), "/proc/%" PRIu64 "/exe", pid);
    ImageScan scan = {0};
    scan.store = store;
    if (!pid || g_stat(exe, &scan.image) || !S_ISREG(scan.image.st_mode)) return NULL;
    store->mappings = g_array_new(FALSE, FALSE, sizeof(Mapping));
    read_tls_layout(store, exe);
    store->writable = g_array_new(FALSE, FALSE, sizeof(Mapping));
    store->base = UINT64_MAX;
    if (!cx_read_maps(pid, collect_mapping, &scan) || !store->mappings->len) return NULL;
    char *name = g_file_read_link(exe, NULL);
    char *path = name ? project_path(name, exe, 0, 0) : NULL;
    g_free(name);
    return path;
}
#endif

static gboolean number(GKeyFile *file, const char *group, const char *key, guint64 limit, guint64 *value)
{
    char *s = g_key_file_get_value(file, group, key, NULL);
    char *end = NULL;
    errno = 0;
    guint64 n = s ? g_ascii_strtoull(s, &end, 10) : 0;
    gboolean ok = s && g_ascii_isdigit(*s) && !errno && !*end && n <= limit;
    g_free(s);
    *value = n;
    return ok;
}

#ifdef __linux__
/* Dynamic addresses have no stable module offset. Keep unresolved records
 * across sessions, and only bind them in a matching stopped context. */
enum { GLOBAL_STACK = 1, GLOBAL_HEAP, FRAME_SLOT, FRAME_POINTER, SP_SLOT, SP_POINTER, WORKER_FRAME, WORKER_TLS, MAIN_TLS, DSO_TLS };
typedef struct {
    guint64 base, modid, size;
} TlsImage;
typedef struct {
    guint64 kind, offset, site, size, address, frame;
    uint32_t id, slot_id;
    guint64 slot, moving, retired, verified;
    guint64 moving_tid, moving_sp, prior_pointer;
    char owner[16];
    char module[73];
    TlsImage image;
    gboolean tls_ready;
    uint64_t tls_tid; /* live binding only, never persisted */
    GKeyFile *pending;
} Watch;

static void free_watch(void *item)
{
    Watch *w = item;
    if (w->pending) g_key_file_unref(w->pending);
    g_free(w);
}

static void copy_group(GKeyFile *dst, const char *to, GKeyFile *src, const char *from)
{
    gchar **keys = g_key_file_get_keys(src, from, NULL, NULL);
    for (gchar **key = keys; key && *key; ++key) {
        char *value = g_key_file_get_value(src, from, *key, NULL);
        g_key_file_set_value(dst, to, *key, value);
        g_free(value);
    }
    g_strfreev(keys);
}

static gboolean load_watch(Store *store, GKeyFile *file, const char *group)
{
    Watch w = {0};
    guint64 type;
    if (!store->watches || !number(file, group, "Anchor", DSO_TLS, &w.kind) || !w.kind ||
        !number(file, group, "Type", UINT32_MAX, &type) || !data_watch(type) ||
        !number(file, group, "Size", 8, &w.size) || !w.size || (w.size & (w.size - 1)) ||
        !number(file, group, "Offset", UINT64_MAX - store->base, &w.offset) ||
        !number(file, group, "Site", UINT64_MAX - store->base, &w.site)) return FALSE;
    guint64 mode, count, hits, enabled, encoding, after_init;
    if (!number(file, group, "Policy", XXDEBUG_BP_HIT_COUNT, &mode) ||
        !number(file, group, "Count", UINT64_MAX, &count) ||
        !number(file, group, "Hits", UINT64_MAX, &hits) ||
        !number(file, group, "Enabled", 1, &enabled) ||
        !number(file, group, "AfterInit", 1, &after_init) ||
        !number(file, group, "Encoding", XXDEBUG_SW_DEFAULT, &encoding) ||
        (mode == XXDEBUG_BP_HIT_COUNT && hits >= count)) return FALSE;
    if (w.kind <= GLOBAL_HEAP) {
        if (w.site || w.offset % 4 || !in_ranges(store->writable, store->base + w.offset, 1)) return FALSE;
    } else if (w.kind == DSO_TLS) {
        char *key = g_key_file_get_string(file, group, "TlsModule", NULL);
        char *owner = g_key_file_get_string(file, group, "ThreadName", NULL);
        gboolean ok = key && strlen(key) == 72 && g_str_has_prefix(key, "0-0-") && g_str_has_suffix(key, ".ini") &&
                      strspn(key + 4, "0123456789abcdef") == 64 && owner && strlen(owner) < sizeof(w.owner) &&
                      g_utf8_validate(owner, -1, NULL) && !w.site && !(w.offset % 8) && w.offset <= 65528;
        if (ok) {
            g_strlcpy(w.module, key, sizeof(w.module));
            g_strlcpy(w.owner, owner, sizeof(w.owner));
        }
        g_free(owner);
        g_free(key);
        if (!ok) return FALSE;
    } else if (w.kind == MAIN_TLS) {
        if (w.site || w.offset > 65536 || w.offset % 8 || w.offset + 8 > store->tls_size) return FALSE;
    } else if (w.kind >= WORKER_FRAME) {
        char *owner = g_key_file_get_string(file, group, "ThreadName", NULL);
        gboolean valid = owner && *owner && strlen(owner) < sizeof(w.owner) && g_utf8_validate(owner, -1, NULL);
        if (valid) g_strlcpy(w.owner, owner, sizeof(w.owner));
        g_free(owner);
        if (!valid || w.offset % 8 || w.offset > 65536) return FALSE;
        if (w.kind == WORKER_TLS) {
            if (w.site || w.offset + 8 > store->tls_size) return FALSE;
        } else if (!w.offset || (w.site && !in_ranges(store->mappings, store->base + w.site, 1))) return FALSE;
    } else if (w.offset > 65536 || (w.kind >= SP_SLOT && w.offset >= 4096) ||
               (w.kind < SP_SLOT && !w.offset) || !in_ranges(store->mappings, store->base + w.site, 1)) return FALSE;
    char *condition = g_key_file_get_string(file, group, "Condition", NULL);
    char *log = g_key_file_get_string(file, group, "Log", NULL);
    gboolean valid = condition && log && xxdebug_validate_condition(condition, NULL) == XXDEBUG_OK &&
                     xxdebug_validate_log_template(log, NULL) == XXDEBUG_OK;
    g_free(condition);
    g_free(log);
    if (!valid) return FALSE;
    w.pending = g_key_file_new();
    copy_group(w.pending, "Watch", file, group);
    Watch *record = g_new(Watch, 1);
    *record = w;
    g_ptr_array_add(store->watches, record);
    return TRUE;
}

static Watch *watch_for(const Store *store, const xxdebug_breakpoint *point)
{
    if (!store->watches || !data_watch(point->type)) return NULL;
    for (guint i = 0; i < store->watches->len; ++i) {
        Watch *w = g_ptr_array_index(store->watches, i);
        if (w->id == point->id && w->address == point->address) return w;
    }
    return NULL;
}

static void write_anchor(GKeyFile *file, const char *group, const Watch *w)
{
    g_key_file_set_uint64(file, group, "Anchor", w->kind);
    if (w->kind == DSO_TLS) g_key_file_set_string(file, group, "TlsModule", w->module);
    if (w->owner[0] || w->kind == DSO_TLS) g_key_file_set_string(file, group, "ThreadName", w->owner);
    g_key_file_set_uint64(file, group, "Site", w->site);
    g_key_file_set_uint64(file, group, "Offset", w->offset);
}
#endif

static gboolean restore_one(const Store *store, GKeyFile *file, const char *group, xxdebug *d, uint32_t *id, guint64 resolved)
{
    guint64 type, address, size, mode, count, hits, encoding, enabled, after_init;
    if (!number(file, group, "Type", UINT32_MAX, &type) ||
        !number(file, group, store->mappings ? "Offset" : "Address", UINT64_MAX, &address) ||
        !number(file, group, "Size", UINT32_MAX, &size) ||
        !number(file, group, "Policy", XXDEBUG_BP_HIT_COUNT, &mode) ||
        !number(file, group, "Count", UINT64_MAX, &count) ||
        !number(file, group, "Hits", UINT64_MAX, &hits) ||
        !number(file, group, "Encoding", XXDEBUG_SW_HLT, &encoding) ||
        !number(file, group, "Enabled", 1, &enabled) ||
        !number(file, group, "AfterInit", 1, &after_init)) return FALSE;
    if (resolved) address = resolved;
    else if (store->mappings) {
        if (address > UINT64_MAX - store->base) return FALSE;
        address += store->base;
        if (!owns_point(store, address, size, type)) return FALSE;
    }
    char *condition = g_key_file_get_string(file, group, "Condition", NULL);
    char *log = g_key_file_get_string(file, group, "Log", NULL);
    xxdebug_bp_policy policy = {(uint32_t)mode, count};
    xxdebug_bp_flags flags = (enabled ? 0 : XXDEBUG_BPF_DISABLED) | (after_init ? XXDEBUG_BPF_AFTER_INIT : 0);
    gboolean ok = condition && log &&
        xxdebug_set_breakpoint_ex(d, (uint32_t)type, address, (uint32_t)size, flags, &policy, (uint32_t)encoding, id) == XXDEBUG_OK &&
        xxdebug_set_breakpoint_condition(d, *id, condition) == XXDEBUG_OK &&
        xxdebug_set_breakpoint_log(d, *id, log) == XXDEBUG_OK &&
        xxdebug_restore_breakpoint_hits(d, *id, hits) == XXDEBUG_OK;
    g_free(condition);
    g_free(log);
    return ok;
}

static gboolean restore_points(xxdebug *d, Store *store)
{
    const char *path = store->path;
    GStatBuf st;
    gboolean exists = !g_stat(path, &st);
    gboolean ok = !exists && errno == ENOENT;
    if (exists && st.st_size > 0 && st.st_size <= MAX_BYTES && S_ISREG(st.st_mode)) {
        GKeyFile *file = g_key_file_new();
        guint64 version, n;
        ok = g_key_file_load_from_file(file, path, G_KEY_FILE_NONE, NULL) &&
             number(file, "Project", "Version", 3, &version) &&
             (version == (store->mappings ? 2u : 1u) || (version == 3 && store->watches)) &&
             number(file, "Project", "Points", MAX_POINTS, &n) && n > 0;
        if (ok) {
            /* Empty sets have no file. An understated count would silently
             * discard the remaining groups at the next save. */
            gsize groups;
            char **names = g_key_file_get_groups(file, &groups);
            ok = groups == n + 1;
            g_strfreev(names);
        }
        if (ok) {
            uint32_t *ids = g_new0(uint32_t, n);
            for (guint i = 0; i < n && ok; ++i) {
                char group[32];
                g_snprintf(group, sizeof(group), "Breakpoint %u", i);
#ifdef __linux__
                if (version == 3 && g_key_file_has_key(file, group, "Anchor", NULL)) {
                    ok = load_watch(store, file, group);
                    continue;
                }
#endif
                ok = restore_one(store, file, group, d, &ids[i], 0);
            }
            /* Never leave a partial set active or overwrite an unreadable file. */
            if (!ok) for (guint i = 0; i < n; ++i) if (ids[i]) xxdebug_remove_breakpoint(d, ids[i]);
            g_free(ids);
        }
        g_key_file_free(file);
    }
    store->existed = exists;
    return ok;
}

static void *load(xxdebug *d, const char *program, int engine, int format)
{
    Store *store = g_new0(Store, 1);
#ifdef __linux__
    if (!engine) store->path = native_project(store, xxdebug_pid(d));
    else
#endif
    if (program) store->path = project_path(program, program, engine, format);
    char *path = store->path;
    if (!path) {
        close_store(store);
        return NULL;
    }
#ifdef __linux__
    if (!engine) store->watches = g_ptr_array_new_with_free_func(free_watch);
#endif
    if (!restore_points(d, store)) {
        close_store(store);
        return NULL;
    }
#ifdef __linux__
    if (!engine) {
        store->directory = g_strconcat(path, ".modules", NULL);
        store->libraries = g_ptr_array_new_with_free_func(close_store);
    }
#endif
    return store;
}

static gboolean write_fields(xxdebug *d, const Store *store, const xxdebug_breakpoint *p, GKeyFile *file, const char *group)
{
    xxdebug_bp_policy policy;
    xxdebug_sw_encoding encoding;
    const char *condition = xxdebug_get_breakpoint_condition(d, p->id);
    const char *log = xxdebug_get_breakpoint_log(d, p->id);
    if (!condition || !log || xxdebug_get_breakpoint_policy(d, p->id, &policy) != XXDEBUG_OK ||
        xxdebug_get_breakpoint_encoding(d, p->id, &encoding) != XXDEBUG_OK) return FALSE;
    g_key_file_set_uint64(file, group, "Type", p->type);
    g_key_file_set_uint64(file, group, "Size", p->size);
    g_key_file_set_uint64(file, group, "Policy", policy.mode);
    g_key_file_set_uint64(file, group, "Count", policy.count);
    g_key_file_set_uint64(file, group, "Hits", p->hit_count);
    g_key_file_set_uint64(file, group, "Encoding", encoding);
    g_key_file_set_integer(file, group, "Enabled", p->enabled || (store->unloading && xxdebug_breakpoint_patch_lost(d, p->id)));
    g_key_file_set_integer(file, group, "AfterInit", !!(p->flags & XXDEBUG_BPF_AFTER_INIT));
    g_key_file_set_string(file, group, "Condition", condition);
    g_key_file_set_string(file, group, "Log", log);
    return TRUE;
}

static gboolean save_points(xxdebug *d, Store *store)
{
    size_t n = 0;
    if (xxdebug_list_breakpoints(d, NULL, 0, &n) != XXDEBUG_OK || n > MAX_POINTS) return FALSE;
    xxdebug_breakpoint *points = g_new(xxdebug_breakpoint, n);
    gboolean ok = xxdebug_list_breakpoints(d, points, n, &n) == XXDEBUG_OK;
    GKeyFile *file = g_key_file_new();
    g_key_file_set_integer(file, "Project", "Version", store->mappings ? 2 : 1);
    unsigned saved = 0;
#ifdef __linux__
    if (store->watches && store->watches->len) {
        g_key_file_set_integer(file, "Project", "Version", 3);
        for (guint j = 0; j < store->watches->len; ++j) {
            Watch *w = g_ptr_array_index(store->watches, j);
            if (!w->pending) continue;
            char group[32];
            g_snprintf(group, sizeof(group), "Breakpoint %u", saved++);
            copy_group(file, group, w->pending, "Watch");
        }
    }
#endif
    for (size_t i = 0; ok && i < n; ++i) {
        const xxdebug_breakpoint *p = &points[i];
        gboolean include = !store->mappings || owns_point(store, p->address, p->size, p->type);
#ifdef __linux__
        Watch *w = watch_for(store, p);
        if (w) include = TRUE;
#endif
        if (!include) continue;
        if (saved >= MAX_POINTS) { ok = FALSE; break; }
        char group[32];
        g_snprintf(group, sizeof(group), "Breakpoint %u", saved++);
#ifdef __linux__
        if (w) write_anchor(file, group, w);
        else
#endif
            g_key_file_set_uint64(file, group, store->mappings ? "Offset" : "Address", p->address - store->base);
        ok = write_fields(d, store, p, file, group);
    }
    g_free(points);
    if (ok && !saved && store->existed) {
        if (g_unlink(store->path) && errno != ENOENT) ok = FALSE;
        if (ok) {
            store->existed = FALSE;
            if (store->directory && !store->libraries) {
                /* Remove only empty module indexes, never other versions. */
                char *parent = g_path_get_dirname(store->directory);
                g_rmdir(store->directory);
                g_rmdir(parent);
                g_free(parent);
            }
        }
    } else if (ok && saved) {
        g_key_file_set_uint64(file, "Project", "Points", saved);
        char *dir = g_path_get_dirname(store->path);
        gsize length;
        char *data = g_key_file_to_data(file, &length, NULL);
        ok = data && length <= MAX_BYTES && !g_mkdir_with_parents(dir, 0700);
#if GLIB_CHECK_VERSION(2, 66, 0)
        if (ok) ok = g_file_set_contents_full(store->path, data, length, G_FILE_SET_CONTENTS_CONSISTENT, 0600, NULL);
#else
        if (ok) ok = g_file_set_contents(store->path, data, length, NULL);
#endif
        if (ok) store->existed = TRUE;
        g_free(data);
        g_free(dir);
    }
    g_key_file_free(file);
    return ok;
}

static int save(xxdebug *debugger, void *handle)
{
    Store *store = handle;
    gboolean ok = save_points(debugger, store);
    if (store->libraries) {
        for (guint i = 0; i < store->libraries->len; ++i)
            if (!save_points(debugger, g_ptr_array_index(store->libraries, i))) ok = FALSE;
    }
    if (!ok) g_printerr("CXDebugger: cannot save breakpoints in %s\n", store->path);
    return ok;
}

static void close_store(void *handle)
{
    Store *store = handle;
    if (store->debugger) xxdebug_set_heap_observer(store->debugger, NULL, NULL);
    if (store->calls) g_array_free(store->calls, TRUE);
    if (store->allocations) g_hash_table_unref(store->allocations);
    if (store->watches) g_ptr_array_free(store->watches, TRUE);
    if (store->writable) g_array_free(store->writable, TRUE);
    if (store->data) g_array_free(store->data, TRUE);
    if (store->mappings) g_array_free(store->mappings, TRUE);
    if (store->libraries) g_ptr_array_free(store->libraries, TRUE);
    g_free(store->directory);
    g_free(store->path);
    g_free(store);
}

#ifdef __linux__
typedef struct {
    Store *project;
    xxdebug *debugger;
    xxdebug_breakpoint *points;
    size_t count;
    gboolean ok;
    const xxdebug_event *event;
    GArray *tails;
} LibraryScan;

/* Only inspect libraries adjacent to an anonymous watchpoint. A stack
 * or heap watchpoint must not trigger an ELF scan of every loaded DSO. */
static void watch_tail(const cx_linux_region *row, void *user)
{
    LibraryScan *scan = user;
    if (row->inode || *row->path) return;
    for (size_t i = 0; i < scan->count; ++i) {
        const xxdebug_breakpoint *p = &scan->points[i];
        if (p->address >= row->start && p->address < row->end && data_watch(p->type)) {
            g_array_append_val(scan->tails, row->start);
            return;
        }
    }
}

/* The Linux load event can precede the final data mappings. Hardware
 * watchpoints need only a virtual address, so arm them before constructors
 * run. Use p_memsz for zero-filled .bss and exclude padding between loads. */
static void library_data(Store *lib, const char *path, guint64 code)
{
    FILE *f = g_fopen(path, "rb");
    if (!f) return;
    unsigned char ident[EI_NIDENT];
    guint64 offset, bias = 0;
    guint count, size;
    gboolean found = FALSE;
    if (fread(ident, 1, sizeof(ident), f) != sizeof(ident) || memcmp(ident, ELFMAG, SELFMAG) ||
        ident[EI_DATA] != ELFDATA2LSB) goto done;
    rewind(f);
    if (ident[EI_CLASS] == ELFCLASS64) {
        Elf64_Ehdr h;
        if (fread(&h, sizeof(h), 1, f) != 1 || h.e_type != ET_DYN || h.e_phentsize != sizeof(Elf64_Phdr)) goto done;
        offset = h.e_phoff;
        count = h.e_phnum;
        size = sizeof(Elf64_Phdr);
    } else if (ident[EI_CLASS] == ELFCLASS32) {
        Elf32_Ehdr h;
        if (fread(&h, sizeof(h), 1, f) != 1 || h.e_type != ET_DYN || h.e_phentsize != sizeof(Elf32_Phdr)) goto done;
        offset = h.e_phoff;
        count = h.e_phnum;
        size = sizeof(Elf32_Phdr);
    } else goto done;
    if (!count || count > 65536u / size || offset > LONG_MAX || fseek(f, (long)offset, SEEK_SET)) goto done;
    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0) goto done;
    GArray *ranges = g_array_new(FALSE, FALSE, sizeof(Mapping));
    for (guint i = 0; i < count; ++i) {
        Elf64_Phdr p;
        if (ident[EI_CLASS] == ELFCLASS64) {
            if (fread(&p, sizeof(p), 1, f) != 1) goto failed;
        } else {
            Elf32_Phdr q;
            if (fread(&q, sizeof(q), 1, f) != 1) goto failed;
            p.p_type = q.p_type;
            p.p_offset = q.p_offset;
            p.p_vaddr = q.p_vaddr;
            p.p_filesz = q.p_filesz;
            p.p_memsz = q.p_memsz;
            p.p_flags = q.p_flags;
        }
        if (p.p_type != PT_LOAD || !p.p_memsz) continue;
        if (p.p_filesz > p.p_memsz || p.p_vaddr > UINT64_MAX - p.p_memsz) goto failed;
        if (p.p_flags & PF_X) {
            guint64 start = p.p_vaddr - p.p_vaddr % page;
            if (code >= start && p.p_offset - p.p_offset % page == code - lib->base) {
                bias = code - start;
                found = TRUE;
            }
        } else if (p.p_flags & (PF_R | PF_W)) {
            Mapping range = {p.p_vaddr, p.p_vaddr + p.p_memsz};
            g_array_append_val(ranges, range);
        }
    }
    if (!found) goto failed;
    for (guint i = 0; i < ranges->len; ++i) {
        Mapping *range = &g_array_index(ranges, Mapping, i);
        if (range->end > UINT64_MAX - bias || range->start + bias < lib->base) goto failed;
        range->start += bias;
        range->end += bias;
    }
    lib->data = ranges;
    goto done;
failed:
    g_array_free(ranges, TRUE);
done:
    fclose(f);
}

/* Only fingerprint libraries with saved points or a user breakpoint.
 * The path index avoids reading unrelated libraries at every startup. */
static void bind_library(void *user, const char *path, uint64_t base, uint64_t end, uint64_t code)
{
    LibraryScan *scan = user;
    Store *project = scan->project;
    if (scan->event && scan->event->kind == XXDEBUG_EVENT_MODULE_LOADED && scan->event->u.module.base != base) return;
    if (!code || !path || !g_path_is_absolute(path) || in_ranges(project->mappings, code, 1)) return;
    for (guint i = 0; i < project->libraries->len; ++i) {
        Store *active = g_ptr_array_index(project->libraries, i);
        if (active->base == base) return;
    }
    gboolean requested = FALSE;
    for (size_t i = 0; i < scan->count; ++i) {
        guint64 address = scan->points[i].address;
        if (address >= base && address < end) requested = TRUE;
    }
    for (guint i = 0; scan->tails && i < scan->tails->len; ++i)
        if (end == g_array_index(scan->tails, guint64, i)) requested = TRUE;
    char *key = g_compute_checksum_for_string(G_CHECKSUM_SHA256, path, -1);
    char *dir = g_build_filename(project->directory, key, NULL);
    g_free(key);
    gboolean indexed = g_file_test(dir, G_FILE_TEST_IS_DIR);
    if (!requested && !indexed) {
        g_free(dir);
        return;
    }
    Store *lib = g_new0(Store, 1);
    ImageScan image = {0};
    image.store = lib;
    image.limit = end;
    lib->base = base;
    lib->mappings = g_array_new(FALSE, FALSE, sizeof(Mapping));
    if (g_stat(path, &image.image) || !S_ISREG(image.image.st_mode) ||
        !cx_read_maps(xxdebug_pid(scan->debugger), collect_mapping, &image)) goto done;
    if (!in_ranges(lib->mappings, code, 1)) goto done;
    library_data(lib, path, code);
    requested = FALSE;
    for (size_t i = 0; i < scan->count; ++i) {
        const xxdebug_breakpoint *p = &scan->points[i];
        if (owns_point(lib, p->address, p->size, p->type)) requested = TRUE;
    }
    if (!requested && !indexed) goto done;
    char *name = project_name(path, path, 0, 0);
    if (!name) goto done;
    lib->directory = g_strdup(dir);
    lib->path = g_build_filename(dir, name, NULL);
    g_free(name);
    if (!requested && !g_file_test(lib->path, G_FILE_TEST_EXISTS)) goto done;
    if (restore_points(scan->debugger, lib)) {
        g_ptr_array_add(project->libraries, lib);
        lib = NULL;
    } else scan->ok = FALSE;
done:
    if (lib) close_store(lib);
    g_free(dir);
}

/* The core has already retired missing software patches at an unload
 * stop. Keep the user's enabled state and retire stale hardware slots too. */
static void start_allocator(Store *s, xxdebug *d);
static gboolean needs_allocator(Store *s);

static gboolean needs_dso(const Store *s);
static gboolean update_dso(Store *s, xxdebug *d, const xxdebug_event *event);

static int modules(xxdebug *d, void *handle, const xxdebug_event *event)
{
    Store *project = handle;
    if (!project->libraries) return 0;
    if (event && event->kind == XXDEBUG_EVENT_MODULE_LOADED) start_allocator(project, d);
    gboolean dynamic = needs_dso(project);
    if (dynamic && !update_dso(project, d, event)) return -1;
    gboolean waiting = dynamic || (needs_allocator(project) && !project->entry[0] && !project->heap_failed);
    if (event && !project->libraries->len && !g_file_test(project->directory, G_FILE_TEST_IS_DIR)) return waiting;
    LibraryScan scan = {project, d, NULL, 0, TRUE, event, NULL};
    if (!event || event->kind == XXDEBUG_EVENT_MODULE_UNLOADED) {
        if (xxdebug_list_breakpoints(d, NULL, 0, &scan.count) != XXDEBUG_OK || scan.count > MAX_POINTS) return -1;
        scan.points = g_new(xxdebug_breakpoint, scan.count);
        if (xxdebug_list_breakpoints(d, scan.points, scan.count, &scan.count) != XXDEBUG_OK) {
            g_free(scan.points);
            return -1;
        }
    }
    if (event && event->kind == XXDEBUG_EVENT_MODULE_UNLOADED) {
        for (guint i = 0; i < project->libraries->len; ++i) {
            Store *lib = g_ptr_array_index(project->libraries, i);
            if (lib->base != event->u.module.base) continue;
            lib->unloading = TRUE;
            if (!save_points(d, lib)) scan.ok = FALSE;
            for (size_t j = 0; j < scan.count; ++j) {
                xxdebug_breakpoint *p = &scan.points[j];
                if (owns_point(lib, p->address, p->size, p->type) && xxdebug_remove_breakpoint(d, p->id) != XXDEBUG_OK) scan.ok = FALSE;
            }
            g_ptr_array_remove_index(project->libraries, i);
            break;
        }
    } else {
        for (size_t i = 0; i < scan.count; ++i) {
            if (!data_watch(scan.points[i].type)) continue;
            scan.tails = g_array_new(FALSE, FALSE, sizeof(guint64));
            cx_read_maps(xxdebug_pid(d), watch_tail, &scan);
            break;
        }
        if (!xxdebug_visit_linux_modules_ex(d, bind_library, &scan)) scan.ok = FALSE;
        if (scan.tails) g_array_free(scan.tails, TRUE);
    }
    g_free(scan.points);
    if (!scan.ok) return -1;
    return waiting || project->libraries->len || g_file_test(project->directory, G_FILE_TEST_IS_DIR);
}
#else
#define modules NULL
#endif

#ifdef __linux__
typedef struct {
    Mapping stack, heap;
    guint64 sp, bp, pc;
    unsigned width;
} WatchContext;

static void watch_mapping(const cx_linux_region *row, void *user)
{
    WatchContext *ctx = user;
    if (row->perms[0] != 'r' || row->perms[1] != 'w') return;
    if (!strcmp(row->path, "[stack]")) ctx->stack = (Mapping){row->start, row->end};
    if (!strcmp(row->path, "[heap]")) ctx->heap = (Mapping){row->start, row->end};
}

static gboolean contains(Mapping m, guint64 address, guint64 size)
{
    return address >= m.start && address < m.end && size <= m.end - address;
}

static guint64 pointer_at(xxdebug *d, guint64 slot, unsigned width)
{
    guint64 value = 0;
    size_t got;
    return xxdebug_read_memory(d, slot, &value, width, &got) == XXDEBUG_OK && got == width ? value : 0;
}

/* Only accept exact aligned pointers. No guesses based on distance from
 * brk, stack top or an adjacent allocation. */
static guint64 pointer_slot(xxdebug *d, Mapping m, unsigned width, guint64 address)
{
    guint64 words[512];
    guint64 found = 0;
    for (guint64 start = m.start; start < m.end;) {
        size_t got, n = MIN(m.end - start, sizeof(words));
        if (xxdebug_read_memory(d, start, words, n, &got) != XXDEBUG_OK || got != n) return 0;
        for (size_t i = 0; i + width <= n; i += width) {
            guint64 value = 0;
            memcpy(&value, (char *)words + i, width);
            if (value != address) continue;
            if (found) return 0;
            found = start + i;
        }
        start += n;
    }
    return found;
}

/* A pthread arena generally resides outside [heap]. For an existing
 * allocation on Attach, require a private anonymous mapping, an exact
 * global reference and a plausible live glibc non-main-arena chunk. */
typedef struct {
    guint64 address, size;
    gboolean mapped, libc;
} ArenaCheck;

static void arena_mapping(const cx_linux_region *row, void *user)
{
    ArenaCheck *check = user;
    if (g_str_has_suffix(row->path, "/libc.so.6")) check->libc = TRUE;
    if ((!row->path[0] || g_str_has_prefix(row->path, "[anon: glibc: malloc arena")) &&
        !strcmp(row->perms, "rw-p") && row->end - row->start >= 16 &&
        check->address >= row->start + 16 && check->address < row->end &&
        check->size <= row->end - check->address) check->mapped = TRUE;
}

static gboolean arena_block(xxdebug *d, guint64 address, guint64 size)
{
    if (!address || address % 16 || address < 16) return FALSE;
    guint64 header = pointer_at(d, address - 8, 8);
    guint64 span = header & ~G_GUINT64_CONSTANT(7);
    if ((header & 6) != 4 || span < 32 || span % 16 || span - 8 < size) return FALSE;
    ArenaCheck check = {address, span - 8, FALSE, FALSE};
    return cx_read_maps(xxdebug_pid(d), arena_mapping, &check) && check.mapped && check.libc;
}

/* Persist the Linux thread name, never the TID, frame or FS base.
 * A duplicate live name cannot identify the intended owner. */
static gboolean thread_name(xxdebug *d, uint64_t tid, char name[16])
{
    char path[96], buf[18];
    g_snprintf(path, sizeof(path), "/proc/%" PRIu64 "/task/%" PRIu64 "/comm", xxdebug_pid(d), tid);
    FILE *f = g_fopen(path, "rb");
    if (!f) return FALSE;
    size_t n = fread(buf, 1, sizeof(buf), f);
    fclose(f);
    if (n < 2 || n > 16 || buf[n - 1] != '\n' || !g_utf8_validate(buf, n - 1, NULL)) return FALSE;
    buf[n - 1] = 0;
    g_strlcpy(name, buf, 16);
    return TRUE;
}

static uint64_t *application_threads(xxdebug *d, size_t *n)
{
    if (xxdebug_list_threads(d, NULL, 0, n) != XXDEBUG_OK || !*n || *n > 4096) return NULL;
    size_t capacity = *n;
    uint64_t *ids = g_new(uint64_t, capacity);
    if (xxdebug_list_threads(d, ids, capacity, n) == XXDEBUG_OK && *n <= capacity) return ids;
    g_free(ids);
    return NULL;
}

static uint64_t unique_worker(xxdebug *d, const char *name)
{
    size_t n = 0;
    uint64_t *ids = application_threads(d, &n), found = 0;
    for (size_t i = 0; ids && i < n; ++i) {
        char current[16];
        if (ids[i] == xxdebug_pid(d) || !thread_name(d, ids[i], current) || strcmp(name, current)) continue;
        if (found) { found = 0; break; }
        found = ids[i];
    }
    g_free(ids);
    return found;
}

static Mapping thread_tls(const Store *s, const xxdebug_x86_regs *r)
{
    guint64 fs = r->seg_base[XXDEBUG_X86_FS];
    if (!s->tls_size || fs < s->tls_distance) return (Mapping){0, 0};
    guint64 begin = fs - s->tls_distance;
    return (Mapping){begin, begin + s->tls_size};
}

/* Walk only bounded, monotonically increasing frame chains. A zero
 * site denotes the outer pthread frame returning to the runtime. */
static guint64 worker_frame(xxdebug *d, const Store *s, const xxdebug_x86_regs *r,
                            Watch *w, guint64 target)
{
    guint64 sp = r->gpr[XXDEBUG_X86_RSP], bp = r->gpr[XXDEBUG_X86_RBP], found = 0;
    for (unsigned depth = 0; depth < 48 && bp >= sp && bp - sp <= 1048576 && !(bp % 8) && bp <= UINT64_MAX - 16; ++depth) {
        guint64 parent = pointer_at(d, bp, 8), ret = pointer_at(d, bp + 8, 8);
        gboolean app = in_ranges(s->mappings, ret, 1);
        guint64 site = app ? ret - s->base : 0;
        if (ret && (app || !parent) && bp - sp <= 65536) {
            guint64 slot = 0;
            if (target) slot = pointer_slot(d, (Mapping){sp, bp}, 8, target);
            else if (w->site == site && w->offset <= bp - sp) slot = bp - w->offset;
            if (slot) {
                if (found) return 0;
                found = slot;
                if (target) {
                    w->site = site;
                    w->offset = bp - slot;
                }
            }
        }
        sp = bp + 16;
        bp = parent;
    }
    return found;
}

/* The loader assigns a fresh module number on each load. Read a relocation
 * for this DSO's own TLS, never the number of an imported TLS variable. */
static gboolean dso_layout(const char *path, guint64 base, TlsImage *out)
{
    FILE *f = g_fopen(path, "rb");
    if (!f) return FALSE;
    Elf64_Ehdr h;
    gboolean ok = FALSE;
    guint64 first = UINT64_MAX, size = 0;
    if (fread(&h, sizeof(h), 1, f) != 1 || memcmp(h.e_ident, ELFMAG, SELFMAG) ||
        h.e_ident[EI_CLASS] != ELFCLASS64 || h.e_ident[EI_DATA] != ELFDATA2LSB ||
        h.e_type != ET_DYN || h.e_machine != EM_X86_64 || h.e_phentsize != sizeof(Elf64_Phdr) ||
        h.e_shentsize != sizeof(Elf64_Shdr) || h.e_phnum > 1024 || h.e_shnum > 4096 ||
        h.e_phoff > G_MAXLONG || h.e_shoff > G_MAXLONG || fseek(f, (long)h.e_phoff, SEEK_SET)) goto done;
    for (unsigned i = 0; i < h.e_phnum; ++i) {
        Elf64_Phdr ph;
        if (fread(&ph, sizeof(ph), 1, f) != 1) goto done;
        if (ph.p_type == PT_LOAD) first = MIN(first, ph.p_vaddr);
        if (ph.p_type == PT_TLS) size = ph.p_memsz;
    }
    if (size < 8 || size > 65536 || first > base || first % 4096) goto done;
    guint64 bias = base - first;
    unsigned budget = 65536;
    for (unsigned i = 0; i < h.e_shnum; ++i) {
        Elf64_Shdr sh;
        if (h.e_shoff > G_MAXLONG - i * sizeof(sh) ||
            fseek(f, (long)(h.e_shoff + i * sizeof(sh)), SEEK_SET) || fread(&sh, sizeof(sh), 1, f) != 1) goto done;
        if (sh.sh_type != SHT_RELA || !(sh.sh_flags & SHF_ALLOC) || sh.sh_entsize != sizeof(Elf64_Rela) ||
            sh.sh_offset > G_MAXLONG || fseek(f, (long)sh.sh_offset, SEEK_SET)) continue;
        for (guint64 j = 0; j < sh.sh_size / sizeof(Elf64_Rela); ++j) {
            Elf64_Rela rel;
            if (!budget || fread(&rel, sizeof(rel), 1, f) != 1) goto done;
            --budget;
            if (ELF64_R_TYPE(rel.r_info) != R_X86_64_DTPMOD64 || rel.r_offset > UINT64_MAX - bias) continue;
            unsigned sym = ELF64_R_SYM(rel.r_info);
            if (sym) {
                Elf64_Shdr table;
                Elf64_Sym symbol;
                long pos = ftell(f);
                if (pos < 0 || sh.sh_link >= h.e_shnum || h.e_shoff > G_MAXLONG - sh.sh_link * sizeof(table) ||
                    fseek(f, (long)(h.e_shoff + sh.sh_link * sizeof(table)), SEEK_SET) ||
                    fread(&table, sizeof(table), 1, f) != 1 || table.sh_type != SHT_DYNSYM ||
                    sym >= table.sh_size / sizeof(symbol) || table.sh_offset > G_MAXLONG - sym * sizeof(symbol) ||
                    fseek(f, (long)(table.sh_offset + sym * sizeof(symbol)), SEEK_SET) ||
                    fread(&symbol, sizeof(symbol), 1, f) != 1 || fseek(f, pos, SEEK_SET)) goto done;
                if (symbol.st_shndx == SHN_UNDEF || ELF64_ST_TYPE(symbol.st_info) != STT_TLS) continue;
            }
            /* A load notification can precede the mapping of the GOT.
             * Check the program headers instead of the current maps end. */
            if (fseek(f, (long)h.e_phoff, SEEK_SET)) goto done;
            gboolean data = FALSE;
            for (unsigned k = 0; k < h.e_phnum; ++k) {
                Elf64_Phdr ph;
                if (fread(&ph, sizeof(ph), 1, f) != 1) goto done;
                if (ph.p_type == PT_LOAD && (ph.p_flags & PF_W) && ph.p_memsz >= 8 &&
                    rel.r_offset >= ph.p_vaddr && rel.r_offset - ph.p_vaddr <= ph.p_memsz - 8) data = TRUE;
            }
            if (!data || rel.r_offset % 8) goto done;
            *out = (TlsImage){base, bias + rel.r_offset, size};
            ok = TRUE;
            goto done;
        }
    }
done:
    fclose(f);
    return ok;
}

/* Linux x86-64 glibc stores the per-thread dynamic thread vector at
 * FS+8. Each entry consists of the TLS address and allocation owner. */
static guint64 dso_block(xxdebug *d, const TlsImage *image, const xxdebug_x86_regs *regs)
{
    guint64 fs = regs->seg_base[XXDEBUG_X86_FS];
    if (!image->modid || !fs || fs > UINT64_MAX - 8) return 0;
    guint64 id = pointer_at(d, image->modid, 8);
    guint64 dtv = pointer_at(d, fs + 8, 8);
    if (!id || id > 65536 || dtv < 16 || dtv > UINT64_MAX - id * 16 ||
        id > pointer_at(d, dtv - 16, 8)) return 0;
    guint64 addr = pointer_at(d, dtv + id * 16, 8);
    return addr && addr <= UINT64_MAX - image->size ? addr : 0;
}

typedef struct {
    Store *store;
    xxdebug *d;
    Watch *capture;
    guint64 base;
    gboolean initial;
    unsigned matches;
} TlsScan;

static void tls_image(void *user, const char *path, uint64_t base, uint64_t end, uint64_t code)
{
    TlsScan *scan = user;
    if (!path || !g_path_is_absolute(path) || !code || !base || (scan->base && scan->base != base) ||
        in_ranges(scan->store->mappings, code, 1)) return;
    TlsImage image;
    if (end <= base || !dso_layout(path, base, &image) || image.modid < base) return;
    if (!scan->capture) {
        char *key = project_name(path, path, 0, 0);
        if (!key) return;
        for (guint i = 0; i < scan->store->watches->len; ++i) {
            Watch *w = g_ptr_array_index(scan->store->watches, i);
            if (w->kind != DSO_TLS || strcmp(key, w->module) || w->offset + 8 > image.size) continue;
            if (w->image.base == base) continue;
            w->image = image;
            w->tls_ready = scan->initial;
            w->tls_tid = 0;
        }
        g_free(key);
        return;
    }
    size_t n = 0;
    uint64_t *ids = application_threads(scan->d, &n);
    for (size_t i = 0; ids && i < n; ++i) {
        xxdebug_x86_regs regs;
        if (xxdebug_get_regs(scan->d, ids[i], &regs) != XXDEBUG_OK || regs.mode != XXDEBUG_MODE_X86_64) continue;
        guint64 block = dso_block(scan->d, &image, &regs);
        if (!block) continue;
        guint64 slot = pointer_slot(scan->d, (Mapping){block, block + image.size}, 8, scan->capture->address);
        if (!slot) continue;
        Watch *w = scan->capture;
        if (++scan->matches != 1) break;
        if (ids[i] != xxdebug_pid(scan->d) &&
            (!thread_name(scan->d, ids[i], w->owner) || unique_worker(scan->d, w->owner) != ids[i])) break;
        char *key = project_name(path, path, 0, 0);
        if (!key) break;
        g_strlcpy(w->module, key, sizeof(w->module));
        g_free(key);
        w->image = image;
        w->tls_ready = TRUE;
        w->tls_tid = ids[i];
        w->kind = DSO_TLS;
        w->offset = slot - block;
        w->verified = w->address;
    }
    g_free(ids);
}

static gboolean capture_dso(xxdebug *d, Store *s, Watch *w)
{
    Watch candidate = *w;
    TlsScan scan = {s, d, &candidate, 0, FALSE, 0};
    if (!xxdebug_visit_linux_modules_ex(d, tls_image, &scan) || scan.matches != 1 || !candidate.module[0]) return FALSE;
    *w = candidate;
    return TRUE;
}

static guint64 worker_slot(xxdebug *d, const Store *s, Watch *w)
{
    if (w->kind == DSO_TLS && !w->tls_ready) return 0;
    uint64_t tid = !w->owner[0] ? xxdebug_pid(d) : unique_worker(d, w->owner);
    xxdebug_x86_regs regs;
    if (!tid || xxdebug_get_regs(d, tid, &regs) != XXDEBUG_OK || regs.mode != XXDEBUG_MODE_X86_64) return 0;
    if (w->kind == DSO_TLS) {
        if (w->tls_tid && tid != w->tls_tid) return 0;
        guint64 block = dso_block(d, &w->image, &regs);
        if (!block || w->offset + 8 > w->image.size) return 0;
        w->tls_tid = tid;
        return block + w->offset;
    }
    if (w->kind == WORKER_TLS || w->kind == MAIN_TLS) {
        Mapping tls = thread_tls(s, &regs);
        return tls.start && tls.end - tls.start >= w->offset + 8 ? tls.start + w->offset : 0;
    }
    return worker_frame(d, s, &regs, w, 0);
}

static gboolean capture_thread_pointer(xxdebug *d, const Store *s, Watch *watch)
{
    size_t n = 0;
    uint64_t *ids = application_threads(d, &n);
    gboolean found = FALSE;
    for (size_t i = 0; ids && i < n; ++i) {
        xxdebug_x86_regs r;
        gboolean leader = ids[i] == xxdebug_pid(d);
        if ((leader && !s->tls_size) || xxdebug_get_regs(d, ids[i], &r) != XXDEBUG_OK ||
            r.mode != XXDEBUG_MODE_X86_64) continue;
        Watch w = *watch;
        Mapping tls = thread_tls(s, &r);
        guint64 slot = tls.start ? pointer_slot(d, tls, 8, w.address) : 0;
        if (slot) {
            w.kind = leader ? MAIN_TLS : WORKER_TLS;
            w.offset = slot - tls.start;
            w.site = 0;
        } else {
            if (leader) continue;
            slot = worker_frame(d, s, &r, &w, w.address);
            if (!slot) continue;
            w.kind = WORKER_FRAME;
        }
        if (found || (!leader && (!thread_name(d, ids[i], w.owner) || unique_worker(d, w.owner) != ids[i]))) {
            found = FALSE;
            break;
        }
        w.verified = w.address;
        *watch = w;
        found = TRUE;
    }
    g_free(ids);
    return found;
}

static Watch *capture_watch(xxdebug *d, Store *store, const WatchContext *ctx, const xxdebug_breakpoint *p)
{
    gboolean heap = contains(ctx->heap, p->address, p->size);
    gboolean arena = !heap && ctx->width == 8 && !contains(ctx->stack, p->address, p->size) &&
                     arena_block(d, p->address, p->size);
    if (!heap && !arena && (!contains(ctx->stack, p->address, p->size) || p->address < ctx->sp)) return NULL;
    Watch w = {.size = p->size, .id = p->id, .address = p->address};
    guint64 global = 0;
    for (guint i = 0; i < store->writable->len; ++i) {
        Mapping m = g_array_index(store->writable, Mapping, i);
        if (m.end - m.start > 1024 * 1024) continue;
        guint64 slot = pointer_slot(d, m, ctx->width, p->address);
        if (!slot) continue;
        if (global) return NULL;
        global = slot;
    }
    if (global) {
        w.kind = heap || arena ? GLOBAL_HEAP : GLOBAL_STACK;
        if (arena) w.verified = p->address;
        w.offset = global - store->base;
    } else if (ctx->width == 8 && (heap || arena) &&
               (capture_dso(d, store, &w) || capture_thread_pointer(d, store, &w))) {
        /* An exact thread-local reference was found. */
    } else {
        if (arena || !contains(ctx->stack, ctx->sp, ctx->width)) return NULL;
        gboolean frame = ctx->bp > ctx->sp && ctx->bp - ctx->sp <= 65536 &&
                         contains(ctx->stack, ctx->bp, 2 * ctx->width);
        guint64 site = frame ? pointer_at(d, ctx->bp + ctx->width, ctx->width) : 0;
        frame = frame && in_ranges(store->mappings, site, 1);
        if (!frame) site = ctx->pc;
        if (!in_ranges(store->mappings, site, 1)) return NULL;
        Mapping locals = {ctx->sp, frame ? ctx->bp : MIN(ctx->stack.end, ctx->sp + 4096)};
        guint64 slot = heap ? pointer_slot(d, locals, ctx->width, p->address) : p->address;
        if (!contains(locals, slot, heap ? ctx->width : p->size)) return NULL;
        w.kind = frame ? (heap ? FRAME_POINTER : FRAME_SLOT) : (heap ? SP_POINTER : SP_SLOT);
        w.frame = frame ? ctx->bp : ctx->sp;
        w.site = site - store->base;
        w.offset = frame ? ctx->bp - slot : slot - ctx->sp;
    }
    Watch *record = g_new(Watch, 1);
    *record = w;
    return record;
}

static guint64 resolve_watch(xxdebug *d, const Store *store, const WatchContext *ctx, Watch *w)
{
    guint64 address;
    gboolean heap = w->kind >= WORKER_FRAME || w->kind == GLOBAL_HEAP || w->kind == FRAME_POINTER || w->kind == SP_POINTER;
    if (w->kind >= WORKER_FRAME) {
        guint64 owner_slot = worker_slot(d, store, w);
        if (!owner_slot) return 0;
        address = pointer_at(d, owner_slot, 8);
    } else if (w->kind <= GLOBAL_HEAP) {
        guint64 slot = store->base + w->offset;
        if (!in_ranges(store->writable, slot, ctx->width) || slot % ctx->width) return 0;
        address = pointer_at(d, slot, ctx->width);
    } else {
        if (!contains(ctx->stack, ctx->sp, ctx->width)) return 0;
        guint64 slot;
        if (w->kind == FRAME_SLOT || w->kind == FRAME_POINTER) {
            if (ctx->bp < ctx->sp || w->offset > ctx->bp - ctx->sp ||
                !contains(ctx->stack, ctx->bp, 2 * ctx->width) ||
                pointer_at(d, ctx->bp + ctx->width, ctx->width) != store->base + w->site) return 0;
            slot = ctx->bp - w->offset;
        } else {
            if (ctx->pc != store->base + w->site || w->offset >= 4096) return 0;
            slot = ctx->sp + w->offset;
        }
        if (!contains(ctx->stack, slot, heap ? ctx->width : w->size)) return 0;
        address = heap ? pointer_at(d, slot, ctx->width) : slot;
    }
    if (!heap && address < ctx->sp) return 0;
    /* A peer can stop between realloc returning and the caller storing
     * its result. Do not lose the new binding or re-arm the freed block. */
    if (heap && w->id && w->prior_pointer) {
        if (address == w->prior_pointer) return w->address;
        w->prior_pointer = 0;
    }
    /* A large realloc may move the block out of the brk mapping. */
    if (heap && w->id && w->verified == address) return address;
    if ((w->kind == GLOBAL_HEAP || w->kind >= WORKER_FRAME) && ctx->width == 8 && !contains(ctx->heap, address, w->size) &&
        arena_block(d, address, w->size)) return address;
    return contains(heap ? ctx->heap : ctx->stack, address, w->size) && !(address % w->size) ? address : 0;
}

/* Native SysV AMD64. The entry and return stops are owned by the core.
 * They are invisible to the user's log, hit policies and breakpoint list. */
enum { ALLOC_MALLOC, ALLOC_CALLOC, ALLOC_REALLOC, ALLOC_FREE };
typedef struct {
    guint64 tid, sp, pc, old, size;
    uint32_t stop;
    guint64 tls_id;
} AllocCall;

static gboolean heap_watch(const Watch *w)
{
    return w->kind >= WORKER_FRAME || w->kind == GLOBAL_HEAP || w->kind == FRAME_POINTER || w->kind == SP_POINTER;
}

static gboolean suspend_watch(Store *store, xxdebug *d, Watch *w, const xxdebug_breakpoint *point)
{
    GKeyFile *record = g_key_file_new();
    if (!write_fields(d, store, point, record, "Watch") || xxdebug_remove_breakpoint(d, w->id) != XXDEBUG_OK) {
        g_key_file_unref(record);
        return FALSE;
    }
    write_anchor(record, "Watch", w);
    w->pending = record;
    w->id = 0;
    w->address = 0;
    return TRUE;
}

static gboolean bind_watch(Store *store, xxdebug *d, Watch *w, guint64 address)
{
    if (!address || !w->pending || address % w->size) return FALSE;
    if (w->slot_id) {
        if (xxdebug_remove_heap_stop(d, w->slot_id) != XXDEBUG_OK) return FALSE;
        w->slot_id = 0;
    }
    uint32_t id = 0;
    if (!restore_one(store, w->pending, "Watch", d, &id, address)) {
        if (id) xxdebug_remove_breakpoint(d, id);
        return FALSE;
    }
    w->prior_pointer = 0;
    w->address = address;
    w->id = id;
    w->retired = w->moving = 0;
    g_key_file_unref(w->pending);
    w->pending = NULL;
    return TRUE;
}

static gboolean needs_dso(const Store *s)
{
    if (s->watches) for (guint i = 0; i < s->watches->len; ++i)
        if (((Watch *)g_ptr_array_index(s->watches, i))->kind == DSO_TLS) return TRUE;
    return FALSE;
}

static gboolean update_dso(Store *s, xxdebug *d, const xxdebug_event *event)
{
    if (event && event->kind == XXDEBUG_EVENT_MODULE_UNLOADED) {
        for (guint i = 0; i < s->watches->len; ++i) {
            Watch *w = g_ptr_array_index(s->watches, i);
            if (w->kind != DSO_TLS || !w->image.base || w->image.base != event->u.module.base) continue;
            if (w->id) {
                xxdebug_breakpoint point;
                if (xxdebug_get_breakpoint(d, w->id, &point) != XXDEBUG_OK || !suspend_watch(s, d, w, &point)) return FALSE;
            }
            if (w->slot_id && xxdebug_remove_heap_stop(d, w->slot_id) != XXDEBUG_OK) return FALSE;
            w->slot_id = 0;
            w->slot = w->moving = w->retired = w->verified = w->prior_pointer = 0;
            w->image = (TlsImage){0};
            w->tls_ready = FALSE;
            w->tls_tid = 0;
        }
        return TRUE;
    }
    gboolean loaded = event && event->kind == XXDEBUG_EVENT_MODULE_LOADED;
    TlsScan scan = {s, d, NULL, loaded ? event->u.module.base : 0, !loaded, 0};
    return xxdebug_visit_linux_modules_ex(d, tls_image, &scan);
}

#ifdef CXDEBUGGER_SYMBOLS
#include <xxsymbols/xxsym_query.h>

static gboolean needs_allocator(Store *s)
{
    if (s->watches) for (guint i = 0; i < s->watches->len; ++i)
        if (heap_watch(g_ptr_array_index(s->watches, i))) return TRUE;
    return FALSE;
}

/* Once free starts, the old address belongs to the allocator. Wait for a
 * fresh assignment to the saved reference, even if malloc reuses it. */
static int wait_for_pointer(Store *s, Watch *w, const xxdebug_x86_regs *regs)
{
    if (w->slot_id || !w->pending || w->moving) return 1;
    guint64 slot = 0;
    if (w->kind == GLOBAL_HEAP) {
        slot = s->base + w->offset;
        if (!in_ranges(s->writable, slot, 8)) return 0;
    } else if (w->kind >= WORKER_FRAME) {
        slot = worker_slot(s->debugger, s, w);
        if (!slot) return 1;
    } else if (w->kind == FRAME_POINTER) {
        guint64 bp = regs->gpr[XXDEBUG_X86_RBP];
        if (bp < w->offset || bp - w->offset < regs->gpr[XXDEBUG_X86_RSP] ||
            pointer_at(s->debugger, bp + 8, 8) != s->base + w->site) return 1;
        w->frame = bp;
        slot = bp - w->offset;
    } else return 1;
    if (slot % 8) return 0;
    w->slot = slot;
    return xxdebug_heap_stop(s->debugger, slot, 8, &w->slot_id) == XXDEBUG_OK;
}

static int allocation_return(Store *s, const AllocCall *call, const xxdebug_x86_regs *regs)
{
    if (call->tls_id) {
        /* The first access may allocate the DTV entry lazily. Only use
         * it after the loader has returned for this module and thread. */
        for (guint i = 0; i < s->watches->len; ++i) {
            Watch *w = g_ptr_array_index(s->watches, i);
            if (w->kind != DSO_TLS || !w->pending || !w->image.modid ||
                pointer_at(s->debugger, w->image.modid, 8) != call->tls_id ||
                (w->owner[0] ? unique_worker(s->debugger, w->owner) : xxdebug_pid(s->debugger)) != call->tid) continue;
            w->tls_ready = TRUE;
            w->tls_tid = call->tid;
            if (w->slot_id && worker_slot(s->debugger, s, w) != w->slot) {
                if (xxdebug_remove_heap_stop(s->debugger, w->slot_id) != XXDEBUG_OK) return 0;
                w->slot_id = 0;
            }
            if (!wait_for_pointer(s, w, regs)) return 0;
        }
        return 1;
    }
    guint64 result = regs->gpr[XXDEBUG_X86_RAX];
    int ok = 1;
    for (guint i = 0; i < s->watches->len; ++i) {
        Watch *w = g_ptr_array_index(s->watches, i);
        if (!heap_watch(w) || !w->pending) continue;
        if (call->old && w->moving == call->old && w->moving_tid == call->tid && w->moving_sp == call->sp) {
            w->moving_tid = w->moving_sp = 0;
            w->moving = 0;
            /* realloc failure leaves the old allocation intact. glibc's
             * realloc(p, 0) instead releases it. */
            guint64 address = result ? result : call->size ? call->old : 0;
            if (address && (!result || call->size >= w->size)) {
                w->verified = address;
                if (!bind_watch(s, s->debugger, w, address)) ok = 0;
                else if (address != call->old) w->prior_pointer = call->old;
                continue;
            }
        }
        if (result) {
            /* The program may allocate several blocks before publishing a
             * pointer. Keep a bounded set only while waiting for a store. */
            if (g_hash_table_size(s->allocations) >= 4096) g_hash_table_remove_all(s->allocations);
            g_hash_table_insert(s->allocations, GSIZE_TO_POINTER(result), GSIZE_TO_POINTER(call->size));
        }
        if (!wait_for_pointer(s, w, regs)) ok = 0;
    }
    return ok;
}

static int heap_event(void *user, xxdebug *d, uint32_t id, uint64_t tid)
{
    Store *s = user;
    xxdebug_x86_regs regs;
    if (xxdebug_get_regs(d, tid, &regs) != XXDEBUG_OK) return 0;
    for (guint i = 0; i < s->watches->len; ++i) {
        Watch *w = g_ptr_array_index(s->watches, i);
        if (w->slot_id != id) continue;
        if (w->kind >= WORKER_FRAME && worker_slot(d, s, w) != w->slot) {
            if (xxdebug_remove_heap_stop(d, id) != XXDEBUG_OK) return 0;
            w->slot_id = 0;
            return 1;
        }
        guint64 value = pointer_at(d, w->slot, 8);
        if (!value || GPOINTER_TO_SIZE(g_hash_table_lookup(s->allocations, GSIZE_TO_POINTER(value))) < w->size) return 1;
        w->verified = value;
        return bind_watch(s, d, w, value);
    }
    guint64 sp = regs.gpr[XXDEBUG_X86_RSP];
    for (guint i = s->calls->len; i > 0; --i) {
        AllocCall call = g_array_index(s->calls, AllocCall, i - 1);
        if (call.stop != id || call.tid != tid || call.sp != sp) continue;
        g_array_remove_index(s->calls, i - 1);
        gboolean shared = FALSE;
        for (guint j = 0; j < s->calls->len; ++j)
            if (g_array_index(s->calls, AllocCall, j).stop == id) shared = TRUE;
        if (!shared && xxdebug_remove_heap_stop(d, id) != XXDEBUG_OK) return 0;
        return allocation_return(s, &call, &regs);
    }
    unsigned op = 0;
    while (op < 4 && s->entry[op] != id) ++op;
    if (op == 4 && id != s->tls_entry) return 1; /* another invocation */
    guint64 a = regs.gpr[XXDEBUG_X86_RDI], b = regs.gpr[XXDEBUG_X86_RSI];
    guint64 tls_id = op == 4 ? pointer_at(d, a, 8) : 0;
    if (op == 4 && !tls_id) return 1;
    guint64 old = op == ALLOC_FREE || op == ALLOC_REALLOC ? a : 0;
    if (old) g_hash_table_remove(s->allocations, GSIZE_TO_POINTER(old));
    gboolean pending = FALSE;
    for (guint i = 0; i < s->watches->len; ++i) {
        Watch *w = g_ptr_array_index(s->watches, i);
        if (!heap_watch(w)) continue;

        if (old && w->id && w->address == old) {
            xxdebug_breakpoint p;
            if (xxdebug_get_breakpoint(d, w->id, &p) != XXDEBUG_OK) continue;
            if (!suspend_watch(s, d, w, &p)) return 0;
            w->retired = old;
            if (op == ALLOC_REALLOC) {
                /* A different thread can reuse old before the original
                 * caller reaches the shared return site. */
                w->moving = old;
                w->moving_tid = tid;
                w->moving_sp = sp + 8;
            }
        }
        if (w->pending && (!tls_id || (w->kind == DSO_TLS && w->image.modid &&
            pointer_at(d, w->image.modid, 8) == tls_id))) pending = TRUE;
    }
    if (!pending || op == ALLOC_FREE) return 1;
    guint64 pc = pointer_at(d, sp, 8);
    if (!pc || s->calls->len >= 256) return 0;
    guint64 size = op == ALLOC_REALLOC ? b : op == ALLOC_CALLOC ? (a && b > UINT64_MAX / a ? 0 : a * b) : a;
    AllocCall call = {tid, sp + 8, pc, old, size, 0, tls_id};
    for (guint i = 0; i < s->calls->len; ++i) {
        AllocCall *other = &g_array_index(s->calls, AllocCall, i);
        if (other->pc == pc) call.stop = other->stop;
    }
    if (!call.stop && xxdebug_heap_stop(d, pc, 0, &call.stop) != XXDEBUG_OK) return 0;
    g_array_append_val(s->calls, call);
    return 1;
}

static void allocator_image(void *user, const char *path, uint64_t base, uint64_t end, uint64_t code)
{
    Store *s = user;
    const char *name = path ? strrchr(path, '/') : NULL;
    if (!name || !code) return;
    gboolean loader = !strcmp(name + 1, "ld-linux-x86-64.so.2");
    if (loader ? (s->tls_entry || !needs_dso(s)) : (strcmp(name + 1, "libc.so.6") || s->entry[0])) return;
    xxsym_module_options opts;
    xxsym_module_default_options(&opts);
    opts.source_mask = XXSYM_SOURCE_BIT(XXSYM_SOURCE_SYMTAB);
    opts.allow_symbol_server = false;
    opts.enable_demangle = false;
    xxsym_module *module = NULL;
    if (xxsym_module_open_file(path, &opts, &module) != XXSYM_OK) return;
    if (loader) {
        xxsym_symbol_info info = {0};
        if (xxsym_module_resolve_name(module, "__tls_get_addr", XXSYM_MATCH_EXACT, &info) == XXSYM_OK &&
            info.rva < end - base && base + info.rva >= code)
            xxdebug_heap_stop(s->debugger, base + info.rva, 0, &s->tls_entry);
        xxsym_module_release(module);
        return;
    }
    const char *names[] = {"malloc", "calloc", "realloc", "free"};
    guint i;
    for (i = 0; i < 4; ++i) {
        xxsym_symbol_info info = {0};
        if (xxsym_module_resolve_name(module, names[i], XXSYM_MATCH_EXACT, &info) != XXSYM_OK ||
            info.rva >= end - base || base + info.rva < code ||
            xxdebug_heap_stop(s->debugger, base + info.rva, 0, &s->entry[i]) != XXDEBUG_OK) break;
    }
    xxsym_module_release(module);
    if (i < 4) {
        while (i) xxdebug_remove_heap_stop(s->debugger, s->entry[--i]);
        memset(s->entry, 0, sizeof(s->entry));
        s->heap_failed = TRUE;
    }
}

static void start_allocator(Store *s, xxdebug *d)
{
    if (s->tls_entry && !needs_dso(s)) {
        xxdebug_remove_heap_stop(d, s->tls_entry);
        s->tls_entry = 0;
    }
    if (!needs_allocator(s)) {
        if (!s->debugger) return;
        for (guint i = 0; i < s->calls->len; ++i)
            xxdebug_remove_heap_stop(d, g_array_index(s->calls, AllocCall, i).stop);
        g_array_set_size(s->calls, 0);
        g_hash_table_remove_all(s->allocations);
        for (unsigned i = 0; i < 4; ++i) {
            if (s->entry[i]) xxdebug_remove_heap_stop(d, s->entry[i]);
            s->entry[i] = 0;
        }
        xxdebug_set_heap_observer(d, NULL, NULL);
        s->debugger = NULL;
        s->heap_failed = FALSE;
        return;
    }
    if (s->entry[0] && (!needs_dso(s) || s->tls_entry)) return;
    xxdebug_mode mode;
    if (xxdebug_get_mode(d, 0, &mode) != XXDEBUG_OK || mode != XXDEBUG_MODE_X86_64) return;
    s->debugger = d;
    if (!s->allocations) s->allocations = g_hash_table_new(g_direct_hash, g_direct_equal);
    if (!s->calls) s->calls = g_array_new(FALSE, FALSE, sizeof(AllocCall));
    xxdebug_set_heap_observer(d, heap_event, s);
    xxdebug_visit_linux_modules_ex(d, allocator_image, s);
}
#else
static void start_allocator(Store *s, xxdebug *d) { (void)s; (void)d; }
static gboolean needs_allocator(Store *s) { (void)s; return FALSE; }
#endif

static int sync_watches(xxdebug *d, void *handle, int capture, size_t *pending)
{
    Store *store = handle;
    *pending = 0;
    if (!store->watches || (!capture && !store->watches->len)) return 1;
    size_t n = 0;
    if (xxdebug_list_breakpoints(d, NULL, 0, &n) != XXDEBUG_OK || n > MAX_POINTS) return 0;
    xxdebug_breakpoint *points = g_new(xxdebug_breakpoint, n);
    gboolean ok = xxdebug_list_breakpoints(d, points, n, &n) == XXDEBUG_OK;
    gboolean needed = store->watches->len != 0;
    for (size_t i = 0; ok && !needed && i < n; ++i)
        needed = data_watch(points[i].type) && !owns_point(store, points[i].address, points[i].size, points[i].type);
    if (!ok || !needed) { g_free(points); return ok; }
    WatchContext ctx = {0};
    xxdebug_x86_regs regs;
    if (xxdebug_get_regs(d, xxdebug_pid(d), &regs) != XXDEBUG_OK ||
        !cx_read_maps(xxdebug_pid(d), watch_mapping, &ctx)) { g_free(points); return 1; }
    ctx.width = regs.mode == XXDEBUG_MODE_X86_64 ? 8 : 4;
    ctx.sp = regs.gpr[XXDEBUG_X86_RSP];
    ctx.bp = regs.gpr[XXDEBUG_X86_RBP];
    ctx.pc = regs.pc;
    for (guint j = store->watches->len; j > 0; --j) {
        Watch *w = g_ptr_array_index(store->watches, j - 1);
        if (w->id) {
            size_t i = 0;
            while (i < n && points[i].id != w->id) ++i;
            if (i == n || points[i].address != w->address || !data_watch(points[i].type)) {
                g_ptr_array_remove_index(store->watches, j - 1);
                continue;
            }
            w->size = points[i].size;
            /* Retire a stale binding at a stop. A deeper call alone does
             * not invalidate the caller's frame. */
            if (w->kind >= FRAME_SLOT && w->kind <= FRAME_POINTER &&
                ctx.bp < w->frame && ctx.sp <= w->frame &&
                pointer_at(d, w->frame + ctx.width, ctx.width) == store->base + w->site) continue;
            if ((w->kind == SP_SLOT || w->kind == SP_POINTER) && ctx.pc != store->base + w->site &&
                ctx.sp <= w->frame) continue;
            if (resolve_watch(d, store, &ctx, w) == w->address) continue;
            if (!suspend_watch(store, d, w, &points[i])) {
                ok = FALSE;
                continue;
            }
            points[i].id = 0;
        }
        if (w->slot_id && w->kind >= WORKER_FRAME && worker_slot(d, store, w) != w->slot) {
            if (xxdebug_remove_heap_stop(d, w->slot_id) != XXDEBUG_OK) { ok = FALSE; continue; }
            w->slot_id = 0;
        }
        guint64 address = resolve_watch(d, store, &ctx, w);
        if (!address || w->moving || w->retired || w->slot_id) continue;
        w->frame = w->kind >= SP_SLOT ? ctx.sp : ctx.bp;
        if (!bind_watch(store, d, w, address)) ok = FALSE;
    }
    int temporary = 0;
    if (capture) {
        for (size_t i = 0; i < n; ++i) {
            const xxdebug_breakpoint *p = &points[i];
            if (!p->id || !data_watch(p->type) || watch_for(store, p)) continue;
            Watch *w = capture_watch(d, store, &ctx, p);
            if (w) g_ptr_array_add(store->watches, w);
            else if (contains(ctx.heap, p->address, p->size) || contains(ctx.stack, p->address, p->size) ||
                     (ctx.width == 8 && arena_block(d, p->address, p->size))) temporary = 1;
        }
    }
    for (guint i = 0; i < store->watches->len; ++i) {
        Watch *w = g_ptr_array_index(store->watches, i);
        if (w->pending) ++*pending;
    }
    start_allocator(store, d);
    g_free(points);
    if (store->heap_failed) return 3;
    return ok ? (temporary ? 2 : 1) : 0;
}
#else
#define sync_watches NULL
#endif

const cx_breakpoint_store cx_gui_breakpoint_store = {load, save, close_store, modules, sync_watches};
