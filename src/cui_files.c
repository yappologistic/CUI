/* File browser and open/save dialog. A folder is read once when it is
 * entered (or reloaded) into a buffer the browser owns; sorting and
 * filtering keep an index that is rebuilt only when the listing, the sort or
 * the filter changes; the list builds only the rows in view. */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#include "cui_internal.h"
#include <time.h>

#if defined(_WIN32)
#include <windows.h>
#elif !defined(__wasm__) && !defined(__EMSCRIPTEN__) && !defined(CUI_NO_FILESYSTEM)
#include <dirent.h>
#include <sys/stat.h>
#if defined(__linux__)
#include <mntent.h>
#elif defined(__APPLE__)
#include <sys/mount.h>
#endif
#endif


#if defined(_WIN32)
#define CUI__SEP '\\'
#else
#define CUI__SEP '/'
#endif
#define CUI__FB_PATH 1024
#define CUI__FB_HIST 16
#define CUI__FB_ROW  30.0f

/* ------------------------------------------------------------------------ */
/* Listing a folder on the local disk                                       */
/* ------------------------------------------------------------------------ */

#if defined(_WIN32)
int cui_fs_list(void *user, const char *path, cui_file_entry *out, int cap, char *names, size_t names_cap, bool hidden) {
    (void)user;
    wchar_t wpath[CUI__FB_PATH + 4];
    int n = MultiByteToWideChar(CP_UTF8, 0, path && *path ? path : ".", -1, wpath, CUI__FB_PATH);
    if (n <= 0) return -1;
    n--;   /* without the terminator */
    if (n > 0 && wpath[n - 1] != L'\\' && wpath[n - 1] != L'/') wpath[n++] = L'\\';
    wpath[n++] = L'*'; wpath[n] = 0;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(wpath, &fd);
    if (h == INVALID_HANDLE_VALUE) return -1;
    int count = 0;
    size_t used = 0;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        if (!hidden && ((fd.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN) || fd.cFileName[0] == L'.')) continue;
        if (count >= cap || used >= names_cap) break;   /* with no room left the call below would only measure */
        int len = WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, names + used, (int)(names_cap - used), NULL, NULL);
        if (len <= 0) break;   /* out of name space */
        cui_file_entry *e = &out[count++];
        e->name = names + used;
        used += (size_t)len;
        e->dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        e->size = e->dir ? 0 : ((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
        uint64_t ft = ((uint64_t)fd.ftLastWriteTime.dwHighDateTime << 32) | fd.ftLastWriteTime.dwLowDateTime;
        e->modified = ft ? (int64_t)(ft / 10000000ull) - 11644473600ll : 0;   /* 100 ns since 1601 to seconds since 1970 */
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return count;
}
#elif defined(__wasm__) || defined(__EMSCRIPTEN__) || defined(CUI_NO_FILESYSTEM)
int cui_fs_list(void *user, const char *path, cui_file_entry *out, int cap, char *names, size_t names_cap, bool hidden) {
    (void)user; (void)path; (void)out; (void)cap; (void)names; (void)names_cap; (void)hidden;
    return -1;   /* no local disk */
}
#else
int cui_fs_list(void *user, const char *path, cui_file_entry *out, int cap, char *names, size_t names_cap, bool hidden) {
    (void)user;
    const char *dir = path && *path ? path : ".";
    DIR *d = opendir(dir);
    if (!d) return -1;
    int count = 0;
    size_t used = 0, dl = strlen(dir);
    char full[4096];
    struct dirent *de;
    while ((de = readdir(d)) != NULL && count < cap) {
        const char *nm = de->d_name;
        if (!strcmp(nm, ".") || !strcmp(nm, "..")) continue;
        if (!hidden && nm[0] == '.') continue;
        size_t nl = strlen(nm);
        if (used + nl + 1 > names_cap) break;
        cui_file_entry *e = &out[count];
        memcpy(names + used, nm, nl + 1);
        e->name = names + used;
        used += nl + 1;
        e->dir = false; e->size = 0; e->modified = 0;
        if (dl + nl + 2 < sizeof full) {
            memcpy(full, dir, dl);
            size_t k = dl;
            if (k && full[k - 1] != '/') full[k++] = '/';
            memcpy(full + k, nm, nl + 1);
            struct stat st;
            if (stat(full, &st) == 0) {
                e->dir = S_ISDIR(st.st_mode);
                e->size = e->dir ? 0 : (uint64_t)st.st_size;
                e->modified = (int64_t)st.st_mtime;
            }
        }
        count++;
    }
    closedir(d);
    return count;
}
#endif

/* ------------------------------------------------------------------------ */
/* Paths                                                                    */
/* ------------------------------------------------------------------------ */

static bool cui__is_sep(char c) { return c == '/' || c == '\\'; }

/* the parent of path in place; false at the root */
static bool cui__path_up(char *path) {
    size_t n = strlen(path);
    while (n > 1 && cui__is_sep(path[n - 1])) n--;   /* trailing separators */
    size_t k = n;
    while (k > 0 && !cui__is_sep(path[k - 1])) k--;
    if (k == 0) return false;
    if (k == 1 || (k == 3 && path[1] == ':')) { path[k] = 0; return k < n; }   /* "/" or "C:\" */
    path[k - 1] = 0;
    return true;
}

static void cui__path_join(char *out, size_t cap, const char *dir, const char *name) {
    size_t dl = strlen(dir);
    bool sep = dl > 0 && !cui__is_sep(dir[dl - 1]);
    /* the separator the path already uses ("/w" stays "/w/a" on Windows too), else the system's */
    char c = strchr(dir, '/') ? '/' : strchr(dir, '\\') ? '\\' : CUI__SEP;
    snprintf(out, cap, "%s%s%s", dir, sep ? (char[2]){ c, 0 } : "", name);
}

static size_t cui__fb_join_len(const char *dir, const char *name, bool local_disk, bool *sep_out, char *sep_char) {
    size_t dl = strlen(dir), nl = strlen(name);
    bool sep;
    char c;
#if defined(_WIN32)
    (void)local_disk;
    c = strchr(dir, '/') ? '/' : strchr(dir, '\\') ? '\\' : CUI__SEP;
    sep = dl > 0 && !cui__is_sep(dir[dl - 1]);
#else
    if (local_disk) {
        c = '/';
        sep = dl > 0 && dir[dl - 1] != '/';
    } else {
        c = strchr(dir, '/') ? '/' : strchr(dir, '\\') ? '\\' : CUI__SEP;
        sep = dl > 0 && dir[dl - 1] != c;
    }
#endif
    if (sep_out) *sep_out = sep;
    if (sep_char) *sep_char = c;
    return dl + (sep ? 1u : 0u) + nl;
}

static const char *cui__fb_join_frame(cui_ctx *ui, const char *dir, const char *name, bool local_disk) {
    bool sep = false;
    char c = CUI__SEP;
    size_t dl = strlen(dir), nl = strlen(name);
    size_t len = cui__fb_join_len(dir, name, local_disk, &sep, &c);
    char *buf = cui__frame_alloc(ui, len + 1u);
    if (!buf) return "";
    memcpy(buf, dir, dl);
    size_t k = dl;
    if (sep) buf[k++] = c;
    memcpy(buf + k, name, nl + 1u);
    return buf;
}

/* a pattern list like "*.png;*.jpg": case-insensitive, * and ? only */
static bool cui__glob1(const char *p, const char *pe, const char *s) {
    while (p < pe) {
        if (*p == '*') {
            p++;
            if (p == pe) return true;
            for (; *s; s++) if (cui__glob1(p, pe, s)) return true;
            return false;
        }
        if (!*s) return false;
        char a = *p, b = *s;
        a = (char)cui__ascii_lower(a);
        b = (char)cui__ascii_lower(b);
        if (a != '?' && a != b) return false;
        p++; s++;
    }
    return !*s;
}
static bool cui__glob(const char *list, const char *name) {
    if (!list || !*list) return true;
    for (const char *p = list; *p;) {
        while (*p == ';' || *p == ' ' || *p == ',') p++;
        const char *e = p;
        while (*e && *e != ';' && *e != ',') e++;
        const char *t = e;
        while (t > p && t[-1] == ' ') t--;
        if (t > p && cui__glob1(p, t, name)) return true;
        p = e;
    }
    return false;
}

static const char *cui__file_icon(const cui_file_entry *e) {
    if (e->dir) return CUI_ICON_FOLDER;
    const char *dot = strrchr(e->name, '.');
    if (!dot) return CUI_ICON_FILE;
    static const struct { const char *ext; const char *icon; } map[] = {
        { "png", CUI_ICON_IMAGE }, { "jpg", CUI_ICON_IMAGE }, { "jpeg", CUI_ICON_IMAGE }, { "gif", CUI_ICON_IMAGE }, { "webp", CUI_ICON_IMAGE },
        { "svg", CUI_ICON_IMAGE }, { "bmp", CUI_ICON_IMAGE }, { "c", CUI_ICON_CODE }, { "h", CUI_ICON_CODE }, { "cpp", CUI_ICON_CODE },
        { "js", CUI_ICON_CODE }, { "ts", CUI_ICON_CODE }, { "py", CUI_ICON_CODE }, { "rs", CUI_ICON_CODE }, { "go", CUI_ICON_CODE },
        { "json", CUI_ICON_CODE }, { "txt", CUI_ICON_FILE_TEXT }, { "md", CUI_ICON_FILE_TEXT }, { "pdf", CUI_ICON_FILE_TEXT },
        { "zip", CUI_ICON_ARCHIVE }, { "gz", CUI_ICON_ARCHIVE }, { "tar", CUI_ICON_ARCHIVE }, { "7z", CUI_ICON_ARCHIVE },
        { "mp3", CUI_ICON_MUSIC }, { "wav", CUI_ICON_MUSIC }, { "flac", CUI_ICON_MUSIC }, { "mp4", CUI_ICON_VIDEO }, { "mov", CUI_ICON_VIDEO },
        { "db", CUI_ICON_DATABASE }, { "sqlite", CUI_ICON_DATABASE },
    };
    for (size_t k = 0; k < sizeof map / sizeof map[0]; k++) {
        const char *a = dot + 1, *b = map[k].ext;
        while (*a && *b && (*a | 32) == *b) { a++; b++; }
        if (!*a && !*b) return map[k].icon;
    }
    return CUI_ICON_FILE;
}

static const char *cui__file_size(cui_ctx *ui, const cui_file_entry *e) {
    return e->dir ? "\xe2\x80\x94" : cui__size_text(ui, (double)e->size);
}

static const char *cui__file_date(cui_ctx *ui, int64_t t, time_t now) {
    if (t <= 0) return "";
    time_t tt = (time_t)t;
    struct tm a, b;
#if defined(_WIN32)
    localtime_s(&a, &tt); localtime_s(&b, &now);
#else
    localtime_r(&tt, &a); localtime_r(&now, &b);
#endif
    if (a.tm_year == b.tm_year && a.tm_yday == b.tm_yday) return cui__frame_printf(ui, "%s, %d:%02d", cui__today_text(ui), a.tm_hour, a.tm_min);
    if (a.tm_year == b.tm_year) return cui__frame_printf(ui, "%s, %d:%02d", cui__date_md(ui, a.tm_mon, a.tm_mday), a.tm_hour, a.tm_min);
    return cui__date_mdy(ui, a.tm_mon, a.tm_mday, a.tm_year + 1900);
}

/* ------------------------------------------------------------------------ */
/* Browser                                                                  */
/* ------------------------------------------------------------------------ */

typedef struct {
    char path[CUI__FB_PATH], label[320];
    const char *icon;
    bool volume;
} cui__fb_place;

typedef struct {
    char loaded[CUI__FB_PATH];
    cui_file_entry *ent; int n, cap;
    char *names; size_t ncap;
    int *order; int norder;
    uint32_t order_key;
    bool *marked;                   /* one bool per entry in ent (cap entries) */
    int marked_count;               /* marked visible non-dir entries */
    int eligible_count;             /* visible non-dir entries in order */
    int sort; bool desc;            /* 0 name, 1 date, 2 size */
    char query[128];
    int sel;                        /* focused entry index into ent, -1 */
    int anchor;                     /* Shift-selection anchor index into ent, -1 */
    cui_id press_id;                /* row or checkbox id pressed on mouse down */
    int press_mods;                 /* modifiers captured on mouse press */
    char hist[CUI__FB_HIST][CUI__FB_PATH]; int hn, hpos;
    char typed[32]; int typed_n; double typed_at;
    bool error, nav_error, init, reload, scroll_to_sel;
    cui__fb_place *places;
    int places_n, places_cap;
    bool places_init;
} cui__fb_state;

static void cui__fb_dtor(cui_ctx *ui, void *data) {
    cui__fb_state *s = data;
    cui__free(ui, s->ent); cui__free(ui, s->names); cui__free(ui, s->order);
    cui__free(ui, s->marked); cui__free(ui, s->places);
    s->ent = NULL; s->names = NULL; s->order = NULL; s->marked = NULL;
}

static void cui__fb_clear_marks(cui__fb_state *s) {
    if (s->marked && s->n > 0) memset(s->marked, 0, (size_t)s->n * sizeof(bool));
    s->marked_count = 0;
}

static void cui__fb_set_mark(cui__fb_state *s, int ent_idx, bool on) {
    if (!s->marked || ent_idx < 0 || ent_idx >= s->n || s->ent[ent_idx].dir) return;
    if (s->marked[ent_idx] == on) return;
    s->marked[ent_idx] = on;
    s->marked_count += on ? 1 : -1;
}

static int cui__fb_order_pos(const cui__fb_state *s, int ent_idx) {
    if (ent_idx < 0) return -1;
    for (int k = 0; k < s->norder; k++) if (s->order[k] == ent_idx) return k;
    return -1;
}

static void cui__fb_mark_range(cui__fb_state *s, int pos_a, int pos_b) {
    cui__fb_clear_marks(s);
    if (pos_a < 0) pos_a = pos_b;
    if (pos_b < 0 || s->norder <= 0) return;
    int lo = CUI_CLAMP(CUI_MIN(pos_a, pos_b), 0, s->norder - 1);
    int hi = CUI_CLAMP(CUI_MAX(pos_a, pos_b), 0, s->norder - 1);
    for (int k = lo; k <= hi; k++) cui__fb_set_mark(s, s->order[k], true);
}

static void cui__fb_mark_all(cui__fb_state *s, bool on) {
    if (!on) { cui__fb_clear_marks(s); return; }
    for (int k = 0; k < s->norder; k++) cui__fb_set_mark(s, s->order[k], true);
}

static void cui__fb_load(cui_ctx *ui, cui__fb_state *s, const char *path, const cui_file_browser_opts *o) {
    if (strlen(path) >= sizeof s->loaded) {
        s->error = true;
        s->nav_error = false;
        s->n = 0; s->norder = 0; s->order_key = 0;
        s->eligible_count = 0; s->marked_count = 0;
        s->sel = -1; s->anchor = -1; s->press_id = 0; s->press_mods = 0;
        s->loaded[0] = 0;
        return;
    }
    int cap = o->max_entries > 0 ? o->max_entries : 20000;
    if (s->cap < cap) {
        cui__free(ui, s->ent); cui__free(ui, s->marked);
        s->ent = cui__alloc(ui, sizeof(cui_file_entry) * (size_t)cap);
        s->marked = s->ent ? cui__alloc(ui, sizeof(bool) * (size_t)cap) : NULL;
        s->cap = s->ent && s->marked ? cap : 0;
    }
    size_t ncap = (size_t)cap * 40;
    if (s->ncap < ncap) { cui__free(ui, s->names); s->names = cui__alloc(ui, ncap); s->ncap = s->names ? ncap : 0; }
    cui_file_list_fn fn = o->list ? o->list : cui_fs_list;
    int n = s->ent && s->marked && s->names ? fn(o->list_user, path, s->ent, s->cap, s->names, s->ncap, o->hidden) : -1;
    s->error = n < 0;
    s->nav_error = false;
    s->n = n < 0 ? 0 : n;
    if (s->marked && s->cap > 0) memset(s->marked, 0, sizeof(bool) * (size_t)s->cap);
    s->marked_count = 0;
    s->eligible_count = 0;
    snprintf(s->loaded, sizeof s->loaded, "%s", path);
    s->order_key = 0;   /* sort again */
    s->sel = -1;
    s->anchor = -1;
    s->press_id = 0;
    s->press_mods = 0;
}

static cui__fb_state *cui__fb_sorting;   /* qsort has no user pointer; sorting is not reentrant */
static int cui__fb_cmp(const void *pa, const void *pb) {
    cui__fb_state *s = cui__fb_sorting;
    const cui_file_entry *a = &s->ent[*(const int *)pa], *b = &s->ent[*(const int *)pb];
    if (a->dir != b->dir) return a->dir ? -1 : 1;   /* folders first, whichever way */
    int c = 0;
    if (s->sort == 1) c = a->modified < b->modified ? -1 : a->modified > b->modified;
    else if (s->sort == 2) c = a->size < b->size ? -1 : a->size > b->size;
    if (c == 0) {
        /* names: case-insensitive, numbers by value (file2 before file10) */
        const char *x = a->name, *y = b->name;
        while (*x && *y && c == 0) {
            if (*x >= '0' && *x <= '9' && *y >= '0' && *y <= '9') {
                const char *xs = x, *ys = y;
                while (*xs == '0') xs++;
                while (*ys == '0') ys++;
                const char *xe = xs, *ye = ys;
                while (*xe >= '0' && *xe <= '9') xe++;
                while (*ye >= '0' && *ye <= '9') ye++;
                if (xe - xs != ye - ys) c = (xe - xs) < (ye - ys) ? -1 : 1;
                else c = strncmp(xs, ys, (size_t)(xe - xs));
                x = xe; y = ye;
            } else {
                char p = *x, q = *y;
                p = (char)cui__ascii_lower(p);
                q = (char)cui__ascii_lower(q);
                c = (unsigned char)p < (unsigned char)q ? -1 : (unsigned char)p > (unsigned char)q;
                x++; y++;
            }
        }
        if (c == 0) c = *x ? 1 : *y ? -1 : 0;
    }
    return s->desc ? -c : c;
}

/* the filtered, sorted index; rebuilt only when what it depends on changes */
static void cui__fb_order(cui_ctx *ui, cui__fb_state *s, const cui_file_browser_opts *o) {
    uint32_t key = (uint32_t)s->n * 2654435761u ^ (uint32_t)s->sort * 97u ^ (s->desc ? 0x51u : 0) ^ (o->folders_only ? 0x1000u : 0);
    key ^= cui__hash_str(s->query, 0x0F11u) ^ cui__hash_str(o->filter ? o->filter : "", 0x0F12u);
    if (key == 0) key = 1;
    if (key == s->order_key && s->order) return;
    cui__free(ui, s->order);
    s->order = cui__alloc(ui, sizeof(int) * (size_t)CUI_MAX(1, s->n));
    s->norder = 0;
    if (!s->order) return;
    for (int i = 0; i < s->n; i++) {
        const cui_file_entry *e = &s->ent[i];
        if (!e->dir && (o->folders_only || !cui__glob(o->filter, e->name))) continue;
        if (!cui__contains_ci(e->name, s->query)) continue;
        s->order[s->norder++] = i;
    }
    cui__fb_sorting = s;
    qsort(s->order, (size_t)s->norder, sizeof(int), cui__fb_cmp);
    cui__fb_sorting = NULL;
    s->order_key = key;
    /* Clear cursor, anchor and marks for entries hidden by the current filter. */
    s->eligible_count = 0;
    if (s->n > 0) {
        bool *vis = cui__frame_alloc(ui, sizeof(bool) * (size_t)s->n);
        if (vis) {
            memset(vis, 0, sizeof(bool) * (size_t)s->n);
            for (int k = 0; k < s->norder; k++) {
                int i = s->order[k];
                vis[i] = true;
                if (!s->ent[i].dir) s->eligible_count++;
            }
            if (s->sel >= 0 && (s->sel >= s->n || !vis[s->sel])) s->sel = -1;
            if (s->anchor >= 0 && (s->anchor >= s->n || !vis[s->anchor])) s->anchor = -1;
            if (s->marked) {
                s->marked_count = 0;
                for (int i = 0; i < s->n; i++) {
                    if (!vis[i] || s->ent[i].dir) s->marked[i] = false;
                    else if (s->marked[i]) s->marked_count++;
                }
            }
        }
    } else {
        s->sel = -1;
        s->anchor = -1;
        s->marked_count = 0;
    }
}

static bool cui__fb_go(cui__fb_state *s, char *path, size_t cap, const char *to, bool record) {
    if (!to || !*to || !strcmp(path, to)) return true;
    size_t len = strlen(to);
    if (len >= cap || len >= CUI__FB_PATH) { s->nav_error = true; return false; }
    if (record) {
        if (s->hn == 0 && strlen(path) < CUI__FB_PATH) { snprintf(s->hist[0], CUI__FB_PATH, "%s", path); s->hn = 1; s->hpos = 0; }
        if (s->hn > 0) {
            s->hn = s->hpos + 1;   /* forward history ends here */
            if (s->hn >= CUI__FB_HIST) { memmove(s->hist[0], s->hist[1], (size_t)(CUI__FB_HIST - 1) * CUI__FB_PATH); s->hn--; }
            snprintf(s->hist[s->hn], CUI__FB_PATH, "%s", to);
            s->hpos = s->hn; s->hn++;
        }
    }
    memcpy(path, to, len + 1u);
    s->nav_error = false;
    s->query[0] = 0;
    cui__fb_clear_marks(s);
    s->sel = -1;
    s->anchor = -1;
    return true;
}

/** Add a complete, unique path; never expose a truncated navigation target. */
static void cui__fb_add_place(cui_ctx *ui, cui__fb_state *s, const char *path, const char *label, const char *icon, bool volume) {
    if (!path || !*path || strlen(path) >= CUI__FB_PATH) return;
    for (int i = 0; i < s->places_n; i++) if (!strcmp(s->places[i].path, path)) return;
    if (s->places_n == s->places_cap) {
        int cap = s->places_cap ? s->places_cap * 2 : 16;
        cui__fb_place *p = cui__alloc(ui, (size_t)cap * sizeof *p);
        if (!p) return;
        if (s->places_n) memcpy(p, s->places, (size_t)s->places_n * sizeof *p);
        cui__free(ui, s->places); s->places = p; s->places_cap = cap;
    }
    cui__fb_place *p = &s->places[s->places_n++];
    snprintf(p->path, sizeof p->path, "%s", path);
    snprintf(p->label, sizeof p->label, "%s", label);
    p->icon = icon; p->volume = volume;
}

/** Compare an ancestor on a path boundary, accepting both Windows separators. */
static bool cui__fb_below(const char *path, const char *root) {
    size_t n = strlen(root);
    if (!n) return false;
    for (size_t i = 0; i < n; i++) {
        if (!path[i]) return false;
#if defined(_WIN32)
        if (cui__is_sep(path[i]) && cui__is_sep(root[i])) continue;
        if (cui__ascii_lower(path[i]) != cui__ascii_lower(root[i])) return false;
#else
        if (path[i] != root[i]) return false;
#endif
    }
    return cui__is_sep(root[n - 1]) || !path[n] || cui__is_sep(path[n]);
}

#if defined(__linux__) && !defined(CUI_NO_FILESYSTEM)
/** Leave kernel, runtime and container mounts out of the user-facing list. */
static bool cui__fb_user_mount(const struct mntent *m) {
    const char *p = m->mnt_dir, *type = m->mnt_type;
    /* /etc: a container binds its hosts, hostname and resolv.conf files there from the host's disk */
    static const char *const system[] = { "/dev", "/proc", "/sys", "/boot", "/etc", "/usr", "/var/lib", "/var/run", "/snap", "/mnt/wsl", "/mnt/wslg" };
    static const char *const pseudo[] = { "proc", "sysfs", "devtmpfs", "devpts", "cgroup", "cgroup2", "securityfs", "pstore", "debugfs", "tracefs", "configfs", "mqueue", "hugetlbfs", "rpc_pipefs", "binfmt_misc", "fusectl", "nsfs", "efivarfs", "bpf", "autofs", "overlay", "squashfs", "fuse.portal", "fuse.gvfsd-fuse" };
    if (p[0] != '/' || !strcmp(p, "/")) return false;
    for (size_t i = 0; i < sizeof system / sizeof system[0]; i++) if (cui__fb_below(p, system[i])) return false;
    if (cui__fb_below(p, "/run") && !cui__fb_below(p, "/run/media")) return false;
    for (size_t i = 0; i < sizeof pseudo / sizeof pseudo[0]; i++) if (!strcmp(type, pseudo[i])) return false;
    if (cui__fb_below(p, "/media") || cui__fb_below(p, "/run/media") || cui__fb_below(p, "/mnt")) return true;
    return !strncmp(m->mnt_fsname, "/dev/", 5) || !strcmp(type, "nfs") || !strcmp(type, "nfs4") ||
        !strcmp(type, "cifs") || !strcmp(type, "smb3") || !strncmp(type, "fuse.", 5);
}
#endif

/** Snapshot native drives/mounts on first use or refresh, without extra libraries. */
static void cui__fb_default_places(cui_ctx *ui, cui__fb_state *s) {
    const char *home = getenv("HOME");
#if defined(_WIN32)
    if (!home) home = getenv("USERPROFILE");
#endif
    s->places_n = 0; s->places_init = true;
    if (home && *home) {
        static const char *sub[] = { NULL, "Desktop", "Documents", "Downloads" };
        static const char *lab[] = { "Home", "Desktop", "Documents", "Downloads" };
        for (int k = 0; k < 4; k++) {
            char path[CUI__FB_PATH];
            if (strlen(home) + (sub[k] ? strlen(sub[k]) + 1 : 0) >= sizeof path) continue;
            if (sub[k]) cui__path_join(path, sizeof path, home, sub[k]);
            else snprintf(path, sizeof path, "%s", home);
            cui__fb_add_place(ui, s, path, lab[k], k == 0 ? CUI_ICON_HOUSE : k == 3 ? CUI_ICON_DOWNLOAD : CUI_ICON_FOLDER, false);
        }
    }
#if defined(_WIN32) && !defined(CUI_NO_FILESYSTEM)
    DWORD drives = GetLogicalDrives();
    for (int k = 0; k < 26; k++) {
        if (!(drives & ((DWORD)1 << k))) continue;
        wchar_t root[] = L"A:\\", name[256] = { 0 };
        char path[] = "A:\\", label[320], utf8[256] = { 0 };
        root[0] += (wchar_t)k; path[0] += (char)k;
        UINT type = GetDriveTypeW(root);
        /* Disconnected network drives must not trigger a remote label lookup.
         * Empty removable drives must not display a system error dialog. */
        DWORD previous;
        if (type != DRIVE_REMOTE && SetThreadErrorMode(SEM_FAILCRITICALERRORS, &previous)) {
            if (GetVolumeInformationW(root, name, 256, NULL, NULL, NULL, NULL, 0) &&
                !WideCharToMultiByte(CP_UTF8, 0, name, -1, utf8, sizeof utf8, NULL, NULL)) utf8[0] = 0;
            SetThreadErrorMode(previous, NULL);
        }
        const char *fallback = type == DRIVE_REMOTE ? "Network" : type == DRIVE_REMOVABLE ? "Removable drive" : type == DRIVE_CDROM ? "Optical drive" : "Local disk";
        snprintf(label, sizeof label, "%s (%c:)", *utf8 ? utf8 : fallback, path[0]);
        cui__fb_add_place(ui, s, path, label, type == DRIVE_REMOTE ? CUI_ICON_LINK : CUI_ICON_MONITOR, true);
    }
#elif !defined(__wasm__) && !defined(__EMSCRIPTEN__) && !defined(CUI_NO_FILESYSTEM)
    cui__fb_add_place(ui, s, "/", "File system", CUI_ICON_MONITOR, true);
#if defined(__linux__)
    FILE *mounts = setmntent("/proc/self/mounts", "r");
    if (mounts) {
        struct mntent *m;
        while ((m = getmntent(mounts)) != NULL) {
            if (!cui__fb_user_mount(m)) continue;
            const char *label = strrchr(m->mnt_dir, '/');
            cui__fb_add_place(ui, s, m->mnt_dir, label && label[1] ? label + 1 : m->mnt_dir, CUI_ICON_MONITOR, true);
        }
        endmntent(mounts);
    }
#elif defined(__APPLE__)
    struct statfs *mounts;
    int count = getmntinfo(&mounts, MNT_NOWAIT);
    for (int k = 0; k < count; k++) {
        const char *path = mounts[k].f_mntonname;
        if ((mounts[k].f_flags & MNT_DONTBROWSE) || !strcmp(path, "/") ||
            cui__fb_below(path, "/System") || cui__fb_below(path, "/dev")) continue;
        const char *label = strrchr(path, '/');
        cui__fb_add_place(ui, s, path, label && label[1] ? label + 1 : path, CUI_ICON_MONITOR, true);
    }
#endif
#endif
}

/* one frame of the browser: what its phases share */
typedef struct {
    cui_ctx *ui;
    const cui_file_browser_opts *o;
    cui__fb_state *s;
    cui_id id, lid;                    /* the browser, its list */
    char *path; size_t path_cap;
    cui_rect pr;                       /* the browser, last frame */
    bool narrow, tiny;                 /* narrow drops the places and the date, tiny the size and the filter */
    bool multi;                        /* multiple file selection active this frame */
    float fs, fx;                      /* text sizes: names, and the small print */
    cui_interact lr;                   /* the list */
    /* what the user asked for this frame, carried out at the end */
    bool go_back, go_fwd, go_up, reload, confirm_marked;
    const char *go_to;
    int picked;                        /* an entry opened by Enter or a double click */
    cui_path_bar_result pb;
    int nseg, root_len; size_t plen;   /* the path bar's segments */
} cui__fb_frame;

typedef struct { float t, mixed; } cui__fb_check_paint;
static void cui__paint_fb_check(cui_ctx *ui, cui_node *n, void *data) {
    cui__fb_check_paint *p = data;
    cui_rect r = n->rect;
    cui_color on = CUI_C(ui, CONTROL_ON);
    float t = CUI_MAX(p->t, p->mixed);
    cui_draw_rect_border(ui, r, CUI_CORNERS(5), cui_mix(CUI_C(ui, SURFACE), on, t), cui_mix(CUI_C(ui, BORDER_STRONG), on, t), 1);
    if (p->mixed > 0.01f && p->t < 0.5f) {
        cui_draw_rect(ui, (cui_rect){ r.x + 4, r.y + r.h * 0.5f - 0.8f, r.w - 8, 1.6f }, CUI_CORNERS(0.8f), CUI_C(ui, CONTROL_GLYPH));
    } else if (p->t > 0.02f) {
        cui__draw_check(ui, cui__rect_inset(r, 3.5f), p->t, 1.6f, CUI_C(ui, CONTROL_GLYPH));
    }
}

static void cui__fb_checkbox(cui_ctx *ui, cui_id id, bool on, bool mixed) {
    float *t = cui_state(ui, id, sizeof(float) * 2);
    cui__tween(ui, &t[0], on ? 1.0f : 0.0f, CUI__T_STATE);
    cui__tween(ui, &t[1], mixed ? 1.0f : 0.0f, CUI__T_STATE);
    int c = cui__leaf(ui, id, CUI_PX(16), CUI_PX(16));
    cui__fb_check_paint *p = cui__frame_alloc(ui, sizeof *p);
    p->t = t[0]; p->mixed = t[1];
    ui->nodes[c].paint = cui__paint_fb_check;
    ui->nodes[c].paint_data = p;
    ui->nodes[c].self_align = CUI_ALIGN_CENTER;
    cui__mark_interactive(ui, c, 0);
}

/* the path up to and including segment `seg` of the path bar */
static void cui__fb_path_prefix(const char *path, int root_len, size_t plen, int seg, char *out, size_t cap) {
    size_t k = (size_t)root_len;
    int seen = root_len ? 1 : 0;
    while (seen <= seg && k < plen) {
        while (k < plen && cui__is_sep(path[k])) k++;
        while (k < plen && !cui__is_sep(path[k])) k++;
        seen++;
    }
    snprintf(out, cap, "%.*s", (int)(k ? k : 1), path);
}

/* toolbar: back, forward, up, the path as segments, the filter and reload */
static void cui__fb_build_toolbar(cui__fb_frame *f) {
    cui_ctx *ui = f->ui;
    cui__fb_state *s = f->s;
    int bar = cui__node_new(ui, 0);
    ui->nodes[bar].dir = CUI_ROW; ui->nodes[bar].gap = 4; ui->nodes[bar].align = CUI_ALIGN_CENTER; ui->nodes[bar].w = CUI_FILL;
    cui__open(ui, bar);
    cui_button_opts bo;
    memset(&bo, 0, sizeof bo);
    bo.size = CUI_SIZE_SM; bo.variant = CUI_BUTTON_GHOST;
    bo.tooltip = "Back"; bo.disabled = s->hpos <= 0;
    f->go_back = cui_icon_button_ex(ui, CUI_ICON_ARROW_LEFT, &bo);
    bo.tooltip = "Forward"; bo.disabled = s->hpos >= s->hn - 1;
    f->go_fwd = cui_icon_button_ex(ui, CUI_ICON_ARROW_RIGHT, &bo);
    bo.tooltip = "Up"; bo.disabled = false;
    f->go_up = cui_icon_button_ex(ui, CUI_ICON_ARROW_UP, &bo);
    /* the path as segments; the root is its own segment */
    const char *segs[64];
    int nseg = 0;
    char *pcopy = cui__frame_strdup(ui, f->path, -1);
    size_t plen = strlen(pcopy);
    int root_len = plen && cui__is_sep(pcopy[0]) ? 1 : (plen >= 2 && pcopy[1] == ':') ? (plen >= 3 && cui__is_sep(pcopy[2]) ? 3 : 2) : 0;
    if (root_len) segs[nseg++] = cui__frame_strdup(ui, pcopy, root_len);
    for (char *p = pcopy + root_len; *p && nseg < 64;) {
        while (*p && cui__is_sep(*p)) p++;
        if (!*p) break;
        char *e = p;
        while (*e && !cui__is_sep(*e)) e++;
        segs[nseg++] = cui__frame_strdup(ui, p, (int)(e - p));
        p = e;
    }
    if (nseg == 0) segs[nseg++] = f->path;
    cui_path_bar_opts po;
    memset(&po, 0, sizeof po);
    po.text = f->path; po.size = CUI_SIZE_SM;
    f->pb = cui_path_bar_ex(ui, "path", segs, nseg, &po);
    f->nseg = nseg; f->root_len = root_len; f->plen = plen;
    if (!f->tiny) {
        cui_input_opts io;
        memset(&io, 0, sizeof io);
        io.placeholder = "Filter"; io.icon = CUI_ICON_SEARCH; io.width = CUI_PX(f->narrow ? 120 : 180); io.clearable = true; io.size = CUI_SIZE_SM;
        cui_input_ex(ui, "filter", s->query, sizeof s->query, &io);
    }
    bo.tooltip = "Reload (F5)";
    f->reload = cui_icon_button_ex(ui, CUI_ICON_REFRESH_CW, &bo);
    cui__close(ui);
}

/** Render a muted sidebar group heading. */
static void cui__fb_places_heading(cui_ctx *ui, const char *label) {
    cui_box box;
    memset(&box, 0, sizeof box);
    box.width = CUI_FILL; box.pad_x = 8; box.pad_y = 6;
    cui_box_begin(ui, &box);
    cui__text_node(ui, label, -1, CUI_FONT_MEDIUM, cui__fs(ui, ui->theme.text_xs), CUI_C(ui, TEXT_SECONDARY), false);
    cui_box_end(ui);
}

/** Build a scrollable sidebar of custom places or native places and volumes. */
static void cui__fb_build_places(cui__fb_frame *f) {
    cui_ctx *ui = f->ui;
    const cui_file_browser_opts *o = f->o;
    cui__fb_state *s = f->s;
    const char *const *places = o->places;
    if (!places && !s->places_init) cui__fb_default_places(ui, s);
    int np = places ? o->place_count : s->places_n;
    int selected_place = -1;
    size_t longest = 0;
    if (!places) for (int k = 0; k < np; k++) {
        const cui__fb_place *p = &s->places[k];
        size_t len = strlen(p->path);
        if (len > longest && cui__fb_below(f->path, p->path)) { selected_place = k; longest = len; }
    }
    cui_scroll_opts so;
    memset(&so, 0, sizeof so);
    so.id = "places"; so.width = CUI_PX(180); so.height = CUI_FILL; so.gap = 1;
    cui_scroll_begin(ui, &so);
    bool volumes = false;
    if (np > 0 && (places || !s->places[0].volume)) cui__fb_places_heading(ui, "Places");
    for (int k = 0; k < np; k++) {
        const char *pp = places ? places[k] : s->places[k].path;
        if (!pp || !*pp) continue;
        const char *label = places ? pp : s->places[k].label;
        if (!places && s->places[k].volume && !volumes) {
#if defined(_WIN32)
            cui__fb_places_heading(ui, "Drives");
#elif defined(__APPLE__)
            cui__fb_places_heading(ui, "Volumes");
#else
            cui__fb_places_heading(ui, "Devices");
#endif
            volumes = true;
        }
        if (places) { const char *sl = pp + strlen(pp); while (sl > pp && !cui__is_sep(sl[-1])) sl--; if (*sl) label = sl; }
        cui_id pid = cui__hash_str(pp, f->id ^ 0x91ACu);
        cui_interact pr2 = cui__interact(ui, pid, CUI_IF_FOCUSABLE);
        bool here = places ? !strcmp(pp, f->path) : k == selected_place;
        if (pr2.clicked || pr2.keyboard_activate) f->go_to = pp;
        int row = cui__node_new(ui, pid);
        cui_node *rn = &ui->nodes[row];
        rn->dir = CUI_ROW; rn->gap = 8; rn->align = CUI_ALIGN_CENTER; rn->w = CUI_FILL; rn->h = CUI_PX(28);
        rn->pad[1] = rn->pad[3] = 8;
        rn->radius = CUI_CORNERS(ui->theme.radius_control);
        rn->bg = here ? CUI_C(ui, ACTIVE) : pr2.hovered ? CUI_C(ui, HOVER) : cui__rgba(0, 0, 0, 0);
        cui__mark_interactive(ui, row, CUI_IF_FOCUSABLE);
        cui__focus_ring(ui, row, pr2.focus_visible ? 1.0f : 0.0f);
        if (pr2.hovered) cui__set_cursor(ui, CUI_CURSOR_HAND);
        cui__open(ui, row);
        const char *icon = places ? CUI_ICON_FOLDER : s->places[k].icon;
        cui__icon_node(ui, icon, 15, here ? CUI_C(ui, FOREGROUND) : CUI_C(ui, TEXT_SECONDARY));
        int t = cui__text_node(ui, label, -1, here ? CUI_FONT_MEDIUM : CUI_FONT_BODY, cui__fs(ui, ui->theme.text_sm), CUI_C(ui, FOREGROUND), false);
        ui->nodes[t].w = CUI_FILL; ui->nodes[t].line_height = 1.3f;
        cui__close(ui);
    }
    cui_scroll_end(ui);
}

/* the column titles: a click sorts by that column, again reverses it */
static void cui__fb_build_header(cui__fb_frame *f) {
    cui_ctx *ui = f->ui;
    cui__fb_state *s = f->s;
    int head = cui__node_new(ui, 0);
    ui->nodes[head].dir = CUI_ROW; ui->nodes[head].align = CUI_ALIGN_CENTER; ui->nodes[head].w = CUI_FILL; ui->nodes[head].h = CUI_PX(30);
    ui->nodes[head].pad[1] = 12; ui->nodes[head].pad[3] = 12; ui->nodes[head].gap = 12;
    ui->nodes[head].bg = CUI_C(ui, SURFACE_MUTED);
    cui__open(ui, head);
    if (f->multi) {
        int cell = cui__node_new(ui, 0);
        ui->nodes[cell].w = CUI_PX(18); ui->nodes[cell].h = CUI_FILL;
        ui->nodes[cell].dir = CUI_ROW; ui->nodes[cell].align = CUI_ALIGN_CENTER; ui->nodes[cell].justify = CUI_JUSTIFY_CENTER;
        cui__open(ui, cell);
        cui_id all_id = f->id ^ 0xA11u;
        cui_interact ar = cui__interact(ui, all_id, CUI_IF_KEEP_FOCUS);
        if (ar.clicked && s->eligible_count > 0) {
            s->nav_error = false;
            cui__fb_mark_all(s, s->marked_count < s->eligible_count);
            ui->focus = f->lid;
        }
        bool all_on = s->eligible_count > 0 && s->marked_count == s->eligible_count;
        bool mixed = s->marked_count > 0 && s->marked_count < s->eligible_count;
        cui__fb_checkbox(ui, all_id, all_on, mixed);
        if (ar.hovered && s->eligible_count > 0) cui__set_cursor(ui, CUI_CURSOR_HAND);
        cui__close(ui);
    }
    static const char *titles[3] = { "Name", "Date modified", "Size" };
    for (int k = 0; k < 3; k++) {
        if ((k == 1 && f->narrow) || (k == 2 && f->tiny)) continue;
        cui_id hid = f->id ^ (0x4EAD0u + (unsigned)k);
        cui_interact hr = cui__interact(ui, hid, f->multi ? CUI_IF_KEEP_FOCUS : 0);
        if (hr.clicked) { s->nav_error = false; if (s->sort == k) s->desc = !s->desc; else { s->sort = k; s->desc = false; } }
        int c = cui__node_new(ui, hid);
        cui_node *hn = &ui->nodes[c];
        hn->dir = CUI_ROW; hn->align = CUI_ALIGN_CENTER; hn->gap = 4; hn->h = CUI_FILL;
        hn->w = k == 0 ? CUI_FILL : CUI_PX(k == 1 ? 150 : 76);
        hn->justify = k == 2 ? CUI_JUSTIFY_END : CUI_JUSTIFY_START;
        cui__mark_interactive(ui, c, 0);
        if (hr.hovered) cui__set_cursor(ui, CUI_CURSOR_HAND);
        cui__open(ui, c);
        int t = cui__text_node(ui, titles[k], -1, CUI_FONT_MEDIUM, f->fx, s->sort == k || hr.hovered ? CUI_C(ui, FOREGROUND) : CUI_C(ui, TEXT_SECONDARY), false);
        ui->nodes[t].line_height = 1.3f;
        if (s->sort == k) cui__icon_node(ui, s->desc ? CUI_ICON_ARROW_DOWN : CUI_ICON_ARROW_UP, 12, CUI_C(ui, FOREGROUND));
        cui__close(ui);
    }
    cui__close(ui);
    int line = cui__leaf(ui, 0, CUI_FILL, CUI_PX(1));
    ui->nodes[line].bg = CUI_C(ui, BORDER);
}

/* the next entry, from the selection on, whose name starts with what was typed (ASCII, any case) */
static int cui__fb_type_ahead(cui__fb_state *s, int pos) {
    int start = s->typed_n == 1 ? pos + 1 : CUI_MAX(pos, 0);
    for (int j = 0; j < s->norder; j++) {
        int k = (start + j) % s->norder;
        const char *nm = s->ent[s->order[k]].name;
        bool ok = true;
        for (int c = 0; c < s->typed_n && ok; c++) ok = cui__ascii_lower((unsigned char)nm[c]) == cui__ascii_lower((unsigned char)s->typed[c]);
        if (ok) return k;
    }
    return -1;
}

static int cui__fb_nav_key(cui_ctx *ui, cui_key k) {
    if (cui_shortcut(ui, CUI_MOD_SHIFT, k)) return 2;
    if (cui_shortcut(ui, 0, k)) return 1;
    return 0;
}

/* keys: on the list (arrows, pages, Home, End, Enter, type-ahead, Backspace), and anywhere
 * when nothing else has focus (Alt+arrows for history, F5) */
static void cui__fb_keys(cui__fb_frame *f) {
    cui_ctx *ui = f->ui;
    cui__fb_state *s = f->s;
    int pos = cui__fb_order_pos(s, s->sel);
    if (!s->error && f->lr.focused && s->norder > 0) {
        int np = pos, page = (int)CUI_MAX(1.0f, (f->pr.h - 80) / CUI__FB_ROW);
        bool shift_nav = false;
        if (f->multi) {
            int dn = cui__fb_nav_key(ui, CUI_KEY_DOWN), up = cui__fb_nav_key(ui, CUI_KEY_UP);
            int pd = cui__fb_nav_key(ui, CUI_KEY_PAGE_DOWN), pu = cui__fb_nav_key(ui, CUI_KEY_PAGE_UP);
            int hm = cui__fb_nav_key(ui, CUI_KEY_HOME), en = cui__fb_nav_key(ui, CUI_KEY_END);
            bool any_nav = dn || up || pd || pu || hm || en;
            if (dn) np = pos < 0 ? 0 : pos + 1;
            if (up) np = pos < 0 ? 0 : pos - 1;
            if (pd) np = (pos < 0 ? 0 : pos) + page;
            if (pu) np = (pos < 0 ? 0 : pos) - page;
            if (hm) np = 0;
            if (en) np = s->norder - 1;
            shift_nav = dn == 2 || up == 2 || pd == 2 || pu == 2 || hm == 2 || en == 2;
            if (any_nav) {
                s->nav_error = false;
                np = CUI_CLAMP(np, 0, s->norder - 1);
                if (shift_nav) {
                    int ap = cui__fb_order_pos(s, s->anchor);
                    if (ap < 0) { ap = pos >= 0 ? pos : np; s->anchor = s->order[ap]; }
                    s->sel = s->order[np]; pos = np; s->scroll_to_sel = true;
                    cui__fb_mark_range(s, ap, np);
                } else if (np != pos) {
                    s->sel = s->order[np]; pos = np; s->anchor = s->sel; s->scroll_to_sel = true;
                }
            }
            if (cui_shortcut(ui, 0, CUI_KEY_SPACE) && pos >= 0 && !s->ent[s->sel].dir) {
                s->nav_error = false;
                cui__fb_set_mark(s, s->sel, !s->marked[s->sel]);
                s->anchor = s->sel;
            }
            if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_A)) { s->nav_error = false; cui__fb_mark_all(s, true); }
            if (cui_shortcut(ui, 0, CUI_KEY_ESCAPE)) { s->nav_error = false; cui__fb_clear_marks(s); }
            if (cui_shortcut(ui, 0, CUI_KEY_ENTER)) {
                s->nav_error = false;
                if (pos >= 0 && s->ent[s->sel].dir) f->picked = s->sel;
                else if (s->marked_count > 0) f->confirm_marked = true;
            }
            if (ui->text_in_len > 0 && !(ui->mods & (CUI_MOD_CTRL | CUI_MOD_ALT | CUI_MOD_SUPER)) &&
                !cui_key_pressed(ui, CUI_KEY_SPACE)) {
                s->nav_error = false;
                if (ui->time - s->typed_at > 1.0) s->typed_n = 0;
                for (int k = 0; k < ui->text_in_len && s->typed_n < 31; k++) s->typed[s->typed_n++] = ui->text_in[k];
                s->typed[s->typed_n] = 0;
                s->typed_at = ui->time;
                int k = cui__fb_type_ahead(s, pos);
                if (k >= 0 && k != pos) { s->sel = s->order[k]; pos = k; s->anchor = s->sel; s->scroll_to_sel = true; }
            }
        } else {
            if (cui_key_pressed(ui, CUI_KEY_DOWN)) np = pos < 0 ? 0 : pos + 1;
            if (cui_key_pressed(ui, CUI_KEY_UP)) np = pos < 0 ? 0 : pos - 1;
            if (cui_key_pressed(ui, CUI_KEY_PAGE_DOWN)) np = (pos < 0 ? 0 : pos) + page;
            if (cui_key_pressed(ui, CUI_KEY_PAGE_UP)) np = (pos < 0 ? 0 : pos) - page;
            if (cui_key_pressed(ui, CUI_KEY_HOME)) np = 0;
            if (cui_key_pressed(ui, CUI_KEY_END)) np = s->norder - 1;
            if (cui_key_pressed(ui, CUI_KEY_ENTER) && pos >= 0) { s->nav_error = false; f->picked = s->sel; }
            if (ui->text_in_len > 0 && !(ui->mods & (CUI_MOD_CTRL | CUI_MOD_ALT))) {
                if (ui->time - s->typed_at > 1.0) s->typed_n = 0;
                for (int k = 0; k < ui->text_in_len && s->typed_n < 31; k++) s->typed[s->typed_n++] = ui->text_in[k];
                s->typed[s->typed_n] = 0;
                s->typed_at = ui->time;
                int k = cui__fb_type_ahead(s, pos);
                if (k >= 0) np = k;
            }
            if (np != pos) { s->nav_error = false; np = CUI_CLAMP(np, 0, s->norder - 1); s->sel = s->order[np]; pos = np; s->scroll_to_sel = true; }
        }
    }
    if (f->lr.focused || ui->focus == 0) {
        if (cui_key_pressed(ui, CUI_KEY_BACKSPACE) && f->lr.focused) f->go_up = true;
        if (cui_key_pressed(ui, CUI_KEY_LEFT) && (ui->mods & CUI_MOD_ALT)) f->go_back = true;
        if (cui_key_pressed(ui, CUI_KEY_RIGHT) && (ui->mods & CUI_MOD_ALT)) f->go_fwd = true;
        if (cui_key_pressed(ui, CUI_KEY_F5)) f->reload = true;
    }
    /* keep the selection in view */
    if (s->scroll_to_sel && pos >= 0) {
        cui_scroll_state *ss = cui_state(ui, cui_make_id(ui, "rows"), sizeof *ss);
        float y = pos * CUI__FB_ROW, vh = ss->view_h > 0 ? ss->view_h : 300;
        if (y < ss->ty) ss->ty = y;
        else if (y + CUI__FB_ROW > ss->ty + vh) ss->ty = y + CUI__FB_ROW - vh;
        s->scroll_to_sel = false;
    }
}

