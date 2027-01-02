/* Rich text (WYSIWYG HTML) editor: structured block + inline-span document
 * backed by an HTML buffer, with tolerant HTML parsing & clean serialization,
 * persistent per-block mixed-style layout, selection, shared undo/redo,
 * formatting toolbar, link popover and an optional HTML source view. */
#include "cui_internal.h"
#ifdef CUI_TEXT_SHAPING
#include "cui_bidi.h"
#endif

#define RT_SALT      0x521C4E01u
#define RT_BAR_W     12.0f
#define RT_PAD_X     20.0f
#define RT_PAD_Y     16.0f

/* ------------------------------------------------------------------------ */
/* Document & persistent layout model                                       */
/* ------------------------------------------------------------------------ */

enum {
    RT_M_BOLD      = 1 << 0,
    RT_M_ITALIC    = 1 << 1,
    RT_M_UNDERLINE = 1 << 2,
    RT_M_STRIKE    = 1 << 3,
    RT_M_CODE      = 1 << 4
};

enum {
    RT_BK_P = 0,
    RT_BK_H1, RT_BK_H2, RT_BK_H3, RT_BK_H4, RT_BK_H5, RT_BK_H6,
    RT_BK_UL, RT_BK_OL,
    RT_BK_QUOTE,
    RT_BK_CODE,
    RT_BK_HR
};

enum { RT_AL_LEFT = 0, RT_AL_CENTER, RT_AL_RIGHT, RT_AL_JUSTIFY };

typedef struct {
    uint8_t flags;
    uint8_t tone;       /* 0 = default, 1..7 = palette tone, 255 = custom rgb */
    int16_t link;       /* -1 = none, else index into doc->links */
    uint8_t cr, cg, cb, pad_;
} rt_mark;

typedef struct {
    cui_font reg, bold, italic, bold_italic, mono;
    float body_size;
} rt_fonts;

typedef struct {
    int off, len;
    float x, w;
    rt_mark mark;
    bool code_lead, code_trail;
} rt_vseg;

typedef struct {
    int byte_start, byte_end;
    float rel_y, h, rel_base_y, width;   /* y/base_y relative to the block's y0 */
    int seg_first, seg_count;            /* indices into the owning block's segs[] */
    bool hard_end;
} rt_vline;

typedef struct {
    uint8_t kind;
    uint8_t align;
    char *text;
    rt_mark *marks;
    int len, cap;
    /* cached per-block stats */
    int words, chars;
    bool stats_dirty;
    /* cached per-block layout (heap-allocated, rebuilt only when dirty or geometry changes) */
    rt_vline *lines;
    int line_count, line_cap;
    rt_vseg *segs;
    int seg_count, seg_cap;
    float y0, y1, height;
    float x_left, content_w;
    int first_line;
    int ol_num;
    bool rtl;
    bool lay_dirty;
} rt_block;

typedef struct {
    rt_block *blocks;
    int count, cap;
    char **links;
    uint32_t *link_hash;      /* of each link, so that finding one among thousands compares numbers */
    int link_count, link_cap;
    bool has_unsupported;
    int word_count, char_count;
    bool stats_valid;
} rt_doc;

typedef struct {
    rt_fonts fonts;
    cui_font roles[5]; int font_count; /* the faces behind the fonts: a role can get another one while the app runs */
    float inner_w;
    bool unshaped;
    cui_direction dir;
    float total_h;
    int total_lines;
    bool valid;
} rt_lay_cache;

typedef struct { int blk, off; } rt_pos;

typedef struct {
    cui_edit_state ed;        /* first: shared undo/redo history and edit state */
    rt_doc doc;
    rt_lay_cache lay;
    rt_pos caret, anchor;
    rt_mark active_mark;
    bool has_active_mark;
    float pref_x;
    bool has_pref_x;
    double sy;
    float bar_t, bar_grab;
    bool bar_drag;
    double last_activity;
    int drag_unit;            /* 0 none, 1 char, 2 word, 3 block */
    uint32_t drag_gen;
    rt_pos drag_a, drag_b;
    float focus_t;
    uint64_t html_hash;
    int html_len;
    bool synced;
    bool init;
    bool source_mode;
    bool src_dirty;
    bool src_autofocus;
    uint32_t doc_gen;
    uint32_t src_epoch;
    /* link popover editing state */
    char link_buf[512];
    bool link_focus;
    rt_pos link_a, link_b;
    uint32_t link_gen;
    /* internal rich clipboard (used when OS clipboard text matches what we copied) */
    char *clip_plain;
    char *clip_html;
    /* toolbar chevron animation */
    float style_chev;
    bool tab_free;            /* Esc released Tab, which types spaces in a code block: the next one moves focus */
} rt_state;

static const cui_tone rt_palette[8] = {
    CUI_TONE_NEUTRAL, CUI_TONE_ROSE, CUI_TONE_DANGER, CUI_TONE_WARNING,
    CUI_TONE_SUCCESS, CUI_TONE_TEAL, CUI_TONE_INFO, CUI_TONE_VIOLET
};
static const char *const rt_tone_names[8] = {
    "neutral", "rose", "danger", "warning", "success", "teal", "info", "violet"
};

static rt_mark rt_mark_default(void) {
    rt_mark m;
    memset(&m, 0, sizeof m);
    m.link = -1;
    return m;
}

static bool rt_mark_eq(rt_mark a, rt_mark b) {
    if (a.flags != b.flags || a.tone != b.tone || a.link != b.link) return false;
    if (a.tone == 255 && (a.cr != b.cr || a.cg != b.cg || a.cb != b.cb)) return false;
    return true;
}

static bool rt_fonts_eq(const rt_fonts *a, const rt_fonts *b) {
    return a->reg == b->reg && a->bold == b->bold && a->italic == b->italic &&
           a->bold_italic == b->bold_italic && a->mono == b->mono &&
           fabsf(a->body_size - b->body_size) < 0.001f;
}

static int rt_pos_cmp(rt_pos a, rt_pos b) {
    if (a.blk != b.blk) return a.blk < b.blk ? -1 : 1;
    if (a.off != b.off) return a.off < b.off ? -1 : 1;
    return 0;
}

static void rt_sel_norm(rt_pos a, rt_pos b, rt_pos *lo, rt_pos *hi) {
    if (rt_pos_cmp(a, b) <= 0) { *lo = a; *hi = b; }
    else { *lo = b; *hi = a; }
}

static rt_pos rt_pos_clamp(const rt_doc *d, rt_pos p) {
    if (d->count <= 0) { p.blk = 0; p.off = 0; return p; }
    p.blk = CUI_CLAMP(p.blk, 0, d->count - 1);
    const rt_block *B = &d->blocks[p.blk];
    if (B->kind == RT_BK_HR) p.off = 0;
    else {
        p.off = CUI_CLAMP(p.off, 0, B->len);
        while (p.off > 0 && p.off < B->len && ((unsigned char)B->text[p.off] & 0xC0) == 0x80)
            p.off--;
    }
    return p;
}

static int rt_pos_to_flat(const rt_doc *d, rt_pos p) {
    p = rt_pos_clamp(d, p);
    int flat = 0;
    for (int bi = 0; bi < p.blk; bi++) flat += d->blocks[bi].len + 1;
    return flat + p.off;
}

static rt_pos rt_flat_to_pos(const rt_doc *d, int flat) {
    rt_pos p = { 0, 0 };
    if (d->count <= 0 || flat <= 0) return p;
    for (int bi = 0; bi < d->count; bi++) {
        int bl = d->blocks[bi].len;
        if (flat <= bl || bi == d->count - 1) {
            p.blk = bi;
            p.off = CUI_CLAMP(flat, 0, bl);
            return rt_pos_clamp(d, p);
        }
        flat -= bl + 1;
    }
    return p;
}

/* Fast 4-lane 64-bit hash so idle-frame external-change detection stays in the
 * tens of microseconds even on 256 KB documents. */
static uint64_t rt_hash_bytes(const char *s, int len) {
    uint64_t h0 = 0x9e3779b97f4a7c15ULL ^ (uint64_t)len;
    uint64_t h1 = 0xbf58476d1ce4e5b9ULL;
    uint64_t h2 = 0x94d049bb133111ebULL;
    uint64_t h3 = 0x2545f4914f6cdd1dULL;
    int i = 0;
    while (i + 32 <= len) {
        uint64_t w0, w1, w2, w3;
        memcpy(&w0, s + i, 8);
        memcpy(&w1, s + i + 8, 8);
        memcpy(&w2, s + i + 16, 8);
        memcpy(&w3, s + i + 24, 8);
        h0 = (h0 ^ w0) * 0x9e3779b185ebca87ULL;
        h1 = (h1 ^ w1) * 0xc2b2ae3d27d4eb4fULL;
        h2 = (h2 ^ w2) * 0x165667b19e3779f9ULL;
        h3 = (h3 ^ w3) * 0x85ebca77c2b2ae63ULL;
        i += 32;
    }
    uint64_t h = h0 ^ (h1 >> 1) ^ (h2 << 1) ^ (h3 >> 3);
    while (i + 8 <= len) {
        uint64_t w;
        memcpy(&w, s + i, 8);
        h = (h ^ w) * 0x9e3779b185ebca87ULL;
        i += 8;
    }
    while (i < len) {
        h ^= (unsigned char)s[i++];
        h *= 1099511628211ULL;
    }
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    return h;
}

/* ---- doc memory helpers ---- */

static void rt_block_free(cui_ctx *ui, rt_block *B) {
    cui__free(ui, B->text);
    cui__free(ui, B->marks);
    cui__free(ui, B->lines);
    cui__free(ui, B->segs);
    B->text = NULL; B->marks = NULL; B->len = B->cap = 0;
    B->lines = NULL; B->line_count = B->line_cap = 0;
    B->segs = NULL; B->seg_count = B->seg_cap = 0;
}

static void rt_doc_clear(cui_ctx *ui, rt_doc *d) {
    for (int i = 0; i < d->count; i++) rt_block_free(ui, &d->blocks[i]);
    d->count = 0;
    for (int i = 0; i < d->link_count; i++) cui__free(ui, d->links[i]);
    d->link_count = 0;
    d->has_unsupported = false;
    d->word_count = 0;
    d->char_count = 0;
    d->stats_valid = false;
}

static void rt_doc_free(cui_ctx *ui, rt_doc *d) {
    rt_doc_clear(ui, d);
    cui__free(ui, d->blocks);
    cui__free(ui, d->links);
    cui__free(ui, d->link_hash);
    memset(d, 0, sizeof *d);
}

static void rt_clear_undo(cui_ctx *ui, rt_state *st) {
    for (int i = 0; i < CUI__UNDO_MAX; i++) {
        cui__free(ui, st->ed.undo[i]);
        st->ed.undo[i] = NULL;
    }
    st->ed.undo_count = 0;
    st->ed.undo_pos = 0;
    st->ed.last_edit = 0;
    st->ed.last_kind = 0;
    st->ed.last_cursor = 0;
}

static void rt_state_free(cui_ctx *ui, void *ptr) {
    rt_state *st = ptr;
    rt_doc_free(ui, &st->doc);
    rt_clear_undo(ui, st);
    cui__free(ui, st->clip_plain);
    cui__free(ui, st->clip_html);
}

static void rt_block_reserve(cui_ctx *ui, rt_block *B, int need) {
    if (B->len + need + 1 <= B->cap) return;
    int ncap = B->cap ? B->cap * 2 : 64;
    while (ncap < B->len + need + 1) ncap *= 2;
    B->text = cui__realloc(ui, B->text, (size_t)ncap);
    B->marks = cui__realloc(ui, B->marks, (size_t)ncap * sizeof(rt_mark));
    B->cap = ncap;
}

/* n empty blocks before block `at`; returns the first */
static rt_block *rt_doc_insert_blocks(cui_ctx *ui, rt_doc *d, int at, int n, uint8_t kind, uint8_t align) {
    if (d->count + n > d->cap) {
        int ncap = d->cap ? d->cap * 2 : 16;
        while (ncap < d->count + n) ncap *= 2;
        d->blocks = cui__realloc(ui, d->blocks, (size_t)ncap * sizeof(rt_block));
        d->cap = ncap;
    }
    at = CUI_CLAMP(at, 0, d->count);
    if (at < d->count) memmove(&d->blocks[at + n], &d->blocks[at], (size_t)(d->count - at) * sizeof(rt_block));
    d->count += n;
    memset(&d->blocks[at], 0, (size_t)n * sizeof(rt_block));
    for (int i = at; i < at + n; i++) {
        rt_block *B = &d->blocks[i];
        B->kind = kind;
        B->align = align;
        B->lay_dirty = true;
        B->stats_dirty = true;
    }
    d->stats_valid = false;
    return &d->blocks[at];
}

static rt_block *rt_doc_insert_block(cui_ctx *ui, rt_doc *d, int at, uint8_t kind, uint8_t align) {
    return rt_doc_insert_blocks(ui, d, at, 1, kind, align);
}

static void rt_doc_remove_blocks(cui_ctx *ui, rt_doc *d, int at, int n) {
    if (at < 0 || n <= 0 || at + n > d->count) return;
    for (int i = at; i < at + n; i++) rt_block_free(ui, &d->blocks[i]);
    if (at + n < d->count) memmove(&d->blocks[at], &d->blocks[at + n], (size_t)(d->count - at - n) * sizeof(rt_block));
    d->count -= n;
    d->stats_valid = false;
}

static void rt_doc_remove_block(cui_ctx *ui, rt_doc *d, int at) { rt_doc_remove_blocks(ui, d, at, 1); }

static int16_t rt_doc_intern_link(cui_ctx *ui, rt_doc *d, const char *url, int ulen) {
    if (!url || ulen <= 0) return -1;
    uint32_t h = cui__hash(url, (size_t)ulen, 0);
    for (int i = 0; i < d->link_count; i++) {
        if (d->link_hash[i] == h && (int)strlen(d->links[i]) == ulen && memcmp(d->links[i], url, (size_t)ulen) == 0)
            return (int16_t)i;
    }
    if (d->link_count >= 16000) return -1;
    if (d->link_count + 1 > d->link_cap) {
        int ncap = d->link_cap ? d->link_cap * 2 : 8;
        d->links = cui__realloc(ui, d->links, (size_t)ncap * sizeof(char *));
        d->link_hash = cui__realloc(ui, d->link_hash, (size_t)ncap * sizeof *d->link_hash);
        d->link_cap = ncap;
    }
    char *copy = cui__alloc(ui, (size_t)ulen + 1);
    memcpy(copy, url, (size_t)ulen);
    copy[ulen] = 0;
    d->links[d->link_count] = copy;
    d->link_hash[d->link_count] = h;
    return (int16_t)d->link_count++;
}

static void rt_block_insert(cui_ctx *ui, rt_block *B, int pos, const char *s, int n, rt_mark m) {
    if (n <= 0 || B->kind == RT_BK_HR) return;
    pos = CUI_CLAMP(pos, 0, B->len);
    if (B->kind == RT_BK_CODE) m = rt_mark_default();
    rt_block_reserve(ui, B, n);
    if (pos < B->len) {
        memmove(B->text + pos + n, B->text + pos, (size_t)(B->len - pos));
        memmove(B->marks + pos + n, B->marks + pos, (size_t)(B->len - pos) * sizeof(rt_mark));
    }
    for (int i = 0; i < n; i++) {
        /* HTML has no way to keep these two (as &#13; or from the clipboard): they read back as white space */
        B->text[pos + i] = s[i] == '\r' || s[i] == '\f' ? ' ' : s[i];
        B->marks[pos + i] = m;
    }
    B->len += n;
    B->text[B->len] = 0;
    B->lay_dirty = true;
    B->stats_dirty = true;
}

static void rt_block_insert_marks(cui_ctx *ui, rt_block *B, int pos, const char *s, const rt_mark *ms, int n) {
    if (n <= 0 || B->kind == RT_BK_HR) return;
    pos = CUI_CLAMP(pos, 0, B->len);
    rt_block_reserve(ui, B, n);
    if (pos < B->len) {
        memmove(B->text + pos + n, B->text + pos, (size_t)(B->len - pos));
        memmove(B->marks + pos + n, B->marks + pos, (size_t)(B->len - pos) * sizeof(rt_mark));
    }
    memcpy(B->text + pos, s, (size_t)n);
    if (B->kind == RT_BK_CODE) for (int i = 0; i < n; i++) B->marks[pos + i] = rt_mark_default();
    else memcpy(B->marks + pos, ms, (size_t)n * sizeof(rt_mark));
    B->len += n;
    B->text[B->len] = 0;
    B->lay_dirty = true;
    B->stats_dirty = true;
}

static void rt_block_delete(rt_block *B, int a, int b) {
    a = CUI_CLAMP(a, 0, B->len);
    b = CUI_CLAMP(b, 0, B->len);
    if (b <= a) return;
    memmove(B->text + a, B->text + b, (size_t)(B->len - b));
    memmove(B->marks + a, B->marks + b, (size_t)(B->len - b) * sizeof(rt_mark));
    B->len -= (b - a);
    if (B->text) B->text[B->len] = 0;
    B->lay_dirty = true;
    B->stats_dirty = true;
}

static void rt_touch_doc(rt_state *st) {
    st->lay.valid = false;
    st->doc.stats_valid = false;
}

/* ------------------------------------------------------------------------ */
/* HTML parser                                                              */
/* ------------------------------------------------------------------------ */

static bool rt_ws(unsigned char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; }

static bool rt_ieqn(const char *a, int alen, const char *b, int blen) {
    if (alen != blen) return false;
    for (int i = 0; i < alen; i++) {
        if (cui__ascii_lower((unsigned char)a[i]) != cui__ascii_lower((unsigned char)b[i])) return false;
    }
    return true;
}

static bool rt_ieq(const char *a, int alen, const char *lit) {
    return rt_ieqn(a, alen, lit, (int)strlen(lit));
}


/* Decode an HTML entity starting at s[i] == '&'. Returns bytes consumed in s, writes UTF-8 into out. */
static int rt_decode_entity(const char *s, int n, int i, char out[8], int *out_len, bool *is_nbsp) {
    if (is_nbsp) *is_nbsp = false;
    int j = i + 1;
    while (j < n && j - i < 12 && s[j] != ';' && s[j] != '<' && !rt_ws((unsigned char)s[j])) j++;
    if (j >= n || s[j] != ';') { out[0] = '&'; *out_len = 1; return 1; }
    const char *e = s + i + 1;
    int el = j - (i + 1);
    if (el >= 2 && e[0] == '#') {
        uint32_t cp = 0;
        bool ok = false;
        if (el >= 3 && (e[1] == 'x' || e[1] == 'X')) {
            ok = true;
            for (int k = 2; k < el; k++) {
                int d = cui__hex_value(e[k]);
                if (d < 0) { ok = false; break; }
                if (cp <= 0x10FFFF) cp = cp * 16 + (uint32_t)d;
            }
        } else {
            ok = true;
            for (int k = 1; k < el; k++) {
                if (e[k] < '0' || e[k] > '9') { ok = false; break; }
                if (cp <= 0x10FFFF) cp = cp * 10 + (uint32_t)(e[k] - '0');
            }
        }
        if (ok && cp > 0 && cp <= 0x10FFFF) {
            *out_len = cui__utf8_encode(cp, out);
            return (j - i) + 1;
        }
    }
    static const char *const map[][2] = {
        { "amp", "&" }, { "lt", "<" }, { "gt", ">" }, { "quot", "\"" },
        { "apos", "'" }, { "nbsp", " " }, { "mdash", "\xe2\x80\x94" },
        { "ndash", "\xe2\x80\x93" }, { "hellip", "\xe2\x80\xa6" },
        { "copy", "\xc2\xa9" }, { "middot", "\xc2\xb7" }, { "bull", "\xe2\x80\xa2" },
    };
    for (int k = 0; k < CUI_COUNTOF(map); k++) {
        if (rt_ieq(e, el, map[k][0])) {
            int ml = (int)strlen(map[k][1]);
            memcpy(out, map[k][1], (size_t)ml);
            *out_len = ml;
            if (is_nbsp && k == 5) *is_nbsp = true;
            return (j - i) + 1;
        }
    }
    out[0] = '&'; *out_len = 1;
    return 1;
}

static void rt_decode_attr(cui_ctx *ui, const char *s, int len, char **out, int *out_len) {
    char *buf = cui__frame_alloc(ui, (size_t)len + 8);
    int o = 0;
    for (int i = 0; i < len; ) {
        if (s[i] == '&') {
            char dec[8]; int dl = 0;
            i += rt_decode_entity(s, len, i, dec, &dl, NULL);
            memcpy(buf + o, dec, (size_t)dl);
            o += dl;
        } else {
            buf[o++] = s[i++];
        }
    }
    buf[o] = 0;
    *out = buf;
    *out_len = o;
}

/* Extract attribute value from tag attribute region [s, s+len). */
static bool rt_find_attr(const char *s, int len, const char *name, const char **val, int *vlen) {
    int i = 0;
    while (i < len) {
        while (i < len && rt_ws((unsigned char)s[i])) i++;
        if (i >= len || s[i] == '/') break;
        int ns = i;
        while (i < len && !rt_ws((unsigned char)s[i]) && s[i] != '=' && s[i] != '/') i++;
        int nl = i - ns;
        while (i < len && rt_ws((unsigned char)s[i])) i++;
        const char *vs = NULL; int vl = 0;
        if (i < len && s[i] == '=') {
            i++;
            while (i < len && rt_ws((unsigned char)s[i])) i++;
            if (i < len && (s[i] == '"' || s[i] == '\'')) {
                char q = s[i++];
                vs = s + i;
                while (i < len && s[i] != q) i++;
                vl = (int)((s + i) - vs);
                if (i < len && s[i] == q) i++;
            } else {
                vs = s + i;
                while (i < len && !rt_ws((unsigned char)s[i])) i++;
                vl = (int)((s + i) - vs);
            }
        }
        if (nl > 0 && rt_ieq(s + ns, nl, name)) {
            *val = vs ? vs : "";
            *vlen = vl;
            return true;
        }
    }
    return false;
}

static bool rt_parse_css_color(const char *s, int len, uint8_t *r, uint8_t *g, uint8_t *b) {
    while (len > 0 && rt_ws((unsigned char)*s)) { s++; len--; }
    while (len > 0 && rt_ws((unsigned char)s[len - 1])) len--;
    if (len == 7 && s[0] == '#') {
        int v[6];
        for (int k = 0; k < 6; k++) { v[k] = cui__hex_value(s[k + 1]); if (v[k] < 0) return false; }
        *r = (uint8_t)(v[0] * 16 + v[1]);
        *g = (uint8_t)(v[2] * 16 + v[3]);
        *b = (uint8_t)(v[4] * 16 + v[5]);
        return true;
    }
    if (len == 4 && s[0] == '#') {
        int v[3];
        for (int k = 0; k < 3; k++) { v[k] = cui__hex_value(s[k + 1]); if (v[k] < 0) return false; }
        *r = (uint8_t)(v[0] * 17); *g = (uint8_t)(v[1] * 17); *b = (uint8_t)(v[2] * 17);
        return true;
    }
    if (len > 4 && rt_ieq(s, 4, "rgb(")) {
        int vals[3] = { 0, 0, 0 }, c = 0, i = 4;
        while (i < len && c < 3) {
            while (i < len && (rt_ws((unsigned char)s[i]) || s[i] == ',')) i++;
            int num = 0; bool any = false;
            while (i < len && s[i] >= '0' && s[i] <= '9') {
                if (num < 255) num = CUI_MIN(255, num * 10 + (s[i] - '0'));
                i++;
                any = true;
            }
            if (!any) break;
            vals[c++] = num;
        }
        if (c == 3) { *r = (uint8_t)vals[0]; *g = (uint8_t)vals[1]; *b = (uint8_t)vals[2]; return true; }
    }
    static const struct { const char *name; uint8_t r, g, b; } named[] = {
        { "black", 0, 0, 0 }, { "white", 255, 255, 255 }, { "red", 255, 0, 0 }, { "blue", 0, 0, 255 },
        { "green", 0, 128, 0 }, { "orange", 255, 165, 0 }, { "purple", 128, 0, 128 }, { "teal", 0, 128, 128 },
        { "gray", 128, 128, 128 }, { "grey", 128, 128, 128 }, { "silver", 192, 192, 192 }, { "navy", 0, 0, 128 },
        { "maroon", 128, 0, 0 }, { "yellow", 255, 255, 0 },
    };
    for (int k = 0; k < CUI_COUNTOF(named); k++) {
        if (rt_ieq(s, len, named[k].name)) { *r = named[k].r; *g = named[k].g; *b = named[k].b; return true; }
    }
    return false;
}

