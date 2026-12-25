/* Rich text (WYSIWYG HTML) editor: structured block + inline-span document
 * backed by an HTML buffer, with tolerant HTML parsing & clean serialization,
 * editable mixed-style wrapping, selection, undo/redo, formatting toolbar,
 * link popover and an optional HTML source view. */
#include "cui_internal.h"

#define RT_SALT      0x521C4E01u
#define RT_UNDO_MAX  64
#define RT_SHEAR     0.2f
#define RT_BAR_W     12.0f
#define RT_PAD_X     20.0f
#define RT_PAD_Y     16.0f

/* ------------------------------------------------------------------------ */
/* Document model                                                           */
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
    uint8_t kind;
    uint8_t align;
    char *text;
    rt_mark *marks;
    int len, cap;
} rt_block;

typedef struct {
    rt_block *blocks;
    int count, cap;
    char **links;
    int link_count, link_cap;
} rt_doc;

typedef struct { int blk, off; } rt_pos;

typedef struct {
    char *html;
    rt_pos caret, anchor;
} rt_undo_entry;

typedef struct {
    rt_doc doc;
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
    /* undo history */
    rt_undo_entry undo[RT_UNDO_MAX];
    int undo_count, undo_pos;
    double last_edit;
    int last_kind;
    rt_pos last_caret;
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

static uint64_t rt_hash_bytes(const char *s, int len) {
    uint64_t h = 14695981039346656037ULL;
    for (int i = 0; i < len; i++) {
        h ^= (unsigned char)s[i];
        h *= 1099511628211ULL;
    }
    return h;
}

/* ---- doc memory helpers ---- */

static void rt_block_free(cui_ctx *ui, rt_block *B) {
    cui__free(ui, B->text);
    cui__free(ui, B->marks);
    B->text = NULL; B->marks = NULL; B->len = B->cap = 0;
}

static void rt_doc_clear(cui_ctx *ui, rt_doc *d) {
    for (int i = 0; i < d->count; i++) rt_block_free(ui, &d->blocks[i]);
    d->count = 0;
    for (int i = 0; i < d->link_count; i++) cui__free(ui, d->links[i]);
    d->link_count = 0;
}

static void rt_doc_free(cui_ctx *ui, rt_doc *d) {
    rt_doc_clear(ui, d);
    cui__free(ui, d->blocks);
    cui__free(ui, d->links);
    memset(d, 0, sizeof *d);
}

static void rt_state_free(cui_ctx *ui, void *ptr) {
    rt_state *st = ptr;
    rt_doc_free(ui, &st->doc);
    for (int i = 0; i < RT_UNDO_MAX; i++) { cui__free(ui, st->undo[i].html); st->undo[i].html = NULL; }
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

static rt_block *rt_doc_insert_block(cui_ctx *ui, rt_doc *d, int at, uint8_t kind, uint8_t align) {
    if (d->count + 1 > d->cap) {
        int ncap = d->cap ? d->cap * 2 : 16;
        d->blocks = cui__realloc(ui, d->blocks, (size_t)ncap * sizeof(rt_block));
        d->cap = ncap;
    }
    at = CUI_CLAMP(at, 0, d->count);
    if (at < d->count) memmove(&d->blocks[at + 1], &d->blocks[at], (size_t)(d->count - at) * sizeof(rt_block));
    d->count++;
    rt_block *B = &d->blocks[at];
    memset(B, 0, sizeof *B);
    B->kind = kind;
    B->align = align;
    return B;
}

static void rt_doc_remove_block(cui_ctx *ui, rt_doc *d, int at) {
    if (at < 0 || at >= d->count) return;
    rt_block_free(ui, &d->blocks[at]);
    if (at + 1 < d->count) memmove(&d->blocks[at], &d->blocks[at + 1], (size_t)(d->count - at - 1) * sizeof(rt_block));
    d->count--;
}

static int16_t rt_doc_intern_link(cui_ctx *ui, rt_doc *d, const char *url, int ulen) {
    if (!url || ulen <= 0) return -1;
    for (int i = 0; i < d->link_count; i++) {
        if ((int)strlen(d->links[i]) == ulen && memcmp(d->links[i], url, (size_t)ulen) == 0)
            return (int16_t)i;
    }
    if (d->link_count >= 16000) return -1;
    if (d->link_count + 1 > d->link_cap) {
        int ncap = d->link_cap ? d->link_cap * 2 : 8;
        d->links = cui__realloc(ui, d->links, (size_t)ncap * sizeof(char *));
        d->link_cap = ncap;
    }
    char *copy = cui__alloc(ui, (size_t)ulen + 1);
    memcpy(copy, url, (size_t)ulen);
    copy[ulen] = 0;
    d->links[d->link_count] = copy;
    return (int16_t)d->link_count++;
}

static void rt_block_insert(cui_ctx *ui, rt_block *B, int pos, const char *s, int n, rt_mark m) {
    if (n <= 0 || B->kind == RT_BK_HR) return;
    pos = CUI_CLAMP(pos, 0, B->len);
    rt_block_reserve(ui, B, n);
    if (pos < B->len) {
        memmove(B->text + pos + n, B->text + pos, (size_t)(B->len - pos));
        memmove(B->marks + pos + n, B->marks + pos, (size_t)(B->len - pos) * sizeof(rt_mark));
    }
    memcpy(B->text + pos, s, (size_t)n);
    for (int i = 0; i < n; i++) B->marks[pos + i] = m;
    B->len += n;
    B->text[B->len] = 0;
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
    memcpy(B->marks + pos, ms, (size_t)n * sizeof(rt_mark));
    B->len += n;
    B->text[B->len] = 0;
}

static void rt_block_delete(rt_block *B, int a, int b) {
    a = CUI_CLAMP(a, 0, B->len);
    b = CUI_CLAMP(b, 0, B->len);
    if (b <= a) return;
    memmove(B->text + a, B->text + b, (size_t)(B->len - b));
    memmove(B->marks + a, B->marks + b, (size_t)(B->len - b) * sizeof(rt_mark));
    B->len -= (b - a);
    if (B->text) B->text[B->len] = 0;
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

static int rt_hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Decode an HTML entity starting at s[i] == '&'. Returns bytes consumed in s, writes UTF-8 into out. */
static int rt_decode_entity(const char *s, int n, int i, char out[8], int *out_len) {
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
                int d = rt_hex_digit(e[k]);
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
            i += rt_decode_entity(s, len, i, dec, &dl);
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
        for (int k = 0; k < 6; k++) { v[k] = rt_hex_digit(s[k + 1]); if (v[k] < 0) return false; }
        *r = (uint8_t)(v[0] * 16 + v[1]);
        *g = (uint8_t)(v[2] * 16 + v[3]);
        *b = (uint8_t)(v[4] * 16 + v[5]);
        return true;
    }
    if (len == 4 && s[0] == '#') {
        int v[3];
        for (int k = 0; k < 3; k++) { v[k] = rt_hex_digit(s[k + 1]); if (v[k] < 0) return false; }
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
        { "red", 220, 38, 38 }, { "blue", 37, 99, 235 }, { "green", 22, 163, 74 },
        { "orange", 234, 88, 12 }, { "purple", 147, 51, 234 }, { "teal", 13, 148, 136 },
        { "rose", 225, 29, 72 }, { "gray", 107, 114, 128 }, { "grey", 107, 114, 128 },
    };
    for (int k = 0; k < CUI_COUNTOF(named); k++) {
        if (rt_ieq(s, len, named[k].name)) { *r = named[k].r; *g = named[k].g; *b = named[k].b; return true; }
    }
    return false;
}

static void rt_parse_style_attr(const char *s, int len, rt_mark *m, uint8_t *align, bool keep_tone) {
    int i = 0;
    while (i < len) {
        while (i < len && (rt_ws((unsigned char)s[i]) || s[i] == ';')) i++;
        int ks = i;
        while (i < len && s[i] != ':' && s[i] != ';') i++;
        int ke = i;
        while (ke > ks && rt_ws((unsigned char)s[ke - 1])) ke--;
        if (i >= len || s[i] != ':') { while (i < len && s[i] != ';') i++; continue; }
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
        } else if (m && rt_ieq(s + ks, kl, "color")) {
            uint8_t r = 0, g = 0, b = 0;
            if (rt_parse_css_color(s + vs, vl, &r, &g, &b)) {
                if (!keep_tone) { m->tone = 255; m->cr = r; m->cg = g; m->cb = b; }
            }
        } else if (m && rt_ieq(s + ks, kl, "font-weight")) {
            if (rt_ieq(s + vs, vl, "bold") || rt_ieq(s + vs, vl, "600") || rt_ieq(s + vs, vl, "700") || rt_ieq(s + vs, vl, "800"))
                m->flags |= RT_M_BOLD;
        } else if (m && rt_ieq(s + ks, kl, "font-style")) {
            if (rt_ieq(s + vs, vl, "italic") || rt_ieq(s + vs, vl, "oblique")) m->flags |= RT_M_ITALIC;
        } else if (m && rt_ieq(s + ks, kl, "text-decoration")) {
            for (int q = vs; q + 9 <= ve; q++) if (rt_ieq(s + q, 9, "underline")) m->flags |= RT_M_UNDERLINE;
            for (int q = vs; q + 12 <= ve; q++) if (rt_ieq(s + q, 12, "line-through")) m->flags |= RT_M_STRIKE;
        }
    }
}

static uint8_t rt_parse_align_attrs(const char *attrs, int alen) {
    uint8_t al = RT_AL_LEFT;
    const char *v = NULL; int vl = 0;
    if (rt_find_attr(attrs, alen, "align", &v, &vl)) {
        if (rt_ieq(v, vl, "center")) al = RT_AL_CENTER;
        else if (rt_ieq(v, vl, "right")) al = RT_AL_RIGHT;
        else if (rt_ieq(v, vl, "justify")) al = RT_AL_JUSTIFY;
    }
    if (rt_find_attr(attrs, alen, "style", &v, &vl)) rt_parse_style_attr(v, vl, NULL, &al, false);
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
    int quote_depth = 0;
    bool in_pre = false;
    bool pre_skip_nl = false;
    int cur_blk = -1;
    bool pending_space = false;
    rt_mark pending_space_mark = rt_mark_default();

    int i = 0;
    while (i < n) {
        if (html[i] == '<' && (cui__markup_tag_open(html, n, i) ||
                               (i + 1 < n && (html[i + 1] == '!' || html[i + 1] == '?')))) {
            /* comment */
            if (i + 3 < n && html[i + 1] == '!' && html[i + 2] == '-' && html[i + 3] == '-') {
                i += 4;
                while (i + 2 < n && !(html[i] == '-' && html[i + 1] == '-' && html[i + 2] == '>')) i++;
                if (i + 2 < n) i += 3; else i = n;
                continue;
            }
            /* doctype / processing instruction */
            if (i + 1 < n && (html[i + 1] == '!' || html[i + 1] == '?')) {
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

            /* block tags */
            int bk = -1;
            if (rt_ieq(tname, tlen, "p") || rt_ieq(tname, tlen, "div")) bk = quote_depth > 0 ? RT_BK_QUOTE : RT_BK_P;
            else if (rt_ieq(tname, tlen, "h1")) bk = RT_BK_H1;
            else if (rt_ieq(tname, tlen, "h2")) bk = RT_BK_H2;
            else if (rt_ieq(tname, tlen, "h3")) bk = RT_BK_H3;
            else if (rt_ieq(tname, tlen, "h4")) bk = RT_BK_H4;
            else if (rt_ieq(tname, tlen, "h5")) bk = RT_BK_H5;
            else if (rt_ieq(tname, tlen, "h6")) bk = RT_BK_H6;
            else if (rt_ieq(tname, tlen, "li")) bk = (list_depth > 0 && list_stack[list_depth - 1] == RT_BK_OL) ? RT_BK_OL : RT_BK_UL;

            if (rt_ieq(tname, tlen, "ul")) {
                if (!closing) { if (list_depth < 16) list_stack[list_depth++] = RT_BK_UL; else list_over++; }
                else if (list_over > 0) list_over--;
                else if (list_depth > 0) list_depth--;
                cur_blk = -1; pending_space = false;
                continue;
            }
            if (rt_ieq(tname, tlen, "ol")) {
                if (!closing) { if (list_depth < 16) list_stack[list_depth++] = RT_BK_OL; else list_over++; }
                else if (list_over > 0) list_over--;
                else if (list_depth > 0) list_depth--;
                cur_blk = -1; pending_space = false;
                continue;
            }
            if (rt_ieq(tname, tlen, "blockquote")) {
                if (!closing) {
                    quote_depth++;
                    cur_blk = -1; pending_space = false;
                } else {
                    if (quote_depth > 0) quote_depth--;
                    cur_blk = -1; pending_space = false;
                }
                continue;
            }
            if (rt_ieq(tname, tlen, "pre")) {
                if (!closing) {
                    in_pre = true; pre_skip_nl = true;
                    rt_doc_insert_block(ui, d, d->count, RT_BK_CODE, RT_AL_LEFT);
                    cur_blk = d->count - 1;
                    pending_space = false;
                } else {
                    in_pre = false; pre_skip_nl = false;
                    cur_blk = -1; pending_space = false;
                }
                continue;
            }
            if (rt_ieq(tname, tlen, "hr")) {
                if (!closing) {
                    rt_doc_insert_block(ui, d, d->count, RT_BK_HR, RT_AL_LEFT);
                    cur_blk = -1; pending_space = false;
                }
                continue;
            }
            if (bk >= 0) {
                if (!closing) {
                    uint8_t al = rt_parse_align_attrs(attrs, alen);
                    rt_doc_insert_block(ui, d, d->count, (uint8_t)bk, al);
                    cur_blk = d->count - 1;
                    pending_space = false;
                } else {
                    cur_blk = -1;
                    pending_space = false;
                }
                continue;
            }
            if (rt_ieq(tname, tlen, "br")) {
                if (!closing) {
                    if (cur_blk < 0) {
                        rt_doc_insert_block(ui, d, d->count, quote_depth > 0 ? RT_BK_QUOTE : RT_BK_P, RT_AL_LEFT);
                        cur_blk = d->count - 1;
                    }
                    rt_block_insert(ui, &d->blocks[cur_blk], d->blocks[cur_blk].len, "\n", 1, cur);
                    pending_space = false;
                }
                continue;
            }

            /* inline formatting tags */
            int itag = rt_inline_tag_id(tname, tlen);
            if (itag >= 0) {
                if (!closing && !self_close) {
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
                                cur.link = rt_doc_intern_link(ui, d, dec, dl);
                            }
                        } else if (rt_ieq(tname, tlen, "span")) {
                            const char *tv = NULL; int tl = 0;
                            bool span_has_tone = false;
                            if (rt_find_attr(attrs, alen, "data-tone", &tv, &tl)) {
                                for (int k = 1; k < 8; k++) if (rt_ieq(tv, tl, rt_tone_names[k])) { cur.tone = (uint8_t)k; span_has_tone = true; break; }
                            }
                            if (rt_find_attr(attrs, alen, "style", &tv, &tl)) rt_parse_style_attr(tv, tl, &cur, NULL, span_has_tone);
                        }
                    } else {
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
            }
            continue;
        }

        /* text content */
        if (in_pre) {
            if (cur_blk < 0) { rt_doc_insert_block(ui, d, d->count, RT_BK_CODE, RT_AL_LEFT); cur_blk = d->count - 1; }
            if (html[i] == '&') {
                char dec[8]; int dl = 0;
                i += rt_decode_entity(html, n, i, dec, &dl);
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
            rt_doc_insert_block(ui, d, d->count, quote_depth > 0 ? RT_BK_QUOTE : RT_BK_P, RT_AL_LEFT);
            cur_blk = d->count - 1;
            pending_space = false;
        }
        if (pending_space) {
            rt_block_insert(ui, &d->blocks[cur_blk], d->blocks[cur_blk].len, " ", 1, pending_space_mark);
            pending_space = false;
        }
        if (html[i] == '&') {
            char dec[8]; int dl = 0;
            i += rt_decode_entity(html, n, i, dec, &dl);
            rt_block_insert(ui, &d->blocks[cur_blk], d->blocks[cur_blk].len, dec, dl, cur);
        } else {
            int st = i++;
            while (i < n && html[i] != '<' && html[i] != '&' && !rt_ws((unsigned char)html[i])) i++;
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
    if (w->overflow) return;
    if (w->len + n + 1 > w->cap) { w->overflow = true; return; }
    memcpy(w->buf + w->len, s, n);
    w->len += n;
    w->buf[w->len] = 0;
}
static void rt_w_str(rt_writer *w, const char *s) { rt_w_put(w, s, strlen(s)); }

static void rt_w_escaped(rt_writer *w, const char *s, int n, bool attr, bool code_block) {
    for (int i = 0; i < n && !w->overflow; i++) {
        char c = s[i];
        if (c == '&') rt_w_str(w, "&amp;");
        else if (c == '<') rt_w_str(w, "&lt;");
        else if (c == '>') rt_w_str(w, "&gt;");
        else if (attr && c == '"') rt_w_str(w, "&quot;");
        else if (!attr && !code_block && c == '\n') rt_w_str(w, "<br>");
        else rt_w_put(w, &c, 1);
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
    for (int i = a; i < b && !w->overflow; i++) {
        char c = blk_text[i];
        if (c == '&') rt_w_str(w, "&amp;");
        else if (c == '<') rt_w_str(w, "&lt;");
        else if (c == '>') rt_w_str(w, "&gt;");
        else if (c == '\n') rt_w_str(w, "<br>");
        else if (c == '\t') rt_w_str(w, "&#9;");
        else if (c == ' ' && (i == 0 || i + 1 == blk_len || blk_text[i - 1] == ' ' || blk_text[i - 1] == '\n' || blk_text[i + 1] == '\n'))
            rt_w_str(w, "&nbsp;");
        else rt_w_put(w, &c, 1);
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
            for (int k = a; k < b; k++) {
                rt_mark m = S->marks[k];
                if (m.link >= 0 && m.link < d->link_count)
                    m.link = rt_doc_intern_link(ui, &tmp, d->links[m.link], (int)strlen(d->links[m.link]));
                rt_block_insert(ui, D, D->len, S->text + k, 1, m);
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
/* Mixed-style editable layout (frame memory)                               */
/* ------------------------------------------------------------------------ */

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
    int blk;
    int byte_start, byte_end;
    float y, h, base_y, width;
    int seg_first, seg_count;
    bool hard_end;
} rt_vline;

typedef struct {
    float y0, y1;
    float x_left, content_w;
    int first_line, line_count;
    int ol_num;
} rt_vblock;

typedef struct {
    rt_vblock *blocks;
    int block_count;
    rt_vline *lines;
    int line_count, line_cap;
    rt_vseg *segs;
    int seg_count, seg_cap;
    float total_h;
    float content_w;
    rt_fonts fonts;
} rt_lay;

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

static rt_vseg *rt_lay_add_seg(cui_ctx *ui, rt_lay *L) {
    if (L->seg_count == L->seg_cap) {
        int ncap = L->seg_cap ? L->seg_cap * 2 : 64;
        rt_vseg *ns = cui__frame_alloc(ui, (size_t)ncap * sizeof(rt_vseg));
        if (L->seg_count) memcpy(ns, L->segs, (size_t)L->seg_count * sizeof(rt_vseg));
        L->segs = ns; L->seg_cap = ncap;
    }
    rt_vseg *s = &L->segs[L->seg_count++];
    memset(s, 0, sizeof *s);
    return s;
}

static rt_vline *rt_lay_add_line(cui_ctx *ui, rt_lay *L) {
    if (L->line_count == L->line_cap) {
        int ncap = L->line_cap ? L->line_cap * 2 : 32;
        rt_vline *nl = cui__frame_alloc(ui, (size_t)ncap * sizeof(rt_vline));
        if (L->line_count) memcpy(nl, L->lines, (size_t)L->line_count * sizeof(rt_vline));
        L->lines = nl; L->line_cap = ncap;
    }
    rt_vline *ln = &L->lines[L->line_count++];
    memset(ln, 0, sizeof *ln);
    return ln;
}

static void rt_lay_append_seg(cui_ctx *ui, rt_lay *L, rt_vline *ln, int off, int len, float x, float w, rt_mark m, bool lead, bool trail, bool allow_merge) {
    if (allow_merge && ln->seg_count > 0) {
        rt_vseg *prev = &L->segs[ln->seg_first + ln->seg_count - 1];
        if (prev->off + prev->len == off && rt_mark_eq(prev->mark, m)) {
            prev->len += len;
            prev->w = (x + w) - prev->x;
            prev->code_trail = trail;
            ln->byte_end = off + len;
            return;
        }
    }
    rt_vseg *s = rt_lay_add_seg(ui, L);
    s->off = off; s->len = len; s->x = x; s->w = w; s->mark = m;
    s->code_lead = lead; s->code_trail = trail;
    ln->seg_count++;
    ln->byte_end = off + len;
}

static void rt_lay_apply_align(rt_lay *L, const rt_block *B, rt_vline *ln, uint8_t align, float W, bool last_of_para) {
    if (align == RT_AL_LEFT || ln->seg_count == 0) return;
    float extra = W - ln->width;
    if (align == RT_AL_CENTER) {
        if (extra > 0.5f) {
            float dx = extra * 0.5f;
            for (int k = 0; k < ln->seg_count; k++) L->segs[ln->seg_first + k].x += dx;
        }
    } else if (align == RT_AL_RIGHT) {
        if (extra > 0.5f) {
            for (int k = 0; k < ln->seg_count; k++) L->segs[ln->seg_first + k].x += extra;
        }
    } else if (align == RT_AL_JUSTIFY && !last_of_para && !ln->hard_end) {
        int first_vis = -1, last_vis = -1;
        for (int k = 0; k < ln->seg_count; k++) {
            const rt_vseg *s = &L->segs[ln->seg_first + k];
            bool sp = s->len > 0 && (B->text[s->off] == ' ' || B->text[s->off] == '\t');
            if (!sp) { if (first_vis < 0) first_vis = k; last_vis = k; }
        }
        if (first_vis >= 0 && last_vis > first_vis) {
            float vis_w = (L->segs[ln->seg_first + last_vis].x + L->segs[ln->seg_first + last_vis].w) - L->segs[ln->seg_first].x;
            float jextra = W - vis_w;
            int gaps = 0;
            bool prev_sp = false;
            for (int k = first_vis + 1; k < last_vis; k++) {
                const rt_vseg *s = &L->segs[ln->seg_first + k];
                bool sp = s->len > 0 && (B->text[s->off] == ' ' || B->text[s->off] == '\t');
                if (sp && !prev_sp) gaps++;
                prev_sp = sp;
            }
            if (jextra > 0.5f && gaps > 0) {
                float step = CUI_MIN(jextra / (float)gaps, 24.0f);
                float acc = 0;
                prev_sp = false;
                for (int k = 0; k < ln->seg_count; k++) {
                    rt_vseg *s = &L->segs[ln->seg_first + k];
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

/* Lay out a single block's wrapped lines starting at *cur_y. */
static void rt_layout_block(cui_ctx *ui, rt_lay *L, const rt_block *B, int bi, float x_left, float W, float *cur_y, int ol_num) {
    rt_vblock *vb = &L->blocks[bi];
    vb->x_left = x_left;
    vb->content_w = W;
    vb->first_line = L->line_count;
    vb->ol_num = ol_num;

    float bsz = rt_block_font_size(&L->fonts, B->kind);
    cui_font bf = rt_block_is_heading(B->kind) ? L->fonts.bold : (B->kind == RT_BK_CODE ? L->fonts.mono : L->fonts.reg);
    float fh = cui__font_line_height(ui, bf, bsz);
    float asc = cui__font_ascent(ui, bf, bsz);
    float lh = roundf(bsz * (rt_block_is_heading(B->kind) ? 1.32f : (B->kind == RT_BK_CODE ? 1.52f : 1.55f)));
    if (lh < fh) lh = ceilf(fh);

    if (B->kind == RT_BK_HR) {
        vb->y0 = *cur_y;
        rt_vline *ln = rt_lay_add_line(ui, L);
        ln->blk = bi; ln->y = *cur_y; ln->h = 20.0f; ln->base_y = *cur_y + 10.0f;
        ln->byte_start = 0; ln->byte_end = 0; ln->seg_first = L->seg_count; ln->seg_count = 0;
        ln->hard_end = true;
        *cur_y += 20.0f;
        vb->y1 = *cur_y;
        vb->line_count = 1;
        return;
    }

    float pad_top = B->kind == RT_BK_CODE ? 10.0f : (B->kind == RT_BK_QUOTE ? 4.0f : 0.0f);
    float pad_bot = B->kind == RT_BK_CODE ? 10.0f : (B->kind == RT_BK_QUOTE ? 4.0f : 0.0f);
    vb->y0 = *cur_y;
    *cur_y += pad_top;

    int sub = 0;
    for (;;) {
        /* find next hard break '\n' or end of block */
        int sub_end = sub;
        while (sub_end < B->len && B->text[sub_end] != '\n') sub_end++;
        bool has_br = sub_end < B->len && B->text[sub_end] == '\n';

        rt_vline *ln = rt_lay_add_line(ui, L);
        ln->blk = bi; ln->y = *cur_y; ln->h = lh; ln->base_y = *cur_y + (lh - fh) * 0.5f + asc;
        ln->byte_start = sub; ln->byte_end = sub;
        ln->seg_first = L->seg_count; ln->seg_count = 0;
        int ln_idx = L->line_count - 1;
        float x = 0;

        int pos = sub;
        while (pos < sub_end) {
            /* collect next token: either a space run or a non-space word (possibly spanning marks) */
            bool is_sp = B->text[pos] == ' ' || B->text[pos] == '\t';
            int tok_end = pos;
            if (is_sp) {
                while (tok_end < sub_end && (B->text[tok_end] == ' ' || B->text[tok_end] == '\t')) tok_end++;
            } else {
                while (tok_end < sub_end && B->text[tok_end] != ' ' && B->text[tok_end] != '\t') tok_end++;
            }
            /* measure token across marks */
            float tw = 0;
            for (int p = pos; p < tok_end; ) {
                rt_mark m = B->marks[p];
                int q = p + 1;
                while (q < tok_end && rt_mark_eq(B->marks[q], m)) q++;
                bool lead = (m.flags & RT_M_CODE) && (p == 0 || !rt_mark_eq(B->marks[p - 1], m));
                bool trail = (m.flags & RT_M_CODE) && (q == B->len || !rt_mark_eq(B->marks[q], m));
                tw += rt_measure_piece(ui, &L->fonts, B->kind, B->text + p, q - p, m, lead, trail);
                p = q;
            }
            /* wrap before non-space word if it overflows and line already has content */
            if (!is_sp && x > 0 && x + tw > W) {
                L->lines[ln_idx].width = x;
                L->lines[ln_idx].hard_end = false;
                rt_lay_apply_align(L, B, &L->lines[ln_idx], B->align, W, false);
                *cur_y += lh;
                ln = rt_lay_add_line(ui, L);
                ln_idx = L->line_count - 1;
                ln->blk = bi; ln->y = *cur_y; ln->h = lh; ln->base_y = *cur_y + (lh - fh) * 0.5f + asc;
                ln->byte_start = pos; ln->byte_end = pos;
                ln->seg_first = L->seg_count; ln->seg_count = 0;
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
                    float pw = rt_measure_piece(ui, &L->fonts, B->kind, B->text + p, q - p, m, lead, trail);
                    rt_lay_append_seg(ui, L, &L->lines[ln_idx], p, q - p, x, pw, m, lead, trail, allow_merge);
                    x += pw;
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
                        int nk = cui__utf8_next(B->text, run_end, k);
                        if (nk <= k) nk = k + 1;
                        bool lead = (m.flags & RT_M_CODE) && (k == 0 || !rt_mark_eq(B->marks[k - 1], m));
                        bool trail = (m.flags & RT_M_CODE) && (nk == B->len || !rt_mark_eq(B->marks[nk], m));
                        float cw = rt_measure_piece(ui, &L->fonts, B->kind, B->text + k, nk - k, m, lead, trail);
                        if (x + cw > W && x > 0) {
                            if (k > chunk) {
                                bool cl = (m.flags & RT_M_CODE) && (chunk == 0 || !rt_mark_eq(B->marks[chunk - 1], m));
                                rt_lay_append_seg(ui, L, &L->lines[ln_idx], chunk, k - chunk, chunk_x, x - chunk_x, m, cl, false, allow_merge);
                            }
                            L->lines[ln_idx].width = x;
                            L->lines[ln_idx].hard_end = false;
                            rt_lay_apply_align(L, B, &L->lines[ln_idx], B->align, W, false);
                            *cur_y += lh;
                            ln = rt_lay_add_line(ui, L);
                            ln_idx = L->line_count - 1;
                            ln->blk = bi; ln->y = *cur_y; ln->h = lh; ln->base_y = *cur_y + (lh - fh) * 0.5f + asc;
                            ln->byte_start = k; ln->byte_end = k;
                            ln->seg_first = L->seg_count; ln->seg_count = 0;
                            x = 0; chunk_x = 0; chunk = k;
                        }
                        x += cw;
                        k = nk;
                    }
                    if (run_end > chunk) {
                        bool cl = (m.flags & RT_M_CODE) && (chunk == 0 || !rt_mark_eq(B->marks[chunk - 1], m));
                        bool ct = (m.flags & RT_M_CODE) && (run_end == B->len || !rt_mark_eq(B->marks[run_end], m));
                        rt_lay_append_seg(ui, L, &L->lines[ln_idx], chunk, run_end - chunk, chunk_x, x - chunk_x, m, cl, ct, allow_merge);
                    }
                    p = run_end;
                }
            }
            pos = tok_end;
        }
        L->lines[ln_idx].width = x;
        L->lines[ln_idx].hard_end = true;
        rt_lay_apply_align(L, B, &L->lines[ln_idx], B->align, W, !has_br);
        *cur_y += lh;

        if (!has_br) break;
        sub = sub_end + 1;
    }

    *cur_y += pad_bot;
    vb->y1 = *cur_y;
    vb->line_count = L->line_count - vb->first_line;
}

static void rt_build_layout(cui_ctx *ui, const rt_doc *d, const rt_fonts *F, float inner_w, rt_lay *L) {
    memset(L, 0, sizeof *L);
    L->fonts = *F;
    L->content_w = CUI_MAX(40.0f, inner_w);
    L->block_count = d->count;
    L->blocks = cui__frame_alloc(ui, (size_t)CUI_MAX(1, d->count) * sizeof(rt_vblock));

    float y = RT_PAD_Y;
    int ol_num = 0;
    for (int bi = 0; bi < d->count; bi++) {
        const rt_block *B = &d->blocks[bi];
        if (bi > 0) {
            uint8_t pk = d->blocks[bi - 1].kind;
            float gap = 8.0f;
            if (rt_block_is_heading(B->kind)) gap = 16.0f;
            else if ((B->kind == RT_BK_UL && pk == RT_BK_UL) || (B->kind == RT_BK_OL && pk == RT_BK_OL)) gap = 4.0f;
            else if (B->kind == RT_BK_QUOTE && pk == RT_BK_QUOTE) gap = 6.0f;
            else if (rt_block_is_heading(pk)) gap = 6.0f;
            y += gap;
        }
        if (B->kind == RT_BK_OL) ol_num++; else ol_num = 0;
        float x_left = RT_PAD_X;
        float w = L->content_w;
        if (B->kind == RT_BK_UL || B->kind == RT_BK_OL) { x_left += 24.0f; w -= 24.0f; }
        else if (B->kind == RT_BK_QUOTE) { x_left += 16.0f; w -= 16.0f; }
        else if (B->kind == RT_BK_CODE) { x_left += 12.0f; w -= 24.0f; }
        w = CUI_MAX(40.0f, w);
        rt_layout_block(ui, L, B, bi, x_left, w, &y, ol_num);
    }
    L->total_h = y + RT_PAD_Y;
}

/* ---- geometry <-> document position mapping ---- */

static int rt_line_for_pos(const rt_lay *L, rt_pos p) {
    if (p.blk < 0 || p.blk >= L->block_count) return 0;
    const rt_vblock *vb = &L->blocks[p.blk];
    for (int k = 0; k < vb->line_count; k++) {
        const rt_vline *ln = &L->lines[vb->first_line + k];
        if (p.off >= ln->byte_start && (p.off < ln->byte_end || (p.off == ln->byte_end && (k == vb->line_count - 1 || L->lines[vb->first_line + k + 1].byte_start > ln->byte_end))))
            return vb->first_line + k;
    }
    return vb->first_line + CUI_MAX(0, vb->line_count - 1);
}

static float rt_x_in_line(cui_ctx *ui, const rt_lay *L, const rt_doc *d, int line_idx, int off) {
    const rt_vline *ln = &L->lines[line_idx];
    const rt_block *B = &d->blocks[ln->blk];
    float x0 = L->blocks[ln->blk].x_left;
    if (ln->seg_count == 0) {
        if (B->align == RT_AL_CENTER) return x0 + L->blocks[ln->blk].content_w * 0.5f;
        if (B->align == RT_AL_RIGHT) return x0 + L->blocks[ln->blk].content_w;
        return x0;
    }
    if (off <= ln->byte_start) return x0 + L->segs[ln->seg_first].x;
    for (int k = 0; k < ln->seg_count; k++) {
        const rt_vseg *s = &L->segs[ln->seg_first + k];
        if (off >= s->off && off <= s->off + s->len) {
            if (off == s->off) return x0 + s->x;
            if (off == s->off + s->len) return x0 + s->x + s->w;
            bool si = false;
            cui_font f = rt_seg_font(&L->fonts, B->kind, s->mark, &si);
            float sz = rt_seg_size(&L->fonts, B->kind, s->mark);
            float pad = (B->kind != RT_BK_CODE && (s->mark.flags & RT_M_CODE) && s->code_lead) ? rt_code_pad(L->fonts.body_size) : 0;
            return x0 + s->x + pad + cui__text_width(ui, f, sz, B->text + s->off, off - s->off, B->kind == RT_BK_CODE);
        }
    }
    const rt_vseg *last = &L->segs[ln->seg_first + ln->seg_count - 1];
    return x0 + last->x + last->w;
}

static int rt_hit_in_line(cui_ctx *ui, const rt_lay *L, const rt_doc *d, int line_idx, float doc_x) {
    const rt_vline *ln = &L->lines[line_idx];
    const rt_block *B = &d->blocks[ln->blk];
    if (B->kind == RT_BK_HR || ln->seg_count == 0) return ln->byte_start;
    float lx = doc_x - L->blocks[ln->blk].x_left;
    const rt_vseg *first = &L->segs[ln->seg_first];
    if (lx <= first->x) return first->off;
    for (int k = 0; k < ln->seg_count; k++) {
        const rt_vseg *s = &L->segs[ln->seg_first + k];
        if (lx <= s->x + s->w || k == ln->seg_count - 1) {
            bool si = false;
            cui_font f = rt_seg_font(&L->fonts, B->kind, s->mark, &si);
            float sz = rt_seg_size(&L->fonts, B->kind, s->mark);
            float pad = (B->kind != RT_BK_CODE && (s->mark.flags & RT_M_CODE) && s->code_lead) ? rt_code_pad(L->fonts.body_size) : 0;
            int hit = cui__text_hit(ui, f, sz, B->text + s->off, s->len, CUI_MAX(0.0f, lx - s->x - pad));
            return s->off + hit;
        }
    }
    return ln->byte_end;
}

static rt_pos rt_hit_doc(cui_ctx *ui, const rt_lay *L, const rt_doc *d, float doc_x, float doc_y, int16_t *hit_link) {
    if (hit_link) *hit_link = -1;
    if (L->line_count <= 0) { rt_pos z = { 0, 0 }; return z; }
    int best = 0;
    float best_d = 1e30f;
    for (int i = 0; i < L->line_count; i++) {
        const rt_vline *ln = &L->lines[i];
        if (doc_y >= ln->y && doc_y < ln->y + ln->h) { best = i; best_d = 0; break; }
        float dist = doc_y < ln->y ? ln->y - doc_y : doc_y - (ln->y + ln->h);
        if (dist < best_d) { best_d = dist; best = i; }
    }
    const rt_vline *ln = &L->lines[best];
    if (hit_link && best_d < 4.0f) {
        float lx = doc_x - L->blocks[ln->blk].x_left;
        for (int k = 0; k < ln->seg_count; k++) {
            const rt_vseg *s = &L->segs[ln->seg_first + k];
            if (lx >= s->x && lx <= s->x + s->w && s->mark.link >= 0) { *hit_link = s->mark.link; break; }
        }
    }
    rt_pos p;
    p.blk = ln->blk;
    p.off = rt_hit_in_line(ui, L, d, best, doc_x);
    return p;
}

/* ------------------------------------------------------------------------ */
/* Undo / Redo & document mutations                                         */
/* ------------------------------------------------------------------------ */

static void rt_clear_undo(cui_ctx *ui, rt_state *st) {
    for (int i = 0; i < RT_UNDO_MAX; i++) {
        cui__free(ui, st->undo[i].html);
        st->undo[i].html = NULL;
    }
    st->undo_count = 0;
    st->undo_pos = 0;
    st->last_edit = 0;
    st->last_kind = 0;
    st->last_caret.blk = 0; st->last_caret.off = 0;
}

static void rt_clear_clip(cui_ctx *ui, rt_state *st) {
    cui__free(ui, st->clip_plain); st->clip_plain = NULL;
    cui__free(ui, st->clip_html); st->clip_html = NULL;
}

static void rt_undo_push(cui_ctx *ui, rt_state *st, const char *cur_html, int kind, rt_pos pre_caret, rt_pos pre_anchor) {
    if (ui->time - st->last_edit < 1.0 && st->undo_pos > 0 && st->undo_pos == st->undo_count &&
        kind == st->last_kind && kind != 3 && rt_pos_cmp(pre_caret, st->last_caret) == 0) {
        st->last_edit = ui->time;
        return;
    }
    st->last_edit = ui->time;
    st->last_kind = kind;
    for (int i = st->undo_pos; i < st->undo_count; i++) {
        cui__free(ui, st->undo[i].html);
        st->undo[i].html = NULL;
    }
    st->undo_count = st->undo_pos;
    if (st->undo_count == RT_UNDO_MAX) {
        cui__free(ui, st->undo[0].html);
        memmove(&st->undo[0], &st->undo[1], (RT_UNDO_MAX - 1) * sizeof(rt_undo_entry));
        st->undo_count--;
    }
    size_t n = strlen(cur_html);
    st->undo[st->undo_count].html = cui__alloc(ui, n + 1);
    memcpy(st->undo[st->undo_count].html, cur_html, n + 1);
    st->undo[st->undo_count].caret = pre_caret;
    st->undo[st->undo_count].anchor = pre_anchor;
    st->undo_count++;
    st->undo_pos = st->undo_count;
}

static bool rt_undo_step(cui_ctx *ui, rt_state *st, char *html, size_t cap, bool redo, bool *refused) {
    if (!redo) {
        if (st->undo_pos <= 0) return false;
        size_t need = strlen(st->undo[st->undo_pos - 1].html);
        if (need + 1 > cap) { if (refused) *refused = true; return false; }
        if (st->undo_pos == st->undo_count) {
            rt_undo_push(ui, st, html, 3, st->caret, st->anchor);
            st->undo_pos--;
            st->last_edit = 0;
        }
        st->undo_pos--;
    } else {
        if (st->undo_pos + 1 >= st->undo_count) return false;
        size_t need = strlen(st->undo[st->undo_pos + 1].html);
        if (need + 1 > cap) { if (refused) *refused = true; return false; }
        st->undo_pos++;
    }
    const rt_undo_entry *e = &st->undo[st->undo_pos];
    size_t n = strlen(e->html);
    memcpy(html, e->html, n + 1);
    rt_parse_html(ui, &st->doc, html, (int)n);
    st->caret = rt_pos_clamp(&st->doc, e->caret);
    st->anchor = rt_pos_clamp(&st->doc, e->anchor);
    st->drag_unit = 0;
    st->has_active_mark = false;
    st->html_len = (int)n;
    st->html_hash = rt_hash_bytes(html, (int)n);
    st->doc_gen++;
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
        if (B->kind == RT_BK_HR) B->kind = RT_BK_P;
        else rt_block_delete(B, lo.off, hi.off);
    } else {
        rt_block *first = &st->doc.blocks[lo.blk];
        rt_block *last = &st->doc.blocks[hi.blk];
        if (first->kind == RT_BK_HR) first->kind = RT_BK_P;
        else rt_block_delete(first, lo.off, first->len);
        if (last->kind != RT_BK_HR && hi.off < last->len) {
            rt_block_insert_marks(ui, first, first->len, last->text + hi.off, last->marks + hi.off, last->len - hi.off);
        }
        for (int bi = hi.blk; bi > lo.blk; bi--) rt_doc_remove_block(ui, &st->doc, bi);
    }
    st->caret = st->anchor = rt_pos_clamp(&st->doc, lo);
    st->has_active_mark = false;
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
    if (B->kind == RT_BK_CODE) m = rt_mark_default();
    int i = 0;
    while (i < n) {
        if (s[i] == '\r') { i++; continue; }
        if (s[i] == '\n' && B->kind != RT_BK_CODE) {
            /* split block on pasted newline */
            uint8_t nk = (B->kind == RT_BK_UL || B->kind == RT_BK_OL || B->kind == RT_BK_QUOTE) ? B->kind : RT_BK_P;
            int tail_len = B->len - st->caret.off;
            rt_block *NB = rt_doc_insert_block(ui, &st->doc, st->caret.blk + 1, nk, B->align);
            B = &st->doc.blocks[st->caret.blk];
            if (tail_len > 0) {
                rt_block_insert_marks(ui, NB, 0, B->text + st->caret.off, B->marks + st->caret.off, tail_len);
                rt_block_delete(B, st->caret.off, B->len);
            }
            st->caret.blk++; st->caret.off = 0; st->anchor = st->caret;
            B = &st->doc.blocks[st->caret.blk];
            i++;
            continue;
        }
        int st0 = i;
        while (i < n && s[i] != '\r' && (B->kind == RT_BK_CODE || s[i] != '\n')) i++;
        rt_block_insert(ui, B, st->caret.off, s + st0, i - st0, m);
        st->caret.off += i - st0;
        st->anchor = st->caret;
    }
    st->active_mark = m;
    st->has_active_mark = true;
}

static void rt_insert_html_fragment(cui_ctx *ui, rt_state *st, const char *frag) {
    rt_doc tmp;
    memset(&tmp, 0, sizeof tmp);
    rt_parse_html(ui, &tmp, frag, (int)strlen(frag));
    rt_delete_selection(ui, st);
    if (tmp.count == 0) { rt_doc_free(ui, &tmp); return; }
    /* Save tail of the current block if we are inserting multiple blocks or a leading HR */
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
    /* Remap fragment link IDs into destination doc once */
    int16_t *lmap = NULL;
    if (tmp.link_count > 0) {
        lmap = cui__frame_alloc(ui, (size_t)tmp.link_count * sizeof(int16_t));
        for (int li = 0; li < tmp.link_count; li++)
            lmap[li] = rt_doc_intern_link(ui, &st->doc, tmp.links[li], (int)strlen(tmp.links[li]));
    }
    for (int bi = 0; bi < tmp.count; bi++) {
        rt_block *S = &tmp.blocks[bi];
        if (bi > 0) {
            rt_doc_insert_block(ui, &st->doc, st->caret.blk + 1, S->kind, S->align);
            st->caret.blk++; st->caret.off = 0;
        } else {
            rt_block *D0 = &st->doc.blocks[st->caret.blk];
            if (D0->kind == RT_BK_HR) {
                rt_doc_insert_block(ui, &st->doc, st->caret.blk + 1, S->kind, S->align);
                st->caret.blk++; st->caret.off = 0;
            } else if (S->kind == RT_BK_HR) {
                if (D0->len == 0) {
                    D0->kind = RT_BK_HR;
                    D0->align = RT_AL_LEFT;
                } else {
                    rt_doc_insert_block(ui, &st->doc, st->caret.blk + 1, RT_BK_HR, RT_AL_LEFT);
                    st->caret.blk++; st->caret.off = 0;
                }
            } else if (D0->len == 0 && tail_len == 0 && (D0->kind == RT_BK_P || S->kind != RT_BK_P)) {
                D0->kind = S->kind;
                D0->align = S->align;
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
    rt_doc_free(ui, &tmp);
}

/* Toggle an inline flag across selection (or on active_mark when collapsed). */
static void rt_toggle_flag(rt_state *st, uint8_t flag) {
    rt_pos lo, hi;
    rt_sel_norm(st->caret, st->anchor, &lo, &hi);
    if (rt_pos_cmp(lo, hi) == 0) {
        rt_mark m = rt_mark_at_caret(st);
        m.flags ^= flag;
        st->active_mark = m;
        st->has_active_mark = true;
        return;
    }
    bool all_set = true;
    int any = 0;
    for (int bi = lo.blk; bi <= hi.blk; bi++) {
        rt_block *B = &st->doc.blocks[bi];
        if (B->kind == RT_BK_CODE || B->kind == RT_BK_HR) continue;
        int a = bi == lo.blk ? lo.off : 0;
        int b = bi == hi.blk ? hi.off : B->len;
        for (int k = a; k < b; k++) {
            if (B->text[k] == '\n') continue;
            any++;
            if (!(B->marks[k].flags & flag)) { all_set = false; break; }
        }
        if (!all_set) break;
    }
    bool enable = !(any > 0 && all_set);
    for (int bi = lo.blk; bi <= hi.blk; bi++) {
        rt_block *B = &st->doc.blocks[bi];
        if (B->kind == RT_BK_CODE || B->kind == RT_BK_HR) continue;
        int a = bi == lo.blk ? lo.off : 0;
        int b = bi == hi.blk ? hi.off : B->len;
        for (int k = a; k < b; k++) {
            if (enable) B->marks[k].flags |= flag;
            else B->marks[k].flags &= (uint8_t)~flag;
        }
    }
    st->has_active_mark = false;
}

static void rt_apply_tone(rt_state *st, uint8_t tone_idx) {
    rt_pos lo, hi;
    rt_sel_norm(st->caret, st->anchor, &lo, &hi);
    if (rt_pos_cmp(lo, hi) == 0) {
        rt_mark m = rt_mark_at_caret(st);
        m.tone = tone_idx;
        st->active_mark = m;
        st->has_active_mark = true;
        return;
    }
    for (int bi = lo.blk; bi <= hi.blk; bi++) {
        rt_block *B = &st->doc.blocks[bi];
        if (B->kind == RT_BK_CODE || B->kind == RT_BK_HR) continue;
        int a = bi == lo.blk ? lo.off : 0;
        int b = bi == hi.blk ? hi.off : B->len;
        for (int k = a; k < b; k++) B->marks[k].tone = tone_idx;
    }
    st->has_active_mark = false;
}

static void rt_apply_link(cui_ctx *ui, rt_state *st, rt_pos lo, rt_pos hi, const char *url) {
    int16_t lid = (url && url[0]) ? rt_doc_intern_link(ui, &st->doc, url, (int)strlen(url)) : -1;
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
            st->has_active_mark = false;
        } else if (lid >= 0 && B->kind != RT_BK_HR && B->kind != RT_BK_CODE) {
            /* insert link URL as clickable text when caret is not on an existing link */
            rt_mark m = rt_mark_at_caret(st);
            m.link = lid;
            int ul = (int)strlen(url);
            rt_block_insert(ui, B, lo.off, url, ul, m);
            st->caret.blk = lo.blk; st->caret.off = lo.off + ul;
            st->anchor = st->caret;
            st->has_active_mark = false;
        }
        return;
    }
    for (int bi = lo.blk; bi <= hi.blk; bi++) {
        rt_block *B = &st->doc.blocks[bi];
        if (B->kind == RT_BK_CODE || B->kind == RT_BK_HR) continue;
        int a = bi == lo.blk ? lo.off : 0;
        int b = bi == hi.blk ? hi.off : B->len;
        for (int k = a; k < b; k++) B->marks[k].link = lid;
    }
    st->has_active_mark = false;
}

static void rt_set_block_kind(rt_state *st, uint8_t kind) {
    rt_pos lo, hi;
    rt_sel_norm(st->caret, st->anchor, &lo, &hi);
    bool toggle_list = (kind == RT_BK_UL || kind == RT_BK_OL || kind == RT_BK_QUOTE || kind == RT_BK_CODE);
    bool all_same = true;
    for (int bi = lo.blk; bi <= hi.blk; bi++) {
        if (st->doc.blocks[bi].kind != kind) { all_same = false; break; }
    }
    uint8_t target = (toggle_list && all_same) ? RT_BK_P : kind;
    for (int bi = lo.blk; bi <= hi.blk; bi++) {
        if (st->doc.blocks[bi].kind == RT_BK_HR) continue;
        st->doc.blocks[bi].kind = target;
    }
}

static void rt_set_block_align(rt_state *st, uint8_t align) {
    rt_pos lo, hi;
    rt_sel_norm(st->caret, st->anchor, &lo, &hi);
    for (int bi = lo.blk; bi <= hi.blk; bi++) st->doc.blocks[bi].align = align;
}

static void rt_insert_hr(cui_ctx *ui, rt_state *st) {
    rt_delete_selection(ui, st);
    int bi = st->caret.blk;
    rt_block *B = &st->doc.blocks[bi];
    if (B->len == 0 && B->kind == RT_BK_P) {
        B->kind = RT_BK_HR;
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
}

static void rt_do_enter(cui_ctx *ui, rt_state *st, bool shift) {
    rt_delete_selection(ui, st);
    rt_block *B = &st->doc.blocks[st->caret.blk];
    if (B->kind == RT_BK_HR) {
        rt_doc_insert_block(ui, &st->doc, st->caret.blk + 1, RT_BK_P, RT_AL_LEFT);
        st->caret.blk++; st->caret.off = 0; st->anchor = st->caret;
        return;
    }
    if (B->kind == RT_BK_CODE) {
        /* double-Enter on empty trailing line exits code block */
        if (!shift && st->caret.off == B->len && B->len > 0 && B->text[B->len - 1] == '\n') {
            rt_block_delete(B, B->len - 1, B->len);
            rt_doc_insert_block(ui, &st->doc, st->caret.blk + 1, RT_BK_P, RT_AL_LEFT);
            st->caret.blk++; st->caret.off = 0; st->anchor = st->caret;
            return;
        }
        rt_block_insert(ui, B, st->caret.off, "\n", 1, rt_mark_default());
        st->caret.off++; st->anchor = st->caret;
        return;
    }
    if (shift) {
        rt_mark m = rt_mark_at_caret(st);
        rt_block_insert(ui, B, st->caret.off, "\n", 1, m);
        st->caret.off++; st->anchor = st->caret;
        return;
    }
    /* empty list item or empty quote exits back to paragraph */
    if (B->len == 0 && (B->kind == RT_BK_UL || B->kind == RT_BK_OL || B->kind == RT_BK_QUOTE)) {
        B->kind = RT_BK_P;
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
        }
        return true;
    }
    if (st->caret.off > 0) {
        int to = word ? cui__edit_word_left(B->text, st->caret.off) : cui__utf8_prev(B->text, st->caret.off);
        rt_block_delete(B, to, st->caret.off);
        st->caret.off = to;
        st->anchor = st->caret;
        st->has_active_mark = false;
        return true;
    }
    /* at offset 0 of a styled block: first convert back to paragraph */
    if (B->kind != RT_BK_P) {
        B->kind = RT_BK_P;
        return true;
    }
    if (st->caret.blk > 0) {
        rt_block *prev = &st->doc.blocks[st->caret.blk - 1];
        if (prev->kind == RT_BK_HR) {
            rt_doc_remove_block(ui, &st->doc, st->caret.blk - 1);
            st->caret.blk--;
            st->anchor = st->caret;
            return true;
        }
        int join_off = prev->len;
        if (B->len > 0) rt_block_insert_marks(ui, prev, prev->len, B->text, B->marks, B->len);
        rt_doc_remove_block(ui, &st->doc, st->caret.blk);
        st->caret.blk--;
        st->caret.off = join_off;
        st->anchor = st->caret;
        st->has_active_mark = false;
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
        }
        return true;
    }
    if (st->caret.off < B->len) {
        int to = word ? cui__edit_word_right(B->text, B->len, st->caret.off) : cui__utf8_next(B->text, B->len, st->caret.off);
        rt_block_delete(B, st->caret.off, to);
        st->has_active_mark = false;
        return true;
    }
    if (st->caret.blk + 1 < st->doc.count) {
        rt_block *nxt = &st->doc.blocks[st->caret.blk + 1];
        if (nxt->kind == RT_BK_HR) {
            rt_doc_remove_block(ui, &st->doc, st->caret.blk + 1);
            return true;
        }
        if (nxt->len > 0) rt_block_insert_marks(ui, B, B->len, nxt->text, nxt->marks, nxt->len);
        rt_doc_remove_block(ui, &st->doc, st->caret.blk + 1);
        st->has_active_mark = false;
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
        j = cui__utf8_next(B->text, B->len, i);
    }
    *a = i; *b = j;
}

/* ------------------------------------------------------------------------ */
/* Painting                                                                 */
/* ------------------------------------------------------------------------ */

typedef struct {
    cui_id body_id, scroll_id;
    const rt_lay *lay;
    /* deep-copied block metadata & text in frame memory so painting is isolated */
    int block_count;
    uint8_t *blk_kind;
    uint8_t *blk_align;
    char **blk_text;
    int *blk_len;
    bool focused, ro, empty;
    const char *placeholder;
    rt_pos caret, anchor;
    double sy, max_sy, caret_phase;
    float view_h, bar_t;
    bool bar_big;
    cui_color fg, fg2, link_c, code_bg, code_block_bg, quote_rail, rule_c, sel_c, caret_c, muted_c, bar_c, border_c;
} rt_paint_data;

static void rt_shear(cui_ctx *ui, int v0, float base) {
    cui_xform x = ui->dl.xform_stack[ui->dl.xform_depth - 1];
    float by = base * ui->scale * x.scale + x.oy;
    for (int v = v0; v < ui->dl.vtx_count; v++) ui->dl.vtx[v].x += RT_SHEAR * (by - ui->dl.vtx[v].y);
}

static cui_color rt_paint_mark_color(cui_ctx *ui, const rt_paint_data *p, rt_mark m, uint8_t bk) {
    if (m.link >= 0) return p->link_c;
    if (m.tone >= 1 && m.tone < 8) return cui__tone_color(ui, rt_palette[m.tone]);
    if (m.tone == 255) return cui__rgba(m.cr, m.cg, m.cb, 255);
    if (bk == RT_BK_QUOTE) return p->fg2;
    return p->fg;
}

static void rt_paint_body(cui_ctx *ui, cui_node *n, void *data) {
    rt_paint_data *p = data;
    const rt_lay *L = p->lay;
    cui_rect r = n->rect;
    cui_push_clip(ui, r);

    float scroll_y = (float)p->sy;
    rt_pos slo, shi;
    rt_sel_norm(p->caret, p->anchor, &slo, &shi);
    bool has_sel = rt_pos_cmp(slo, shi) != 0;

    /* 1. Block chrome (code block cards, quote rails, list markers, HR) */
    for (int bi = 0; bi < p->block_count; bi++) {
        const rt_vblock *vb = &L->blocks[bi];
        float by0 = r.y + vb->y0 - scroll_y;
        float by1 = r.y + vb->y1 - scroll_y;
        if (by1 < r.y - 4 || by0 > r.y + r.h + 4) continue;
        uint8_t bk = p->blk_kind[bi];

        if (bk == RT_BK_CODE) {
            cui_rect cr = { r.x + RT_PAD_X, by0, L->content_w, by1 - by0 };
            cui_draw_rect_border(ui, cr, CUI_CORNERS(6), p->code_block_bg, p->border_c, 1);
        } else if (bk == RT_BK_QUOTE) {
            cui_rect qr = { r.x + RT_PAD_X + 2, by0 + 2, 3.0f, CUI_MAX(4.0f, by1 - by0 - 4) };
            cui_draw_rect(ui, qr, CUI_CORNERS(1.5f), p->quote_rail);
        } else if (bk == RT_BK_HR) {
            float cy = by0 + (by1 - by0) * 0.5f;
            if (has_sel && bi >= slo.blk && bi <= shi.blk) {
                cui_draw_rect(ui, (cui_rect){ r.x + RT_PAD_X, by0 + 2, L->content_w, by1 - by0 - 4 }, CUI_CORNERS(3), p->sel_c);
            }
            cui_draw_rect(ui, (cui_rect){ r.x + RT_PAD_X, cy - 0.5f, L->content_w, 1.0f }, CUI_CORNERS(0), p->rule_c);
        } else if (bk == RT_BK_UL && vb->line_count > 0) {
            const rt_vline *fl = &L->lines[vb->first_line];
            cui_vec2 c = { r.x + RT_PAD_X + 10.0f, r.y + fl->y - scroll_y + fl->h * 0.5f };
            cui_draw_circle(ui, c, 2.6f, p->fg2);
        } else if (bk == RT_BK_OL && vb->line_count > 0) {
            const rt_vline *fl = &L->lines[vb->first_line];
            char num[16];
            snprintf(num, sizeof num, "%d.", vb->ol_num);
            float fh = cui__font_line_height(ui, L->fonts.reg, L->fonts.body_size);
            float nw = cui__text_width(ui, L->fonts.reg, L->fonts.body_size, num, -1, true);
            cui__draw_text_line(ui, L->fonts.reg, L->fonts.body_size,
                                r.x + vb->x_left - 6.0f - nw,
                                r.y + fl->y - scroll_y + (fl->h - fh) * 0.5f,
                                p->fg2, num, -1, true);
        }
    }

    /* 2. Placeholder when empty */
    if (p->empty && p->placeholder && p->placeholder[0] && L->line_count > 0) {
        const rt_vline *fl = &L->lines[0];
        float fh = cui__font_line_height(ui, L->fonts.reg, L->fonts.body_size);
        cui__draw_text_line(ui, L->fonts.reg, L->fonts.body_size,
                            r.x + L->blocks[0].x_left,
                            r.y + fl->y - scroll_y + (fl->h - fh) * 0.5f,
                            p->muted_c, p->placeholder, (int)strlen(p->placeholder), false);
    }

    /* 3. Selection highlights & text lines */
    int caret_line = p->focused && !p->ro && !has_sel ? rt_line_for_pos(L, p->caret) : -1;
    bool unshaped = ui->text_unshaped;
    ui->text_unshaped = true;

    for (int li = 0; li < L->line_count; li++) {
        const rt_vline *ln = &L->lines[li];
        float ly = r.y + ln->y - scroll_y;
        if (ly + ln->h < r.y - 4 || ly > r.y + r.h + 4) continue;
        int bi = ln->blk;
        uint8_t bk = p->blk_kind[bi];
        if (bk == RT_BK_HR) {
            if (li == caret_line) {
                float blink = 0.5f + 0.5f * cosf((float)p->caret_phase * 2.0f * CUI_PI / 1.06f);
                float a = (blink > 0.35f || p->caret_phase < 0.5) ? 1.0f : 0.0f;
                cui_draw_rect(ui, (cui_rect){ r.x + RT_PAD_X, ly + 2, 2.0f, ln->h - 4 }, CUI_CORNERS(1), cui_alpha(p->caret_c, a));
            }
            continue;
        }
        float x0 = r.x + L->blocks[bi].x_left;
        const char *btxt = p->blk_text[bi];

        /* selection band on this visual line */
        if (has_sel && bi >= slo.blk && bi <= shi.blk) {
            int b_lo = bi == slo.blk ? slo.off : 0;
            int b_hi = bi == shi.blk ? shi.off : p->blk_len[bi];
            int a0 = CUI_MAX(b_lo, ln->byte_start);
            int a1 = CUI_MIN(b_hi, ln->byte_end);
            bool extends = (bi < shi.blk) || (b_hi > ln->byte_end && li + 1 < L->line_count && L->lines[li + 1].blk == bi);
            if (a1 > a0 || (extends && b_lo <= ln->byte_end)) {
                /* measure selection bounds from segments */
                float sx0 = x0, sx1 = x0;
                if (ln->seg_count > 0) {
                    sx0 = x0 + L->segs[ln->seg_first].x;
                    sx1 = x0 + L->segs[ln->seg_first + ln->seg_count - 1].x + L->segs[ln->seg_first + ln->seg_count - 1].w;
                    for (int k = 0; k < ln->seg_count; k++) {
                        const rt_vseg *s = &L->segs[ln->seg_first + k];
                        bool si = false;
                        cui_font f = rt_seg_font(&L->fonts, bk, s->mark, &si);
                        float sz = rt_seg_size(&L->fonts, bk, s->mark);
                        float pad = (bk != RT_BK_CODE && (s->mark.flags & RT_M_CODE) && s->code_lead) ? rt_code_pad(L->fonts.body_size) : 0;
                        if (a0 >= s->off && a0 <= s->off + s->len)
                            sx0 = x0 + s->x + (a0 == s->off ? 0 : pad + cui__text_width(ui, f, sz, btxt + s->off, a0 - s->off, bk == RT_BK_CODE));
                        if (a1 >= s->off && a1 <= s->off + s->len)
                            sx1 = x0 + s->x + (a1 == s->off ? 0 : (a1 == s->off + s->len ? s->w : pad + cui__text_width(ui, f, sz, btxt + s->off, a1 - s->off, bk == RT_BK_CODE)));
                    }
                }
                if (extends) sx1 += 5.0f;
                if (sx1 > sx0) cui_draw_rect(ui, (cui_rect){ sx0, ly, sx1 - sx0, ln->h }, CUI_CORNERS(2), p->sel_c);
            }
        }

        /* draw styled segments */
        float base = r.y + ln->base_y - scroll_y;
        for (int k = 0; k < ln->seg_count; k++) {
            const rt_vseg *s = &L->segs[ln->seg_first + k];
            bool synth_it = false;
            cui_font font = rt_seg_font(&L->fonts, bk, s->mark, &synth_it);
            float sz = rt_seg_size(&L->fonts, bk, s->mark);
            cui_color col = rt_paint_mark_color(ui, p, s->mark, bk);
            float sx = x0 + s->x;
            float th = CUI_MAX(1.0f, sz / 13.0f);

            if (bk != RT_BK_CODE && (s->mark.flags & RT_M_CODE)) {
                float ch = sz * 1.48f;
                cui_draw_rect(ui, (cui_rect){ sx, ly + (ln->h - ch) * 0.5f, s->w, ch }, CUI_CORNERS(4), p->code_bg);
            }
            float tx = sx + ((bk != RT_BK_CODE && (s->mark.flags & RT_M_CODE) && s->code_lead) ? rt_code_pad(L->fonts.body_size) : 0);
            int v0 = ui->dl.vtx_count;
            cui__draw_text_line(ui, font, sz, tx, base - cui__font_ascent(ui, font, sz), col, btxt + s->off, s->len, bk == RT_BK_CODE);
            if (synth_it) rt_shear(ui, v0, base);
            if (s->mark.flags & RT_M_STRIKE) {
                cui_draw_rect(ui, (cui_rect){ sx, base - sz * 0.30f, s->w, th }, CUI_CORNERS(0), col);
            }
            if ((s->mark.flags & RT_M_UNDERLINE) || s->mark.link >= 0) {
                float ua = s->mark.link >= 0 && !(s->mark.flags & RT_M_UNDERLINE) ? 0.60f : 1.0f;
                cui_draw_rect(ui, (cui_rect){ sx, base + CUI_MAX(1.5f, sz * 0.14f), s->w, th }, CUI_CORNERS(0), cui_alpha(col, ua));
            }
        }

        /* caret */
        if (li == caret_line) {
            float blink = 0.5f + 0.5f * cosf((float)p->caret_phase * 2.0f * CUI_PI / 1.06f);
            float a = (blink > 0.35f || p->caret_phase < 0.5) ? 1.0f : 0.0f;
            float cx = x0;
            if (ln->seg_count == 0) {
                uint8_t al = p->blk_align[bi];
                if (al == RT_AL_CENTER) cx = x0 + L->blocks[bi].content_w * 0.5f;
                else if (al == RT_AL_RIGHT) cx = x0 + L->blocks[bi].content_w;
                else cx = x0;
            } else if (p->caret.off <= ln->byte_start) {
                cx = x0 + L->segs[ln->seg_first].x;
            } else {
                const rt_vseg *last = &L->segs[ln->seg_first + ln->seg_count - 1];
                cx = x0 + last->x + last->w;
                for (int k = 0; k < ln->seg_count; k++) {
                    const rt_vseg *s = &L->segs[ln->seg_first + k];
                    if (p->caret.off >= s->off && p->caret.off <= s->off + s->len) {
                        if (p->caret.off == s->off) cx = x0 + s->x;
                        else if (p->caret.off == s->off + s->len) cx = x0 + s->x + s->w;
                        else {
                            bool si = false;
                            cui_font f = rt_seg_font(&L->fonts, bk, s->mark, &si);
                            float sz = rt_seg_size(&L->fonts, bk, s->mark);
                            float pad = (bk != RT_BK_CODE && (s->mark.flags & RT_M_CODE) && s->code_lead) ? rt_code_pad(L->fonts.body_size) : 0;
                            cx = x0 + s->x + pad + cui__text_width(ui, f, sz, btxt + s->off, p->caret.off - s->off, bk == RT_BK_CODE);
                        }
                        break;
                    }
                }
            }
            float bsz = rt_block_font_size(&L->fonts, bk);
            cui_font bf = rt_block_is_heading(bk) ? L->fonts.bold : (bk == RT_BK_CODE ? L->fonts.mono : L->fonts.reg);
            float fh = cui__font_line_height(ui, bf, bsz);
            float cy = ly + (ln->h - fh) * 0.5f;
            float cl = roundf(cx * ui->scale) / ui->scale - 0.5f;
            cui_draw_rect(ui, (cui_rect){ cl, cy, 1.75f, fh }, CUI_CORNERS(0.75f), cui_alpha(p->caret_c, a));
        }
    }
    ui->text_unshaped = unshaped;

    /* 4. Vertical scrollbar */
    if (p->max_sy > 0.5 && p->bar_t > 0.01f) {
        float track_h = CUI_MAX(1.0f, r.h - 8.0f);
        float thumb_h = CUI_CLAMP(track_h * (r.h / (float)(r.h + p->max_sy)), 28.0f, track_h);
        float ty = r.y + 4.0f + (float)(p->sy / p->max_sy) * (track_h - thumb_h);
        float bw = p->bar_big ? 7.0f : 4.5f;
        float bx = r.x + r.w - bw - 3.0f;
        cui_draw_rect(ui, (cui_rect){ bx, ty, bw, thumb_h }, CUI_CORNERS(bw * 0.5f),
                      cui_alpha(p->bar_c, p->bar_t * (p->bar_big ? 0.55f : 0.30f)));
    }

    /* 5. Register scroll target for wheel events */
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

/* Custom glyphs for toolbar buttons not in Lucide (strikethrough, alignment) */
typedef struct { int anchor; int kind; cui_color c; } rt_tb_glyph;
enum { RT_G_STRIKE = 0, RT_G_AL_LEFT, RT_G_AL_CENTER, RT_G_AL_RIGHT, RT_G_AL_JUSTIFY };

static void rt_paint_tb_glyph(cui_ctx *ui, cui_node *n, void *data) {
    (void)n;
    rt_tb_glyph *g = data;
    const cui_node *a = &ui->nodes[g->anchor];
    cui_color c = g->c;
    c.a = (uint8_t)(c.a * a->opacity);
    if (g->kind == RT_G_STRIKE) {
        float cx = a->rect.x + a->rect.w * 0.5f;
        float cy = a->rect.y + a->rect.h * 0.5f;
        cui__draw_text_at(ui, CUI_FONT_MEDIUM, 13.5f, cx, cy, CUI__AT_CENTER, c, "S", false);
        cui_draw_rect(ui, (cui_rect){ cx - 6.0f, cy - 0.5f, 12.0f, 1.4f }, CUI_CORNERS(0.5f), c);
        return;
    }
    int ak = g->kind - RT_G_AL_LEFT;
    static const float spans[4][3][2] = {
        { { 3, 21 }, { 3, 15 }, { 3, 18 } },
        { { 3, 21 }, { 6, 18 }, { 5, 19 } },
        { { 3, 21 }, { 9, 21 }, { 6, 21 } },
        { { 3, 21 }, { 3, 21 }, { 3, 21 } },
    };
    float s = 15.0f / 24.0f;
    float ox = roundf(a->rect.x + a->rect.w * 0.5f) - 12 * s;
    float oy = roundf(a->rect.y + a->rect.h * 0.5f) - 12 * s;
    float t = 1.45f;
    for (int row = 0; row < 3; row++) {
        float x0 = ox + spans[ak][row][0] * s;
        float x1 = ox + spans[ak][row][1] * s;
        float y = oy + (6 + 6 * row) * s;
        cui_draw_rect(ui, (cui_rect){ x0, y - t * 0.5f, x1 - x0, t }, CUI_CORNERS(t * 0.5f), c);
    }
}

static void rt_tb_glyph_on(cui_ctx *ui, int anchor, int kind, cui_color c) {
    int m = cui__absolute(ui, 0, 0, 0, 0, 0);
    ui->nodes[m].abs_anchor = anchor;
    ui->nodes[m].flags |= CUI_NF_OVERLAY;
    rt_tb_glyph *g = CUI_PAINT_DATA(ui, rt_tb_glyph);
    g->anchor = anchor; g->kind = kind; g->c = c;
    ui->nodes[m].paint = rt_paint_tb_glyph;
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
    rt_lay lay;
    cui_rect br;
    bool known, focused, ro;
    bool mutated, reveal;
    bool open_link_req;
    double max_sy;
    float view_h;
    bool over_vbar;
    cui_interact lr;
    /* pre-edit transaction state for rollback & deferred undo push */
    int edit_kind;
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
        F->res->refused = true;
        return false;
    }
    if (new_len == F->st->html_len && memcmp(tmp, F->html, (size_t)new_len) == 0) {
        return true;
    }
    rt_undo_push(F->ui, F->st, F->html, F->edit_kind, F->edit_caret, F->edit_anchor);
    memcpy(F->html, tmp, (size_t)new_len + 1);
    F->st->html_len = new_len;
    F->st->html_hash = rt_hash_bytes(F->html, new_len);
    F->st->last_caret = F->st->caret;
    F->st->doc_gen++;
    if (F->st->src_dirty) { F->st->src_epoch++; F->st->src_dirty = false; }
    F->res->changed = true;
    F->mutated = true;
    F->reveal = true;
    return true;
}

static void rt_open_link_popover(rt_frame *F) {
    rt_state *st = F->st;
    rt_sel_norm(st->caret, st->anchor, &st->link_a, &st->link_b);
    st->link_gen = st->doc_gen;
    st->link_buf[0] = 0;
    /* pre-fill if selection or caret is on an existing link */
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
            rt_apply_link(ui, st, st->link_a, st->link_b, NULL);
            rt_commit(F);
            cui__popup_set(ui, F->link_pid, false);
            ui->focus = F->body_id;
        }
        cui_button_opts ab;
        memset(&ab, 0, sizeof ab);
        ab.size = CUI_SIZE_SM; ab.variant = CUI_BUTTON_PRIMARY; ab.disabled = !can_edit;
        if ((cui_button_ex(ui, "Apply", &ab) || (fl & CUI_SUBMITTED)) && can_edit) {
            rt_begin_edit(F, 3);
            rt_apply_link(ui, st, st->link_a, st->link_b, st->link_buf);
            rt_commit(F);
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
    {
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
                    rt_set_block_kind(st, styles[k].kind);
                    rt_commit(F);
                    ui->focus = F->body_id;
                }
            }
            cui__popup_end(ui);
        }
    }

    rt_tb_sep(ui);

    /* 2. Inline formatting: Bold, Italic, Underline, Strike, Inline Code */
    cur_m = rt_mark_at_caret(st);
    if (rt_tb_icon_btn(ui, "bold", CUI_ICON_BOLD, (cur_m.flags & RT_M_BOLD) != 0, dis, "Bold", "Ctrl B")) {
        rt_begin_edit(F, 3); rt_toggle_flag(st, RT_M_BOLD); rt_commit(F); ui->focus = F->body_id;
    }
    if (rt_tb_icon_btn(ui, "italic", CUI_ICON_ITALIC, (cur_m.flags & RT_M_ITALIC) != 0, dis, "Italic", "Ctrl I")) {
        rt_begin_edit(F, 3); rt_toggle_flag(st, RT_M_ITALIC); rt_commit(F); ui->focus = F->body_id;
    }
    if (rt_tb_icon_btn(ui, "under", CUI_ICON_UNDERLINE, (cur_m.flags & RT_M_UNDERLINE) != 0, dis, "Underline", "Ctrl U")) {
        rt_begin_edit(F, 3); rt_toggle_flag(st, RT_M_UNDERLINE); rt_commit(F); ui->focus = F->body_id;
    }
    {
        bool on = (cur_m.flags & RT_M_STRIKE) != 0;
        if (rt_tb_icon_btn(ui, "strike", "", on, dis, "Strikethrough", "Ctrl Shift X")) {
            rt_begin_edit(F, 3); rt_toggle_flag(st, RT_M_STRIKE); rt_commit(F); ui->focus = F->body_id;
        }
        rt_tb_glyph_on(ui, ui->last_node, RT_G_STRIKE, on ? cui__emphasis(ui) : CUI_C(ui, FOREGROUND));
    }
    if (rt_tb_icon_btn(ui, "code", CUI_ICON_CODE, (cur_m.flags & RT_M_CODE) != 0, dis, "Inline code", "Ctrl E")) {
        rt_begin_edit(F, 3); rt_toggle_flag(st, RT_M_CODE); rt_commit(F); ui->focus = F->body_id;
    }

    rt_tb_sep(ui);

    /* 3. Color swatch dropdown */
    {
        cur_m = rt_mark_at_caret(st);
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
                    rt_apply_tone(st, (uint8_t)k);
                    rt_commit(F);
                    cui__popup_set(ui, cpid, false);
                    ui->focus = F->body_id;
                }
            }
            cui__close(ui);
            cui__popup_end(ui);
        }
    }

    /* 4. Link button (popover itself is built outside the toolbar so Ctrl+K works with no_toolbar) */
    {
        cur_m = rt_mark_at_caret(st);
        cui_popup *lp = cui__popup_get(ui, F->link_pid, false);
        bool open = lp && lp->open;
        if (rt_tb_icon_btn(ui, "link", CUI_ICON_LINK, open || cur_m.link >= 0, dis, "Insert link", "Ctrl K")) {
            if (open) cui__popup_set(ui, F->link_pid, false);
            else rt_open_link_popover(F);
        }
        F->link_anchor_id = ui->last_id;
    }

    rt_tb_sep(ui);

    /* 5. Lists & HR */
    if (rt_tb_icon_btn(ui, "ul", CUI_ICON_LIST, rt_cur_block(st)->kind == RT_BK_UL, dis, "Bulleted list", NULL)) {
        rt_begin_edit(F, 3); rt_set_block_kind(st, RT_BK_UL); rt_commit(F); ui->focus = F->body_id;
    }
    if (rt_tb_icon_btn(ui, "ol", CUI_ICON_HASH, rt_cur_block(st)->kind == RT_BK_OL, dis, "Numbered list", NULL)) {
        rt_begin_edit(F, 3); rt_set_block_kind(st, RT_BK_OL); rt_commit(F); ui->focus = F->body_id;
    }
    if (rt_tb_icon_btn(ui, "hr", CUI_ICON_MINUS, false, dis, "Horizontal rule", NULL)) {
        rt_begin_edit(F, 3); rt_insert_hr(ui, st); rt_commit(F); ui->focus = F->body_id;
    }

    /* 6. Alignment dropdown */
    {
        int al = CUI_CLAMP((int)rt_cur_block(st)->align, 0, 3);
        cui_id apid = cui_make_id(ui, "al_pop") ^ 0xA119u;
        cui_popup *ap = cui__popup_get(ui, apid, false);
        bool open = ap && ap->open;
        if (dis && open) { cui__popup_set(ui, apid, false); open = false; }
        if (rt_tb_icon_btn(ui, "align", "", open || al != 0, dis, "Text alignment", NULL)) {
            cui__popup_set(ui, apid, !open);
        }
        cui_id atid = ui->last_id;
        rt_tb_glyph_on(ui, ui->last_node, RT_G_AL_LEFT + al, CUI_C(ui, FOREGROUND));
        if (cui__popup_begin(ui, apid, atid, CUI_PLACE_BOTTOM_START, 0, 4, 0, false)) {
            int row = cui__node_new(ui, 0);
            ui->nodes[row].dir = CUI_ROW; ui->nodes[row].gap = 2;
            cui__open(ui, row);
            static const char *const anames[4] = { "Align left", "Align center", "Align right", "Justify" };
            for (int k = 0; k < 4; k++) {
                char aid[16];
                snprintf(aid, sizeof aid, "al_%d", k);
                if (rt_tb_icon_btn(ui, aid, "", k == al, dis, anames[k], NULL) && !dis) {
                    rt_begin_edit(F, 3); rt_set_block_align(st, (uint8_t)k); rt_commit(F);
                    cui__popup_set(ui, apid, false);
                    ui->focus = F->body_id;
                }
                rt_tb_glyph_on(ui, ui->last_node, RT_G_AL_LEFT + k, CUI_C(ui, FOREGROUND));
            }
            cui__close(ui);
            cui__popup_end(ui);
        }
    }

    rt_tb_sep(ui);

    /* 7. Undo / Redo */
    bool can_undo = !dis && st->undo_pos > 0;
    bool can_redo = !dis && st->undo_pos + 1 < st->undo_count;
    if (rt_tb_icon_btn(ui, "undo", CUI_ICON_UNDO_2, false, !can_undo, "Undo", "Ctrl Z")) {
        if (rt_undo_step(ui, st, F->html, F->cap, false, &F->res->refused)) { F->res->changed = true; F->mutated = true; F->reveal = true; }
        ui->focus = F->body_id;
    }
    if (rt_tb_icon_btn(ui, "redo", CUI_ICON_REDO_2, false, !can_redo, "Redo", "Ctrl Y")) {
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
                /* re-parse any changes made in HTML source mode */
                int n = (int)strlen(F->html);
                uint64_t nh = rt_hash_bytes(F->html, n);
                if (n != st->html_len || nh != st->html_hash) {
                    rt_clear_undo(ui, st);
                    st->doc_gen++;
                }
                rt_parse_html(ui, &st->doc, F->html, n);
                st->caret = rt_pos_clamp(&st->doc, st->caret);
                st->anchor = rt_pos_clamp(&st->doc, st->anchor);
                st->has_active_mark = false;
                st->html_len = n;
                st->html_hash = nh;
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
        rt_hit_doc(ui, &F->lay, &st->doc, ui->mx - F->br.x, ui->my - F->br.y + (float)st->sy, &hlink);
        if (hlink >= 0 && (prim || F->ro)) {
            cui__set_cursor(ui, CUI_CURSOR_HAND);
            cui__tooltip_passive(ui, F->body_id, st->doc.links[hlink]);
        } else {
            cui__set_cursor(ui, CUI_CURSOR_TEXT);
        }
    }

    /* wheel scroll */
    if (ui->scroll_target == F->scroll_id && ui->scroll_dy != 0) {
        st->sy = CUI_CLAMP(st->sy - (double)ui->scroll_dy * 42.0, 0.0, F->max_sy);
        st->last_activity = ui->time;
        ui->scroll_dy = 0;
    }

    /* scrollbar drag */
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

    /* text click & drag */
    if (press_edge && F->known) {
        ui->focus = F->body_id;
        ui->caret_time = ui->time;
        int16_t hlink = -1;
        rt_pos hit = rt_hit_doc(ui, &F->lay, &st->doc, ui->mx - F->br.x, ui->my - F->br.y + (float)st->sy, &hlink);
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
            rt_pos hit = rt_hit_doc(ui, &F->lay, &st->doc, ui->mx - F->br.x, ui->my - F->br.y + (float)st->sy, NULL);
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
            /* auto-scroll while dragging outside viewport */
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

static void rt_handle_keys(rt_frame *F) {
    cui_ctx *ui = F->ui;
    rt_state *st = F->st;
    ui->edit = (struct cui_edit_state *)(void *)st;
    if (cui__keys_covered(ui)) return;

    int mods = ui->mods;
    bool shift = (mods & CUI_MOD_SHIFT) != 0;
    bool prim = (mods & CUI_MOD_PRIMARY) != 0;
#if defined(__APPLE__)
    bool word_mod = (mods & CUI_MOD_ALT) != 0;
#else
    bool word_mod = (mods & CUI_MOD_CTRL) != 0;
#endif
    rt_pos before_c = st->caret, before_a = st->anchor;
    bool moved_v = false;

    /* Selection & Navigation */
    if (prim && cui_key_pressed(ui, CUI_KEY_A)) {
        st->anchor.blk = 0; st->anchor.off = 0;
        st->caret.blk = st->doc.count - 1;
        st->caret.off = st->doc.blocks[st->caret.blk].len;
        st->has_active_mark = false;
    }

    for (int rep = ui->kpressed[CUI_KEY_LEFT]; rep > 0; rep--) {
        if (!shift && rt_pos_cmp(st->caret, st->anchor) != 0) {
            rt_pos lo, hi; rt_sel_norm(st->caret, st->anchor, &lo, &hi);
            rt_move_pos(F, lo, false);
        } else if (st->caret.off > 0) {
            const rt_block *B = &st->doc.blocks[st->caret.blk];
            rt_pos to = st->caret;
            to.off = word_mod ? cui__edit_word_left(B->text, to.off) : cui__utf8_prev(B->text, to.off);
            rt_move_pos(F, to, shift);
        } else if (st->caret.blk > 0) {
            rt_pos to = { st->caret.blk - 1, st->doc.blocks[st->caret.blk - 1].len };
            rt_move_pos(F, to, shift);
        }
    }
    for (int rep = ui->kpressed[CUI_KEY_RIGHT]; rep > 0; rep--) {
        const rt_block *B = &st->doc.blocks[st->caret.blk];
        if (!shift && rt_pos_cmp(st->caret, st->anchor) != 0) {
            rt_pos lo, hi; rt_sel_norm(st->caret, st->anchor, &lo, &hi);
            rt_move_pos(F, hi, false);
        } else if (st->caret.off < B->len) {
            rt_pos to = st->caret;
            to.off = word_mod ? cui__edit_word_right(B->text, B->len, to.off) : cui__utf8_next(B->text, B->len, to.off);
            rt_move_pos(F, to, shift);
        } else if (st->caret.blk + 1 < st->doc.count) {
            rt_pos to = { st->caret.blk + 1, 0 };
            rt_move_pos(F, to, shift);
        }
    }

    int vdelta = (int)ui->kpressed[CUI_KEY_DOWN] - (int)ui->kpressed[CUI_KEY_UP];
    int pdelta = (int)ui->kpressed[CUI_KEY_PAGE_DOWN] - (int)ui->kpressed[CUI_KEY_PAGE_UP];
    if (pdelta != 0) {
        int step = CUI_MAX(1, (int)(F->view_h / CUI_MAX(14.0f, F->lay.fonts.body_size * 1.55f)));
        vdelta += pdelta * step;
    }
    if (vdelta != 0 && F->lay.line_count > 0) {
        moved_v = true;
        int li = rt_line_for_pos(&F->lay, st->caret);
        if (!st->has_pref_x) {
            st->pref_x = rt_x_in_line(ui, &F->lay, &st->doc, li, st->caret.off);
            st->has_pref_x = true;
        }
        int nli = CUI_CLAMP(li + vdelta, 0, F->lay.line_count - 1);
        rt_pos to;
        to.blk = F->lay.lines[nli].blk;
        to.off = rt_hit_in_line(ui, &F->lay, &st->doc, nli, st->pref_x);
        rt_move_pos(F, to, shift);
    }

    if (cui_key_pressed(ui, CUI_KEY_HOME)) {
        if (prim) { rt_pos to = { 0, 0 }; rt_move_pos(F, to, shift); }
        else if (F->lay.line_count > 0) {
            int li = rt_line_for_pos(&F->lay, st->caret);
            rt_pos to = { F->lay.lines[li].blk, F->lay.lines[li].byte_start };
            rt_move_pos(F, to, shift);
        }
    }
    if (cui_key_pressed(ui, CUI_KEY_END)) {
        if (prim) { rt_pos to = { st->doc.count - 1, st->doc.blocks[st->doc.count - 1].len }; rt_move_pos(F, to, shift); }
        else if (F->lay.line_count > 0) {
            int li = rt_line_for_pos(&F->lay, st->caret);
            rt_pos to = { F->lay.lines[li].blk, F->lay.lines[li].byte_end };
            rt_move_pos(F, to, shift);
        }
    }

    /* Clipboard: Copy / Cut (exclude Shift so Ctrl+Shift+X dispatches to Strikethrough) */
    if (prim && !shift && (cui_key_pressed(ui, CUI_KEY_C) || (cui_key_pressed(ui, CUI_KEY_X) && !F->ro))) {
        rt_pos lo, hi; rt_sel_norm(st->caret, st->anchor, &lo, &hi);
        if (rt_pos_cmp(lo, hi) != 0) {
            char *plain = rt_extract_plain(ui, &st->doc, lo, hi, false);
            char *rhtml = rt_serialize_range_html(ui, &st->doc, lo, hi);
            cui__free(ui, st->clip_plain); st->clip_plain = plain;
            cui__free(ui, st->clip_html); st->clip_html = rhtml;
            if (ui->platform.set_clipboard) ui->platform.set_clipboard(ui->platform.user, plain);
            if (cui_key_pressed(ui, CUI_KEY_X)) {
                rt_begin_edit(F, 3);
                rt_delete_selection(ui, st);
                rt_commit(F);
            }
        }
    }

    if (!F->ro) {
        /* Undo / Redo */
        if (prim && cui_key_pressed(ui, CUI_KEY_Z)) {
            if (rt_undo_step(ui, st, F->html, F->cap, shift, &F->res->refused)) { F->res->changed = true; F->mutated = true; F->reveal = true; }
        } else if (prim && !shift && cui_key_pressed(ui, CUI_KEY_Y)) {
            if (rt_undo_step(ui, st, F->html, F->cap, true, &F->res->refused)) { F->res->changed = true; F->mutated = true; F->reveal = true; }
        }

        /* Formatting shortcuts */
        if (prim && !shift && cui_key_pressed(ui, CUI_KEY_B)) { rt_begin_edit(F, 3); rt_toggle_flag(st, RT_M_BOLD); rt_commit(F); }
        if (prim && !shift && cui_key_pressed(ui, CUI_KEY_I)) { rt_begin_edit(F, 3); rt_toggle_flag(st, RT_M_ITALIC); rt_commit(F); }
        if (prim && !shift && cui_key_pressed(ui, CUI_KEY_U)) { rt_begin_edit(F, 3); rt_toggle_flag(st, RT_M_UNDERLINE); rt_commit(F); }
        if (prim && shift && cui_key_pressed(ui, CUI_KEY_X)) { rt_begin_edit(F, 3); rt_toggle_flag(st, RT_M_STRIKE); rt_commit(F); }
        if (prim && !shift && cui_key_pressed(ui, CUI_KEY_E)) { rt_begin_edit(F, 3); rt_toggle_flag(st, RT_M_CODE); rt_commit(F); }
        if (prim && !shift && cui_key_pressed(ui, CUI_KEY_K)) { F->open_link_req = true; }

        /* Paste (Ctrl+Shift+V forces plain-text paste) */
        if (prim && cui_key_pressed(ui, CUI_KEY_V) && ui->platform.get_clipboard) {
            const char *clip = ui->platform.get_clipboard(ui->platform.user);
            if (clip && clip[0]) {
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

        /* Backspace / Delete / Enter / Tab / Text input */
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
        if (cui_key_pressed(ui, CUI_KEY_TAB) && st->doc.blocks[st->caret.blk].kind == RT_BK_CODE) {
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
    }

    if (rt_pos_cmp(st->caret, before_c) != 0 || rt_pos_cmp(st->anchor, before_a) != 0 || F->mutated) {
        ui->caret_time = ui->time;
        if (!moved_v) st->has_pref_x = false;
    }
    if (!F->ro && st->doc.blocks[st->caret.blk].kind == RT_BK_CODE) ui->tab_owner = F->body_id;
}

static void rt_count_stats(const rt_doc *d, int *words, int *chars) {
    int w = 0, c = 0;
    for (int bi = 0; bi < d->count; bi++) {
        const rt_block *B = &d->blocks[bi];
        bool in_w = false;
        for (int i = 0; i < B->len; i++) {
            unsigned char ch = (unsigned char)B->text[i];
            if ((ch & 0xC0) != 0x80) c++;
            if (rt_ws(ch)) { in_w = false; }
            else if (!in_w) { in_w = true; w++; }
        }
    }
    *words = w; *chars = c;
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
    if (!memchr(html, 0, cap)) html[cap - 1] = 0;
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

    /* sync from external HTML buffer if changed */
    int cur_len = (int)strlen(html);
    uint64_t cur_hash = rt_hash_bytes(html, cur_len);
    if (!st->synced || cur_len != st->html_len || cur_hash != st->html_hash) {
        if (st->synced) {
            rt_clear_undo(ui, st);
            rt_clear_clip(ui, st);
            st->doc_gen++;
            cui_popup *lp = cui__popup_get(ui, F.link_pid, false);
            if (lp && lp->open) { cui__popup_set(ui, F.link_pid, false); st->link_focus = false; }
            if (st->src_dirty) { st->src_epoch++; st->src_dirty = false; }
        }
        rt_parse_html(ui, &st->doc, html, cur_len);
        st->caret = rt_pos_clamp(&st->doc, st->caret);
        st->anchor = rt_pos_clamp(&st->doc, st->anchor);
        st->drag_unit = 0;
        st->html_len = cur_len;
        st->html_hash = cur_hash;
        st->synced = true;
        st->has_active_mark = false;
    }

    rt_fonts fonts;
    fonts.reg = o->font_regular > 0 ? o->font_regular : CUI_FONT_BODY;
    fonts.bold = o->font_bold > 0 ? o->font_bold : CUI_FONT_MEDIUM;
    fonts.italic = o->font_italic;
    fonts.bold_italic = o->font_bold_italic;
    fonts.mono = o->font_mono > 0 ? o->font_mono : CUI_FONT_MONO;
    fonts.body_size = cui__fs(ui, o->size > 0 ? o->size : 14.0f);

    float h_opt = o->height > 0 ? o->height : 360.0f;
    F.br = cui__prev_rect(ui, F.body_id);
    F.known = cui__has_prev_rect(ui, F.body_id) && F.br.w > 0;
    if (!F.known) {
        F.br.w = 560; F.br.h = CUI_MAX(120.0f, h_opt - 44.0f);
        if (!st->source_mode) ui->animating = true;
    }
    F.view_h = CUI_MAX(40.0f, F.br.h);

    /* layout before input (for hit-testing and vertical motion) */
    if (!st->source_mode) {
        rt_build_layout(ui, &st->doc, &fonts, F.br.w - 2 * RT_PAD_X - RT_BAR_W, &F.lay);
        F.max_sy = CUI_MAX(0.0, (double)F.lay.total_h - (double)F.view_h);
        st->sy = CUI_CLAMP(st->sy, 0.0, F.max_sy);

        rt_handle_pointer(&F);
        F.focused = ui->focus == F.body_id;
        if (F.focused) rt_handle_keys(&F);
    }

    /* build outer container */
    bool dark = ui->mode == CUI_THEME_DARK;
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
        char src_id[32];
        snprintf(src_id, sizeof src_id, "html_src_%u", st->src_epoch);
        cui_push_id(ui, id_str);
        cui_code_editor_opts co;
        memset(&co, 0, sizeof co);
        co.lang = "html";
        co.height = -1;
        co.read_only = F.ro;
        co.autofocus = st->src_autofocus;
        st->src_autofocus = false;
        co.placeholder = o->placeholder ? o->placeholder : "<p>Enter HTML...</p>";
        cui_code_editor_result cr = cui_code_editor_ex(ui, src_id, html, cap, &co);
        cui_pop_id(ui);
        res.changed = cr.changed;
        res.refused = cr.refused;
        res.focused = cr.focused;
        if (cr.changed) {
            int n = (int)strlen(html);
            st->src_dirty = true;
            rt_clear_undo(ui, st);
            rt_clear_clip(ui, st);
            st->doc_gen++;
            rt_parse_html(ui, &st->doc, html, n);
            st->caret = rt_pos_clamp(&st->doc, st->caret);
            st->anchor = rt_pos_clamp(&st->doc, st->anchor);
            st->drag_unit = 0;
            st->has_active_mark = false;
            st->html_len = n;
            st->html_hash = rt_hash_bytes(html, n);
        }
    } else {
        /* re-layout after mutations or mode switch (e.g. HTML source -> Visual) */
        if (F.mutated || !F.lay.blocks) {
            if (!F.known) ui->animating = true;
            rt_build_layout(ui, &st->doc, &fonts, F.br.w - 2 * RT_PAD_X - RT_BAR_W, &F.lay);
            F.max_sy = CUI_MAX(0.0, (double)F.lay.total_h - (double)F.view_h);
        }
        /* reveal caret in scroll viewport */
        if (F.reveal && F.lay.line_count > 0) {
            int cl = rt_line_for_pos(&F.lay, st->caret);
            const rt_vline *ln = &F.lay.lines[cl];
            if ((double)ln->y < st->sy + 12.0) st->sy = CUI_MAX(0.0, (double)ln->y - 12.0);
            else if ((double)(ln->y + ln->h) > st->sy + (double)F.view_h - 12.0)
                st->sy = (double)(ln->y + ln->h) - (double)F.view_h + 12.0;
        }
        st->sy = CUI_CLAMP(st->sy, 0.0, F.max_sy);

        /* IME position */
        if (F.focused && ui->platform.set_text_input_rect && F.lay.line_count > 0) {
            int cl = rt_line_for_pos(&F.lay, st->caret);
            const rt_vline *ln = &F.lay.lines[cl];
            float cx = F.br.x + rt_x_in_line(ui, &F.lay, &st->doc, cl, st->caret.off);
            cui_rect cr = { cx, F.br.y + ln->y - (float)st->sy, 1.5f, ln->h };
            ui->platform.set_text_input_rect(ui->platform.user, cr);
        }
        if (F.focused) cui__wakeup_after(ui, 0.53f);

        /* build body node + isolated paint snapshot in frame memory */
        int body = cui__node_new(ui, F.body_id);
        cui_node *bdn = &ui->nodes[body];
        bdn->w = CUI_FILL; bdn->h = CUI_FILL;
        cui__mark_interactive(ui, body, CUI_IF_FOCUSABLE | CUI_IF_DRAG);

        rt_paint_data *pd = CUI_PAINT_DATA(ui, rt_paint_data);
        memset(pd, 0, sizeof *pd);
        pd->body_id = F.body_id;
        pd->scroll_id = F.scroll_id;
        rt_lay *lay_copy = CUI_PAINT_DATA(ui, rt_lay);
        *lay_copy = F.lay;
        pd->lay = lay_copy;
        pd->block_count = st->doc.count;
        pd->blk_kind = cui__frame_alloc(ui, (size_t)CUI_MAX(1, st->doc.count));
        pd->blk_align = cui__frame_alloc(ui, (size_t)CUI_MAX(1, st->doc.count));
        pd->blk_text = cui__frame_alloc(ui, (size_t)CUI_MAX(1, st->doc.count) * sizeof(char *));
        pd->blk_len = cui__frame_alloc(ui, (size_t)CUI_MAX(1, st->doc.count) * sizeof(int));
        for (int bi = 0; bi < st->doc.count; bi++) {
            pd->blk_kind[bi] = st->doc.blocks[bi].kind;
            pd->blk_align[bi] = st->doc.blocks[bi].align;
            pd->blk_len[bi] = st->doc.blocks[bi].len;
            pd->blk_text[bi] = st->doc.blocks[bi].len > 0 ? cui__frame_strdup(ui, st->doc.blocks[bi].text, st->doc.blocks[bi].len) : "";
        }
        pd->focused = F.focused;
        pd->ro = F.ro;
        pd->empty = st->doc.count == 1 && st->doc.blocks[0].kind == RT_BK_P && st->doc.blocks[0].len == 0;
        pd->placeholder = o->placeholder;
        pd->caret = st->caret;
        pd->anchor = st->anchor;
        pd->sy = st->sy;
        pd->max_sy = F.max_sy;
        pd->view_h = F.view_h;
        pd->caret_phase = ui->time - ui->caret_time;

        cui_color fg = CUI_C(ui, FOREGROUND);
        cui_color acc = ui->accent == CUI_ACCENT_NEUTRAL ? cui_oklch(0.6f, 0.13f, 250, 1) : CUI_C(ui, ACCENT);
        pd->fg = fg;
        pd->fg2 = CUI_C(ui, TEXT_SECONDARY);
        pd->link_c = cui_mix(CUI_C(ui, ACCENT_STRONG), fg, ui->accent == CUI_ACCENT_NEUTRAL ? 1.0f : 0.0f);
        pd->code_bg = CUI_C(ui, ACTIVE);
        pd->code_block_bg = dark ? cui_mix(CUI_C(ui, SURFACE), CUI_C(ui, BACKGROUND), 0.45f) : CUI_C(ui, SURFACE_MUTED);
        pd->quote_rail = cui_mix(CUI_C(ui, BORDER), CUI_C(ui, BORDER_STRONG), 0.55f);
        pd->rule_c = CUI_C(ui, BORDER);
        pd->sel_c = cui_alpha(acc, F.focused ? (dark ? 0.30f : 0.24f) : (dark ? 0.14f : 0.10f));
        pd->caret_c = ui->accent == CUI_ACCENT_NEUTRAL ? fg : CUI_C(ui, ACCENT);
        pd->muted_c = CUI_C(ui, TEXT_MUTED);
        pd->bar_c = ui->accent == CUI_ACCENT_NEUTRAL ? fg : CUI_C(ui, ACCENT);
        pd->border_c = CUI_C(ui, BORDER);

        bool recent = st->last_activity > 0 && ui->time - st->last_activity < 0.9;
        bool vb = F.over_vbar && (F.lr.hovered || st->bar_drag);
        bool show_bar = recent || vb || st->bar_drag || (F.lr.hovered && F.max_sy > 0.5);
        if (recent) cui__wakeup_after(ui, (float)(0.9 - (ui->time - st->last_activity)) + 0.01f);
        cui__tween(ui, &st->bar_t, show_bar ? 1.0f : 0.0f, show_bar ? 0.12f : 0.3f);
        pd->bar_t = st->bar_t;
        pd->bar_big = vb || st->bar_drag;

        bdn->paint = rt_paint_body;
        bdn->paint_data = pd;

        res.focused = (ui->focus == F.body_id);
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
    res.block_count = st->doc.count;
    rt_count_stats(&st->doc, &res.word_count, &res.char_count);
    res.html_length = st->html_len;
    return res;
}