/* the rows in view, or why there are none */
static void cui__fb_build_rows(cui__fb_frame *f) {
    cui_ctx *ui = f->ui;
    cui__fb_state *s = f->s;
    if (s->error || s->norder == 0) {
        int e = cui__node_new(ui, 0);
        ui->nodes[e].w = CUI_FILL; ui->nodes[e].h = CUI_FILL; ui->nodes[e].align = CUI_ALIGN_CENTER; ui->nodes[e].justify = CUI_JUSTIFY_CENTER;
        cui__open(ui, e);
        const char *msg = s->error ? "This folder could not be read" : s->query[0] ? "Nothing matches the filter" : "This folder is empty";
        cui__text_node(ui, msg, -1, CUI_FONT_BODY, f->fs, CUI_C(ui, TEXT_MUTED), false);
        cui__close(ui);
        return;
    }
    int first, last;
    cui_virtual_list_begin(ui, "rows", s->norder, CUI__FB_ROW, CUI_FILL, &first, &last);
    time_t now = time(NULL);
    if (!ui->mdown[0] && !ui->mreleased[0]) s->press_id = 0;
    for (int k = first; k < last; k++) {
        int i = s->order[k];
        const cui_file_entry *e = &s->ent[i];
        cui_id rid = cui__hash(&i, sizeof i, f->id ^ 0x20E5u);
        cui_id cid = rid ^ 0xC4Eu;
        cui_interact rr = cui__interact(ui, rid, CUI_IF_KEEP_FOCUS);
        cui_interact cr;
        memset(&cr, 0, sizeof cr);
        bool check_clicked = false;
        if (f->multi && !e->dir) {
            cr = cui__interact(ui, cid, CUI_IF_KEEP_FOCUS);
            if (cr.hovered && ui->mpressed[0]) { s->press_id = cid; s->press_mods = ui->mods; }
            if (cr.clicked) {
                check_clicked = true;
                s->nav_error = false;
                int mods = s->press_id == cid ? s->press_mods : ui->mods;
                ui->focus = f->lid;
                s->sel = i;
                if (mods & CUI_MOD_SHIFT) {
                    int ap = cui__fb_order_pos(s, s->anchor);
                    if (ap < 0) { ap = k; s->anchor = i; }
                    cui__fb_mark_range(s, ap, k);
                } else {
                    cui__fb_set_mark(s, i, !(s->marked && s->marked[i]));
                    s->anchor = i;
                }
                if (s->press_id == cid) s->press_id = 0;
            }
        }
        if (f->multi) {
            if (!check_clicked && rr.hovered && ui->mpressed[0]) { s->press_id = rid; s->press_mods = ui->mods; }
            if (!check_clicked && rr.clicked) {
                s->nav_error = false;
                int mods = s->press_id == rid ? s->press_mods : ui->mods;
                ui->focus = f->lid;
                s->sel = i;
                if (e->dir) {
                    if (ui->click_count >= 2 && !(mods & (CUI_MOD_PRIMARY | CUI_MOD_SHIFT))) {
                        f->picked = i;
                    } else if (mods & CUI_MOD_SHIFT) {
                        int ap = cui__fb_order_pos(s, s->anchor);
                        if (ap >= 0) cui__fb_mark_range(s, ap, k);
                    } else if (!(mods & CUI_MOD_PRIMARY)) {
                        cui__fb_clear_marks(s);
                        s->anchor = -1;
                    }
                } else {
                    if (ui->click_count >= 2 && !(mods & (CUI_MOD_PRIMARY | CUI_MOD_SHIFT))) {
                        cui__fb_clear_marks(s);
                        cui__fb_set_mark(s, i, true);
                        s->anchor = i;
                        f->picked = i;
                    } else if (mods & CUI_MOD_SHIFT) {
                        int ap = cui__fb_order_pos(s, s->anchor);
                        if (ap < 0) { ap = k; s->anchor = i; }
                        cui__fb_mark_range(s, ap, k);
                    } else if (mods & CUI_MOD_PRIMARY) {
                        cui__fb_set_mark(s, i, !(s->marked && s->marked[i]));
                        s->anchor = i;
                    } else {
                        cui__fb_clear_marks(s);
                        cui__fb_set_mark(s, i, true);
                        s->anchor = i;
                    }
                }
                if (s->press_id == rid) s->press_id = 0;
            }
        } else {
            if (rr.clicked || (rr.pressed && ui->mpressed[0])) { s->sel = i; ui->focus = f->lid; }
            if (rr.clicked && ui->click_count >= 2) f->picked = i;
        }
        bool sel = i == s->sel;
        bool marked = f->multi && !e->dir && s->marked && s->marked[i];
        int row = cui__node_new(ui, rid);
        cui_node *rn = &ui->nodes[row];
        rn->dir = CUI_ROW; rn->gap = 12; rn->align = CUI_ALIGN_CENTER; rn->w = CUI_FILL; rn->h = CUI_PX(CUI__FB_ROW);
        rn->pad[1] = rn->pad[3] = 12;
        if (f->multi) {
            cui_color active_tint = f->lr.focused ? cui_mix(CUI_C(ui, SURFACE), cui__emphasis(ui), ui->accent == CUI_ACCENT_NEUTRAL ? 0.08f : 0.16f) : CUI_C(ui, ACTIVE);
            rn->bg = marked ? active_tint : (sel && e->dir) ? CUI_C(ui, ACTIVE) : (rr.hovered || cr.hovered) ? CUI_C(ui, HOVER) : cui__rgba(0, 0, 0, 0);
        } else {
            rn->bg = sel ? (f->lr.focused ? cui_mix(CUI_C(ui, SURFACE), cui__emphasis(ui), ui->accent == CUI_ACCENT_NEUTRAL ? 0.08f : 0.16f) : CUI_C(ui, ACTIVE)) : rr.hovered ? CUI_C(ui, HOVER) : cui__rgba(0, 0, 0, 0);
        }
        cui__mark_interactive(ui, row, 0);
        cui__open(ui, row);
        if (f->multi && f->lr.focused && f->lr.focus_visible && sel) {
            int bar = cui__absolute(ui, 0, 0, 0, 2, CUI__FB_ROW);
            ui->nodes[bar].bg = cui__emphasis(ui);
        }
        if (f->multi) {
            int cell = cui__node_new(ui, 0);
            ui->nodes[cell].w = CUI_PX(18); ui->nodes[cell].h = CUI_FILL;
            ui->nodes[cell].dir = CUI_ROW; ui->nodes[cell].align = CUI_ALIGN_CENTER; ui->nodes[cell].justify = CUI_JUSTIFY_CENTER;
            cui__open(ui, cell);
            if (!e->dir) {
                cui__fb_checkbox(ui, cid, marked, false);
                if (cr.hovered) cui__set_cursor(ui, CUI_CURSOR_HAND);
            }
            cui__close(ui);
        }
        int nm = cui__node_new(ui, 0);
        ui->nodes[nm].dir = CUI_ROW; ui->nodes[nm].gap = 8; ui->nodes[nm].align = CUI_ALIGN_CENTER; ui->nodes[nm].w = CUI_FILL;
        cui__open(ui, nm);
        cui__icon_node(ui, cui__file_icon(e), 15, e->dir ? CUI_C(ui, FOREGROUND) : CUI_C(ui, TEXT_SECONDARY));
        int t = cui__text_node(ui, e->name, -1, CUI_FONT_BODY, f->fs, CUI_C(ui, FOREGROUND), false);
        ui->nodes[t].w = CUI_FILL; ui->nodes[t].line_height = 1.3f;
        cui__close(ui);
        if (!f->narrow) {
            int dt = cui__text_node(ui, cui__file_date(ui, e->modified, now), -1, CUI_FONT_BODY, f->fx, CUI_C(ui, TEXT_SECONDARY), false);
            ui->nodes[dt].w = CUI_PX(150); ui->nodes[dt].flags |= CUI_NF_TABULAR;
        }
        if (!f->tiny) {
            int sz = cui__text_node(ui, cui__file_size(ui, e), -1, CUI_FONT_BODY, f->fx, CUI_C(ui, TEXT_SECONDARY), false);
            ui->nodes[sz].w = CUI_PX(76); ui->nodes[sz].text_align = CUI_TEXT_RIGHT; ui->nodes[sz].flags |= CUI_NF_TABULAR;
        }
        cui__close(ui);
    }
    cui_virtual_list_end(ui);
}