static bool rt_parse_style_attr(const char *s, int len, rt_mark *m, uint8_t *align, bool keep_tone) {
    bool all_ok = true;
    int i = 0;
    while (i < len) {
        while (i < len && (rt_ws((unsigned char)s[i]) || s[i] == ';')) i++;
        if (i >= len) break;
        int ks = i;
        while (i < len && s[i] != ':' && s[i] != ';') i++;
        int ke = i;
        while (ke > ks && rt_ws((unsigned char)s[ke - 1])) ke--;
        if (i >= len || s[i] != ':') { all_ok = false; while (i < len && s[i] != ';') i++; continue; }
        i++;
        while (i < len && rt_ws((unsigned char)s[i])) i++;
        int vs = i;
        while (i < len && s[i] != ';') i++;
        int ve = i;
        while (ve > vs && rt_ws((unsigned char)s[ve - 1])) ve--;
        int kl = ke - ks, vl = ve - vs;
        if (align && rt_ieq(s + ks, kl, "text-align")) {
            if (rt_ieq(s + vs, vl, "center")) *align = RT_AL_CENTER;
            else if (rt_ieq(s + vs, vl, "right")) *align = RT_AL_RIGHT;
            else if (rt_ieq(s + vs, vl, "justify")) *align = RT_AL_JUSTIFY;
            else if (rt_ieq(s + vs, vl, "left")) *align = RT_AL_LEFT;
            else all_ok = false;
        } else if (m && rt_ieq(s + ks, kl, "color")) {
            uint8_t r = 0, g = 0, b = 0;
            if (rt_parse_css_color(s + vs, vl, &r, &g, &b)) {
                if (!keep_tone) { m->tone = 255; m->cr = r; m->cg = g; m->cb = b; }
            } else all_ok = false;
        } else if (m && rt_ieq(s + ks, kl, "font-weight")) {
            if (rt_ieq(s + vs, vl, "bold") || rt_ieq(s + vs, vl, "600") || rt_ieq(s + vs, vl, "700") || rt_ieq(s + vs, vl, "800"))
                m->flags |= RT_M_BOLD;
            else all_ok = false;
        } else if (m && rt_ieq(s + ks, kl, "font-style")) {
            if (rt_ieq(s + vs, vl, "italic") || rt_ieq(s + vs, vl, "oblique")) m->flags |= RT_M_ITALIC;
            else all_ok = false;
        } else if (m && rt_ieq(s + ks, kl, "text-decoration")) {
            bool any = false, bad = false;
            int q = vs;
            while (q < ve) {
                while (q < ve && rt_ws((unsigned char)s[q])) q++;
                int ts = q;
                while (q < ve && !rt_ws((unsigned char)s[q])) q++;
                int tl = q - ts;
                if (tl <= 0) break;
                if (rt_ieq(s + ts, tl, "underline")) { m->flags |= RT_M_UNDERLINE; any = true; }
                else if (rt_ieq(s + ts, tl, "line-through")) { m->flags |= RT_M_STRIKE; any = true; }
                else bad = true;
            }
            if (!any || bad) all_ok = false;
        } else {
            all_ok = false;
        }
    }
    return all_ok;
}

/* Check whether every attribute on a supported tag is preserved by the model.
 * allow_mode: 0 = none, 1 = block (align, style text-align), 2 = <a> (href), 3 = <span> (data-tone, style). */
static bool rt_attrs_supported(const char *s, int len, int allow_mode) {
    int i = 0;
    while (i < len) {
        while (i < len && rt_ws((unsigned char)s[i])) i++;
        if (i >= len || s[i] == '/') break;
        int ns = i;
        while (i < len && !rt_ws((unsigned char)s[i]) && s[i] != '=' && s[i] != '/') i++;
        int nl = i - ns;
        while (i < len && rt_ws((unsigned char)s[i])) i++;
        const char *vs = ""; int vl = 0;
        if (i < len && s[i] == '=') {
            i++;
            while (i < len && rt_ws((unsigned char)s[i])) i++;
            if (i < len && (s[i] == '"' || s[i] == '\'')) {
                char q = s[i++];
                vs = s + i;
                while (i < len && s[i] != q) i++;
                vl = (int)((s + i) - vs);
                if (i < len && s[i] == q) i++;
            } else {
                vs = s + i;
                while (i < len && !rt_ws((unsigned char)s[i])) i++;
                vl = (int)((s + i) - vs);
            }
        }
        if (nl <= 0) continue;
        if (allow_mode == 0) return false;
        if (allow_mode == 1) {
            if (rt_ieq(s + ns, nl, "align")) {
                if (!rt_ieq(vs, vl, "left") && !rt_ieq(vs, vl, "center") &&
                    !rt_ieq(vs, vl, "right") && !rt_ieq(vs, vl, "justify")) return false;
            } else if (rt_ieq(s + ns, nl, "style")) {
                uint8_t dummy = RT_AL_LEFT;
                if (!rt_parse_style_attr(vs, vl, NULL, &dummy, false)) return false;
            } else {
                return false;
            }
        } else if (allow_mode == 2) {
            if (!rt_ieq(s + ns, nl, "href") || vl <= 0) return false;
        } else if (allow_mode == 3) {
            if (rt_ieq(s + ns, nl, "data-tone")) {
                bool ok = false;
                for (int k = 1; k < 8; k++) if (rt_ieq(vs, vl, rt_tone_names[k])) { ok = true; break; }
                if (!ok) return false;
            } else if (rt_ieq(s + ns, nl, "style")) {
                rt_mark dm = rt_mark_default();
                if (!rt_parse_style_attr(vs, vl, &dm, NULL, false)) return false;
            } else {
                return false;
            }
        }
    }
    return true;
}

static uint8_t rt_parse_align_attrs(const char *attrs, int alen, bool *has_explicit) {
    uint8_t al = RT_AL_LEFT;
    if (has_explicit) *has_explicit = false;
    const char *v = NULL; int vl = 0;
    if (rt_find_attr(attrs, alen, "align", &v, &vl)) {
        if (rt_ieq(v, vl, "center")) { al = RT_AL_CENTER; if (has_explicit) *has_explicit = true; }
        else if (rt_ieq(v, vl, "right")) { al = RT_AL_RIGHT; if (has_explicit) *has_explicit = true; }
        else if (rt_ieq(v, vl, "justify")) { al = RT_AL_JUSTIFY; if (has_explicit) *has_explicit = true; }
        else if (rt_ieq(v, vl, "left")) { al = RT_AL_LEFT; if (has_explicit) *has_explicit = true; }
    }
    if (rt_find_attr(attrs, alen, "style", &v, &vl)) {
        uint8_t before = al;
        rt_parse_style_attr(v, vl, NULL, &al, false);
        if (has_explicit && al != before) *has_explicit = true;
    }
    return al;
}

typedef struct {
    char tag[16];
    rt_mark saved;
} rt_mark_frame;

static int rt_inline_tag_id(const char *tname, int tlen) {
    static const char *const names[11] = {
        "strong", "b", "em", "i", "u", "s", "del", "strike", "code", "a", "span"
    };
    for (int k = 0; k < 11; k++) {
        if (rt_ieq(tname, tlen, names[k])) return k;
    }
    return -1;
}

static void rt_parse_html(cui_ctx *ui, rt_doc *d, const char *html, int n) {
    rt_doc_clear(ui, d);
    if (!html || n <= 0) {
        rt_doc_insert_block(ui, d, 0, RT_BK_P, RT_AL_LEFT);
        return;
    }
    rt_mark cur = rt_mark_default();
    rt_mark_frame mstack[64];
    int mdepth = 0;
    int m_over[11] = { 0 };
    int m_over_total = 0;
    uint8_t list_stack[16];
    int list_depth = 0;
    int list_over = 0;
    int quote_start[16];
    uint8_t quote_align[16];
    int quote_depth = 0;
    int quote_over = 0;
    uint8_t div_align[16];
    int div_depth = 0;
    int div_over = 0;
    bool in_pre = false;
    bool pre_skip_nl = false;
    int cur_blk = -1;
    int item_blk = -1;            /* the block of the open <li>, -1 outside one */
    bool pending_space = false;
    rt_mark pending_space_mark = rt_mark_default();
    int pending_nbsp_blk = -1;

    int i = 0;
    while (i < n) {
        if (html[i] == '<' && (cui__markup_tag_open(html, n, i) ||
                               (i + 1 < n && (html[i + 1] == '!' || html[i + 1] == '?')))) {
            /* comment */
            if (i + 3 < n && html[i + 1] == '!' && html[i + 2] == '-' && html[i + 3] == '-') {
                d->has_unsupported = true;
                i += 4;
                while (i + 2 < n && !(html[i] == '-' && html[i + 1] == '-' && html[i + 2] == '>')) i++;
                if (i + 2 < n) i += 3; else i = n;
                continue;
            }
            /* doctype / processing instruction */
            if (i + 1 < n && (html[i + 1] == '!' || html[i + 1] == '?')) {
                d->has_unsupported = true;
                while (i < n && html[i] != '>') i++;
                if (i < n) i++;
                continue;
            }
            int ts = i + 1;
            bool closing = ts < n && html[ts] == '/';
            if (closing) ts++;
            int tn = ts;
            while (tn < n && !rt_ws((unsigned char)html[tn]) && html[tn] != '>' && html[tn] != '/') tn++;
            int tlen = tn - ts;
            int te = tn;
            while (te < n && html[te] != '>') {
                if (html[te] == '"' || html[te] == '\'') {
                    char q = html[te++];
                    while (te < n && html[te] != q) te++;
                    if (te < n) te++;
                } else te++;
            }
            int alen = te - tn;
            const char *tname = html + ts;
            const char *attrs = html + tn;
            bool self_close = alen > 0 && attrs[alen - 1] == '/' &&
                              (alen == 1 || rt_ws((unsigned char)attrs[alen - 2]) ||
                               attrs[alen - 2] == '"' || attrs[alen - 2] == '\'');
            i = te < n ? te + 1 : n;
            if (tlen <= 0) continue;
            if (in_pre) pre_skip_nl = false;

            /* skip script / style / head content */
            if (!closing && !self_close && (rt_ieq(tname, tlen, "script") || rt_ieq(tname, tlen, "style") || rt_ieq(tname, tlen, "head"))) {
                d->has_unsupported = true;
                while (i < n) {
                    if (html[i] == '<' && i + 2 + tlen < n && html[i + 1] == '/' && rt_ieqn(html + i + 2, tlen, tname, tlen)) {
                        while (i < n && html[i] != '>') i++;
                        if (i < n) i++;
                        break;
                    }
                    i++;
                }
                continue;
            }

            /* <div> acts as a block container without creating empty paragraphs around nested blocks */
            if (rt_ieq(tname, tlen, "div")) {
                d->has_unsupported = true;
                if (!closing) {
                    uint8_t dal = rt_parse_align_attrs(attrs, alen, NULL);
                    if (div_depth < 16) div_align[div_depth++] = dal; else div_over++;
                } else {
                    if (div_over > 0) div_over--;
                    else if (div_depth > 0) div_depth--;
                }
                cur_blk = -1; pending_space = false; pending_nbsp_blk = -1;
                continue;
            }

            /* block tags */
            int bk = -1;
            if (rt_ieq(tname, tlen, "p")) bk = quote_depth > 0 ? RT_BK_QUOTE : RT_BK_P;
            else if (rt_ieq(tname, tlen, "h1")) bk = RT_BK_H1;
            else if (rt_ieq(tname, tlen, "h2")) bk = RT_BK_H2;
            else if (rt_ieq(tname, tlen, "h3")) bk = RT_BK_H3;
            else if (rt_ieq(tname, tlen, "h4")) bk = RT_BK_H4;
            else if (rt_ieq(tname, tlen, "h5")) bk = RT_BK_H5;
            else if (rt_ieq(tname, tlen, "h6")) bk = RT_BK_H6;
            else if (rt_ieq(tname, tlen, "li")) {
                if (!closing && list_depth == 0) d->has_unsupported = true;
                bk = (list_depth > 0 && list_stack[list_depth - 1] == RT_BK_OL) ? RT_BK_OL : RT_BK_UL;
            }

            /* The document is a flat list of blocks. A heading, a list, code or a rule inside a quote or
             * an item leaves it, and two lists of one kind in a row become one. */
            bool nested = quote_depth > 0 || item_blk >= 0;
            if (rt_ieq(tname, tlen, "li") || rt_ieq(tname, tlen, "ul") || rt_ieq(tname, tlen, "ol")) item_blk = -1;

            if (rt_ieq(tname, tlen, "ul")) {
                if (!closing) {
                    if (nested || (list_depth == 0 && d->count > 0 && d->blocks[d->count - 1].kind == RT_BK_UL)) d->has_unsupported = true;
                    if (list_depth > 0 || !rt_attrs_supported(attrs, alen, 0)) d->has_unsupported = true;
                    if (list_depth < 16) list_stack[list_depth++] = RT_BK_UL; else list_over++;
                } else if (list_over > 0) list_over--;
                else if (list_depth > 0) list_depth--;
                cur_blk = -1; pending_space = false; pending_nbsp_blk = -1;
                continue;
            }
            if (rt_ieq(tname, tlen, "ol")) {
                if (!closing) {
                    if (nested || (list_depth == 0 && d->count > 0 && d->blocks[d->count - 1].kind == RT_BK_OL)) d->has_unsupported = true;
                    if (list_depth > 0 || !rt_attrs_supported(attrs, alen, 0)) d->has_unsupported = true;
                    if (list_depth < 16) list_stack[list_depth++] = RT_BK_OL; else list_over++;
                } else if (list_over > 0) list_over--;
                else if (list_depth > 0) list_depth--;
                cur_blk = -1; pending_space = false; pending_nbsp_blk = -1;
                continue;
            }
            if (rt_ieq(tname, tlen, "blockquote")) {
                if (!closing) {
                    if (nested || !rt_attrs_supported(attrs, alen, 1)) d->has_unsupported = true;
                    uint8_t qal = rt_parse_align_attrs(attrs, alen, NULL);
                    if (quote_depth < 16) {
                        quote_start[quote_depth] = d->count;
                        quote_align[quote_depth] = qal;
                        quote_depth++;
                    } else {
                        quote_over++;
                    }
                    cur_blk = -1; pending_space = false; pending_nbsp_blk = -1;
                } else {
                    if (quote_over > 0) {
                        quote_over--;
                    } else if (quote_depth > 0) {
                        quote_depth--;
                        /* preserve an explicit empty <blockquote></blockquote> block on round-trip */
                        if (d->count == quote_start[quote_depth]) {
                            rt_doc_insert_block(ui, d, d->count, RT_BK_QUOTE, quote_align[quote_depth]);
                        }
                    }
                    cur_blk = -1; pending_space = false; pending_nbsp_blk = -1;
                }
                continue;
            }
            if (rt_ieq(tname, tlen, "pre")) {
                if (!closing) {
                    if (nested || !rt_attrs_supported(attrs, alen, 0)) d->has_unsupported = true;
                    in_pre = true; pre_skip_nl = true;
                    rt_doc_insert_block(ui, d, d->count, RT_BK_CODE, RT_AL_LEFT);
                    cur_blk = d->count - 1;
                    pending_space = false; pending_nbsp_blk = -1;
                } else {
                    in_pre = false; pre_skip_nl = false;
                    cur_blk = -1; pending_space = false; pending_nbsp_blk = -1;
                }
                continue;
            }
            if (rt_ieq(tname, tlen, "hr")) {
                if (!closing) {
                    if (nested || !rt_attrs_supported(attrs, alen, 0)) d->has_unsupported = true;
                    rt_doc_insert_block(ui, d, d->count, RT_BK_HR, RT_AL_LEFT);
                    cur_blk = -1; pending_space = false; pending_nbsp_blk = -1;
                }
                continue;
            }
            if (bk >= 0) {
                if (!closing) {
                    if (!rt_attrs_supported(attrs, alen, 1)) d->has_unsupported = true;
                    bool has_exp = false;
                    uint8_t al = rt_parse_align_attrs(attrs, alen, &has_exp);
                    if (!has_exp && bk == RT_BK_QUOTE && quote_depth > 0) al = quote_align[quote_depth - 1];
                    else if (!has_exp && bk == RT_BK_P && div_depth > 0) al = div_align[div_depth - 1];
                    if (bk == RT_BK_P && item_blk == d->count - 1 && item_blk >= 0 && d->blocks[item_blk].len == 0) {
                        /* <li><p>text</p></li>: the paragraph is the item's text */
                        if (has_exp) d->blocks[item_blk].align = al;
                        cur_blk = item_blk;
                        pending_space = false; pending_nbsp_blk = -1;
                        continue;
                    }
                    if (item_blk >= 0 || (quote_depth > 0 && (bk != RT_BK_QUOTE || d->count > quote_start[quote_depth - 1]))) d->has_unsupported = true;
                    rt_doc_insert_block(ui, d, d->count, (uint8_t)bk, al);
                    cur_blk = d->count - 1;
                    if (rt_ieq(tname, tlen, "li")) item_blk = cur_blk;
                    pending_space = false; pending_nbsp_blk = -1;
                } else {
                    cur_blk = -1;
                    pending_space = false; pending_nbsp_blk = -1;
                }
                continue;
            }
            if (rt_ieq(tname, tlen, "br")) {
                if (!closing) {
                    if (!rt_attrs_supported(attrs, alen, 0)) d->has_unsupported = true;
                    if (cur_blk < 0) {
                        if (item_blk >= 0 || (quote_depth > 0 && d->count > quote_start[quote_depth - 1])) d->has_unsupported = true;
                        uint8_t al = quote_depth > 0 ? quote_align[quote_depth - 1]
                                   : (div_depth > 0 ? div_align[div_depth - 1] : RT_AL_LEFT);
                        rt_doc_insert_block(ui, d, d->count, quote_depth > 0 ? RT_BK_QUOTE : RT_BK_P, al);
                        cur_blk = d->count - 1;
                    }
                    rt_block_insert(ui, &d->blocks[cur_blk], d->blocks[cur_blk].len, "\n", 1, cur);
                    pending_space = false; pending_nbsp_blk = -1;
                }
                continue;
            }

            /* inline formatting tags */
            int itag = rt_inline_tag_id(tname, tlen);
            if (itag >= 0) {
                if (!closing && !self_close) {
                    if (in_pre && !rt_ieq(tname, tlen, "code")) d->has_unsupported = true;
                    if (rt_ieq(tname, tlen, "a")) {
                        if (!rt_attrs_supported(attrs, alen, 2)) d->has_unsupported = true;
                    } else if (rt_ieq(tname, tlen, "span")) {
                        if (!rt_attrs_supported(attrs, alen, 3)) d->has_unsupported = true;
                    } else {
                        if (!rt_attrs_supported(attrs, alen, 0)) d->has_unsupported = true;
                    }
                    if (mdepth < 64 && m_over_total == 0) {
                        rt_mark_frame *fr = &mstack[mdepth++];
                        int cl = CUI_MIN(tlen, 15);
                        memcpy(fr->tag, tname, (size_t)cl);
                        fr->tag[cl] = 0;
                        fr->saved = cur;
                        if (rt_ieq(tname, tlen, "strong") || rt_ieq(tname, tlen, "b")) cur.flags |= RT_M_BOLD;
                        else if (rt_ieq(tname, tlen, "em") || rt_ieq(tname, tlen, "i")) cur.flags |= RT_M_ITALIC;
                        else if (rt_ieq(tname, tlen, "u")) cur.flags |= RT_M_UNDERLINE;
                        else if (rt_ieq(tname, tlen, "s") || rt_ieq(tname, tlen, "del") || rt_ieq(tname, tlen, "strike")) cur.flags |= RT_M_STRIKE;
                        else if (rt_ieq(tname, tlen, "code") && !in_pre) cur.flags |= RT_M_CODE;
                        else if (rt_ieq(tname, tlen, "a")) {
                            const char *href = NULL; int hlen = 0;
                            if (rt_find_attr(attrs, alen, "href", &href, &hlen) && hlen > 0) {
                                char *dec = NULL; int dl = 0;
                                rt_decode_attr(ui, href, hlen, &dec, &dl);
                                int16_t lid = rt_doc_intern_link(ui, d, dec, dl);
                                if (lid < 0) d->has_unsupported = true;
                                cur.link = lid;
                            } else {
                                d->has_unsupported = true;
                            }
                        } else if (rt_ieq(tname, tlen, "span")) {
                            const char *tv = NULL; int tl = 0;
                            bool span_has_tone = false, span_has_style = false;
                            if (rt_find_attr(attrs, alen, "data-tone", &tv, &tl)) {
                                for (int k = 1; k < 8; k++) if (rt_ieq(tv, tl, rt_tone_names[k])) { cur.tone = (uint8_t)k; span_has_tone = true; break; }
                            }
                            if (rt_find_attr(attrs, alen, "style", &tv, &tl)) {
                                span_has_style = true;
                                rt_parse_style_attr(tv, tl, &cur, NULL, span_has_tone);
                            }
                            if (!span_has_tone && !span_has_style) d->has_unsupported = true;
                        }
                    } else {
                        d->has_unsupported = true;
                        m_over[itag]++;
                        m_over_total++;
                    }
                } else if (closing) {
                    if (m_over[itag] > 0) {
                        m_over[itag]--;
                        m_over_total--;
                    } else {
                        for (int k = mdepth - 1; k >= 0; k--) {
                            if (rt_ieq(tname, tlen, mstack[k].tag)) {
                                cur = mstack[k].saved;
                                mdepth = k;
                                break;
                            }
                        }
                    }
                }
                continue;
            }

            /* Any other tag (<img>, <table>, <figure>, <html>, <body>, etc.) is not preserved */
            d->has_unsupported = true;
            continue;
        }

        /* text content */
        if (in_pre) {
            if (cur_blk < 0) { rt_doc_insert_block(ui, d, d->count, RT_BK_CODE, RT_AL_LEFT); cur_blk = d->count - 1; }
            if (html[i] == '&') {
                char dec[8]; int dl = 0;
                i += rt_decode_entity(html, n, i, dec, &dl, NULL);
                rt_block_insert(ui, &d->blocks[cur_blk], d->blocks[cur_blk].len, dec, dl, rt_mark_default());
                pre_skip_nl = false;
            } else if (html[i] == '\r') {
                i++;
            } else if (html[i] == '\n' && pre_skip_nl) {
                pre_skip_nl = false;
                i++;
            } else {
                int st = i++;
                while (i < n && html[i] != '<' && html[i] != '&' && html[i] != '\r') i++;
                rt_block_insert(ui, &d->blocks[cur_blk], d->blocks[cur_blk].len, html + st, i - st, rt_mark_default());
                pre_skip_nl = false;
            }
            continue;
        }

        if (rt_ws((unsigned char)html[i])) {
            while (i < n && rt_ws((unsigned char)html[i])) i++;
            if (cur_blk >= 0 && d->blocks[cur_blk].len > 0 && d->blocks[cur_blk].text[d->blocks[cur_blk].len - 1] != '\n') {
                if (!pending_space) { pending_space = true; pending_space_mark = cur; }
            }
            continue;
        }

        if (cur_blk < 0) {
            if (item_blk >= 0 || (quote_depth > 0 && d->count > quote_start[quote_depth - 1])) d->has_unsupported = true;
            uint8_t al = quote_depth > 0 ? quote_align[quote_depth - 1]
                       : (div_depth > 0 ? div_align[div_depth - 1] : RT_AL_LEFT);
            rt_doc_insert_block(ui, d, d->count, quote_depth > 0 ? RT_BK_QUOTE : RT_BK_P, al);
            cur_blk = d->count - 1;
            pending_space = false; pending_nbsp_blk = -1;
        }
        if (pending_space) {
            if (pending_nbsp_blk == cur_blk) { d->has_unsupported = true; pending_nbsp_blk = -1; }
            rt_block_insert(ui, &d->blocks[cur_blk], d->blocks[cur_blk].len, " ", 1, pending_space_mark);
            pending_space = false;
        }
        if (html[i] == '&') {
            char dec[8]; int dl = 0;
            bool is_nbsp = false;
            i += rt_decode_entity(html, n, i, dec, &dl, &is_nbsp);
            if (pending_nbsp_blk == cur_blk) { d->has_unsupported = true; pending_nbsp_blk = -1; }
            bool nbsp_after_word = is_nbsp && d->blocks[cur_blk].len > 0 &&
                                   d->blocks[cur_blk].text[d->blocks[cur_blk].len - 1] != ' ' &&
                                   d->blocks[cur_blk].text[d->blocks[cur_blk].len - 1] != '\n';
            rt_block_insert(ui, &d->blocks[cur_blk], d->blocks[cur_blk].len, dec, dl, cur);
            if (nbsp_after_word) pending_nbsp_blk = cur_blk;
        } else {
            int st = i++;
            while (i < n && html[i] != '<' && html[i] != '&' && !rt_ws((unsigned char)html[i])) i++;
            if (pending_nbsp_blk == cur_blk) { d->has_unsupported = true; pending_nbsp_blk = -1; }
            rt_block_insert(ui, &d->blocks[cur_blk], d->blocks[cur_blk].len, html + st, i - st, cur);
        }
    }

    if (d->count == 0) rt_doc_insert_block(ui, d, 0, RT_BK_P, RT_AL_LEFT);
}