/* carry out what was asked this frame: open, a path bar segment, a typed path, a place,
 * up, back, forward, reload */
static void cui__fb_navigate(cui__fb_frame *f, cui_file_browser_result *res) {
    cui__fb_state *s = f->s;
    char *path = f->path;
    size_t path_cap = f->path_cap;
    char target[CUI__FB_PATH];
    target[0] = 0;
    if (f->picked >= 0 && f->picked < s->n) {
        const cui_file_entry *e = &s->ent[f->picked];
        const char *joined = cui__fb_join_frame(f->ui, path, e->name, !f->o->list || f->o->list == cui_fs_list);
        if (e->dir) cui__fb_go(s, path, path_cap, joined, true);
        else res->picked = joined;
    }
    if (f->pb.clicked >= 0 && f->pb.clicked < f->nseg - 1) {
        cui__fb_path_prefix(path, f->root_len, f->plen, f->pb.clicked, target, sizeof target);
        cui__fb_go(s, path, path_cap, target, true);
    }
    if (f->pb.submitted) cui__fb_go(s, path, path_cap, f->pb.submitted, true);
    if (f->go_to) cui__fb_go(s, path, path_cap, f->go_to, true);
    if (f->go_up) {
        if (strlen(path) < sizeof target) {
            snprintf(target, sizeof target, "%s", path);
            if (cui__path_up(target)) cui__fb_go(s, path, path_cap, target, true);
        } else s->nav_error = true;
    }
    if (f->go_back && s->hpos > 0) {
        const char *prev = s->hist[s->hpos - 1];
        if (strlen(prev) < path_cap) {
            s->hpos--; snprintf(path, path_cap, "%s", prev);
            s->nav_error = false; s->query[0] = 0; cui__fb_clear_marks(s); s->sel = -1; s->anchor = -1;
        } else s->nav_error = true;
    }
    if (f->go_fwd && s->hpos < s->hn - 1) {
        const char *next = s->hist[s->hpos + 1];
        if (strlen(next) < path_cap) {
            s->hpos++; snprintf(path, path_cap, "%s", next);
            s->nav_error = false; s->query[0] = 0; cui__fb_clear_marks(s); s->sel = -1; s->anchor = -1;
        } else s->nav_error = true;
    }
    if (f->reload) { s->nav_error = false; s->reload = true; }
}

static cui_file_browser_result cui__file_browser_ex(cui_ctx *ui, const char *id_str, char *path, size_t path_cap,
                                                    const cui_file_browser_opts *o, bool build_marked, bool *out_confirm_marked) {
    cui_file_browser_opts d;
    memset(&d, 0, sizeof d);
    if (!o) o = &d;
    cui_file_browser_result res = { NULL, NULL, false, false, NULL, 0 };
    if (out_confirm_marked) *out_confirm_marked = false;
    if (!path || path_cap < 2) return res;
    cui__fb_frame f;
    memset(&f, 0, sizeof f);
    f.ui = ui; f.o = o; f.path = path; f.path_cap = path_cap; f.picked = -1;
    f.multi = o->multiple && !o->folders_only;
    f.id = cui_make_id(ui, id_str ? id_str : "files");
    cui__fb_state *s = f.s = cui_state(ui, f.id, sizeof *s);
    cui__state_set_dtor(ui, f.id, cui__fb_dtor);
    if (!*path) snprintf(path, path_cap, ".");
    if (!s->init) { s->sel = -1; s->anchor = -1; s->init = true; }
    if (!f.multi && s->marked_count > 0) cui__fb_clear_marks(s);
    char before[CUI__FB_PATH];
    bool before_ok = strlen(path) < sizeof before;
    if (before_ok) snprintf(before, sizeof before, "%s", path);
    if (s->reload) s->places_init = false;
    if (s->reload || !before_ok || strcmp(s->loaded, path) != 0) { cui__fb_load(ui, s, path, o); s->reload = false; }
    cui__fb_order(ui, s, o);
    cui_push_id(ui, id_str ? id_str : "files");
    f.pr = cui__prev_rect(ui, f.id);
    f.narrow = f.pr.w > 0 && f.pr.w < 560; f.tiny = f.pr.w > 0 && f.pr.w < 380;
    int col = cui__node_new(ui, f.id);
    cui_node *cn = &ui->nodes[col];
    cn->w = o->width.kind ? o->width : CUI_FILL;
    cn->h = o->height.kind ? o->height : CUI_PX(380);
    cn->self_align = CUI_ALIGN_STRETCH; cn->gap = 8;
    cui__open(ui, col);
    cui__fb_build_toolbar(&f);
    /* body: places and the list */
    int body = cui__node_new(ui, 0);
    ui->nodes[body].dir = CUI_ROW; ui->nodes[body].gap = 8; ui->nodes[body].w = CUI_FILL; ui->nodes[body].h = CUI_FILL;
    ui->nodes[body].align = CUI_ALIGN_STRETCH;
    cui__open(ui, body);
    if (!o->no_places && !f.narrow) cui__fb_build_places(&f);
    /* the list: a header that sorts, then the rows in view */
    f.lid = f.id ^ 0x115Du;
    f.lr = cui__interact(ui, f.lid, CUI_IF_FOCUSABLE);
    int list = cui__node_new(ui, f.lid);
    cui_node *ln = &ui->nodes[list];
    ln->w = CUI_FILL; ln->h = CUI_FILL; ln->gap = 0;
    ln->border = 1; ln->border_color = CUI_C(ui, BORDER);
    ln->radius = CUI_CORNERS(ui->theme.radius_control);
    ln->bg = CUI_C(ui, SURFACE);
    ln->flags |= CUI_NF_CLIP;
    cui__mark_interactive(ui, list, CUI_IF_FOCUSABLE);
    cui__focus_ring(ui, list, f.lr.focus_visible ? 1.0f : 0.0f);
    cui__open(ui, list);
    f.fs = cui__fs(ui, ui->theme.text_sm); f.fx = cui__fs(ui, ui->theme.text_xs);
    cui__fb_build_header(&f);
    cui__fb_order(ui, s, o);   /* reflect toolbar filter or header sort edits in the same frame */
    cui__fb_keys(&f);
    cui__fb_build_rows(&f);
    cui__close(ui);   /* list */
    cui__close(ui);   /* body */
    cui__close(ui);   /* column */
    cui_pop_id(ui);

    cui__fb_navigate(&f, &res);
    res.navigated = before_ok ? strcmp(before, path) != 0 : false;
    if (res.navigated) {
        s->query[0] = 0;
        cui__fb_clear_marks(s);
        s->sel = -1;
        s->anchor = -1;
    }
    bool local_disk = !o->list || o->list == cui_fs_list;
    if (!s->error && !res.navigated) {
        if (s->sel >= 0 && s->sel < s->n) {
            res.selected = cui__fb_join_frame(ui, path, s->ent[s->sel].name, local_disk);
        }
        if (f.multi && s->marked_count > 0) {
            if (build_marked) {
                const char **arr = cui__frame_alloc(ui, sizeof(const char *) * (size_t)s->marked_count);
                if (arr) {
                    int m = 0;
                    for (int k = 0; k < s->norder && m < s->marked_count; k++) {
                        int i = s->order[k];
                        if (!s->ent[i].dir && s->marked && s->marked[i]) arr[m++] = cui__fb_join_frame(ui, path, s->ent[i].name, local_disk);
                    }
                    res.marked = arr;
                    res.marked_count = m;
                    if (f.confirm_marked && m > 0 && !res.picked) res.picked = arr[0];
                }
            } else {
                res.marked_count = s->marked_count;
                if (out_confirm_marked && f.confirm_marked) *out_confirm_marked = true;
            }
        }
    } else if (s->error) {
        res.picked = NULL;
    }
    res.error = s->error || s->nav_error;
    ui->last_id = f.lid;
    return res;
}