/* ------------------------------------------------------------------------ */
/* HTML serializer                                                          */
/* ------------------------------------------------------------------------ */

typedef struct {
    char *buf;
    size_t cap;
    size_t len;
    bool overflow;
} rt_writer;

static void rt_w_put(rt_writer *w, const char *s, size_t n) {
    if (w->overflow || n == 0) return;
    if (w->len + n + 1 > w->cap) { w->overflow = true; return; }
    memcpy(w->buf + w->len, s, n);
    w->len += n;
}
static void rt_w_str(rt_writer *w, const char *s) { rt_w_put(w, s, strlen(s)); }

static void rt_w_escaped(rt_writer *w, const char *s, int n, bool attr, bool code_block) {
    int i = 0;
    while (i < n && !w->overflow) {
        int run = i;
        while (i < n) {
            char c = s[i];
            if (c == '&' || c == '<' || c == '>' || (attr && c == '"') || (!attr && !code_block && c == '\n')) break;
            i++;
        }
        if (i > run) rt_w_put(w, s + run, (size_t)(i - run));
        if (i >= n) break;
        char c = s[i++];
        if (c == '&') rt_w_str(w, "&amp;");
        else if (c == '<') rt_w_str(w, "&lt;");
        else if (c == '>') rt_w_str(w, "&gt;");
        else if (c == '"') rt_w_str(w, "&quot;");
        else if (c == '\n') rt_w_str(w, "<br>");
    }
}

static cui_color rt_mark_color(cui_ctx *ui, rt_mark m) {
    if (m.tone >= 1 && m.tone < 8) return cui__tone_color(ui, rt_palette[m.tone]);
    if (m.tone == 255) return cui__rgba(m.cr, m.cg, m.cb, 255);
    return CUI_C(ui, FOREGROUND);
}

static void rt_w_align_attr(rt_writer *w, uint8_t align) {
    if (align == RT_AL_CENTER) rt_w_str(w, " style=\"text-align: center\"");
    else if (align == RT_AL_RIGHT) rt_w_str(w, " style=\"text-align: right\"");
    else if (align == RT_AL_JUSTIFY) rt_w_str(w, " style=\"text-align: justify\"");
}

static void rt_w_inline_text(rt_writer *w, const char *blk_text, int blk_len, int a, int b) {
    int i = a;
    while (i < b && !w->overflow) {
        int run = i;
        while (i < b) {
            char c = blk_text[i];
            if (c == '&' || c == '<' || c == '>' || c == '\n' || c == '\t') break;
            if (c == ' ' && (i == 0 || i + 1 == blk_len || blk_text[i - 1] == ' ' || blk_text[i - 1] == '\n' || blk_text[i + 1] == '\n')) break;
            i++;
        }
        if (i > run) rt_w_put(w, blk_text + run, (size_t)(i - run));
        if (i >= b) break;
        char c = blk_text[i++];
        if (c == '&') rt_w_str(w, "&amp;");
        else if (c == '<') rt_w_str(w, "&lt;");
        else if (c == '>') rt_w_str(w, "&gt;");
        else if (c == '\n') rt_w_str(w, "<br>");
        else if (c == '\t') rt_w_str(w, "&#9;");
        else rt_w_str(w, "&nbsp;");
    }
}

static void rt_w_inline_runs(cui_ctx *ui, rt_writer *w, const rt_doc *d, const rt_block *B, int a, int b) {
    int i = a;
    while (i < b && !w->overflow) {
        rt_mark m = B->marks[i];
        int j = i + 1;
        while (j < b && rt_mark_eq(B->marks[j], m)) j++;
        bool has_link = m.link >= 0 && m.link < d->link_count;
        bool has_color = m.tone != 0;
        if (has_link) {
            rt_w_str(w, "<a href=\"");
            rt_w_escaped(w, d->links[m.link], (int)strlen(d->links[m.link]), true, false);
            rt_w_str(w, "\">");
        }
        if (has_color) {
            cui_color col = rt_mark_color(ui, m);
            char span_open[96];
            if (m.tone >= 1 && m.tone < 8) {
                snprintf(span_open, sizeof span_open, "<span data-tone=\"%s\" style=\"color: #%02x%02x%02x\">",
                         rt_tone_names[m.tone], col.r, col.g, col.b);
            } else {
                snprintf(span_open, sizeof span_open, "<span style=\"color: #%02x%02x%02x\">", m.cr, m.cg, m.cb);
            }
            rt_w_str(w, span_open);
        }
        if (m.flags & RT_M_BOLD) rt_w_str(w, "<strong>");
        if (m.flags & RT_M_ITALIC) rt_w_str(w, "<em>");
        if (m.flags & RT_M_UNDERLINE) rt_w_str(w, "<u>");
        if (m.flags & RT_M_STRIKE) rt_w_str(w, "<s>");
        if (m.flags & RT_M_CODE) rt_w_str(w, "<code>");
        rt_w_inline_text(w, B->text, B->len, i, j);
        if (m.flags & RT_M_CODE) rt_w_str(w, "</code>");
        if (m.flags & RT_M_STRIKE) rt_w_str(w, "</s>");
        if (m.flags & RT_M_UNDERLINE) rt_w_str(w, "</u>");
        if (m.flags & RT_M_ITALIC) rt_w_str(w, "</em>");
        if (m.flags & RT_M_BOLD) rt_w_str(w, "</strong>");
        if (has_color) rt_w_str(w, "</span>");
        if (has_link) rt_w_str(w, "</a>");
        i = j;
    }
}

static bool rt_serialize_html(cui_ctx *ui, const rt_doc *d, char *out, size_t cap, int *out_len) {
    if (!out || cap == 0) return false;
    rt_writer w;
    w.buf = out; w.cap = cap; w.len = 0; w.overflow = false;
    out[0] = 0;
    /* single empty paragraph serializes to empty string */
    if (d->count == 1 && d->blocks[0].kind == RT_BK_P && d->blocks[0].len == 0 && d->blocks[0].align == RT_AL_LEFT) {
        if (out_len) *out_len = 0;
        return true;
    }
    int i = 0;
    while (i < d->count && !w.overflow) {
        const rt_block *B = &d->blocks[i];
        if (i > 0) rt_w_str(&w, "\n");
        if (B->kind == RT_BK_UL || B->kind == RT_BK_OL) {
            uint8_t lk = B->kind;
            rt_w_str(&w, lk == RT_BK_UL ? "<ul>\n" : "<ol>\n");
            while (i < d->count && d->blocks[i].kind == lk && !w.overflow) {
                const rt_block *L = &d->blocks[i];
                rt_w_str(&w, "  <li");
                rt_w_align_attr(&w, L->align);
                rt_w_str(&w, ">");
                rt_w_inline_runs(ui, &w, d, L, 0, L->len);
                rt_w_str(&w, "</li>\n");
                i++;
            }
            rt_w_str(&w, lk == RT_BK_UL ? "</ul>" : "</ol>");
            continue;
        }
        if (B->kind == RT_BK_HR) {
            rt_w_str(&w, "<hr>");
            i++;
            continue;
        }
        if (B->kind == RT_BK_CODE) {
            rt_w_str(&w, "<pre><code>");
            rt_w_escaped(&w, B->text, B->len, false, true);
            rt_w_str(&w, "</code></pre>");
            i++;
            continue;
        }
        const char *tag = "p";
        switch (B->kind) {
        case RT_BK_H1: tag = "h1"; break;
        case RT_BK_H2: tag = "h2"; break;
        case RT_BK_H3: tag = "h3"; break;
        case RT_BK_H4: tag = "h4"; break;
        case RT_BK_H5: tag = "h5"; break;
        case RT_BK_H6: tag = "h6"; break;
        case RT_BK_QUOTE: tag = "blockquote"; break;
        default: tag = "p"; break;
        }
        rt_w_str(&w, "<"); rt_w_str(&w, tag);
        rt_w_align_attr(&w, B->align);
        rt_w_str(&w, ">");
        rt_w_inline_runs(ui, &w, d, B, 0, B->len);
        rt_w_str(&w, "</"); rt_w_str(&w, tag); rt_w_str(&w, ">");
        i++;
    }
    if (w.overflow) return false;
    w.buf[w.len] = 0;
    if (out_len) *out_len = (int)w.len;
    return true;
}

/* Serialize a selection range [lo, hi) into HTML (for internal rich clipboard). */
static char *rt_serialize_range_html(cui_ctx *ui, const rt_doc *d, rt_pos lo, rt_pos hi) {
    rt_doc tmp;
    memset(&tmp, 0, sizeof tmp);
    for (int bi = lo.blk; bi <= hi.blk && bi < d->count; bi++) {
        const rt_block *S = &d->blocks[bi];
        int a = bi == lo.blk ? lo.off : 0;
        int b = bi == hi.blk ? hi.off : S->len;
        rt_block *D = rt_doc_insert_block(ui, &tmp, tmp.count, S->kind, S->align);
        if (S->kind != RT_BK_HR && b > a) {
            for (int k = a, e; k < b; k = e) {
                rt_mark m = S->marks[k];
                for (e = k + 1; e < b && rt_mark_eq(S->marks[e], m); ) e++;
                if (m.link >= 0 && m.link < d->link_count)
                    m.link = rt_doc_intern_link(ui, &tmp, d->links[m.link], (int)strlen(d->links[m.link]));
                rt_block_insert(ui, D, D->len, S->text + k, e - k, m);
            }
        }
    }
    size_t cap = 4096;
    char *buf = cui__alloc(ui, cap);
    int len = 0;
    while (!rt_serialize_html(ui, &tmp, buf, cap, &len)) {
        if (cap > 1024 * 1024) { cui__free(ui, buf); rt_doc_free(ui, &tmp); return NULL; }
        cap *= 2;
        buf = cui__realloc(ui, buf, cap);
    }
    rt_doc_free(ui, &tmp);
    return buf;
}

static char *rt_extract_plain(cui_ctx *ui, const rt_doc *d, rt_pos lo, rt_pos hi, bool frame_mem) {
    int total = 0;
    for (int bi = lo.blk; bi <= hi.blk && bi < d->count; bi++) {
        const rt_block *B = &d->blocks[bi];
        int a = bi == lo.blk ? lo.off : 0;
        int b = bi == hi.blk ? hi.off : B->len;
        if (bi > lo.blk) total += 1;
        if (b > a) total += b - a;
    }
    char *out = frame_mem ? cui__frame_alloc(ui, (size_t)total + 1) : cui__alloc(ui, (size_t)total + 1);
    int o = 0;
    for (int bi = lo.blk; bi <= hi.blk && bi < d->count; bi++) {
        const rt_block *B = &d->blocks[bi];
        int a = bi == lo.blk ? lo.off : 0;
        int b = bi == hi.blk ? hi.off : B->len;
        if (bi > lo.blk) out[o++] = '\n';
        if (b > a) { memcpy(out + o, B->text + a, (size_t)(b - a)); o += b - a; }
    }
    out[o] = 0;
    return out;
}

/* ------------------------------------------------------------------------ */
/* Persistent per-block mixed-style layout                                  */
/* ------------------------------------------------------------------------ */

static float rt_block_font_size(const rt_fonts *F, uint8_t kind) {
    switch (kind) {
    case RT_BK_H1: return F->body_size * 1.75f;
    case RT_BK_H2: return F->body_size * 1.40f;
    case RT_BK_H3: return F->body_size * 1.18f;
    case RT_BK_H4: return F->body_size * 1.06f;
    case RT_BK_CODE: return F->body_size * 0.90f;
    default: return F->body_size;
    }
}

static bool rt_block_is_heading(uint8_t kind) { return kind >= RT_BK_H1 && kind <= RT_BK_H6; }

static cui_font rt_seg_font(const rt_fonts *F, uint8_t blk_kind, rt_mark m, bool *synth_italic) {
    *synth_italic = false;
    if (blk_kind == RT_BK_CODE || (m.flags & RT_M_CODE)) return F->mono;
    bool bold = (m.flags & RT_M_BOLD) != 0 || rt_block_is_heading(blk_kind);
    bool ital = (m.flags & RT_M_ITALIC) != 0;
    if (bold && ital) {
        if (F->bold_italic > 0) return F->bold_italic;
        *synth_italic = true;
        return F->bold;
    }
    if (ital) {
        if (F->italic > 0) return F->italic;
        *synth_italic = true;
        return F->reg;
    }
    return bold ? F->bold : F->reg;
}

static float rt_seg_size(const rt_fonts *F, uint8_t blk_kind, rt_mark m) {
    float bs = rt_block_font_size(F, blk_kind);
    if (blk_kind != RT_BK_CODE && (m.flags & RT_M_CODE)) return bs * 0.88f;
    return bs;
}

static float rt_code_pad(float body_size) { return CUI_MAX(3.0f, body_size * 0.28f); }

static float rt_measure_piece(cui_ctx *ui, const rt_fonts *F, uint8_t blk_kind, const char *s, int len, rt_mark m, bool lead, bool trail) {
    bool si = false;
    cui_font f = rt_seg_font(F, blk_kind, m, &si);
    float sz = rt_seg_size(F, blk_kind, m);
    float w = len > 0 ? cui__text_width(ui, f, sz, s, len, blk_kind == RT_BK_CODE) : 0;
    if (blk_kind != RT_BK_CODE && (m.flags & RT_M_CODE)) {
        float pad = rt_code_pad(F->body_size);
        if (lead) w += pad;
        if (trail) w += pad;
    }
    return w;
}

#ifdef CUI_TEXT_SHAPING
static bool rt_block_is_rtl(cui_ctx *ui, const rt_block *B) {
    if (B->kind == RT_BK_CODE || B->kind == RT_BK_HR) return false;
    for (int p = 0; p < B->len; ) {
        uint32_t cp = 0;
        p += cui__utf8_decode(B->text + p, B->len - p, &cp);
        int d = cui__bidi_strong_direction(cp);
        if (d >= 0) return d == 1;
    }
    return ui->direction == CUI_DIRECTION_RTL;
}
#endif

static rt_vseg *rt_blk_add_seg(cui_ctx *ui, rt_block *B) {
    if (B->seg_count == B->seg_cap) {
        int ncap = B->seg_cap ? B->seg_cap * 2 : 16;
        B->segs = cui__realloc(ui, B->segs, (size_t)ncap * sizeof(rt_vseg));
        B->seg_cap = ncap;
    }
    rt_vseg *s = &B->segs[B->seg_count++];
    memset(s, 0, sizeof *s);
    return s;
}

static rt_vline *rt_blk_add_line(cui_ctx *ui, rt_block *B) {
    if (B->line_count == B->line_cap) {
        int ncap = B->line_cap ? B->line_cap * 2 : 8;
        B->lines = cui__realloc(ui, B->lines, (size_t)ncap * sizeof(rt_vline));
        B->line_cap = ncap;
    }
    rt_vline *ln = &B->lines[B->line_count++];
    memset(ln, 0, sizeof *ln);
    return ln;
}

static float rt_blk_append_seg(cui_ctx *ui, const rt_fonts *F, rt_block *B, rt_vline *ln,
                               int off, int len, float x, float w, rt_mark m,
                               bool lead, bool trail, bool allow_merge, bool shaped) {
    if (allow_merge && ln->seg_count > 0) {
        rt_vseg *prev = &B->segs[ln->seg_first + ln->seg_count - 1];
        if (prev->off + prev->len == off && rt_mark_eq(prev->mark, m)) {
            prev->len += len;
            prev->code_trail = trail;
            if (shaped && B->kind != RT_BK_CODE) {
                prev->w = rt_measure_piece(ui, F, B->kind, B->text + prev->off, prev->len, prev->mark, prev->code_lead, prev->code_trail);
            } else {
                prev->w = (x + w) - prev->x;
            }
            ln->byte_end = off + len;
            return prev->x + prev->w;
        }
    }
    rt_vseg *s = rt_blk_add_seg(ui, B);
    s->off = off; s->len = len; s->x = x; s->w = w; s->mark = m;
    s->code_lead = lead; s->code_trail = trail;
    ln->seg_count++;
    ln->byte_end = off + len;
    return x + w;
}

static void rt_blk_finish_line(rt_block *B, rt_vline *ln, float W, bool last_of_para, bool shaped) {
    if (ln->seg_count == 0) return;
    /* In shaped read-only RTL blocks, place mixed-style segments in visual right-to-left order. */
    if (shaped && B->rtl && ln->seg_count > 1) {
        float rx = 0;
        for (int k = ln->seg_count - 1; k >= 0; k--) {
            B->segs[ln->seg_first + k].x = rx;
            rx += B->segs[ln->seg_first + k].w;
        }
        ln->width = rx;
    }
    uint8_t align = (shaped && B->rtl && B->align == RT_AL_LEFT) ? RT_AL_RIGHT : B->align;
    if (align == RT_AL_LEFT) return;
    float extra = W - ln->width;
    if (align == RT_AL_CENTER) {
        if (extra > 0.5f) {
            float dx = extra * 0.5f;
            for (int k = 0; k < ln->seg_count; k++) B->segs[ln->seg_first + k].x += dx;
        }
    } else if (align == RT_AL_RIGHT) {
        if (extra > 0.5f) {
            for (int k = 0; k < ln->seg_count; k++) B->segs[ln->seg_first + k].x += extra;
        }
    } else if (align == RT_AL_JUSTIFY && !last_of_para && !ln->hard_end) {
        int first_vis = -1, last_vis = -1;
        for (int k = 0; k < ln->seg_count; k++) {
            const rt_vseg *s = &B->segs[ln->seg_first + k];
            bool sp = s->len > 0 && (B->text[s->off] == ' ' || B->text[s->off] == '\t');
            if (!sp) { if (first_vis < 0) first_vis = k; last_vis = k; }
        }
        if (first_vis >= 0 && last_vis > first_vis) {
            float vis_w = (B->segs[ln->seg_first + last_vis].x + B->segs[ln->seg_first + last_vis].w) - B->segs[ln->seg_first].x;
            float jextra = W - vis_w;
            int gaps = 0;
            bool prev_sp = false;
            for (int k = first_vis + 1; k < last_vis; k++) {
                const rt_vseg *s = &B->segs[ln->seg_first + k];
                bool sp = s->len > 0 && (B->text[s->off] == ' ' || B->text[s->off] == '\t');
                if (sp && !prev_sp) gaps++;
                prev_sp = sp;
            }
            if (jextra > 0.5f && gaps > 0) {
                float step = CUI_MIN(jextra / (float)gaps, 24.0f);
                float acc = 0;
                prev_sp = false;
                for (int k = 0; k < ln->seg_count; k++) {
                    rt_vseg *s = &B->segs[ln->seg_first + k];
                    bool sp = s->len > 0 && (B->text[s->off] == ' ' || B->text[s->off] == '\t');
                    s->x += acc;
                    if (k > first_vis && k < last_vis && sp && !prev_sp) {
                        s->w += step;
                        acc += step;
                    }
                    prev_sp = sp;
                }
            }
        }
    }
}

/* Lay out one block into its own lines[] / segs[] with coordinates relative to y = 0. */
static void rt_layout_block_one(cui_ctx *ui, rt_block *B, const rt_fonts *F, float x_left, float W, bool unshaped) {
    B->line_count = 0;
    B->seg_count = 0;
    B->x_left = x_left;
    B->content_w = W;
    B->lay_dirty = false;

    bool saved_unshaped = ui->text_unshaped;
    ui->text_unshaped = unshaped;
#ifdef CUI_TEXT_SHAPING
    const char *saved_para = ui->text_paragraph;
    int saved_plen = ui->text_paragraph_len;
    cui_direction saved_dir = ui->text_direction;
    B->rtl = !unshaped && rt_block_is_rtl(ui, B);
    if (!unshaped) {
        ui->text_paragraph = NULL;
        ui->text_paragraph_len = 0;
        ui->text_direction = B->rtl ? CUI_DIRECTION_RTL : CUI_DIRECTION_LTR;
        if (B->rtl && B->kind != RT_BK_CODE) B->x_left = RT_PAD_X;   /* its bullet, number or rail is on the right */
    }
#else
    B->rtl = false;
#endif
    bool shaped = !unshaped;

    float bsz = rt_block_font_size(F, B->kind);
    cui_font bf = rt_block_is_heading(B->kind) ? F->bold : (B->kind == RT_BK_CODE ? F->mono : F->reg);
    float fh = cui__font_line_height(ui, bf, bsz);
    float asc = cui__font_ascent(ui, bf, bsz);
    float lh = roundf(bsz * (rt_block_is_heading(B->kind) ? 1.32f : (B->kind == RT_BK_CODE ? 1.52f : 1.55f)));
    if (lh < fh) lh = ceilf(fh);

    if (B->kind == RT_BK_HR) {
        rt_vline *ln = rt_blk_add_line(ui, B);
        ln->rel_y = 0; ln->h = 20.0f; ln->rel_base_y = 10.0f;
        ln->byte_start = 0; ln->byte_end = 0; ln->seg_first = 0; ln->seg_count = 0;
        ln->hard_end = true;
        B->height = 20.0f;
        goto done;
    }

    float pad_top = B->kind == RT_BK_CODE ? 10.0f : (B->kind == RT_BK_QUOTE ? 4.0f : 0.0f);
    float pad_bot = B->kind == RT_BK_CODE ? 10.0f : (B->kind == RT_BK_QUOTE ? 4.0f : 0.0f);
    float cur_y = pad_top;

    int sub = 0;
    for (;;) {
        int sub_end = sub;
        while (sub_end < B->len && B->text[sub_end] != '\n') sub_end++;
        bool has_br = sub_end < B->len && B->text[sub_end] == '\n';

        rt_vline *ln = rt_blk_add_line(ui, B);
        int ln_idx = B->line_count - 1;
        ln->rel_y = cur_y; ln->h = lh; ln->rel_base_y = cur_y + (lh - fh) * 0.5f + asc;
        ln->byte_start = sub; ln->byte_end = sub;
        ln->seg_first = B->seg_count; ln->seg_count = 0;
        float x = 0;

        int pos = sub;
        while (pos < sub_end) {
            bool is_sp = B->text[pos] == ' ' || B->text[pos] == '\t';
            int tok_end = pos;
            if (is_sp) {
                while (tok_end < sub_end && (B->text[tok_end] == ' ' || B->text[tok_end] == '\t')) tok_end++;
            } else {
                while (tok_end < sub_end && B->text[tok_end] != ' ' && B->text[tok_end] != '\t') tok_end++;
            }
            float tw = 0;
            for (int p = pos; p < tok_end; ) {
                rt_mark m = B->marks[p];
                int q = p + 1;
                while (q < tok_end && rt_mark_eq(B->marks[q], m)) q++;
                bool lead = (m.flags & RT_M_CODE) && (p == 0 || !rt_mark_eq(B->marks[p - 1], m));
                bool trail = (m.flags & RT_M_CODE) && (q == B->len || !rt_mark_eq(B->marks[q], m));
                tw += rt_measure_piece(ui, F, B->kind, B->text + p, q - p, m, lead, trail);
                p = q;
            }
            if (!is_sp && x > 0 && x + tw > W) {
                B->lines[ln_idx].width = x;
                B->lines[ln_idx].hard_end = false;
                rt_blk_finish_line(B, &B->lines[ln_idx], W, false, shaped);
                cur_y += lh;
                ln = rt_blk_add_line(ui, B);
                ln_idx = B->line_count - 1;
                ln->rel_y = cur_y; ln->h = lh; ln->rel_base_y = cur_y + (lh - fh) * 0.5f + asc;
                ln->byte_start = pos; ln->byte_end = pos;
                ln->seg_first = B->seg_count; ln->seg_count = 0;
                x = 0;
            }
            bool allow_merge = B->align != RT_AL_JUSTIFY;
            if (is_sp || x + tw <= W) {
                for (int p = pos; p < tok_end; ) {
                    rt_mark m = B->marks[p];
                    int q = p + 1;
                    while (q < tok_end && rt_mark_eq(B->marks[q], m)) q++;
                    bool lead = (m.flags & RT_M_CODE) && (p == 0 || !rt_mark_eq(B->marks[p - 1], m));
                    bool trail = (m.flags & RT_M_CODE) && (q == B->len || !rt_mark_eq(B->marks[q], m));
                    float pw = rt_measure_piece(ui, F, B->kind, B->text + p, q - p, m, lead, trail);
                    x = rt_blk_append_seg(ui, F, B, &B->lines[ln_idx], p, q - p, x, pw, m, lead, trail, allow_merge, shaped);
                    p = q;
                }
            } else {
                /* word wider than W: break between UTF-8 characters */
                int p = pos;
                while (p < tok_end) {
                    rt_mark m = B->marks[p];
                    int run_end = p + 1;
                    while (run_end < tok_end && rt_mark_eq(B->marks[run_end], m)) run_end++;
                    int chunk = p, k = p;
                    float chunk_x = x;
                    while (k < run_end) {
                        int nk = cui__char_next(B->text, run_end, k);
                        if (nk <= k) nk = k + 1;
                        bool lead = (m.flags & RT_M_CODE) && (k == 0 || !rt_mark_eq(B->marks[k - 1], m));
                        bool trail = (m.flags & RT_M_CODE) && (nk == B->len || !rt_mark_eq(B->marks[nk], m));
                        float cw = rt_measure_piece(ui, F, B->kind, B->text + k, nk - k, m, lead, trail);
                        if (x + cw > W && x > 0) {
                            if (k > chunk) {
                                bool cl = (m.flags & RT_M_CODE) && (chunk == 0 || !rt_mark_eq(B->marks[chunk - 1], m));
                                x = rt_blk_append_seg(ui, F, B, &B->lines[ln_idx], chunk, k - chunk, chunk_x, x - chunk_x, m, cl, false, allow_merge, shaped);
                            }
                            B->lines[ln_idx].width = x;
                            B->lines[ln_idx].hard_end = false;
                            rt_blk_finish_line(B, &B->lines[ln_idx], W, false, shaped);
                            cur_y += lh;
                            ln = rt_blk_add_line(ui, B);
                            ln_idx = B->line_count - 1;
                            ln->rel_y = cur_y; ln->h = lh; ln->rel_base_y = cur_y + (lh - fh) * 0.5f + asc;
                            ln->byte_start = k; ln->byte_end = k;
                            ln->seg_first = B->seg_count; ln->seg_count = 0;
                            x = 0; chunk_x = 0; chunk = k;
                        }
                        x += cw;
                        k = nk;
                    }
                    if (run_end > chunk) {
                        bool cl = (m.flags & RT_M_CODE) && (chunk == 0 || !rt_mark_eq(B->marks[chunk - 1], m));
                        bool ct = (m.flags & RT_M_CODE) && (run_end == B->len || !rt_mark_eq(B->marks[run_end], m));
                        x = rt_blk_append_seg(ui, F, B, &B->lines[ln_idx], chunk, run_end - chunk, chunk_x, x - chunk_x, m, cl, ct, allow_merge, shaped);
                    }
                    p = run_end;
                }
            }
            pos = tok_end;
        }
        B->lines[ln_idx].width = x;
        B->lines[ln_idx].hard_end = true;
        rt_blk_finish_line(B, &B->lines[ln_idx], W, !has_br, shaped);
        cur_y += lh;

        if (!has_br) break;
        sub = sub_end + 1;
    }

    B->height = cur_y + pad_bot;

done:
    ui->text_unshaped = saved_unshaped;
#ifdef CUI_TEXT_SHAPING
    ui->text_paragraph = saved_para;
    ui->text_paragraph_len = saved_plen;
    ui->text_direction = saved_dir;
#endif
}

/* Reconcile cached per-block layout. Returns immediately on idle frames; on
 * single-block edits only that block is wrapped and vertical offsets update. */
static void rt_ensure_layout(cui_ctx *ui, rt_state *st, const rt_fonts *F, float inner_w, bool unshaped) {
    float cw = CUI_MAX(40.0f, inner_w);
    cui_direction dir = unshaped ? CUI_DIRECTION_LTR : ui->direction;
    bool full = !rt_fonts_eq(&st->lay.fonts, F) || fabsf(st->lay.inner_w - cw) > 0.25f ||
                st->lay.unshaped != unshaped || st->lay.dir != dir ||
                st->lay.font_count != ui->font_count || memcmp(st->lay.roles, ui->roles, sizeof st->lay.roles) != 0;
    if (full) {
        memcpy(st->lay.roles, ui->roles, sizeof st->lay.roles);
        st->lay.font_count = ui->font_count;
        st->lay.fonts = *F;
        st->lay.inner_w = cw;
        st->lay.unshaped = unshaped;
        st->lay.dir = dir;
        st->lay.valid = false;
        for (int bi = 0; bi < st->doc.count; bi++) st->doc.blocks[bi].lay_dirty = true;
    }
    if (st->lay.valid) return;

    float y = RT_PAD_Y;
    int ol_num = 0;
    int line_acc = 0;
    for (int bi = 0; bi < st->doc.count; bi++) {
        rt_block *B = &st->doc.blocks[bi];
        if (bi > 0) {
            uint8_t pk = st->doc.blocks[bi - 1].kind;
            float gap = 8.0f;
            if (rt_block_is_heading(B->kind)) gap = 16.0f;
            else if ((B->kind == RT_BK_UL && pk == RT_BK_UL) || (B->kind == RT_BK_OL && pk == RT_BK_OL)) gap = 4.0f;
            else if (B->kind == RT_BK_QUOTE && pk == RT_BK_QUOTE) gap = 6.0f;
            else if (rt_block_is_heading(pk)) gap = 6.0f;
            y += gap;
        }
        if (B->kind == RT_BK_OL) ol_num++; else ol_num = 0;
        float x_left = RT_PAD_X;
        float w = cw;
        if (B->kind == RT_BK_UL || B->kind == RT_BK_OL) { x_left += 24.0f; w -= 24.0f; }
        else if (B->kind == RT_BK_QUOTE) { x_left += 16.0f; w -= 16.0f; }
        else if (B->kind == RT_BK_CODE) { x_left += 12.0f; w -= 24.0f; }
        w = CUI_MAX(40.0f, w);
        if (B->lay_dirty || fabsf(B->content_w - w) > 0.01f || B->line_count == 0) {
            rt_layout_block_one(ui, B, F, x_left, w, unshaped);
        }
        B->ol_num = ol_num;
        B->y0 = y;
        B->y1 = y + B->height;
        B->first_line = line_acc;
        y = B->y1;
        line_acc += B->line_count;
    }
    st->lay.total_h = y + RT_PAD_Y;
    st->lay.total_lines = line_acc;
    st->lay.valid = true;
}

/* ---- geometry <-> document position mapping ---- */

/* Binary search the block owning global visual line `global_line`. */
static int rt_block_for_line(const rt_doc *d, int global_line, int *out_local) {
    int lo = 0, hi = d->count - 1;
    while (lo < hi) {
        int mid = (lo + hi + 1) / 2;
        if (d->blocks[mid].first_line <= global_line) lo = mid; else hi = mid - 1;
    }
    const rt_block *B = &d->blocks[lo];
    int loc = CUI_CLAMP(global_line - B->first_line, 0, CUI_MAX(0, B->line_count - 1));
    if (out_local) *out_local = loc;
    return lo;
}

static int rt_line_for_pos(const rt_doc *d, rt_pos p) {
    if (d->count <= 0) return 0;
    p.blk = CUI_CLAMP(p.blk, 0, d->count - 1);
    const rt_block *B = &d->blocks[p.blk];
    for (int k = 0; k < B->line_count; k++) {
        const rt_vline *ln = &B->lines[k];
        if (p.off >= ln->byte_start &&
            (p.off < ln->byte_end ||
             (p.off == ln->byte_end && (k == B->line_count - 1 || B->lines[k + 1].byte_start > ln->byte_end))))
            return B->first_line + k;
    }
    return B->first_line + CUI_MAX(0, B->line_count - 1);
}

static float rt_seg_x_for_off(cui_ctx *ui, const rt_fonts *F, uint8_t bk, bool blk_rtl, bool unshaped,
                              const char *btxt, const rt_vseg *s, int off) {
    if (off <= s->off) return s->x;
    if (off >= s->off + s->len) return s->x + s->w;
    bool si = false;
    cui_font f = rt_seg_font(F, bk, s->mark, &si);
    float sz = rt_seg_size(F, bk, s->mark);
    float pad = (bk != RT_BK_CODE && (s->mark.flags & RT_M_CODE) && s->code_lead) ? rt_code_pad(F->body_size) : 0;
#ifdef CUI_TEXT_SHAPING
    if (!unshaped && cui__text_has_rtl(btxt + s->off, s->len)) {
        cui_edit_line el;
        if (cui__edit_line(ui, f, sz, btxt + s->off, s->len, blk_rtl ? 1 : 0, &el)) {
            return s->x + pad + cui__el_caret_x(&el, off - s->off);
        }
    }
#else
    (void)blk_rtl; (void)unshaped;
#endif
    return s->x + pad + cui__text_width(ui, f, sz, btxt + s->off, off - s->off, bk == RT_BK_CODE);
}

static float rt_x_in_line(cui_ctx *ui, const rt_state *st, int global_line, int off) {
    int loc = 0;
    int bi = rt_block_for_line(&st->doc, global_line, &loc);
    const rt_block *B = &st->doc.blocks[bi];
    const rt_vline *ln = &B->lines[loc];
    float x0 = B->x_left;
    if (ln->seg_count == 0) {
        uint8_t al = (!st->lay.unshaped && B->rtl && B->align == RT_AL_LEFT) ? RT_AL_RIGHT : B->align;
        if (al == RT_AL_CENTER) return x0 + B->content_w * 0.5f;
        if (al == RT_AL_RIGHT) return x0 + B->content_w;
        return x0;
    }
    bool saved_unshaped = ui->text_unshaped;
    ui->text_unshaped = st->lay.unshaped;
#ifdef CUI_TEXT_SHAPING
    const char *saved_para = ui->text_paragraph;
    cui_direction saved_dir = ui->text_direction;
    if (!st->lay.unshaped) {
        ui->text_paragraph = NULL;
        ui->text_direction = B->rtl ? CUI_DIRECTION_RTL : CUI_DIRECTION_LTR;
    }
#endif
    float res = x0 + B->segs[ln->seg_first].x;
    if (off <= ln->byte_start) {
        const rt_vseg *s0 = &B->segs[ln->seg_first];
        res = x0 + (!st->lay.unshaped && B->rtl ? s0->x + s0->w : s0->x);
    } else {
        const rt_vseg *last = &B->segs[ln->seg_first + ln->seg_count - 1];
        res = x0 + (!st->lay.unshaped && B->rtl ? last->x : last->x + last->w);
        for (int k = 0; k < ln->seg_count; k++) {
            const rt_vseg *s = &B->segs[ln->seg_first + k];
            if (off >= s->off && off <= s->off + s->len) {
                res = x0 + rt_seg_x_for_off(ui, &st->lay.fonts, B->kind, B->rtl, st->lay.unshaped, B->text, s, off);
                break;
            }
        }
    }
    ui->text_unshaped = saved_unshaped;
#ifdef CUI_TEXT_SHAPING
    ui->text_paragraph = saved_para;
    ui->text_direction = saved_dir;
#endif
    return res;
}

static int rt_hit_in_line(cui_ctx *ui, const rt_state *st, int global_line, float doc_x) {
    int loc = 0;
    int bi = rt_block_for_line(&st->doc, global_line, &loc);
    const rt_block *B = &st->doc.blocks[bi];
    const rt_vline *ln = &B->lines[loc];
    if (B->kind == RT_BK_HR || ln->seg_count == 0) return ln->byte_start;
    float lx = doc_x - B->x_left;

    /* pick the segment covering lx, or the nearest one (works for LTR and RTL segment order) */
    int best_k = 0;
    float best_d = 1e30f;
    for (int k = 0; k < ln->seg_count; k++) {
        const rt_vseg *s = &B->segs[ln->seg_first + k];
        if (lx >= s->x && lx <= s->x + s->w) { best_k = k; best_d = 0; break; }
        float dist = lx < s->x ? s->x - lx : lx - (s->x + s->w);
        if (dist < best_d) { best_d = dist; best_k = k; }
    }
    const rt_vseg *s = &B->segs[ln->seg_first + best_k];
    bool saved_unshaped = ui->text_unshaped;
    ui->text_unshaped = st->lay.unshaped;
    bool si = false;
    cui_font f = rt_seg_font(&st->lay.fonts, B->kind, s->mark, &si);
    float sz = rt_seg_size(&st->lay.fonts, B->kind, s->mark);
    float pad = (B->kind != RT_BK_CODE && (s->mark.flags & RT_M_CODE) && s->code_lead) ? rt_code_pad(st->lay.fonts.body_size) : 0;
    int hit = 0;
#ifdef CUI_TEXT_SHAPING
    if (!st->lay.unshaped && cui__text_has_rtl(B->text + s->off, s->len)) {
        cui_edit_line el;
        if (cui__edit_line(ui, f, sz, B->text + s->off, s->len, B->rtl ? 1 : 0, &el)) {
            hit = cui__el_hit(&el, lx - s->x - pad);
            ui->text_unshaped = saved_unshaped;
            return s->off + hit;
        }
    }
#endif
    hit = cui__text_hit(ui, f, sz, B->text + s->off, s->len, CUI_MAX(0.0f, lx - s->x - pad));
    ui->text_unshaped = saved_unshaped;
    return s->off + hit;
}

static rt_pos rt_hit_doc(cui_ctx *ui, const rt_state *st, float doc_x, float doc_y, int16_t *hit_link) {
    if (hit_link) *hit_link = -1;
    const rt_doc *d = &st->doc;
    if (d->count <= 0 || st->lay.total_lines <= 0) { rt_pos z = { 0, 0 }; return z; }

    /* binary search for the block nearest doc_y */
    int lo = 0, hi = d->count - 1;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (d->blocks[mid].y1 < doc_y) lo = mid + 1; else hi = mid;
    }
    int best_bi = lo;
    float best_bd = 0;
    if (doc_y < d->blocks[lo].y0) best_bd = d->blocks[lo].y0 - doc_y;
    else if (doc_y > d->blocks[lo].y1) best_bd = doc_y - d->blocks[lo].y1;
    if (lo > 0) {
        float prev_d = doc_y > d->blocks[lo - 1].y1 ? doc_y - d->blocks[lo - 1].y1 : 0;
        if (prev_d < best_bd) { best_bi = lo - 1; best_bd = prev_d; }
    }

    const rt_block *B = &d->blocks[best_bi];
    int best_loc = 0;
    float best_d = 1e30f;
    for (int k = 0; k < B->line_count; k++) {
        const rt_vline *ln = &B->lines[k];
        float ly = B->y0 + ln->rel_y;
        if (doc_y >= ly && doc_y < ly + ln->h) { best_loc = k; best_d = 0; break; }
        float dist = doc_y < ly ? ly - doc_y : doc_y - (ly + ln->h);
        if (dist < best_d) { best_d = dist; best_loc = k; }
    }
    const rt_vline *ln = &B->lines[best_loc];
    if (hit_link && best_d < 4.0f) {
        float lx = doc_x - B->x_left;
        for (int k = 0; k < ln->seg_count; k++) {
            const rt_vseg *s = &B->segs[ln->seg_first + k];
            if (lx >= s->x && lx <= s->x + s->w && s->mark.link >= 0) { *hit_link = s->mark.link; break; }
        }
    }
    rt_pos p;
    p.blk = best_bi;
    p.off = rt_hit_in_line(ui, st, B->first_line + best_loc, doc_x);
    return p;
}

/* ------------------------------------------------------------------------ */
/* Shared undo / redo & document mutations                                  */
/* ------------------------------------------------------------------------ */

/* Read the n bytes of HTML in the buffer as the document, with the caret and the selection where they
 * still fit. A drag and the mark for the next letter belong to the old document and end. */
static void rt_reload(cui_ctx *ui, rt_state *st, const char *html, int n) {
    rt_parse_html(ui, &st->doc, html, n);
    st->caret = rt_pos_clamp(&st->doc, st->caret);
    st->anchor = rt_pos_clamp(&st->doc, st->anchor);
    st->ed.cursor = st->ed.anchor = st->ed.last_cursor = rt_pos_to_flat(&st->doc, st->caret);
    st->drag_unit = 0;
    st->has_active_mark = false;
    st->html_len = n;
    st->html_hash = rt_hash_bytes(html, n);
    rt_touch_doc(st);
}

static void rt_clear_clip(cui_ctx *ui, rt_state *st) {
    cui__free(ui, st->clip_plain); st->clip_plain = NULL;
    cui__free(ui, st->clip_html); st->clip_html = NULL;
}

static bool rt_undo_step(cui_ctx *ui, rt_state *st, char *html, size_t cap, bool redo, bool *refused) {
    cui_edit_state *e = &st->ed;
    bool can_step = !redo ? (e->undo_pos > 0) : (e->undo_pos + 1 < e->undo_count);
    if (!can_step) return false;
    int target = !redo ? e->undo_pos - 1 : e->undo_pos + 1;
    if (strlen(e->undo[target]) + 1 > cap) {
        if (refused) *refused = true;
        return false;
    }
    e->cursor = rt_pos_to_flat(&st->doc, st->caret);
    if (!cui__edit_undo_step(ui, e, html, cap, redo)) return false;
    int n = (int)strlen(html);
    rt_parse_html(ui, &st->doc, html, n);
    st->caret = st->anchor = rt_flat_to_pos(&st->doc, e->cursor);
    e->cursor = e->anchor = e->last_cursor = rt_pos_to_flat(&st->doc, st->caret);
    st->drag_unit = 0;
    st->has_active_mark = false;
    st->html_len = n;
    st->html_hash = rt_hash_bytes(html, n);
    st->doc_gen++;
    rt_touch_doc(st);
    if (st->src_dirty) { st->src_epoch++; st->src_dirty = false; }
    return true;
}

static rt_mark rt_mark_at_caret(const rt_state *st) {
    if (st->has_active_mark) return st->active_mark;
    if (st->caret.blk < 0 || st->caret.blk >= st->doc.count) return rt_mark_default();
    const rt_block *B = &st->doc.blocks[st->caret.blk];
    if (B->kind == RT_BK_CODE || B->kind == RT_BK_HR || B->len == 0) return rt_mark_default();
    int idx = st->caret.off > 0 ? st->caret.off - 1 : 0;
    rt_mark m = B->marks[CUI_CLAMP(idx, 0, B->len - 1)];
    if (st->caret.off == B->len) m.link = -1; /* typing past the end of a link exits the link */
    return m;
}

static void rt_delete_selection(cui_ctx *ui, rt_state *st) {
    rt_pos lo, hi;
    rt_sel_norm(st->caret, st->anchor, &lo, &hi);
    if (rt_pos_cmp(lo, hi) == 0) return;
    if (lo.blk == hi.blk) {
        rt_block *B = &st->doc.blocks[lo.blk];
        if (B->kind == RT_BK_HR) { B->kind = RT_BK_P; B->lay_dirty = true; B->stats_dirty = true; }
        else rt_block_delete(B, lo.off, hi.off);
    } else {
        rt_block *first = &st->doc.blocks[lo.blk];
        rt_block *last = &st->doc.blocks[hi.blk];
        if (first->kind == RT_BK_HR) { first->kind = RT_BK_P; first->lay_dirty = true; first->stats_dirty = true; }
        else rt_block_delete(first, lo.off, first->len);
        if (last->kind != RT_BK_HR && hi.off < last->len) {
            rt_block_insert_marks(ui, first, first->len, last->text + hi.off, last->marks + hi.off, last->len - hi.off);
        }
        rt_doc_remove_blocks(ui, &st->doc, lo.blk + 1, hi.blk - lo.blk);
    }
    st->caret = st->anchor = rt_pos_clamp(&st->doc, lo);
    st->has_active_mark = false;
    rt_touch_doc(st);
}

static void rt_insert_text(cui_ctx *ui, rt_state *st, const char *s, int n) {
    rt_mark m = rt_mark_at_caret(st);
    rt_delete_selection(ui, st);
    rt_block *B = &st->doc.blocks[st->caret.blk];
    if (B->kind == RT_BK_HR) {
        rt_doc_insert_block(ui, &st->doc, st->caret.blk + 1, RT_BK_P, RT_AL_LEFT);
        st->caret.blk++; st->caret.off = 0; st->anchor = st->caret;
        B = &st->doc.blocks[st->caret.blk];
    }
    bool code = B->kind == RT_BK_CODE;
    if (code) m = rt_mark_default();
    int breaks = 0;
    for (int i = 0; i < n && !code; i++) breaks += s[i] == '\n';
    if (breaks > 0) {
        /* make all the new blocks at once and move what follows the caret into the last one */
        uint8_t nk = (B->kind == RT_BK_UL || B->kind == RT_BK_OL || B->kind == RT_BK_QUOTE) ? B->kind : RT_BK_P;
        rt_block *last = rt_doc_insert_blocks(ui, &st->doc, st->caret.blk + 1, breaks, nk, B->align) + breaks - 1;
        B = &st->doc.blocks[st->caret.blk];
        if (st->caret.off < B->len) {
            rt_block_insert_marks(ui, last, 0, B->text + st->caret.off, B->marks + st->caret.off, B->len - st->caret.off);
            rt_block_delete(B, st->caret.off, B->len);
        }
    }
    int i = 0;
    while (i < n) {
        if (s[i] == '\r') { i++; continue; }
        if (s[i] == '\n' && !code) { st->caret.blk++; st->caret.off = 0; i++; continue; }
        int run = i;
        while (i < n && s[i] != '\r' && (code || s[i] != '\n')) i++;
        rt_block_insert(ui, &st->doc.blocks[st->caret.blk], st->caret.off, s + run, i - run, m);
        st->caret.off += i - run;
    }
    st->anchor = st->caret;
    st->active_mark = m;
    st->has_active_mark = true;
    rt_touch_doc(st);
}