cui_file_browser_result cui_file_browser_ex(cui_ctx *ui, const char *id_str, char *path, size_t path_cap, const cui_file_browser_opts *o) {
    return cui__file_browser_ex(ui, id_str, path, path_cap, o, true, NULL);
}

/* ------------------------------------------------------------------------ */
/* Open and save dialog                                                     */
/* ------------------------------------------------------------------------ */

typedef struct { char path[CUI__FB_PATH]; char name[256]; uint32_t sel_hash; int last_marked; bool init, overflow_err, path_error; } cui__fp_state;

/* Pack all marked files in visible order as '\0'-separated paths ending with an empty string ("\0\0"). */
static bool cui__fp_pack_marked(const cui__fb_state *bs, const char *dir, bool local_disk, char *out, size_t out_cap, size_t *out_needed) {
    size_t needed = 1u;   /* terminating empty string */
    bool arith_overflow = false;
    int count = 0;
    for (int k = 0; k < bs->norder; k++) {
        int i = bs->order[k];
        if (bs->ent[i].dir || !bs->marked || !bs->marked[i]) continue;
        size_t len = cui__fb_join_len(dir, bs->ent[i].name, local_disk, NULL, NULL);
        if (len >= SIZE_MAX - needed) { arith_overflow = true; break; }
        needed += len + 1u;
        count++;
    }
    if (count == 0) return false;
    if (arith_overflow) {
        if (out_needed) *out_needed = SIZE_MAX;
        if (out && out_cap > 0) out[0] = '\0';
        return false;
    }
    if (out_needed) *out_needed = needed;
    if (!out || out_cap < needed || out_cap < 2u) {
        if (out && out_cap > 0) out[0] = '\0';
        return false;
    }
    size_t pos = 0;
    for (int k = 0; k < bs->norder; k++) {
        int i = bs->order[k];
        if (bs->ent[i].dir || !bs->marked || !bs->marked[i]) continue;
        bool sep = false;
        char c = CUI__SEP;
        size_t dl = strlen(dir), nl = strlen(bs->ent[i].name);
        cui__fb_join_len(dir, bs->ent[i].name, local_disk, &sep, &c);
        memcpy(out + pos, dir, dl); pos += dl;
        if (sep) out[pos++] = c;
        memcpy(out + pos, bs->ent[i].name, nl + 1u); pos += nl + 1u;
    }
    out[pos] = '\0';
    return true;
}