static void rt_insert_html_fragment(cui_ctx *ui, rt_state *st, const char *frag) {
    rt_doc tmp;
    memset(&tmp, 0, sizeof tmp);
    rt_parse_html(ui, &tmp, frag, (int)strlen(frag));
    rt_delete_selection(ui, st);
    if (tmp.count == 0) { rt_doc_free(ui, &tmp); return; }
    char *tail_txt = NULL;
    rt_mark *tail_mk = NULL;
    int tail_len = 0;
    if (tmp.count > 1 || tmp.blocks[0].kind == RT_BK_HR) {
        rt_block *cur = &st->doc.blocks[st->caret.blk];
        if (cur->kind != RT_BK_HR && st->caret.off < cur->len) {
            tail_len = cur->len - st->caret.off;
            tail_txt = cui__frame_alloc(ui, (size_t)tail_len);
            tail_mk = cui__frame_alloc(ui, (size_t)tail_len * sizeof(rt_mark));
            memcpy(tail_txt, cur->text + st->caret.off, (size_t)tail_len);
            memcpy(tail_mk, cur->marks + st->caret.off, (size_t)tail_len * sizeof(rt_mark));
            rt_block_delete(cur, st->caret.off, cur->len);
        }
    }
    int16_t *lmap = NULL;
    if (tmp.link_count > 0) {
        lmap = cui__frame_alloc(ui, (size_t)tmp.link_count * sizeof(int16_t));
        for (int li = 0; li < tmp.link_count; li++)
            lmap[li] = rt_doc_intern_link(ui, &st->doc, tmp.links[li], (int)strlen(tmp.links[li]));
    }
    for (int bi = 0; bi < tmp.count; bi++) {
        rt_block *S = &tmp.blocks[bi];
        if (bi > 0) {
            if (bi == 1) rt_doc_insert_blocks(ui, &st->doc, st->caret.blk + 1, tmp.count - 1, RT_BK_P, RT_AL_LEFT);
            st->caret.blk++; st->caret.off = 0;
            st->doc.blocks[st->caret.blk].kind = S->kind;
            st->doc.blocks[st->caret.blk].align = S->align;
        } else {
            rt_block *D0 = &st->doc.blocks[st->caret.blk];
            if (D0->kind == RT_BK_HR) {
                rt_doc_insert_block(ui, &st->doc, st->caret.blk + 1, S->kind, S->align);
                st->caret.blk++; st->caret.off = 0;
            } else if (S->kind == RT_BK_HR) {
                if (D0->len == 0) {
                    D0->kind = RT_BK_HR;
                    D0->align = RT_AL_LEFT;
                    D0->lay_dirty = true;
                } else {
                    rt_doc_insert_block(ui, &st->doc, st->caret.blk + 1, RT_BK_HR, RT_AL_LEFT);
                    st->caret.blk++; st->caret.off = 0;
                }
            } else if (D0->len == 0 && tail_len == 0 && (D0->kind == RT_BK_P || S->kind != RT_BK_P)) {
                D0->kind = S->kind;
                D0->align = S->align;
                D0->lay_dirty = true;
            }
        }
        rt_block *D = &st->doc.blocks[st->caret.blk];
        if (S->kind != RT_BK_HR && D->kind != RT_BK_HR && S->len > 0) {
            if (lmap) {
                for (int k = 0; k < S->len; k++) {
                    int16_t l = S->marks[k].link;
                    S->marks[k].link = (l >= 0 && l < tmp.link_count) ? lmap[l] : -1;
                }
            }
            if (D->kind == RT_BK_CODE) {
                rt_block_insert(ui, D, st->caret.off, S->text, S->len, rt_mark_default());
            } else {
                rt_block_insert_marks(ui, D, st->caret.off, S->text, S->marks, S->len);
            }
            st->caret.off += S->len;
        }
    }
    if (tail_len > 0) {
        rt_block *last = &st->doc.blocks[st->caret.blk];
        if (last->kind == RT_BK_HR) {
            last = rt_doc_insert_block(ui, &st->doc, st->caret.blk + 1, RT_BK_P, RT_AL_LEFT);
            st->caret.blk++; st->caret.off = 0;
        }
        rt_block_insert_marks(ui, last, st->caret.off, tail_txt, tail_mk, tail_len);
    }
    st->anchor = st->caret;
    st->has_active_mark = false;
    rt_touch_doc(st);
    rt_doc_free(ui, &tmp);
}

/* These four return whether the document changed: a mark that waits for the next letter, or a
 * style the blocks already have, must not write the HTML anew. */
static bool rt_toggle_flag(rt_state *st, uint8_t flag) {
    rt_pos lo, hi;
    rt_sel_norm(st->caret, st->anchor, &lo, &hi);
    if (rt_pos_cmp(lo, hi) == 0) {
        rt_mark m = rt_mark_at_caret(st);
        m.flags ^= flag;
        st->active_mark = m;
        st->has_active_mark = true;
        return false;
    }
    bool all_set = true;
    bool any = false, changed = false;
    for (int bi = lo.blk; bi <= hi.blk; bi++) {
        rt_block *B = &st->doc.blocks[bi];
        if (B->kind == RT_BK_CODE || B->kind == RT_BK_HR) continue;
        int a = bi == lo.blk ? lo.off : 0;
        int b = bi == hi.blk ? hi.off : B->len;
        for (int k = a; k < b; k++) {
            if (B->text[k] == '\n') continue;
            any = true;
            if (!(B->marks[k].flags & flag)) { all_set = false; break; }
        }
        if (!all_set) break;
    }
    bool enable = !(any && all_set);
    for (int bi = lo.blk; bi <= hi.blk; bi++) {
        rt_block *B = &st->doc.blocks[bi];
        if (B->kind == RT_BK_CODE || B->kind == RT_BK_HR) continue;
        int a = bi == lo.blk ? lo.off : 0;
        int b = bi == hi.blk ? hi.off : B->len;
        for (int k = a; k < b; k++) {
            if (enable) B->marks[k].flags |= flag;
            else B->marks[k].flags &= (uint8_t)~flag;
            changed = true;
        }
        B->lay_dirty = true;
    }
    st->has_active_mark = false;
    st->lay.valid = false;
    return changed;
}

static bool rt_apply_tone(rt_state *st, uint8_t tone_idx) {
    rt_pos lo, hi;
    rt_sel_norm(st->caret, st->anchor, &lo, &hi);
    if (rt_pos_cmp(lo, hi) == 0) {
        rt_mark m = rt_mark_at_caret(st);
        m.tone = tone_idx;
        st->active_mark = m;
        st->has_active_mark = true;
        return false;
    }
    bool changed = false;
    for (int bi = lo.blk; bi <= hi.blk; bi++) {
        rt_block *B = &st->doc.blocks[bi];
        if (B->kind == RT_BK_CODE || B->kind == RT_BK_HR) continue;
        int a = bi == lo.blk ? lo.off : 0;
        int b = bi == hi.blk ? hi.off : B->len;
        for (int k = a; k < b; k++) {
            changed |= B->marks[k].tone != tone_idx;
            B->marks[k].tone = tone_idx;
        }
        B->lay_dirty = true;
    }
    st->has_active_mark = false;
    st->lay.valid = false;
    return changed;
}

static bool rt_apply_link(cui_ctx *ui, rt_state *st, rt_pos lo, rt_pos hi, const char *url, bool *refused) {
    int16_t lid = -1;
    if (url && url[0]) {
        lid = rt_doc_intern_link(ui, &st->doc, url, (int)strlen(url));
        if (lid < 0) {
            if (refused) *refused = true;
            return false;
        }
    }
    lo = rt_pos_clamp(&st->doc, lo);
    hi = rt_pos_clamp(&st->doc, hi);
    if (rt_pos_cmp(lo, hi) == 0) {
        rt_block *B = &st->doc.blocks[lo.blk];
        int idx = -1;
        if (B->kind != RT_BK_HR && B->kind != RT_BK_CODE && B->len > 0) {
            if (lo.off > 0 && B->marks[lo.off - 1].link >= 0) idx = lo.off - 1;
            else if (lo.off < B->len && B->marks[lo.off].link >= 0) idx = lo.off;
        }
        if (idx >= 0) {
            int16_t cur_l = B->marks[idx].link;
            int a = idx, b = idx + 1;
            while (a > 0 && B->marks[a - 1].link == cur_l) a--;
            while (b < B->len && B->marks[b].link == cur_l) b++;
            for (int k = a; k < b; k++) B->marks[k].link = lid;
            B->lay_dirty = true;
            st->lay.valid = false;
            st->has_active_mark = false;
        } else if (lid >= 0 && B->kind != RT_BK_HR && B->kind != RT_BK_CODE) {
            rt_mark m = rt_mark_at_caret(st);
            m.link = lid;
            int ul = (int)strlen(url);
            rt_block_insert(ui, B, lo.off, url, ul, m);
            st->caret.blk = lo.blk; st->caret.off = lo.off + ul;
            st->anchor = st->caret;
            st->has_active_mark = false;
            rt_touch_doc(st);
        }
        return true;
    }
    for (int bi = lo.blk; bi <= hi.blk; bi++) {
        rt_block *B = &st->doc.blocks[bi];
        if (B->kind == RT_BK_CODE || B->kind == RT_BK_HR) continue;
        int a = bi == lo.blk ? lo.off : 0;
        int b = bi == hi.blk ? hi.off : B->len;
        for (int k = a; k < b; k++) B->marks[k].link = lid;
        B->lay_dirty = true;
    }
    st->has_active_mark = false;
    st->lay.valid = false;
    return true;
}

static bool rt_set_block_kind(rt_state *st, uint8_t kind) {
    rt_pos lo, hi;
    rt_sel_norm(st->caret, st->anchor, &lo, &hi);
    bool toggle_list = (kind == RT_BK_UL || kind == RT_BK_OL || kind == RT_BK_QUOTE || kind == RT_BK_CODE);
    bool all_same = true;
    for (int bi = lo.blk; bi <= hi.blk; bi++) {
        if (st->doc.blocks[bi].kind != kind) { all_same = false; break; }
    }
    uint8_t target = (toggle_list && all_same) ? RT_BK_P : kind;
    bool changed = false;
    for (int bi = lo.blk; bi <= hi.blk; bi++) {
        rt_block *B = &st->doc.blocks[bi];
        if (B->kind == RT_BK_HR || B->kind == target) continue;
        changed = true;
        B->kind = target;
        if (target == RT_BK_CODE) {
            B->align = RT_AL_LEFT;
            rt_mark def = rt_mark_default();
            for (int k = 0; k < B->len; k++) B->marks[k] = def;
        }
        B->lay_dirty = true;
    }
    st->lay.valid = false;
    return changed;
}

static bool rt_set_block_align(rt_state *st, uint8_t align) {
    rt_pos lo, hi;
    rt_sel_norm(st->caret, st->anchor, &lo, &hi);
    bool changed = false;
    for (int bi = lo.blk; bi <= hi.blk; bi++) {
        rt_block *B = &st->doc.blocks[bi];
        if (B->kind == RT_BK_HR || B->kind == RT_BK_CODE || B->align == align) continue;
        changed = true;
        B->align = align;
        B->lay_dirty = true;
    }
    st->lay.valid = false;
    return changed;
}

static void rt_insert_hr(cui_ctx *ui, rt_state *st) {
    rt_delete_selection(ui, st);
    int bi = st->caret.blk;
    rt_block *B = &st->doc.blocks[bi];
    if (B->len == 0 && B->kind == RT_BK_P) {
        B->kind = RT_BK_HR;
        B->align = RT_AL_LEFT;
        B->lay_dirty = true;
        rt_doc_insert_block(ui, &st->doc, bi + 1, RT_BK_P, RT_AL_LEFT);
        st->caret.blk = bi + 1; st->caret.off = 0;
    } else {
        int tail = B->len - st->caret.off;
        rt_doc_insert_block(ui, &st->doc, bi + 1, RT_BK_HR, RT_AL_LEFT);
        rt_block *after = rt_doc_insert_block(ui, &st->doc, bi + 2, RT_BK_P, RT_AL_LEFT);
        B = &st->doc.blocks[bi];
        if (tail > 0) {
            rt_block_insert_marks(ui, after, 0, B->text + st->caret.off, B->marks + st->caret.off, tail);
            rt_block_delete(B, st->caret.off, B->len);
        }
        st->caret.blk = bi + 2; st->caret.off = 0;
    }
    st->anchor = st->caret;
    st->has_active_mark = false;
    rt_touch_doc(st);
}

static void rt_do_enter(cui_ctx *ui, rt_state *st, bool shift) {
    rt_delete_selection(ui, st);
    rt_block *B = &st->doc.blocks[st->caret.blk];
    if (B->kind == RT_BK_HR) {
        rt_doc_insert_block(ui, &st->doc, st->caret.blk + 1, RT_BK_P, RT_AL_LEFT);
        st->caret.blk++; st->caret.off = 0; st->anchor = st->caret;
        rt_touch_doc(st);
        return;
    }
    if (B->kind == RT_BK_CODE) {
        if (!shift && st->caret.off == B->len && B->len > 0 && B->text[B->len - 1] == '\n') {
            rt_block_delete(B, B->len - 1, B->len);
            rt_doc_insert_block(ui, &st->doc, st->caret.blk + 1, RT_BK_P, RT_AL_LEFT);
            st->caret.blk++; st->caret.off = 0; st->anchor = st->caret;
            rt_touch_doc(st);
            return;
        }
        rt_block_insert(ui, B, st->caret.off, "\n", 1, rt_mark_default());
        st->caret.off++; st->anchor = st->caret;
        rt_touch_doc(st);
        return;
    }
    if (shift) {
        rt_mark m = rt_mark_at_caret(st);
        rt_block_insert(ui, B, st->caret.off, "\n", 1, m);
        st->caret.off++; st->anchor = st->caret;
        rt_touch_doc(st);
        return;
    }
    if (B->len == 0 && (B->kind == RT_BK_UL || B->kind == RT_BK_OL || B->kind == RT_BK_QUOTE)) {
        B->kind = RT_BK_P;
        B->lay_dirty = true;
        st->lay.valid = false;
        return;
    }
    uint8_t next_kind = RT_BK_P;
    if (B->kind == RT_BK_UL || B->kind == RT_BK_OL || B->kind == RT_BK_QUOTE) next_kind = B->kind;
    else if (rt_block_is_heading(B->kind) && st->caret.off < B->len) next_kind = B->kind;
    int tail = B->len - st->caret.off;
    rt_block *NB = rt_doc_insert_block(ui, &st->doc, st->caret.blk + 1, next_kind, B->align);
    B = &st->doc.blocks[st->caret.blk];
    if (tail > 0) {
        rt_block_insert_marks(ui, NB, 0, B->text + st->caret.off, B->marks + st->caret.off, tail);
        rt_block_delete(B, st->caret.off, B->len);
    }
    st->caret.blk++; st->caret.off = 0; st->anchor = st->caret;
    st->has_active_mark = false;
    rt_touch_doc(st);
}

static bool rt_do_backspace(cui_ctx *ui, rt_state *st, bool word) {
    if (rt_pos_cmp(st->caret, st->anchor) != 0) { rt_delete_selection(ui, st); return true; }
    rt_block *B = &st->doc.blocks[st->caret.blk];
    if (B->kind == RT_BK_HR) {
        if (st->doc.count > 1) {
            int to_blk = CUI_MAX(0, st->caret.blk - 1);
            rt_doc_remove_block(ui, &st->doc, st->caret.blk);
            st->caret.blk = to_blk;
            st->caret.off = st->doc.blocks[to_blk].len;
            st->anchor = st->caret;
        } else {
            B->kind = RT_BK_P;
            B->lay_dirty = true;
        }
        rt_touch_doc(st);
        return true;
    }
    if (st->caret.off > 0) {
        int to = word ? cui__edit_word_left(B->text, st->caret.off) : cui__char_prev(B->text, st->caret.off);
        rt_block_delete(B, to, st->caret.off);
        st->caret.off = to;
        st->anchor = st->caret;
        st->has_active_mark = false;
        rt_touch_doc(st);
        return true;
    }
    if (B->kind != RT_BK_P) {
        B->kind = RT_BK_P;
        B->lay_dirty = true;
        st->lay.valid = false;
        return true;
    }
    if (st->caret.blk > 0) {
        rt_block *prev = &st->doc.blocks[st->caret.blk - 1];
        if (prev->kind == RT_BK_HR) {
            rt_doc_remove_block(ui, &st->doc, st->caret.blk - 1);
            st->caret.blk--;
            st->anchor = st->caret;
            rt_touch_doc(st);
            return true;
        }
        int join_off = prev->len;
        if (B->len > 0) rt_block_insert_marks(ui, prev, prev->len, B->text, B->marks, B->len);
        rt_doc_remove_block(ui, &st->doc, st->caret.blk);
        st->caret.blk--;
        st->caret.off = join_off;
        st->anchor = st->caret;
        st->has_active_mark = false;
        rt_touch_doc(st);
        return true;
    }
    return false;
}

static bool rt_do_delete_fwd(cui_ctx *ui, rt_state *st, bool word) {
    if (rt_pos_cmp(st->caret, st->anchor) != 0) { rt_delete_selection(ui, st); return true; }
    rt_block *B = &st->doc.blocks[st->caret.blk];
    if (B->kind == RT_BK_HR) {
        if (st->doc.count > 1) {
            rt_doc_remove_block(ui, &st->doc, st->caret.blk);
            st->caret.blk = CUI_MIN(st->caret.blk, st->doc.count - 1);
            st->caret.off = 0; st->anchor = st->caret;
        } else {
            B->kind = RT_BK_P;
            B->lay_dirty = true;
        }
        rt_touch_doc(st);
        return true;
    }
    if (st->caret.off < B->len) {
        int to = word ? cui__edit_word_right(B->text, B->len, st->caret.off) : cui__char_next(B->text, B->len, st->caret.off);
        rt_block_delete(B, st->caret.off, to);
        st->has_active_mark = false;
        rt_touch_doc(st);
        return true;
    }
    if (st->caret.blk + 1 < st->doc.count) {
        rt_block *nxt = &st->doc.blocks[st->caret.blk + 1];
        if (nxt->kind == RT_BK_HR) {
            rt_doc_remove_block(ui, &st->doc, st->caret.blk + 1);
            rt_touch_doc(st);
            return true;
        }
        if (nxt->len > 0) rt_block_insert_marks(ui, B, B->len, nxt->text, nxt->marks, nxt->len);
        rt_doc_remove_block(ui, &st->doc, st->caret.blk + 1);
        st->has_active_mark = false;
        rt_touch_doc(st);
        return true;
    }
    return false;
}

static void rt_word_bounds(const rt_block *B, int off, int *a, int *b) {
    if (B->len == 0 || B->kind == RT_BK_HR) { *a = *b = 0; return; }
    int at = off >= B->len ? B->len - 1 : off;
    if (at < 0) at = 0;
    bool w = cui__edit_is_word((unsigned char)B->text[at]);
    int i = at, j = at;
    if (w) {
        while (i > 0 && cui__edit_is_word((unsigned char)B->text[i - 1])) i--;
        while (j < B->len && cui__edit_is_word((unsigned char)B->text[j])) j++;
    } else {
        j = cui__char_next(B->text, B->len, i);
    }
    *a = i; *b = j;
}

/* ------------------------------------------------------------------------ */
/* Painting (visible blocks only, snapshotted in frame memory)              */
/* ------------------------------------------------------------------------ */

typedef struct {
    int blk_idx;
    uint8_t kind, align;
    bool rtl;
    int ol_num;
    float y0, y1, x_left, content_w;
    const char *text;
    int len;
    const rt_vline *lines;
    int line_count;
    const rt_vseg *segs;
    int seg_count;
} rt_paint_blk;

typedef struct {
    cui_id body_id, scroll_id;
    rt_fonts fonts;
    float content_w;
    bool unshaped;
    rt_paint_blk *vis;
    int vis_count;
    bool focused, ro, empty;
    const char *placeholder;
    rt_pos caret, anchor;
    int caret_blk, caret_loc;   /* visual line of caret within caret_blk, or -1 */
    double sy, max_sy, caret_phase;
    float view_h, bar_t;
    bool bar_big;
    cui_color fg, fg2, link_c, code_bg, code_block_bg, quote_rail, rule_c, sel_c, caret_c, muted_c, bar_c, border_c;
} rt_paint_data;

static cui_color rt_paint_mark_color(cui_ctx *ui, const rt_paint_data *p, rt_mark m, uint8_t bk) {
    if (m.link >= 0) return p->link_c;
    if (m.tone >= 1 && m.tone < 8) return cui__tone_color(ui, rt_palette[m.tone]);
    if (m.tone == 255) return cui__rgba(m.cr, m.cg, m.cb, 255);
    if (bk == RT_BK_QUOTE) return p->fg2;
    return p->fg;
}

/* what stands beside or behind a block's text: the card of a code block, a quote's rail, a rule, a bullet or number */
static void rt_paint_chrome(cui_ctx *ui, const rt_paint_data *p, cui_rect r, rt_pos slo, rt_pos shi) {
    float scroll_y = (float)p->sy, right = r.x + RT_PAD_X + p->content_w;
    bool has_sel = rt_pos_cmp(slo, shi) != 0;
    for (int vi = 0; vi < p->vis_count; vi++) {
        const rt_paint_blk *vb = &p->vis[vi];
        float by0 = r.y + vb->y0 - scroll_y;
        float by1 = r.y + vb->y1 - scroll_y;
        if (by1 < r.y - 4 || by0 > r.y + r.h + 4) continue;
        uint8_t bk = vb->kind;

        if (bk == RT_BK_CODE) {
            cui_rect cr = { r.x + RT_PAD_X, by0, p->content_w, by1 - by0 };
            cui_draw_rect_border(ui, cr, CUI_CORNERS(6), p->code_block_bg, p->border_c, 1);
        } else if (bk == RT_BK_QUOTE) {
            cui_rect qr = { vb->rtl ? right - 5.0f : r.x + RT_PAD_X + 2, by0 + 2, 3.0f, CUI_MAX(4.0f, by1 - by0 - 4) };
            cui_draw_rect(ui, qr, CUI_CORNERS(1.5f), p->quote_rail);
        } else if (bk == RT_BK_HR) {
            float cy = by0 + (by1 - by0) * 0.5f;
            if (has_sel && vb->blk_idx >= slo.blk && vb->blk_idx <= shi.blk) {
                cui_draw_rect(ui, (cui_rect){ r.x + RT_PAD_X, by0 + 2, p->content_w, by1 - by0 - 4 }, CUI_CORNERS(3), p->sel_c);
            }
            cui_draw_rect(ui, (cui_rect){ r.x + RT_PAD_X, cy - 0.5f, p->content_w, 1.0f }, CUI_CORNERS(0), p->rule_c);
        } else if (bk == RT_BK_UL && vb->line_count > 0) {
            const rt_vline *fl = &vb->lines[0];
            cui_vec2 c = { vb->rtl ? right - 10.0f : r.x + RT_PAD_X + 10.0f, by0 + fl->rel_y + fl->h * 0.5f };
            cui_draw_circle(ui, c, 2.6f, p->fg2);
        } else if (bk == RT_BK_OL && vb->line_count > 0) {
            const rt_vline *fl = &vb->lines[0];
            char num[16];
            snprintf(num, sizeof num, "%d.", vb->ol_num);
            float fh = cui__font_line_height(ui, p->fonts.reg, p->fonts.body_size);
            float nw = cui__text_width(ui, p->fonts.reg, p->fonts.body_size, num, -1, true);
            cui__draw_text_line(ui, p->fonts.reg, p->fonts.body_size,
                                vb->rtl ? r.x + vb->x_left + vb->content_w + 6.0f : r.x + vb->x_left - 6.0f - nw,
                                by0 + fl->rel_y + (fl->h - fh) * 0.5f,
                                p->fg2, num, -1, true);
        }
    }
}