bool cui_file_picker_ex(cui_ctx *ui, const char *id_str, bool *open, char *out, size_t out_cap, const cui_file_picker_opts *o) {
    cui_file_picker_opts d;
    memset(&d, 0, sizeof d);
    if (!o) o = &d;
    if (o->out_needed) *o->out_needed = 0;
    if (!open) return false;
    cui_id id = cui_make_id(ui, id_str ? id_str : "file-dialog");
    cui__fp_state *s = cui_state(ui, id, sizeof *s);
    if (!*open) { s->init = false; s->overflow_err = false; s->path_error = false; }
    bool opening = *open && !s->init;
    if (opening) {
        const char *start = o->start && *o->start ? o->start : ".";
        size_t slen = strlen(start);
        if (slen >= sizeof s->path) {
            s->path[0] = 0;
            s->path_error = true;
        } else {
            memcpy(s->path, start, slen + 1u);
            s->path_error = false;
        }
        snprintf(s->name, sizeof s->name, "%s", o->name ? o->name : "");
        s->overflow_err = false;
        s->last_marked = -1;
        s->init = true;
    }
    bool done = false;
    bool multi = o->multiple && !o->save && !o->folders;
    const char *title = o->title ? o->title : o->save ? "Save" : o->folders ? "Choose a folder" : "Open";
    cui_dialog_opts dopt;
    memset(&dopt, 0, sizeof dopt);
    dopt.width = CUI_MIN(780.0f, ui->vw - 24);
    cui_push_id(ui, id_str ? id_str : "file-dialog");
    if (cui_dialog_begin(ui, title, open, &dopt)) {
        cui_file_browser_opts bo;
        memset(&bo, 0, sizeof bo);
        bo.height = CUI_PX(CUI_MIN(400.0f, ui->vh - 260));
        bo.filter = o->filter; bo.folders_only = o->folders; bo.list = o->list; bo.list_user = o->list_user;
        bo.multiple = multi;
        cui__fb_state *bs = cui_state(ui, cui_make_id(ui, "browser"), sizeof *bs);
        if (opening) { bs->reload = true; bs->nav_error = false; }
        bool confirm_marked = false;
        cui_file_browser_result r;
        if (s->path_error) {
            memset(&r, 0, sizeof r);
            r.error = true;
            int box = cui__node_new(ui, 0);
            ui->nodes[box].w = CUI_FILL; ui->nodes[box].h = bo.height;
            ui->nodes[box].align = CUI_ALIGN_CENTER; ui->nodes[box].justify = CUI_JUSTIFY_CENTER;
            ui->nodes[box].border = 1; ui->nodes[box].border_color = CUI_C(ui, BORDER);
            ui->nodes[box].radius = CUI_CORNERS(ui->theme.radius_control);
            ui->nodes[box].bg = CUI_C(ui, SURFACE);
            cui__open(ui, box);
            cui__text_node(ui, "This folder could not be read", -1, CUI_FONT_BODY, cui__fs(ui, ui->theme.text_sm), CUI_C(ui, TEXT_MUTED), false);
            cui__close(ui);
        } else {
            r = cui__file_browser_ex(ui, "browser", s->path, sizeof s->path, &bo, false, &confirm_marked);
            bs = cui_state(ui, cui_make_id(ui, "browser"), sizeof *bs);
        }
        if (r.navigated || r.marked_count != s->last_marked) {
            s->overflow_err = false;
            s->last_marked = r.marked_count;
        }
        /* save: selecting a file puts its name in the field */
        uint32_t selh = r.selected ? cui__hash_str(r.selected, 0x5E1u) : 0;
        if (o->save && r.selected && selh != s->sel_hash) {
            if (bs->sel >= 0 && bs->sel < bs->n && bs->ent && !bs->ent[bs->sel].dir) {
                const char *nm = r.selected + strlen(r.selected);
                while (nm > r.selected && !cui__is_sep(nm[-1])) nm--;
                snprintf(s->name, sizeof s->name, "%s", nm);
            }
        }
        s->sel_hash = selh;
        int foot = cui__node_new(ui, 0);
        ui->nodes[foot].dir = CUI_ROW; ui->nodes[foot].gap = 8; ui->nodes[foot].align = CUI_ALIGN_CENTER; ui->nodes[foot].w = CUI_FILL;
        ui->nodes[foot].flags |= CUI_NF_ROW_WRAP;
        cui__open(ui, foot);
        bool submit = false;
        if (o->save) {
            cui_input_opts io;
            memset(&io, 0, sizeof io);
            io.placeholder = "File name"; io.width = CUI_GROW(1);
            if (cui_input_ex(ui, "name", s->name, sizeof s->name, &io) & CUI_SUBMITTED) submit = s->name[0] != 0;
            ui->nodes[ui->last_node].min_w = 160;
        } else {
            const char *fl = o->folders ? NULL : o->filter_label ? o->filter_label : o->filter;
            const char *foot_text = fl ? fl : "";
            cui_color foot_color = CUI_C(ui, TEXT_SECONDARY);
            if (multi && s->overflow_err) {
                foot_text = "Selection does not fit in buffer";
                foot_color = CUI_C(ui, DANGER);
            } else if (!s->path_error && bs->nav_error) {
                foot_text = "Path is too long";
                foot_color = CUI_C(ui, DANGER);
            } else if (multi && r.marked_count > 0) {
                foot_text = fl && *fl
                    ? cui__frame_printf(ui, "%d selected \xc2\xb7 %s", r.marked_count, fl)
                    : cui__frame_printf(ui, "%d selected", r.marked_count);
            }
            int t = cui__text_node(ui, foot_text, -1, CUI_FONT_BODY, cui__fs(ui, ui->theme.text_sm), foot_color, false);
            ui->nodes[t].w = CUI_FILL; ui->nodes[t].min_w = 0;
        }
        cui_button_opts cb;
        memset(&cb, 0, sizeof cb);
        if (cui_button_ex(ui, "Cancel", &cb)) *open = false;
        bool sel_dir = !s->path_error && !bs->error && bs->sel >= 0 && bs->sel < bs->n && bs->ent && bs->ent[bs->sel].dir;
        bool can = o->save ? (s->name[0] != 0 && !s->path_error) : o->folders ? !s->path_error : multi ? (!bs->error && (r.marked_count > 0 || sel_dir)) : (!bs->error && r.selected != NULL);
        cb.variant = CUI_BUTTON_PRIMARY; cb.disabled = !can;
        bool confirm = cui_button_ex(ui, o->save ? "Save" : o->folders ? "Choose" : "Open", &cb) || submit;
        cui__close(ui);
        bool local_disk = !o->list || o->list == cui_fs_list;
        if (multi) {
            if (confirm && r.marked_count == 0 && sel_dir && r.selected) {
                cui__fb_go(bs, s->path, sizeof s->path, r.selected, true);
            } else if (r.picked || confirm_marked || (confirm && r.marked_count > 0)) {
                if (cui__fp_pack_marked(bs, s->path, local_disk, out, out_cap, o->out_needed)) {
                    s->overflow_err = false;
                    done = true;
                } else {
                    s->overflow_err = true;
                }
            }
        } else if (r.picked && !o->save && !o->folders) {
            snprintf(out, out_cap, "%s", r.picked); done = true;
        } else if (r.picked && o->save) {
            const char *nm = r.picked + strlen(r.picked);
            while (nm > r.picked && !cui__is_sep(nm[-1])) nm--;
            snprintf(s->name, sizeof s->name, "%s", nm);
        } else if (confirm) {
            if (o->save) {
                const char *joined = cui__fb_join_frame(ui, s->path, s->name, local_disk);
                snprintf(out, out_cap, "%s", joined);
                done = true;
            } else if (o->folders) { snprintf(out, out_cap, "%s", r.selected ? r.selected : s->path); done = true; }
            else if (r.selected) {
                /* Open on a folder enters it; on a file picks it */
                if (sel_dir) cui__fb_go(bs, s->path, sizeof s->path, r.selected, true);
                else { snprintf(out, out_cap, "%s", r.selected); done = true; }
            }
        }
        if (done) *open = false;
        cui_dialog_end(ui);
    }
    if (!*open) { s->init = false; s->overflow_err = false; s->path_error = false; }
    cui_pop_id(ui);
    return done;
}