/* the selection band on one visual line; `extends` marks a break inside the selection with a sliver after the text */
static void rt_paint_line_sel(cui_ctx *ui, const rt_paint_data *p, const rt_paint_blk *vb, int loc, float x0, float ly, rt_pos slo, rt_pos shi) {
    const rt_vline *ln = &vb->lines[loc];
    const char *btxt = vb->text;
    uint8_t bk = vb->kind;
    int bi = vb->blk_idx;
    if (bi < slo.blk || bi > shi.blk) return;
    int b_lo = bi == slo.blk ? slo.off : 0;
    int b_hi = bi == shi.blk ? shi.off : vb->len;
    int a0 = CUI_MAX(b_lo, ln->byte_start);
    int a1 = CUI_MIN(b_hi, ln->byte_end);
    bool extends = (bi < shi.blk) || (b_hi > ln->byte_end && loc + 1 < vb->line_count);
    if (a1 > a0 || (extends && b_lo <= ln->byte_end)) {
        if (ln->seg_count == 0) {
            if (extends) cui_draw_rect(ui, (cui_rect){ x0, ly, 5.0f, ln->h }, CUI_CORNERS(2), p->sel_c);
        } else {
            for (int k = 0; k < ln->seg_count; k++) {
                const rt_vseg *s = &vb->segs[ln->seg_first + k];
                int sa = CUI_MAX(a0, s->off);
                int sb = CUI_MIN(a1, s->off + s->len);
                if (sb <= sa) continue;
                bool si = false;
                cui_font f = rt_seg_font(&p->fonts, bk, s->mark, &si);
                float sz = rt_seg_size(&p->fonts, bk, s->mark);
                float pad = (bk != RT_BK_CODE && (s->mark.flags & RT_M_CODE) && s->code_lead) ? rt_code_pad(p->fonts.body_size) : 0;
#ifdef CUI_TEXT_SHAPING
                if (!p->unshaped && cui__text_has_rtl(btxt + s->off, s->len)) {
                    cui_edit_line el;
                    if (cui__edit_line(ui, f, sz, btxt + s->off, s->len, vb->rtl ? 1 : 0, &el)) {
                        cui_edit_span *sp = cui__frame_alloc(ui, sizeof *sp * (size_t)CUI_MAX(el.n, 1));
                        int sc = sp ? cui__el_spans(&el, sa - s->off, sb - s->off, sp, el.n) : 0;
                        for (int m = 0; m < sc; m++) {
                            cui_draw_rect(ui, (cui_rect){ x0 + s->x + pad + sp[m].l, ly, sp[m].r - sp[m].l, ln->h }, CUI_CORNERS(2), p->sel_c);
                        }
                        continue;
                    }
                }
#endif
                float sx0 = x0 + s->x + (sa == s->off ? 0 : pad + cui__text_width(ui, f, sz, btxt + s->off, sa - s->off, bk == RT_BK_CODE));
                float sx1 = x0 + s->x + (sb == s->off + s->len ? s->w : pad + cui__text_width(ui, f, sz, btxt + s->off, sb - s->off, bk == RT_BK_CODE));
                if (sx1 > sx0) cui_draw_rect(ui, (cui_rect){ sx0, ly, sx1 - sx0, ln->h }, CUI_CORNERS(2), p->sel_c);
            }
            if (extends) {
                const rt_vseg *edge = &vb->segs[ln->seg_first + ln->seg_count - 1];
                float ex = x0 + edge->x + edge->w;
                cui_draw_rect(ui, (cui_rect){ ex, ly, 5.0f, ln->h }, CUI_CORNERS(2), p->sel_c);
            }
        }
    }
}

/* the styled runs of one visual line */
static void rt_paint_line_text(cui_ctx *ui, const rt_paint_data *p, const rt_paint_blk *vb, const rt_vline *ln, float x0, float ly, float base) {
    const char *btxt = vb->text;
    uint8_t bk = vb->kind;
    for (int k = 0; k < ln->seg_count; k++) {
        const rt_vseg *s = &vb->segs[ln->seg_first + k];
        bool synth_it = false;
        cui_font font = rt_seg_font(&p->fonts, bk, s->mark, &synth_it);
        float sz = rt_seg_size(&p->fonts, bk, s->mark);
        cui_color col = rt_paint_mark_color(ui, p, s->mark, bk);
        float sx = x0 + s->x;
        float th = CUI_MAX(1.0f, sz / 13.0f);

        if (bk != RT_BK_CODE && (s->mark.flags & RT_M_CODE)) {
            float ch = sz * 1.48f;
            cui_draw_rect(ui, (cui_rect){ sx, ly + (ln->h - ch) * 0.5f, s->w, ch }, CUI_CORNERS(4), p->code_bg);
        }
        float tx = sx + ((bk != RT_BK_CODE && (s->mark.flags & RT_M_CODE) && s->code_lead) ? rt_code_pad(p->fonts.body_size) : 0);
        int v0 = ui->dl.vtx_count;
        cui__draw_text_line(ui, font, sz, tx, base - cui__font_ascent(ui, font, sz), col, btxt + s->off, s->len, bk == RT_BK_CODE);
        if (synth_it) cui__shear_text(ui, v0, base);
        if (s->mark.flags & RT_M_STRIKE) {
            cui_draw_rect(ui, (cui_rect){ sx, base - sz * 0.30f, s->w, th }, CUI_CORNERS(0), col);
        }
        if ((s->mark.flags & RT_M_UNDERLINE) || s->mark.link >= 0) {
            float ua = s->mark.link >= 0 && !(s->mark.flags & RT_M_UNDERLINE) ? 0.60f : 1.0f;
            cui_draw_rect(ui, (cui_rect){ sx, base + CUI_MAX(1.5f, sz * 0.14f), s->w, th }, CUI_CORNERS(0), cui_alpha(col, ua));
        }
    }
}

static void rt_paint_caret(cui_ctx *ui, const rt_paint_data *p, const rt_paint_blk *vb, const rt_vline *ln, float x0, float ly) {
    const char *btxt = vb->text;
    uint8_t bk = vb->kind;
    float blink = 0.5f + 0.5f * cosf((float)p->caret_phase * 2.0f * CUI_PI / 1.06f);
    float a = (blink > 0.35f || p->caret_phase < 0.5) ? 1.0f : 0.0f;
    float cx = x0;
    if (ln->seg_count == 0) {
        if (vb->align == RT_AL_CENTER) cx = x0 + vb->content_w * 0.5f;
        else if (vb->align == RT_AL_RIGHT) cx = x0 + vb->content_w;
    } else if (p->caret.off <= ln->byte_start) {
        cx = x0 + vb->segs[ln->seg_first].x;
    } else {
        const rt_vseg *last = &vb->segs[ln->seg_first + ln->seg_count - 1];
        cx = x0 + last->x + last->w;
        for (int k = 0; k < ln->seg_count; k++) {
            const rt_vseg *s = &vb->segs[ln->seg_first + k];
            if (p->caret.off >= s->off && p->caret.off <= s->off + s->len) {
                cx = x0 + rt_seg_x_for_off(ui, &p->fonts, bk, vb->rtl, p->unshaped, btxt, s, p->caret.off);
                break;
            }
        }
    }
    float bsz = rt_block_font_size(&p->fonts, bk);
    cui_font bf = rt_block_is_heading(bk) ? p->fonts.bold : (bk == RT_BK_CODE ? p->fonts.mono : p->fonts.reg);
    float fh = cui__font_line_height(ui, bf, bsz);
    float cy = ly + (ln->h - fh) * 0.5f;
    float cl = roundf(cx * ui->scale) / ui->scale - 0.5f;
    cui_draw_rect(ui, (cui_rect){ cl, cy, 1.75f, fh }, CUI_CORNERS(0.75f), cui_alpha(p->caret_c, a));
}

static void rt_paint_body(cui_ctx *ui, cui_node *n, void *data) {
    rt_paint_data *p = data;
    cui_rect r = n->rect;
    if (r.h > p->view_h + 64.0f) cui_request_redraw(ui);
    cui_push_clip(ui, r);

    float scroll_y = (float)p->sy;
    rt_pos slo, shi;
    rt_sel_norm(p->caret, p->anchor, &slo, &shi);
    bool has_sel = rt_pos_cmp(slo, shi) != 0;

    rt_paint_chrome(ui, p, r, slo, shi);

    /* placeholder */
    if (p->empty && p->placeholder && p->placeholder[0] && p->vis_count > 0 && p->vis[0].line_count > 0) {
        const rt_paint_blk *vb = &p->vis[0];
        const rt_vline *fl = &vb->lines[0];
        float fh = cui__font_line_height(ui, p->fonts.reg, p->fonts.body_size);
        cui__draw_text_line(ui, p->fonts.reg, p->fonts.body_size,
                            r.x + vb->x_left,
                            r.y + vb->y0 + fl->rel_y - scroll_y + (fl->h - fh) * 0.5f,
                            p->muted_c, p->placeholder, (int)strlen(p->placeholder), false);
    }

    /* selection, text and caret of the lines in view */
    bool saved_unshaped = ui->text_unshaped;
    ui->text_unshaped = p->unshaped;
#ifdef CUI_TEXT_SHAPING
    const char *saved_para = ui->text_paragraph;
    int saved_plen = ui->text_paragraph_len;
    cui_direction saved_dir = ui->text_direction;
#endif

    for (int vi = 0; vi < p->vis_count; vi++) {
        const rt_paint_blk *vb = &p->vis[vi];
        int bi = vb->blk_idx;
        uint8_t bk = vb->kind;
        float x0 = r.x + vb->x_left;

#ifdef CUI_TEXT_SHAPING
        if (!p->unshaped) {
            ui->text_paragraph = NULL;
            ui->text_paragraph_len = 0;
            ui->text_direction = vb->rtl ? CUI_DIRECTION_RTL : CUI_DIRECTION_LTR;
        }
#endif

        for (int loc = 0; loc < vb->line_count; loc++) {
            const rt_vline *ln = &vb->lines[loc];
            float ly = r.y + vb->y0 + ln->rel_y - scroll_y;
            if (ly + ln->h < r.y - 4 || ly > r.y + r.h + 4) continue;
            bool is_caret_line = (bi == p->caret_blk && loc == p->caret_loc);

            if (bk == RT_BK_HR) {
                if (is_caret_line) {
                    float blink = 0.5f + 0.5f * cosf((float)p->caret_phase * 2.0f * CUI_PI / 1.06f);
                    float a = (blink > 0.35f || p->caret_phase < 0.5) ? 1.0f : 0.0f;
                    cui_draw_rect(ui, (cui_rect){ r.x + RT_PAD_X, ly + 2, 2.0f, ln->h - 4 }, CUI_CORNERS(1), cui_alpha(p->caret_c, a));
                }
                continue;
            }

            if (has_sel) rt_paint_line_sel(ui, p, vb, loc, x0, ly, slo, shi);
            rt_paint_line_text(ui, p, vb, ln, x0, ly, r.y + vb->y0 + ln->rel_base_y - scroll_y);
            if (is_caret_line) rt_paint_caret(ui, p, vb, ln, x0, ly);
        }
    }

    ui->text_unshaped = saved_unshaped;
#ifdef CUI_TEXT_SHAPING
    ui->text_paragraph = saved_para;
    ui->text_paragraph_len = saved_plen;
    ui->text_direction = saved_dir;
#endif

    /* vertical scrollbar */
    if (p->max_sy > 0.5 && p->bar_t > 0.01f) {
        float track_h = CUI_MAX(1.0f, r.h - 8.0f);
        float thumb_h = CUI_CLAMP(track_h * (r.h / (float)(r.h + p->max_sy)), 28.0f, track_h);
        float ty = r.y + 4.0f + (float)(p->sy / p->max_sy) * (track_h - thumb_h);
        float bw = p->bar_big ? 7.0f : 4.5f;
        float bx = r.x + r.w - bw - 3.0f;
        cui_draw_rect(ui, (cui_rect){ bx, ty, bw, thumb_h }, CUI_CORNERS(bw * 0.5f),
                      cui_alpha(p->bar_c, p->bar_t * (p->bar_big ? 0.55f : 0.30f)));
    }

    /* register scroll target for wheel events */
    {
        cui_rect clip = ui->dl.clip_stack[ui->dl.clip_depth - 1];
        float s = ui->scale;
        cui_rect vis = { clip.x / s, clip.y / s, clip.w / s, clip.h / s };
        cui_scroll_state *ss = cui_state(ui, p->scroll_id, sizeof *ss);
        ss->y = (float)p->sy; ss->view_h = r.h;
        ss->content_h = p->max_sy > 0.5 ? r.h + (float)p->max_sy : r.h;
        cui__paint_add_hit(ui, p->scroll_id, cui__rect_intersect(r, vis), CUI_NF_SCROLL_Y);
    }

    cui_pop_clip(ui);
}

/* the strikethrough glyph, which the icon font does not carry, over the button `anchor` */
typedef struct { int anchor; cui_color c; } rt_strike_glyph;

static void rt_paint_strike_glyph(cui_ctx *ui, cui_node *n, void *data) {
    (void)n;
    rt_strike_glyph *g = data;
    const cui_node *a = &ui->nodes[g->anchor];
    cui_color c = g->c;
    c.a = (uint8_t)(c.a * a->opacity);
    float cx = a->rect.x + a->rect.w * 0.5f, cy = a->rect.y + a->rect.h * 0.5f;
    cui__draw_text_at(ui, CUI_FONT_MEDIUM, 13.5f, cx, cy, CUI__AT_CENTER, c, "S", false);
    cui_draw_rect(ui, (cui_rect){ cx - 6.0f, cy - 0.5f, 12.0f, 1.4f }, CUI_CORNERS(0.5f), c);
}

static void rt_strike_glyph_on(cui_ctx *ui, int anchor, cui_color c) {
    int m = cui__absolute(ui, 0, 0, 0, 0, 0);
    ui->nodes[m].abs_anchor = anchor;
    ui->nodes[m].flags |= CUI_NF_OVERLAY;
    rt_strike_glyph *g = CUI_PAINT_DATA(ui, rt_strike_glyph);
    g->anchor = anchor; g->c = c;
    ui->nodes[m].paint = rt_paint_strike_glyph;
    ui->nodes[m].paint_data = g;
    ui->last_node = anchor;
}

/* ------------------------------------------------------------------------ */
/* Frame context & phases                                                   */
/* ------------------------------------------------------------------------ */

typedef struct {
    cui_ctx *ui;
    const char *id_str;
    cui_id id, body_id, scroll_id, link_pid, link_anchor_id;
    rt_state *st;
    char *html;
    size_t cap;
    const cui_rich_editor_opts *o;
    cui_rich_editor_result *res;
    rt_fonts fonts;
    cui_rect br;
    bool known, focused, ro;
    bool mutated, reveal;
    bool open_link_req;
    double max_sy;
    float view_h, inner_w;
    bool over_vbar;
    cui_interact lr;
    /* pre-edit transaction state for rollback & deferred undo push */
    int edit_kind;
    int edit_flat;
    rt_pos edit_caret, edit_anchor;
    rt_mark edit_active_mark;
    bool edit_has_active_mark;
    const char *edit_link_url;
} rt_frame;

static const rt_block *rt_cur_block(const rt_state *st) {
    return &st->doc.blocks[CUI_CLAMP(st->caret.blk, 0, st->doc.count - 1)];
}

static void rt_begin_edit(rt_frame *F, int kind) {
    F->edit_kind = kind;
    F->edit_flat = rt_pos_to_flat(&F->st->doc, F->st->caret);
    F->edit_caret = F->st->caret;
    F->edit_anchor = F->st->anchor;
    F->edit_active_mark = F->st->active_mark;
    F->edit_has_active_mark = F->st->has_active_mark;
    F->edit_link_url = NULL;
    if (F->edit_has_active_mark && F->edit_active_mark.link >= 0 &&
        F->edit_active_mark.link < F->st->doc.link_count) {
        F->edit_link_url = cui__frame_strdup(F->ui, F->st->doc.links[F->edit_active_mark.link], -1);
    }
}

static bool rt_commit(rt_frame *F) {
    if (F->ro) return false;
    int new_len = 0;
    char *tmp = cui__frame_alloc(F->ui, F->cap);
    if (!rt_serialize_html(F->ui, &F->st->doc, tmp, F->cap, &new_len)) {
        /* rollback to the current committed HTML buffer, preserving undo/redo history */
        rt_parse_html(F->ui, &F->st->doc, F->html, F->st->html_len);
        F->st->caret = rt_pos_clamp(&F->st->doc, F->edit_caret);
        F->st->anchor = rt_pos_clamp(&F->st->doc, F->edit_anchor);
        F->st->drag_unit = 0;
        F->st->active_mark = F->edit_active_mark;
        if (F->edit_has_active_mark && F->st->active_mark.link >= 0) {
            F->st->active_mark.link = F->edit_link_url
                ? rt_doc_intern_link(F->ui, &F->st->doc, F->edit_link_url, (int)strlen(F->edit_link_url))
                : -1;
        }
        F->st->has_active_mark = F->edit_has_active_mark;
        rt_touch_doc(F->st);
        F->mutated = true;
        F->res->refused = true;
        return false;
    }
    if (new_len == F->st->html_len && memcmp(tmp, F->html, (size_t)new_len) == 0) {
        F->st->lay.valid = false;
        F->mutated = true;
        return true;
    }
    F->st->ed.cursor = F->edit_flat;
    cui__edit_undo_push(F->ui, &F->st->ed, F->html, F->edit_kind);
    memcpy(F->html, tmp, (size_t)new_len + 1);
    F->st->html_len = new_len;
    F->st->html_hash = rt_hash_bytes(F->html, new_len);
    F->st->ed.cursor = F->st->ed.last_cursor = rt_pos_to_flat(&F->st->doc, F->st->caret);
    F->st->doc.has_unsupported = false;
    F->st->doc_gen++;
    if (F->st->src_dirty) { F->st->src_epoch++; F->st->src_dirty = false; }
    F->res->changed = true;
    F->mutated = true;
    F->reveal = true;
    return true;
}

/* Whether pasted text can fit at all: each byte takes at least one in the HTML, and each line break
 * at least a closing and an opening tag. A huge clipboard is refused here, before it is taken apart. */
static bool rt_paste_fits(const rt_frame *F, const char *s) {
    int into = CUI_MIN(F->st->caret.blk, F->st->anchor.blk);
    size_t brk = F->st->doc.blocks[into].kind == RT_BK_CODE ? 1 : sizeof "</p>\n<p>" - 1, need = 1;
    for (; *s && need <= F->cap; s++) need += *s == '\n' ? brk : *s != '\r';
    return need <= F->cap;
}

static void rt_open_link_popover(rt_frame *F) {
    rt_state *st = F->st;
    rt_sel_norm(st->caret, st->anchor, &st->link_a, &st->link_b);
    st->link_gen = st->doc_gen;
    st->link_buf[0] = 0;
    rt_block *B = &st->doc.blocks[st->link_a.blk];
    int16_t lid = -1;
    if (B->kind != RT_BK_HR && B->len > 0) {
        int idx = st->link_a.off < B->len ? st->link_a.off : B->len - 1;
        if (rt_pos_cmp(st->link_a, st->link_b) == 0 && st->link_a.off > 0 && B->marks[st->link_a.off - 1].link >= 0)
            idx = st->link_a.off - 1;
        lid = B->marks[idx].link;
    }
    if (lid >= 0 && lid < st->doc.link_count) {
        snprintf(st->link_buf, sizeof st->link_buf, "%s", st->doc.links[lid]);
    }
    st->link_focus = true;
    cui__popup_set(F->ui, F->link_pid, true);
}

static void rt_build_link_popover(rt_frame *F) {
    cui_ctx *ui = F->ui;
    rt_state *st = F->st;
    bool dis = F->ro || st->source_mode;

    cui_push_id(ui, F->id_str);
    cui_push_id(ui, "#tb");

    if (F->open_link_req) {
        if (!dis) rt_open_link_popover(F);
        F->open_link_req = false;
    }

    cui_popup *lp = cui__popup_get(ui, F->link_pid, false);
    if (lp && lp->open && (dis || st->doc_gen != st->link_gen)) {
        cui__popup_set(ui, F->link_pid, false);
        st->link_focus = false;
    }

    cui_id anchor = F->link_anchor_id ? F->link_anchor_id : F->body_id;
    int place = F->link_anchor_id ? CUI_PLACE_BOTTOM_START : CUI_PLACE_TOP_START;
    if (cui__popup_begin(ui, F->link_pid, anchor, place, 290, 10, 8, false)) {
        bool can_edit = !dis && st->doc_gen == st->link_gen;
        int row = cui__node_new(ui, 0);
        ui->nodes[row].dir = CUI_COLUMN; ui->nodes[row].gap = 8; ui->nodes[row].w = CUI_FILL;
        cui__open(ui, row);
        cui_input_opts io;
        memset(&io, 0, sizeof io);
        io.size = CUI_SIZE_SM;
        io.width = CUI_FILL;
        io.disabled = !can_edit;
        io.placeholder = "https://example.com";
        io.icon = CUI_ICON_LINK;
        if (st->link_focus && can_edit) {
            ui->focus = cui_make_id(ui, "link_url");
            ui->tf_select_all = ui->focus;
            st->link_focus = false;
        }
        int fl = cui_input_ex(ui, "link_url", st->link_buf, sizeof st->link_buf, &io);
        int acts = cui__node_new(ui, 0);
        ui->nodes[acts].dir = CUI_ROW; ui->nodes[acts].gap = 6; ui->nodes[acts].w = CUI_FILL;
        ui->nodes[acts].justify = CUI_JUSTIFY_END;
        cui__open(ui, acts);
        cui_button_opts rb;
        memset(&rb, 0, sizeof rb);
        rb.size = CUI_SIZE_SM; rb.variant = CUI_BUTTON_GHOST; rb.disabled = !can_edit;
        if (cui_button_ex(ui, "Remove", &rb) && can_edit) {
            rt_begin_edit(F, 3);
            if (rt_apply_link(ui, st, st->link_a, st->link_b, NULL, &F->res->refused)) rt_commit(F);
            cui__popup_set(ui, F->link_pid, false);
            ui->focus = F->body_id;
        }
        cui_button_opts ab;
        memset(&ab, 0, sizeof ab);
        ab.size = CUI_SIZE_SM; ab.variant = CUI_BUTTON_PRIMARY; ab.disabled = !can_edit;
        if ((cui_button_ex(ui, "Apply", &ab) || (fl & CUI_SUBMITTED)) && can_edit) {
            rt_begin_edit(F, 3);
            if (rt_apply_link(ui, st, st->link_a, st->link_b, st->link_buf, &F->res->refused)) rt_commit(F);
            cui__popup_set(ui, F->link_pid, false);
            ui->focus = F->body_id;
        }
        cui__close(ui);
        cui__close(ui);
        cui__popup_end(ui);
    }

    cui_pop_id(ui);
    cui_pop_id(ui);
}

/* ---- Toolbar ---- */

static bool rt_tb_icon_btn(cui_ctx *ui, const char *id_name, const char *icon, bool selected, bool disabled, const char *tip, const char *shortcut) {
    cui_button_opts bo;
    memset(&bo, 0, sizeof bo);
    bo.variant = CUI_BUTTON_GHOST;
    bo.size = CUI_SIZE_SM;
    bo.selected = selected;
    bo.disabled = disabled;
    bo.tooltip = tip;
    bo.shortcut = shortcut;
    cui_id bid = cui_make_id(ui, id_name);
    bool hit = cui__icon_button_id(ui, bid, icon, &bo);
    ui->nodes[ui->last_node].w = CUI_PX(28);
    ui->nodes[ui->last_node].h = CUI_PX(28);
    return hit;
}

static void rt_tb_sep(cui_ctx *ui) {
    int s = cui__leaf(ui, 0, CUI_PX(1), CUI_PX(16));
    ui->nodes[s].bg = CUI_C(ui, BORDER);
    ui->nodes[s].self_align = CUI_ALIGN_CENTER;
    ui->nodes[s].pad[1] = ui->nodes[s].pad[3] = 2;
}

static const char *rt_key_label(cui_ctx *ui, int mods, cui_key k) {
    cui_key_combo c = { mods, k };
    return cui_shortcut_label(ui, c);
}

/* paragraph, headings, quote and code block, each shown in its own style */
static void rt_tb_style_menu(rt_frame *F, bool dis) {
    cui_ctx *ui = F->ui;
    rt_state *st = F->st;
    static const struct { const char *name; uint8_t kind; float ps; cui_font pf; } styles[] = {
        { "Paragraph",  RT_BK_P,     13, CUI_FONT_BODY },
        { "Heading 1",  RT_BK_H1,    19, CUI_FONT_MEDIUM },
        { "Heading 2",  RT_BK_H2,    16, CUI_FONT_MEDIUM },
        { "Heading 3",  RT_BK_H3,    14, CUI_FONT_MEDIUM },
        { "Blockquote", RT_BK_QUOTE, 13, CUI_FONT_BODY },
        { "Code block", RT_BK_CODE,  12, CUI_FONT_MONO },
    };
    uint8_t bk = rt_cur_block(st)->kind;
    int cur_idx = 0;
    for (int k = 0; k < CUI_COUNTOF(styles); k++) if (styles[k].kind == bk) { cur_idx = k; break; }
    cui_id tid = cui_make_id(ui, "blk_trig"), pid = tid ^ 0xB10Cu;
    cui_popup *pp = cui__popup_get(ui, pid, false);
    bool open = pp && pp->open;
    if (dis && open) { cui__popup_set(ui, pid, false); open = false; }
    cui__tween(ui, &st->style_chev, open ? 1.0f : 0.0f, CUI__T_STATE);

    cui_button_opts bo;
    memset(&bo, 0, sizeof bo);
    bo.variant = CUI_BUTTON_GHOST;
    bo.size = CUI_SIZE_SM;
    bo.disabled = dis;
    bo.selected = open;
    bo.tooltip = "Block style";
    char lab[48];
    snprintf(lab, sizeof lab, "%s  " CUI_ICON_CHEVRON_DOWN, styles[cur_idx].name);
    bool clicked = cui_button_ex(ui, lab, &bo);
    cui_id real_tid = ui->last_id;
    ui->nodes[ui->last_node].h = CUI_PX(28);
    if (clicked && !dis) cui__popup_set(ui, pid, !open);
    if (cui__popup_begin(ui, pid, real_tid, CUI_PLACE_BOTTOM_START, 152, 5, 0, true)) {
        for (int k = 0; k < CUI_COUNTOF(styles); k++) {
            cui_menu_item_opts mo;
            memset(&mo, 0, sizeof mo);
            mo.checked = k == cur_idx;
            mo.disabled = dis;
            mo.font = styles[k].pf;
            mo.text_size = styles[k].ps;
            if (cui_menu_item_ex(ui, styles[k].name, &mo) && !dis) {
                rt_begin_edit(F, 3);
                if (rt_set_block_kind(st, styles[k].kind)) rt_commit(F);
                ui->focus = F->body_id;
            }
        }
        cui__popup_end(ui);
    }
}

/* the theme's tones as swatches */
static void rt_tb_color_menu(rt_frame *F, bool dis) {
    cui_ctx *ui = F->ui;
    rt_state *st = F->st;
    rt_mark cur_m = rt_mark_at_caret(st);
    cui_id cpid = cui_make_id(ui, "col_pop") ^ 0xC010u;
    cui_popup *pp = cui__popup_get(ui, cpid, false);
    bool open = pp && pp->open;
    if (dis && open) { cui__popup_set(ui, cpid, false); open = false; }
    if (rt_tb_icon_btn(ui, "color", CUI_ICON_PALETTE, open || cur_m.tone != 0, dis, "Text color", NULL)) {
        cui__popup_set(ui, cpid, !open);
    }
    cui_id ctid = ui->last_id;
    if (cui__popup_begin(ui, cpid, ctid, CUI_PLACE_BOTTOM_START, 0, 8, 0, false)) {
        int grid = cui__node_new(ui, 0);
        ui->nodes[grid].dir = CUI_GRID;
        ui->nodes[grid].columns = 4;
        ui->nodes[grid].gap = 6;
        cui__open(ui, grid);
        for (int k = 0; k < 8; k++) {
            cui_id sid = cui__hash(&k, sizeof k, cpid);
            cui_interact sr = cui__interact(ui, sid, CUI_IF_FOCUSABLE);
            bool sel = cur_m.tone == k;
            int sw = cui__leaf(ui, sid, CUI_PX(24), CUI_PX(24));
            cui_node *sn = &ui->nodes[sw];
            sn->bg = k == 0 ? CUI_C(ui, FOREGROUND) : cui__tone_color(ui, rt_palette[k]);
            sn->radius = CUI_CORNERS(6);
            if (sel) { sn->border = 2; sn->border_color = CUI_C(ui, SURFACE_RAISED); }
            cui__mark_interactive(ui, sw, CUI_IF_FOCUSABLE);
            if (sr.hovered && !dis) cui__set_cursor(ui, CUI_CURSOR_HAND);
            if (sr.clicked && !dis) {
                rt_begin_edit(F, 3);
                if (rt_apply_tone(st, (uint8_t)k)) rt_commit(F);
                cui__popup_set(ui, cpid, false);
                ui->focus = F->body_id;
            }
        }
        cui__close(ui);
        cui__popup_end(ui);
    }
}

/* left, center, right and justified */
static void rt_tb_align_menu(rt_frame *F, bool dis) {
    cui_ctx *ui = F->ui;
    rt_state *st = F->st;
    int al = CUI_CLAMP((int)rt_cur_block(st)->align, 0, 3);
    cui_id apid = cui_make_id(ui, "al_pop") ^ 0xA119u;
    cui_popup *ap = cui__popup_get(ui, apid, false);
    bool open = ap && ap->open;
    if (dis && open) { cui__popup_set(ui, apid, false); open = false; }
    if (rt_tb_icon_btn(ui, "align", "", open || al != 0, dis, "Text alignment", NULL)) {
        cui__popup_set(ui, apid, !open);
    }
    cui_id atid = ui->last_id;
    cui__cv_glyph_on(ui, ui->last_node, CUI__CV_ALIGN_LEFT + al, 16, CUI_C(ui, FOREGROUND));
    if (cui__popup_begin(ui, apid, atid, CUI_PLACE_BOTTOM_START, 0, 4, 0, false)) {
        int row = cui__node_new(ui, 0);
        ui->nodes[row].dir = CUI_ROW; ui->nodes[row].gap = 2;
        cui__open(ui, row);
        static const char *const anames[4] = { "Align left", "Align center", "Align right", "Justify" };
        for (int k = 0; k < 4; k++) {
            char aid[16];
            snprintf(aid, sizeof aid, "al_%d", k);
            if (rt_tb_icon_btn(ui, aid, "", k == al, dis, anames[k], NULL) && !dis) {
                rt_begin_edit(F, 3); if (rt_set_block_align(st, (uint8_t)k)) rt_commit(F);
                cui__popup_set(ui, apid, false);
                ui->focus = F->body_id;
            }
            cui__cv_glyph_on(ui, ui->last_node, CUI__CV_ALIGN_LEFT + k, 16, CUI_C(ui, FOREGROUND));
        }
        cui__close(ui);
        cui__popup_end(ui);
    }
}

static void rt_build_toolbar(rt_frame *F) {
    cui_ctx *ui = F->ui;
    rt_state *st = F->st;
    bool src = st->source_mode;
    bool dis = F->ro || src;

    rt_mark cur_m = rt_mark_at_caret(st);

    int bar = cui__node_new(ui, 0);
    cui_node *bn = &ui->nodes[bar];
    bn->dir = CUI_ROW; bn->align = CUI_ALIGN_CENTER; bn->gap = 2;
    bn->flags |= CUI_NF_ROW_WRAP;
    bn->w = CUI_FILL;
    bn->pad[0] = bn->pad[2] = 6; bn->pad[1] = bn->pad[3] = 8;
    bn->bg = CUI_C(ui, SURFACE);
    cui__open(ui, bar);
    cui_push_id(ui, F->id_str);
    cui_push_id(ui, "#tb");

    /* 1. Block style dropdown */
    rt_tb_style_menu(F, dis);

    rt_tb_sep(ui);

    /* 2. Inline formatting: Bold, Italic, Underline, Strike, Inline Code */
    cur_m = rt_mark_at_caret(st);
    if (rt_tb_icon_btn(ui, "bold", CUI_ICON_BOLD, (cur_m.flags & RT_M_BOLD) != 0, dis, "Bold", rt_key_label(ui, CUI_MOD_PRIMARY, CUI_KEY_B))) {
        rt_begin_edit(F, 3); if (rt_toggle_flag(st, RT_M_BOLD)) rt_commit(F); ui->focus = F->body_id;
    }
    if (rt_tb_icon_btn(ui, "italic", CUI_ICON_ITALIC, (cur_m.flags & RT_M_ITALIC) != 0, dis, "Italic", rt_key_label(ui, CUI_MOD_PRIMARY, CUI_KEY_I))) {
        rt_begin_edit(F, 3); if (rt_toggle_flag(st, RT_M_ITALIC)) rt_commit(F); ui->focus = F->body_id;
    }
    if (rt_tb_icon_btn(ui, "under", CUI_ICON_UNDERLINE, (cur_m.flags & RT_M_UNDERLINE) != 0, dis, "Underline", rt_key_label(ui, CUI_MOD_PRIMARY, CUI_KEY_U))) {
        rt_begin_edit(F, 3); if (rt_toggle_flag(st, RT_M_UNDERLINE)) rt_commit(F); ui->focus = F->body_id;
    }
    {
        bool on = (cur_m.flags & RT_M_STRIKE) != 0;
        if (rt_tb_icon_btn(ui, "strike", "", on, dis, "Strikethrough", rt_key_label(ui, CUI_MOD_PRIMARY | CUI_MOD_SHIFT, CUI_KEY_X))) {
            rt_begin_edit(F, 3); if (rt_toggle_flag(st, RT_M_STRIKE)) rt_commit(F); ui->focus = F->body_id;
        }
        rt_strike_glyph_on(ui, ui->last_node, on ? cui__emphasis(ui) : CUI_C(ui, FOREGROUND));
    }
    if (rt_tb_icon_btn(ui, "code", CUI_ICON_CODE, (cur_m.flags & RT_M_CODE) != 0, dis, "Inline code", rt_key_label(ui, CUI_MOD_PRIMARY, CUI_KEY_E))) {
        rt_begin_edit(F, 3); if (rt_toggle_flag(st, RT_M_CODE)) rt_commit(F); ui->focus = F->body_id;
    }

    rt_tb_sep(ui);

    /* 3. Color swatch dropdown */
    rt_tb_color_menu(F, dis);

    /* 4. Link button (popover itself is built outside the toolbar so Ctrl+K works with no_toolbar) */
    {
        cur_m = rt_mark_at_caret(st);
        cui_popup *lp = cui__popup_get(ui, F->link_pid, false);
        bool open = lp && lp->open;
        if (rt_tb_icon_btn(ui, "link", CUI_ICON_LINK, open || cur_m.link >= 0, dis, "Insert link", rt_key_label(ui, CUI_MOD_PRIMARY, CUI_KEY_K))) {
            if (open) cui__popup_set(ui, F->link_pid, false);
            else rt_open_link_popover(F);
        }
        F->link_anchor_id = ui->last_id;
    }

    rt_tb_sep(ui);

    /* 5. Lists & HR */
    if (rt_tb_icon_btn(ui, "ul", CUI_ICON_LIST, rt_cur_block(st)->kind == RT_BK_UL, dis, "Bulleted list", NULL)) {
        rt_begin_edit(F, 3); if (rt_set_block_kind(st, RT_BK_UL)) rt_commit(F); ui->focus = F->body_id;
    }
    if (rt_tb_icon_btn(ui, "ol", CUI_ICON_HASH, rt_cur_block(st)->kind == RT_BK_OL, dis, "Numbered list", NULL)) {
        rt_begin_edit(F, 3); if (rt_set_block_kind(st, RT_BK_OL)) rt_commit(F); ui->focus = F->body_id;
    }
    if (rt_tb_icon_btn(ui, "hr", CUI_ICON_MINUS, false, dis, "Horizontal rule", NULL)) {
        rt_begin_edit(F, 3); rt_insert_hr(ui, st); rt_commit(F); ui->focus = F->body_id;
    }

    /* 6. Alignment dropdown */
    rt_tb_align_menu(F, dis);

    rt_tb_sep(ui);

    /* 7. Undo / Redo */
    bool can_undo = !dis && st->ed.undo_pos > 0;
    bool can_redo = !dis && st->ed.undo_pos + 1 < st->ed.undo_count;
    if (rt_tb_icon_btn(ui, "undo", CUI_ICON_UNDO_2, false, !can_undo, "Undo", rt_key_label(ui, CUI_MOD_PRIMARY, CUI_KEY_Z))) {
        if (rt_undo_step(ui, st, F->html, F->cap, false, &F->res->refused)) { F->res->changed = true; F->mutated = true; F->reveal = true; }
        ui->focus = F->body_id;
    }
#if defined(__APPLE__)
    const char *redo_tip = rt_key_label(ui, CUI_MOD_PRIMARY | CUI_MOD_SHIFT, CUI_KEY_Z);
#else
    const char *redo_tip = rt_key_label(ui, CUI_MOD_PRIMARY, CUI_KEY_Y);
#endif
    if (rt_tb_icon_btn(ui, "redo", CUI_ICON_REDO_2, false, !can_redo, "Redo", redo_tip)) {
        if (rt_undo_step(ui, st, F->html, F->cap, true, &F->res->refused)) { F->res->changed = true; F->mutated = true; F->reveal = true; }
        ui->focus = F->body_id;
    }

    /* 8. HTML Source toggle */
    if (!F->o->no_source_toggle) {
        cui_spacer(ui);
        cui_button_opts so;
        memset(&so, 0, sizeof so);
        so.variant = src ? CUI_BUTTON_SECONDARY : CUI_BUTTON_GHOST;
        so.size = CUI_SIZE_SM;
        so.icon = src ? CUI_ICON_EYE : CUI_ICON_CODE;
        so.tooltip = src ? "Switch to visual editor" : "Edit HTML source";
        if (cui_button_ex(ui, src ? "Visual" : "HTML", &so)) {
            st->source_mode = !st->source_mode;
            st->drag_unit = 0;
            if (!st->source_mode) {
                int n = (int)strlen(F->html);
                if (n != st->html_len || rt_hash_bytes(F->html, n) != st->html_hash) {
                    rt_clear_undo(ui, st);
                    st->doc_gen++;
                }
                rt_reload(ui, st, F->html, n);
                F->mutated = true;
                ui->focus = F->body_id;
            }
        }
        ui->nodes[ui->last_node].h = CUI_PX(28);
    }

    cui_pop_id(ui);
    cui_pop_id(ui);
    cui__close(ui);
    int div = cui__leaf(ui, 0, CUI_FILL, CUI_PX(1));
    ui->nodes[div].bg = CUI_C(ui, BORDER);
}

/* ---- Pointer & Keyboard input ---- */

static void rt_handle_pointer(rt_frame *F) {
    cui_ctx *ui = F->ui;
    rt_state *st = F->st;
    cui_interact lr = cui__interact(ui, F->body_id, CUI_IF_FOCUSABLE | CUI_IF_DRAG);
    F->lr = lr;

    F->over_vbar = F->known && F->max_sy > 0.5 && ui->mx >= F->br.x + F->br.w - RT_BAR_W && ui->mx <= F->br.x + F->br.w;
    bool prim = (ui->mods & CUI_MOD_PRIMARY) != 0;

    if (lr.hovered && !F->over_vbar) {
        int16_t hlink = -1;
        rt_hit_doc(ui, st, ui->mx - F->br.x, ui->my - F->br.y + (float)st->sy, &hlink);
        if (hlink >= 0 && (prim || F->ro)) {
            cui__set_cursor(ui, CUI_CURSOR_HAND);
            cui__tooltip_passive(ui, F->body_id, st->doc.links[hlink]);
        } else {
            cui__set_cursor(ui, CUI_CURSOR_TEXT);
        }
    }

    if (ui->scroll_target == F->scroll_id && ui->scroll_dy != 0) {
        st->sy = CUI_CLAMP(st->sy - (double)ui->scroll_dy * 42.0, 0.0, F->max_sy);
        st->last_activity = ui->time;
        ui->scroll_dy = 0;
    }

    bool press_edge = lr.hovered && ui->mpressed[CUI_MOUSE_LEFT];
    if (press_edge && F->over_vbar && F->max_sy > 0.5) {
        float track_h = CUI_MAX(1.0f, F->br.h - 8.0f);
        float thumb_h = CUI_CLAMP(track_h * (F->br.h / (float)(F->br.h + F->max_sy)), 28.0f, track_h);
        float ty = F->br.y + 4.0f + (float)(st->sy / F->max_sy) * (track_h - thumb_h);
        st->bar_drag = true;
        st->bar_grab = (ui->my >= ty && ui->my <= ty + thumb_h) ? ui->my - ty : thumb_h * 0.5f;
        st->last_activity = ui->time;
    }
    if (st->bar_drag) {
        if (!ui->mdown[0]) { st->bar_drag = false; }
        else if (F->max_sy > 0.5) {
            float track_h = CUI_MAX(1.0f, F->br.h - 8.0f);
            float thumb_h = CUI_CLAMP(track_h * (F->br.h / (float)(F->br.h + F->max_sy)), 28.0f, track_h);
            float t = cui__clampf((ui->my - F->br.y - 4.0f - st->bar_grab) / CUI_MAX(1.0f, track_h - thumb_h), 0.0f, 1.0f);
            st->sy = (double)t * F->max_sy;
            st->last_activity = ui->time;
        }
        return;
    }

    if (press_edge && F->known) {
        ui->focus = F->body_id;
        ui->caret_time = ui->time;
        int16_t hlink = -1;
        rt_pos hit = rt_hit_doc(ui, st, ui->mx - F->br.x, ui->my - F->br.y + (float)st->sy, &hlink);
        if (hlink >= 0 && (prim || F->ro)) {
            F->res->clicked_link = cui__frame_strdup(ui, st->doc.links[hlink], -1);
            return;
        }
        bool shift = (ui->mods & CUI_MOD_SHIFT) != 0;
        int clicks = ui->click_count;
        if (clicks >= 3) {
            st->drag_unit = 3;
            st->drag_a.blk = hit.blk; st->drag_a.off = 0;
            st->drag_b.blk = hit.blk; st->drag_b.off = st->doc.blocks[hit.blk].len;
            st->anchor = st->drag_a; st->caret = st->drag_b;
        } else if (clicks == 2) {
            int wa, wb;
            rt_word_bounds(&st->doc.blocks[hit.blk], hit.off, &wa, &wb);
            st->drag_unit = 2;
            st->drag_a.blk = hit.blk; st->drag_a.off = wa;
            st->drag_b.blk = hit.blk; st->drag_b.off = wb;
            st->anchor = st->drag_a; st->caret = st->drag_b;
        } else {
            st->drag_unit = 1;
            st->caret = hit;
            if (!shift) st->anchor = hit;
            st->drag_a = st->anchor; st->drag_b = st->caret;
        }
        st->drag_gen = st->doc_gen;
        st->has_active_mark = false;
        st->has_pref_x = false;
    }
    if (st->drag_unit > 0) {
        if (!ui->mdown[0] || st->drag_gen != st->doc_gen) {
            st->drag_unit = 0;
        } else if (F->known && !press_edge) {
            rt_pos hit = rt_hit_doc(ui, st, ui->mx - F->br.x, ui->my - F->br.y + (float)st->sy, NULL);
            rt_pos da = rt_pos_clamp(&st->doc, st->drag_a);
            rt_pos db = rt_pos_clamp(&st->doc, st->drag_b);
            if (st->drag_unit == 1) {
                st->caret = hit;
            } else if (st->drag_unit == 2) {
                int wa, wb;
                rt_word_bounds(&st->doc.blocks[hit.blk], hit.off, &wa, &wb);
                rt_pos p0 = { hit.blk, wa }, p1 = { hit.blk, wb };
                if (rt_pos_cmp(p0, da) < 0) { st->anchor = db; st->caret = p0; }
                else { st->anchor = da; st->caret = p1; }
            } else if (st->drag_unit == 3) {
                rt_pos p0 = { hit.blk, 0 }, p1 = { hit.blk, st->doc.blocks[hit.blk].len };
                if (hit.blk < da.blk) { st->anchor = db; st->caret = p0; }
                else { st->anchor = da; st->caret = p1; }
            }
            if (ui->my < F->br.y) { st->sy = CUI_MAX(0.0, st->sy - 10.0); ui->animating = true; }
            else if (ui->my > F->br.y + F->br.h) { st->sy = CUI_MIN(F->max_sy, st->sy + 10.0); ui->animating = true; }
        }
    }
}

static void rt_move_pos(rt_frame *F, rt_pos to, bool extend) {
    F->st->caret = rt_pos_clamp(&F->st->doc, to);
    if (!extend) F->st->anchor = F->st->caret;
    F->st->has_active_mark = false;
    F->reveal = true;
}

/* Home and End: the ends of the visual line, or of the document */
static void rt_move_line_edge(rt_frame *F, bool doc, bool end, bool extend) {
    const rt_state *st = F->st;
    const rt_doc *d = &st->doc;
    rt_pos to = { 0, 0 };
    if (doc) {
        if (end) { to.blk = d->count - 1; to.off = d->blocks[to.blk].len; }
    } else {
        int loc = 0;
        to.blk = rt_block_for_line(d, rt_line_for_pos(d, st->caret), &loc);
        const rt_vline *ln = &d->blocks[to.blk].lines[loc];
        to.off = end ? ln->byte_end : ln->byte_start;
    }
    rt_move_pos(F, to, extend);
}

static void rt_handle_keys(rt_frame *F) {
    cui_ctx *ui = F->ui;
    rt_state *st = F->st;
    ui->edit = &st->ed;
    if (cui__keys_covered(ui)) return;

    int mods = ui->mods;
    bool shift = (mods & CUI_MOD_SHIFT) != 0;
    bool prim = (mods & CUI_MOD_PRIMARY) != 0;
#if defined(__APPLE__)
    bool word_mod = (mods & CUI_MOD_ALT) != 0, line_mod = (mods & CUI_MOD_SUPER) != 0;
#else
    bool word_mod = (mods & CUI_MOD_CTRL) != 0, line_mod = false;
#endif
    rt_pos before_c = st->caret, before_a = st->anchor;
    bool moved_v = false;
    for (int k = CUI_KEY_NONE + 1; k < CUI_KEY_COUNT; k++)
        if (ui->kpressed[k] && k != CUI_KEY_TAB && k != CUI_KEY_ESCAPE) st->tab_free = false;
    if (ui->text_in_len > 0) st->tab_free = false;

    /* Selection & Navigation */
    if (prim && cui_key_pressed(ui, CUI_KEY_A)) {
        st->anchor.blk = 0; st->anchor.off = 0;
        st->caret.blk = st->doc.count - 1;
        st->caret.off = st->doc.blocks[st->caret.blk].len;
        st->has_active_mark = false;
    }

    for (int rep = line_mod ? 0 : ui->kpressed[CUI_KEY_LEFT]; rep > 0; rep--) {
        if (!shift && rt_pos_cmp(st->caret, st->anchor) != 0) {
            rt_pos lo, hi; rt_sel_norm(st->caret, st->anchor, &lo, &hi);
            rt_move_pos(F, lo, false);
        } else if (st->caret.off > 0) {
            const rt_block *B = &st->doc.blocks[st->caret.blk];
            rt_pos to = st->caret;
            to.off = word_mod ? cui__edit_word_left(B->text, to.off) : cui__char_prev(B->text, to.off);
            rt_move_pos(F, to, shift);
        } else if (st->caret.blk > 0) {
            rt_pos to = { st->caret.blk - 1, st->doc.blocks[st->caret.blk - 1].len };
            rt_move_pos(F, to, shift);
        }
    }
    for (int rep = line_mod ? 0 : ui->kpressed[CUI_KEY_RIGHT]; rep > 0; rep--) {
        const rt_block *B = &st->doc.blocks[st->caret.blk];
        if (!shift && rt_pos_cmp(st->caret, st->anchor) != 0) {
            rt_pos lo, hi; rt_sel_norm(st->caret, st->anchor, &lo, &hi);
            rt_move_pos(F, hi, false);
        } else if (st->caret.off < B->len) {
            rt_pos to = st->caret;
            to.off = word_mod ? cui__edit_word_right(B->text, B->len, to.off) : cui__char_next(B->text, B->len, to.off);
            rt_move_pos(F, to, shift);
        } else if (st->caret.blk + 1 < st->doc.count) {
            rt_pos to = { st->caret.blk + 1, 0 };
            rt_move_pos(F, to, shift);
        }
    }

    int vdelta = (int)ui->kpressed[CUI_KEY_DOWN] - (int)ui->kpressed[CUI_KEY_UP];
    if (line_mod && vdelta != 0) { rt_move_line_edge(F, true, vdelta > 0, shift); vdelta = 0; }
    int pdelta = (int)ui->kpressed[CUI_KEY_PAGE_DOWN] - (int)ui->kpressed[CUI_KEY_PAGE_UP];
    if (pdelta != 0) {
        int step = CUI_MAX(1, (int)(F->view_h / CUI_MAX(14.0f, st->lay.fonts.body_size * 1.55f)));
        vdelta += pdelta * step;
    }
    if (vdelta != 0 && st->lay.total_lines > 0) {
        moved_v = true;
        int li = rt_line_for_pos(&st->doc, st->caret);
        if (!st->has_pref_x) {
            st->pref_x = rt_x_in_line(ui, st, li, st->caret.off);
            st->has_pref_x = true;
        }
        int nli = CUI_CLAMP(li + vdelta, 0, st->lay.total_lines - 1);
        int nloc = 0;
        rt_pos to;
        to.blk = rt_block_for_line(&st->doc, nli, &nloc);
        to.off = rt_hit_in_line(ui, st, nli, st->pref_x);
        rt_move_pos(F, to, shift);
    }

    if (cui_key_pressed(ui, CUI_KEY_HOME)) rt_move_line_edge(F, prim, false, shift);
    if (cui_key_pressed(ui, CUI_KEY_END)) rt_move_line_edge(F, prim, true, shift);
    if (line_mod && cui_key_pressed(ui, CUI_KEY_LEFT)) rt_move_line_edge(F, false, false, shift);
    if (line_mod && cui_key_pressed(ui, CUI_KEY_RIGHT)) rt_move_line_edge(F, false, true, shift);

    /* Clipboard: Copy / Cut (exclude Shift so Ctrl+Shift+X dispatches to Strikethrough) */
    if (prim && !shift && (cui_key_pressed(ui, CUI_KEY_C) || (cui_key_pressed(ui, CUI_KEY_X) && !F->ro))) {
        rt_pos lo, hi; rt_sel_norm(st->caret, st->anchor, &lo, &hi);
        if (rt_pos_cmp(lo, hi) != 0) {
            char *plain = rt_extract_plain(ui, &st->doc, lo, hi, false);
            char *rhtml = rt_serialize_range_html(ui, &st->doc, lo, hi);
            cui__free(ui, st->clip_plain); st->clip_plain = plain;
            cui__free(ui, st->clip_html); st->clip_html = rhtml;
            if (ui->platform.set_clipboard) ui->platform.set_clipboard(ui->platform.user, plain);
            if (cui_key_pressed(ui, CUI_KEY_X) && !F->ro) {
                rt_begin_edit(F, 3);
                rt_delete_selection(ui, st);
                rt_commit(F);
            }
        }
    }

    if (!F->ro) {
        if (prim && cui_key_pressed(ui, CUI_KEY_Z)) {
            if (rt_undo_step(ui, st, F->html, F->cap, shift, &F->res->refused)) { F->res->changed = true; F->mutated = true; F->reveal = true; }
        } else if (prim && !shift && cui_key_pressed(ui, CUI_KEY_Y)) {
            if (rt_undo_step(ui, st, F->html, F->cap, true, &F->res->refused)) { F->res->changed = true; F->mutated = true; F->reveal = true; }
        }

        if (prim && !shift && cui_key_pressed(ui, CUI_KEY_B)) { rt_begin_edit(F, 3); if (rt_toggle_flag(st, RT_M_BOLD)) rt_commit(F); }
        if (prim && !shift && cui_key_pressed(ui, CUI_KEY_I)) { rt_begin_edit(F, 3); if (rt_toggle_flag(st, RT_M_ITALIC)) rt_commit(F); }
        if (prim && !shift && cui_key_pressed(ui, CUI_KEY_U)) { rt_begin_edit(F, 3); if (rt_toggle_flag(st, RT_M_UNDERLINE)) rt_commit(F); }
        if (prim && shift && cui_key_pressed(ui, CUI_KEY_X)) { rt_begin_edit(F, 3); if (rt_toggle_flag(st, RT_M_STRIKE)) rt_commit(F); }
        if (prim && !shift && cui_key_pressed(ui, CUI_KEY_E)) { rt_begin_edit(F, 3); if (rt_toggle_flag(st, RT_M_CODE)) rt_commit(F); }
        if (prim && !shift && cui_key_pressed(ui, CUI_KEY_K)) { F->open_link_req = true; }

        if (prim && cui_key_pressed(ui, CUI_KEY_V) && ui->platform.get_clipboard) {
            const char *clip = ui->platform.get_clipboard(ui->platform.user);
            if (clip && clip[0] && !rt_paste_fits(F, clip)) F->res->refused = true;
            else if (clip && clip[0]) {
                rt_begin_edit(F, 3);
                if (!shift && st->clip_plain && st->clip_html && strcmp(clip, st->clip_plain) == 0) {
                    rt_insert_html_fragment(ui, st, st->clip_html);
                } else {
                    if (st->clip_plain && strcmp(clip, st->clip_plain) != 0) rt_clear_clip(ui, st);
                    rt_insert_text(ui, st, clip, (int)strlen(clip));
                }
                rt_commit(F);
            }
        }

        for (int rep = ui->kpressed[CUI_KEY_BACKSPACE]; rep > 0; rep--) {
            rt_begin_edit(F, 2);
            if (rt_do_backspace(ui, st, word_mod)) rt_commit(F);
        }
        for (int rep = ui->kpressed[CUI_KEY_DELETE]; rep > 0; rep--) {
            rt_begin_edit(F, 2);
            if (rt_do_delete_fwd(ui, st, word_mod)) rt_commit(F);
        }
        for (int rep = ui->kpressed[CUI_KEY_ENTER]; rep > 0 && !prim; rep--) {
            rt_begin_edit(F, 3);
            rt_do_enter(ui, st, shift);
            rt_commit(F);
        }
        if (cui_key_pressed(ui, CUI_KEY_TAB) && !shift && !st->tab_free && st->doc.blocks[st->caret.blk].kind == RT_BK_CODE) {
            rt_begin_edit(F, 1);
            rt_insert_text(ui, st, "    ", 4);
            rt_commit(F);
        }
        if (ui->text_in_len > 0 && !(prim && !(mods & CUI_MOD_ALT))) {
            rt_begin_edit(F, 1);
            rt_insert_text(ui, st, ui->text_in, ui->text_in_len);
            rt_commit(F);
        }
    }

    if (cui_key_pressed(ui, CUI_KEY_ESCAPE)) {
        if (rt_pos_cmp(st->caret, st->anchor) != 0) st->anchor = st->caret;
        else st->tab_free = true;
    }

    if (rt_pos_cmp(st->caret, before_c) != 0 || rt_pos_cmp(st->anchor, before_a) != 0 || F->mutated) {
        ui->caret_time = ui->time;
        if (!moved_v) st->has_pref_x = false;
    }
    if (!F->ro && !st->tab_free && st->doc.blocks[st->caret.blk].kind == RT_BK_CODE) ui->tab_owner = F->body_id;
}

static void rt_ensure_stats(rt_doc *d) {
    if (d->stats_valid) return;
    int tw = 0, tc = 0;
    for (int bi = 0; bi < d->count; bi++) {
        rt_block *B = &d->blocks[bi];
        if (B->stats_dirty) {
            int w = 0, c = 0;
            bool in_w = false;
            for (int i = 0; i < B->len; i++) {
                unsigned char ch = (unsigned char)B->text[i];
                if ((ch & 0xC0) != 0x80) c++;
                if (rt_ws(ch)) in_w = false;
                else if (!in_w) { in_w = true; w++; }
            }
            B->words = w;
            B->chars = c;
            B->stats_dirty = false;
        }
        tw += B->words;
        tc += B->chars;
    }
    d->word_count = tw;
    d->char_count = tc;
    d->stats_valid = true;
}

/* ------------------------------------------------------------------------ */
/* Building the frame                                                       */
/* ------------------------------------------------------------------------ */

/* the app may have changed the buffer since the last frame: then it is a new document */
static void rt_sync_buffer(rt_frame *F, int cur_len) {
    cui_ctx *ui = F->ui;
    rt_state *st = F->st;
    uint64_t cur_hash = rt_hash_bytes(F->html, cur_len);
    if (!st->synced || cur_len != st->html_len || cur_hash != st->html_hash) {
        if (st->synced) {
            rt_clear_undo(ui, st);
            rt_clear_clip(ui, st);
            st->doc_gen++;
            cui_popup *lp = cui__popup_get(ui, F->link_pid, false);
            if (lp && lp->open) { cui__popup_set(ui, F->link_pid, false); st->link_focus = false; }
            if (st->src_dirty) { st->src_epoch++; st->src_dirty = false; }
        }
        rt_reload(ui, st, F->html, cur_len);
        st->synced = true;
    }
}

/* the HTML source view: the code editor on the same buffer */
static void rt_build_source(rt_frame *F) {
    cui_ctx *ui = F->ui;
    rt_state *st = F->st;
    char src_id[32];
    snprintf(src_id, sizeof src_id, "html_src_%u", st->src_epoch);
    cui_push_id(ui, F->id_str);
    cui_code_editor_opts co;
    memset(&co, 0, sizeof co);
    co.lang = "html";
    co.height = -1;
    co.read_only = F->ro;
    co.autofocus = st->src_autofocus;
    st->src_autofocus = false;
    co.placeholder = F->o->placeholder ? F->o->placeholder : "<p>Enter HTML...</p>";
    cui_code_editor_result cr = cui_code_editor_ex(ui, src_id, F->html, F->cap, &co);
    cui_pop_id(ui);
    F->res->changed = cr.changed;
    F->res->refused = cr.refused;
    F->res->focused = cr.focused;
    if (cr.changed) {
        int n = (int)strlen(F->html);
        st->src_dirty = true;
        rt_clear_undo(ui, st);
        rt_clear_clip(ui, st);
        st->doc_gen++;
        rt_reload(ui, st, F->html, n);
    }
}

/* after input: scroll to the caret when an edit or a key moved it, and tell the IME where it is */
static void rt_reveal_caret(rt_frame *F) {
    cui_ctx *ui = F->ui;
    rt_state *st = F->st;
    /* reveal caret in scroll viewport */
    if (F->reveal && st->lay.total_lines > 0) {
        int cl = rt_line_for_pos(&st->doc, st->caret), cloc = 0;
        int cbi = rt_block_for_line(&st->doc, cl, &cloc);
        const rt_block *cB = &st->doc.blocks[cbi];
        const rt_vline *ln = &cB->lines[cloc];
        double ly = (double)cB->y0 + (double)ln->rel_y;
        if (ly < st->sy + 12.0) st->sy = CUI_MAX(0.0, ly - 12.0);
        else if (ly + (double)ln->h > st->sy + (double)F->view_h - 12.0)
            st->sy = ly + (double)ln->h - (double)F->view_h + 12.0;
    }
    st->sy = CUI_CLAMP(st->sy, 0.0, F->max_sy);

    /* IME position */
    if (F->focused && ui->platform.set_text_input_rect && st->lay.total_lines > 0) {
        int cl = rt_line_for_pos(&st->doc, st->caret), cloc = 0;
        int cbi = rt_block_for_line(&st->doc, cl, &cloc);
        const rt_block *cB = &st->doc.blocks[cbi];
        const rt_vline *ln = &cB->lines[cloc];
        float cx = F->br.x + rt_x_in_line(ui, st, cl, st->caret.off);
        cui_rect cr = { cx, F->br.y + cB->y0 + ln->rel_y - (float)st->sy, 1.5f, ln->h };
        ui->platform.set_text_input_rect(ui->platform.user, cr);
    }
}

/* Copy the blocks in view into frame memory: the paint callback runs at the end of the frame, when the
 * app may have changed the document again. */
static void rt_snapshot_visible(const rt_frame *F, rt_paint_data *pd) {
    cui_ctx *ui = F->ui;
    const rt_state *st = F->st;
    /* binary search first visible block, scan until past bottom margin */
    double vis_top = st->sy - 8.0;
    double vis_bot = st->sy + (double)F->view_h + 64.0;
    int lo = 0, hi = st->doc.count;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if ((double)st->doc.blocks[mid].y1 < vis_top) lo = mid + 1; else hi = mid;
    }
    int vis_first = lo;
    int vis_last = vis_first;
    while (vis_last < st->doc.count && (double)st->doc.blocks[vis_last].y0 <= vis_bot) vis_last++;
    if (vis_first == vis_last && st->doc.count > 0) {
        vis_first = CUI_CLAMP(vis_first, 0, st->doc.count - 1);
        vis_last = vis_first + 1;
    }
    int vis_count = vis_last - vis_first;
    pd->vis_count = vis_count;
    pd->vis = cui__frame_alloc(ui, (size_t)CUI_MAX(1, vis_count) * sizeof(rt_paint_blk));
    for (int vi = 0; vi < vis_count; vi++) {
        int bi = vis_first + vi;
        const rt_block *B = &st->doc.blocks[bi];
        rt_paint_blk *pb = &pd->vis[vi];
        pb->blk_idx = bi;
        pb->kind = B->kind;
        pb->align = B->align;
        pb->rtl = B->rtl;
        pb->ol_num = B->ol_num;
        pb->y0 = B->y0;
        pb->y1 = B->y1;
        pb->x_left = B->x_left;
        pb->content_w = B->content_w;
        pb->len = B->len;
        pb->text = B->len > 0 ? cui__frame_strdup(ui, B->text, B->len) : "";
        pb->line_count = B->line_count;
        if (B->line_count > 0) {
            rt_vline *lc = cui__frame_alloc(ui, (size_t)B->line_count * sizeof(rt_vline));
            memcpy(lc, B->lines, (size_t)B->line_count * sizeof(rt_vline));
            pb->lines = lc;
        } else pb->lines = NULL;
        pb->seg_count = B->seg_count;
        if (B->seg_count > 0) {
            rt_vseg *sc = cui__frame_alloc(ui, (size_t)B->seg_count * sizeof(rt_vseg));
            memcpy(sc, B->segs, (size_t)B->seg_count * sizeof(rt_vseg));
            pb->segs = sc;
        } else pb->segs = NULL;
    }
}

static void rt_body_colors(cui_ctx *ui, rt_paint_data *pd) {
    bool dark = ui->mode == CUI_THEME_DARK;
    cui_color fg = CUI_C(ui, FOREGROUND);
    cui_color acc = ui->accent == CUI_ACCENT_NEUTRAL ? cui_oklch(0.6f, 0.13f, 250, 1) : CUI_C(ui, ACCENT);
    pd->fg = fg;
    pd->fg2 = CUI_C(ui, TEXT_SECONDARY);
    pd->link_c = cui_mix(CUI_C(ui, ACCENT_STRONG), fg, ui->accent == CUI_ACCENT_NEUTRAL ? 1.0f : 0.0f);
    pd->code_bg = CUI_C(ui, ACTIVE);
    pd->code_block_bg = dark ? cui_mix(CUI_C(ui, SURFACE), CUI_C(ui, BACKGROUND), 0.45f) : CUI_C(ui, SURFACE_MUTED);
    pd->quote_rail = cui_mix(CUI_C(ui, BORDER), CUI_C(ui, BORDER_STRONG), 0.55f);
    pd->rule_c = CUI_C(ui, BORDER);
    pd->sel_c = cui_alpha(acc, pd->focused ? (dark ? 0.30f : 0.24f) : (dark ? 0.14f : 0.10f));
    pd->caret_c = ui->accent == CUI_ACCENT_NEUTRAL ? fg : CUI_C(ui, ACCENT);
    pd->muted_c = CUI_C(ui, TEXT_MUTED);
    pd->bar_c = ui->accent == CUI_ACCENT_NEUTRAL ? fg : CUI_C(ui, ACCENT);
    pd->border_c = CUI_C(ui, BORDER);
}

/* the visual view: lay out what input changed, then one node that paints the blocks in view */
static void rt_build_body(rt_frame *F) {
    cui_ctx *ui = F->ui;
    rt_state *st = F->st;
    /* reconcile only dirty blocks after input/toolbar mutations or mode switch */
    if (F->mutated || !st->lay.valid) {
        if (!F->known) ui->animating = true;
        rt_ensure_layout(ui, st, &F->fonts, F->inner_w, !F->ro);
        F->max_sy = CUI_MAX(0.0, (double)st->lay.total_h - (double)F->view_h);
    }
    rt_reveal_caret(F);
    if (F->focused) cui__wakeup_after(ui, 0.53f);

    /* build body node + snapshot ONLY the visible blocks into frame memory */
    int body = cui__node_new(ui, F->body_id);
    cui_node *bdn = &ui->nodes[body];
    bdn->w = CUI_FILL; bdn->h = CUI_FILL;
    cui__mark_interactive(ui, body, CUI_IF_FOCUSABLE | CUI_IF_DRAG);

    rt_paint_data *pd = CUI_PAINT_DATA(ui, rt_paint_data);
    memset(pd, 0, sizeof *pd);
    pd->body_id = F->body_id;
    pd->scroll_id = F->scroll_id;
    pd->fonts = st->lay.fonts;
    pd->content_w = st->lay.inner_w;
    pd->unshaped = st->lay.unshaped;

    rt_snapshot_visible(F, pd);
    pd->focused = F->focused;
    pd->ro = F->ro;
    pd->empty = st->doc.count == 1 && st->doc.blocks[0].kind == RT_BK_P && st->doc.blocks[0].len == 0;
    pd->placeholder = F->o->placeholder;
    pd->caret = st->caret;
    pd->anchor = st->anchor;
    pd->caret_blk = -1;
    pd->caret_loc = -1;
    if (F->focused && !F->ro && rt_pos_cmp(st->caret, st->anchor) == 0 && st->lay.total_lines > 0) {
        int cl = rt_line_for_pos(&st->doc, st->caret);
        pd->caret_blk = rt_block_for_line(&st->doc, cl, &pd->caret_loc);
    }
    pd->sy = st->sy;
    pd->max_sy = F->max_sy;
    pd->view_h = F->view_h;
    pd->caret_phase = ui->time - ui->caret_time;

    rt_body_colors(ui, pd);

    bool recent = st->last_activity > 0 && ui->time - st->last_activity < 0.9;
    bool vb = F->over_vbar && (F->lr.hovered || st->bar_drag);
    bool show_bar = recent || vb || st->bar_drag || (F->lr.hovered && F->max_sy > 0.5);
    if (recent) cui__wakeup_after(ui, (float)(0.9 - (ui->time - st->last_activity)) + 0.01f);
    cui__tween(ui, &st->bar_t, show_bar ? 1.0f : 0.0f, show_bar ? 0.12f : 0.3f);
    pd->bar_t = st->bar_t;
    pd->bar_big = vb || st->bar_drag;

    bdn->paint = rt_paint_body;
    bdn->paint_data = pd;

    F->res->focused = (ui->focus == F->body_id);
}

/* ------------------------------------------------------------------------ */
/* Public entry point                                                       */
/* ------------------------------------------------------------------------ */

cui_rich_editor_result cui_rich_editor_ex(cui_ctx *ui, const char *id_str, char *html, size_t cap, const cui_rich_editor_opts *o) {
    cui_rich_editor_opts d;
    memset(&d, 0, sizeof d);
    if (!o) o = &d;
    cui_rich_editor_result res;
    memset(&res, 0, sizeof res);
    static char empty_buf[1];
    if (!html || cap == 0) { html = empty_buf; cap = 1; empty_buf[0] = 0; }
    const char *nul = memchr(html, 0, cap);
    int cur_len = 0;
    if (!nul) { html[cap - 1] = 0; cur_len = (int)(cap - 1); }
    else cur_len = (int)(nul - html);
    if (!id_str) id_str = "rich_editor";

    rt_frame F;
    memset(&F, 0, sizeof F);
    F.ui = ui; F.id_str = id_str; F.html = html; F.cap = cap; F.o = o; F.res = &res;
    F.id = cui_make_id(ui, id_str);
    F.body_id = F.id ^ 0x521B0D1u;
    F.scroll_id = F.id ^ 0x5215C01u;
    F.link_pid = F.id ^ 0x521114Bu;
    F.ro = o->read_only;

    int focus_start = ui->focus_count;
    rt_state *st = cui_state(ui, F.id ^ RT_SALT, sizeof *st);
    F.st = st;
    if (!st->init) {
        st->init = true;
        cui_state_on_free(ui, F.id ^ RT_SALT, rt_state_free);
        st->source_mode = o->show_source;
        if (o->autofocus) {
            if (st->source_mode) st->src_autofocus = true;
            else ui->focus = F.body_id;
        }
    }
    if (o->no_source_toggle && !o->show_source && st->source_mode) {
        st->source_mode = false;
    }

    rt_sync_buffer(&F, cur_len);

    F.fonts.reg = o->font_regular > 0 ? o->font_regular : CUI_FONT_BODY;
    F.fonts.bold = o->font_bold > 0 ? o->font_bold : CUI_FONT_MEDIUM;
    F.fonts.italic = o->font_italic;
    F.fonts.bold_italic = o->font_bold_italic;
    F.fonts.mono = o->font_mono > 0 ? o->font_mono : CUI_FONT_MONO;
    F.fonts.body_size = cui__fs(ui, o->size > 0 ? o->size : 14.0f);

    float h_opt = o->height > 0 ? o->height : 360.0f;
    F.br = cui__prev_rect(ui, F.body_id);
    F.known = cui__has_prev_rect(ui, F.body_id) && F.br.w > 0;
    if (!F.known) {
        F.br.w = 560; F.br.h = CUI_MAX(120.0f, h_opt - 44.0f);
        if (!st->source_mode) ui->animating = true;
    }
    F.view_h = CUI_MAX(40.0f, F.br.h);
    F.inner_w = F.br.w - 2 * RT_PAD_X - RT_BAR_W;

    /* ensure cached layout before input (O(1) on idle frames) */
    if (!st->source_mode) {
        rt_ensure_layout(ui, st, &F.fonts, F.inner_w, !F.ro);
        F.max_sy = CUI_MAX(0.0, (double)st->lay.total_h - (double)F.view_h);
        st->sy = CUI_CLAMP(st->sy, 0.0, F.max_sy);

        rt_handle_pointer(&F);
        F.focused = ui->focus == F.body_id;
        if (F.focused) rt_handle_keys(&F);
        else st->tab_free = false;
    }

    /* build outer container */
    int outer = cui__node_new(ui, F.id);
    cui_node *on = &ui->nodes[outer];
    on->dir = CUI_COLUMN;
    on->w = o->width.kind ? o->width : CUI_FILL;
    on->h = o->height < 0 ? CUI_FILL : CUI_PX(h_opt);
    on->min_h = 120;
    on->radius = CUI_CORNERS(ui->theme.radius_control);
    on->bg = CUI_C(ui, SURFACE_RAISED);
    on->border = 1;
    cui__tween(ui, &st->focus_t, (ui->focus == F.body_id) ? 1.0f : 0.0f, CUI__T_FOCUS);
    on->border_color = cui_mix(CUI_C(ui, BORDER), cui__edge_on(ui), st->focus_t * 0.7f);
    on->flags |= CUI_NF_CLIP;
    cui__open(ui, outer);

    if (!o->no_toolbar) rt_build_toolbar(&F);
    rt_build_link_popover(&F);

    if (st->source_mode) {
        rt_build_source(&F);
    } else {
        rt_build_body(&F);
    }

    if (!res.focused && ui->focus != 0) {
        for (int k = focus_start; k < ui->focus_count; k++) {
            if (ui->focus_order[k].id == ui->focus) { res.focused = true; break; }
        }
    }

    if (F.focused) cui__focus_ring(ui, outer, ui->focus_visible ? 1.0f : 0.0f);
    cui__close(ui);
    ui->last_id = F.id;

    res.source_mode = st->source_mode;
    res.has_unsupported = st->doc.has_unsupported;
    res.block_count = st->doc.count;
    rt_ensure_stats(&st->doc);
    res.word_count = st->doc.word_count;
    res.char_count = st->doc.char_count;
    res.html_length = st->html_len;
    return res;
}
