/* Markdown view: a CommonMark-ish subset rendered as native content.
 *
 * The text is parsed every frame straight from the caller's buffer. Blocks are
 * found line by line (containers strip their prefixes into new line lists that
 * still point into the text), inline styles come from a delimiter stack, and
 * each paragraph is wrapped by hand, since one line mixes fonts, into a single
 * painted node with an invisible hit box per link. Code blocks and tables are
 * drawn by cui_code_block and cui_table. Memory comes from the frame arena. */
#include "cui_internal.h"


#define MD_MAX_DEPTH 12      /* containers nested deeper show as text */
#define MD_WINDOW 64         /* how far back a closing * or _ looks for its opener */
#define MD_MAX_RUN 64        /* longer runs of * _ ~ are plain text */
#define MD_MAX_TICKS 32      /* longer runs of backticks are plain text */
#define MD_MAX_COLS CUI__MD_MAX_COLS   /* table columns beyond this are dropped */

/* ------------------------------------------------------------------------ */
/* Lines                                                                    */
/* ------------------------------------------------------------------------ */

typedef struct { const char *s; int len, off; } md_line;   /* off: byte offset of s in the text */

static bool md_sp(char c) { return c == ' ' || c == '\t'; }

static int md_indent(md_line L, int *bytes) {
    int col = 0, i = 0;
    while (i < L.len && md_sp(L.s[i])) { col = L.s[i] == '\t' ? (col / 4 + 1) * 4 : col + 1; i++; }
    if (bytes) *bytes = i;
    return col;
}
static bool md_blank(md_line L) {
    for (int i = 0; i < L.len; i++) if (!md_sp(L.s[i])) return false;
    return true;
}
static md_line md_skip(md_line L, int bytes) {
    if (bytes > L.len) bytes = L.len;
    L.s += bytes; L.len -= bytes; L.off += bytes;
    return L;
}
static md_line md_strip_cols(md_line L, int cols) {
    int col = 0, i = 0;
    while (i < L.len && col < cols && md_sp(L.s[i])) { col = L.s[i] == '\t' ? (col / 4 + 1) * 4 : col + 1; i++; }
    return md_skip(L, i);
}
static md_line md_trim(md_line L) {
    int b;
    md_indent(L, &b);
    L = md_skip(L, b);
    while (L.len > 0 && md_sp(L.s[L.len - 1])) L.len--;
    return L;
}
static bool md_has(md_line L, char c) { return L.len > 0 && memchr(L.s, c, (size_t)L.len) != NULL; }

/* ------------------------------------------------------------------------ */
/* Inline parsing                                                           */
/* ------------------------------------------------------------------------ */

enum { MS_STRONG = 1, MS_EM = 2, MS_STRIKE = 4, MS_CODE = 8, MS_BREAK = 16, MS_HTML = 32, MS_IN_HTML = 64, MS_KEY = 128 };   /* a tag; text in one; text in <kbd> */
typedef struct { const char *p; int len; uint8_t style; int link; const char *src; int src_len; uint8_t html, pads; int key; } md_run;   /* src: an entity as it is written, when p is its character; html: the token kind in a tag;
                                                                     * pads: 1 before and 2 after it, inside of its box; key: the number of its <kbd>, from 1 */
typedef struct { const char *url; int len; const char *from, *to, *text_to; bool www, pending, autolink; } md_link;   /* from, to: all of its source; text_to: where the text of a [link]() ends */
typedef struct { md_run *runs; int nruns; md_link *links; int nlinks; } md_inline;

enum { TK_TXT, TK_DELIM, TK_CODE, TK_BR, TK_LOPEN, TK_LCLOSE, TK_AUTO };
typedef struct {
    const char *p; int len;
    uint8_t kind, ch, can_open, can_close, hidden, image;
    int16_t count, orig;
    int8_t pre[3], post[3];   /* strong, em, strike: closes before / opens after this token */
    int link;
    const char *src; int src_len;   /* of an entity: as it is written */
} md_tok;

static bool md_ws(unsigned char c) { return c == 0 || c == ' ' || c == '\t' || c == '\n' || c == '\r'; }
static bool md_punct(unsigned char c) { return (c >= 33 && c <= 47) || (c >= 58 && c <= 64) || (c >= 91 && c <= 96) || (c >= 123 && c <= 126); }
static bool md_url_lead(unsigned char c) { return md_ws(c) || c == '(' || c == '*' || c == '_' || c == '~' || c == '"' || c == '\''; }

typedef struct { md_tok *t; int n, cap; } md_toks;
static md_tok *md_add(md_toks *T, int kind, const char *p, int len) {
    if (T->n >= T->cap) return NULL;
    md_tok *t = &T->t[T->n++];
    memset(t, 0, sizeof *t);
    t->kind = (uint8_t)kind; t->p = p; t->len = len; t->link = -1;
    return t;
}

/* (destination "title") after a ]. Returns 1 and the end, 0 when it is not a
 * link, -1 when the text ends first. */
static int md_link_dest(const char *s, int n, int at, const char **url, int *ulen, int *end) {
    if (at >= n) return -1;
    if (s[at] != '(') return 0;
    int j = at + 1;
    while (j < n && md_ws((unsigned char)s[j])) j++;
    if (j >= n) return -1;
    int us = j, ue;
    if (s[j] == '<') {
        us = ++j;
        while (j < n && s[j] != '>' && s[j] != '\n') { if (s[j] == '\\' && j + 1 < n) j++; j++; }
        if (j >= n) return -1;
        if (s[j] != '>') return 0;
        ue = j++;
    } else {
        int depth = 0;
        while (j < n && !md_ws((unsigned char)s[j])) {
            if (s[j] == '\\' && j + 1 < n) { j += 2; continue; }
            if (s[j] == '(') { if (++depth > 32) return 0; }
            else if (s[j] == ')') { if (depth == 0) break; depth--; }
            j++;
        }
        if (j >= n) return -1;
        ue = j;
    }
    while (j < n && md_ws((unsigned char)s[j])) j++;
    if (j >= n) return -1;
    if (s[j] == '"' || s[j] == '\'' || s[j] == '(') {
        char q = s[j] == '(' ? ')' : s[j];
        j++;
        while (j < n && s[j] != q) { if (s[j] == '\\' && j + 1 < n) j++; j++; }
        if (j >= n) return -1;
        j++;
        while (j < n && md_ws((unsigned char)s[j])) j++;
        if (j >= n) return -1;
    }
    if (s[j] != ')') return 0;
    *url = s + us; *ulen = ue - us; *end = j + 1;
    return 1;
}

/* <scheme:...> autolink: index of the closing >, or -1 */
static int md_autolink(const char *s, int n, int i) {
    int j = i + 1, k = 0;
    if (j >= n || !((s[j] >= 'a' && s[j] <= 'z') || (s[j] >= 'A' && s[j] <= 'Z'))) return -1;
    while (j < n && k < 32 && ((s[j] >= 'a' && s[j] <= 'z') || (s[j] >= 'A' && s[j] <= 'Z') || (s[j] >= '0' && s[j] <= '9') ||
                               s[j] == '+' || s[j] == '.' || s[j] == '-')) { j++; k++; }
    if (k < 2 || j >= n || s[j] != ':') return -1;
    while (j < n && s[j] != '>' && s[j] != '<' && !md_ws((unsigned char)s[j])) j++;
    return j < n && s[j] == '>' ? j : -1;
}

/* <br>, <br/>, <br />: end of the tag, or -1 */
static int md_br_tag(const char *s, int n, int i) {
    if (i + 3 >= n || (s[i + 1] != 'b' && s[i + 1] != 'B') || (s[i + 2] != 'r' && s[i + 2] != 'R')) return -1;
    int j = i + 3;
    while (j < n && s[j] == ' ') j++;
    if (j < n && s[j] == '/') j++;
    return j < n && s[j] == '>' ? j + 1 : -1;
}

static int md_indent_bytes(md_line L) { int b; md_indent(L, &b); return b; }
static bool md_comment_mark(const char *s, int n) { return n >= 4 && !memcmp(s, "<!--", 4); }
/* Where the next comment ends at or after i, behind its -->; -1: it does not. */
static int md_comment_end(const char *s, int n, int i) {
    for (; i + 3 <= n; i++) if (s[i] == '-' && s[i + 1] == '-' && s[i + 2] == '>') return i + 3;
    return -1;
}

/* bare https://, http:// and www. links: end of the URL, or i */
static int md_bare_url(const char *s, int n, int i, bool *www) {
    int pre = 0;
    if (n - i > 8 && !strncmp(s + i, "https://", 8)) pre = 8;
    else if (n - i > 7 && !strncmp(s + i, "http://", 7)) pre = 7;
    else if (n - i > 4 && !strncmp(s + i, "www.", 4)) { pre = 4; *www = true; }
    if (!pre) return i;
    int e = i + pre;
    /* quotes and brackets are in no URL, but behind it in HTML: <a href="https://a.b">; a ' can be, unless it also stands in front */
    char quote = i > 0 && s[i - 1] == '\'' ? '\'' : '"';
    while (e < n && !md_ws((unsigned char)s[e]) && !strchr("<>\"", s[e]) && s[e] != quote) e++;
    while (e > i + pre && strchr("?!.,:*_~'\";", s[e - 1])) e--;
    if (e > i + pre && s[e - 1] == ')') {
        int open = 0, close = 0;
        for (int k = i; k < e; k++) { if (s[k] == '(') open++; else if (s[k] == ')') close++; }
        if (close > open) e--;
    }
    return e > i + pre ? e : i;
}

static void md_emit(md_run *runs, int *nr, const char *p, int len, int style, int link) {
    if (len <= 0 && !(style & MS_BREAK)) return;
    if (*nr > 0 && !(style & MS_BREAK)) {
        md_run *q = &runs[*nr - 1];
        if (q->style == style && q->link == link && q->p + q->len == p) { q->len += len; return; }
    }
    md_run *r = &runs[(*nr)++];
    r->p = p; r->len = len; r->style = (uint8_t)style; r->link = link;
    r->src = NULL; r->src_len = 0; r->html = 0;
    r->pads = style & MS_CODE ? 3 : 0; r->key = 0;
}

/* Parses inline markdown into styled runs. tail: the text is still arriving
 * and this is its end, so unclosed markers render as if closed. source: for the
 * editor, where comments are text. */
static md_inline md_parse_inline(cui_ctx *ui, const char *s, int n, bool tail, bool source) {
    md_inline out;
    memset(&out, 0, sizeof out);
    if (n <= 0) return out;
    int specials = 0;
    for (int i = 0; i < n; i++) {
        char c = s[i];
        if (c == '*' || c == '_' || c == '~' || c == '`' || c == '[' || c == ']' || c == '!' || c == '\\' || c == '<' || c == '&' || c == '\n') specials++;
        else if ((c == 'h' || c == 'w') && (i == 0 || md_url_lead((unsigned char)s[i - 1]))) specials++;
    }
    md_toks T;
    T.cap = specials * 2 + 2; T.n = 0;
    T.t = cui__frame_alloc(ui, sizeof(md_tok) * (size_t)T.cap);
    int link_cap = specials + 1, nl = 0;
    md_link *links = cui__frame_alloc(ui, sizeof(md_link) * (size_t)link_cap);
    int stack[32], nb = 0;            /* open [ and ![ tokens */
    int no_tick[MD_MAX_TICKS + 1];    /* no closing run of this length at or after */
    for (int k = 0; k <= MD_MAX_TICKS; k++) no_tick[k] = n + 1;
    bool no_comment = false;
    int i = 0, ts = 0;
#define MD_FLUSH() do { if (i > ts) md_add(&T, TK_TXT, s + ts, i - ts); } while (0)
    while (i < n) {
        unsigned char c = (unsigned char)s[i];
        if (c == '\\' && i + 1 < n && md_punct((unsigned char)s[i + 1])) {
            MD_FLUSH();
            md_add(&T, TK_TXT, s + i + 1, 1);
            i += 2; ts = i;
            continue;
        }
        if (c == '\n') { MD_FLUSH(); md_add(&T, TK_BR, s + i, 0); i++; ts = i; continue; }
        if (c == '`') {
            int k = 0;
            while (i + k < n && s[i + k] == '`') k++;
            MD_FLUSH();
            int close = -1;
            if (k <= MD_MAX_TICKS && i + k < no_tick[k]) {
                int j = i + k;
                while (j < n) {
                    if (s[j] != '`') { j++; continue; }
                    int m = j;
                    while (m < n && s[m] == '`') m++;
                    if (m - j == k) { close = j; break; }
                    j = m;
                }
                if (close < 0) no_tick[k] = i + k;
            }
            int cs = i + k, ce = close >= 0 ? close : n;
            if (close >= 0 || (tail && k <= MD_MAX_TICKS)) {
                bool all_sp = true;
                for (int q = cs; q < ce; q++) if (s[q] != ' ') { all_sp = false; break; }
                if (close >= 0 && ce - cs >= 2 && s[cs] == ' ' && s[ce - 1] == ' ' && !all_sp) { cs++; ce--; }
                md_add(&T, TK_CODE, s + cs, ce - cs);
                i = close >= 0 ? close + k : n;
            } else {
                md_add(&T, TK_TXT, s + i, k);
                i += k;
            }
            ts = i;
            continue;
        }
        if (c == '*' || c == '_' || c == '~') {
            int k = 0;
            while (i + k < n && s[i + k] == (char)c) k++;
            MD_FLUSH();
            md_tok *t = md_add(&T, TK_DELIM, s + i, k);
            if (t) {
                unsigned char before = i > 0 ? (unsigned char)s[i - 1] : 0, after = i + k < n ? (unsigned char)s[i + k] : 0;
                bool lf = !md_ws(after) && (!md_punct(after) || md_ws(before) || md_punct(before));
                bool rf = !md_ws(before) && (!md_punct(before) || md_ws(after) || md_punct(after));
                t->ch = c;
                t->count = t->orig = (int16_t)CUI_MIN(k, 127);
                if (c == '_') { t->can_open = lf && (!rf || md_punct(before)); t->can_close = rf && (!lf || md_punct(after)); }
                else { t->can_open = lf; t->can_close = rf; }
                if (k > MD_MAX_RUN || (c == '~' && k != 2)) t->can_open = t->can_close = 0;
                if (tail && i + k >= n) { t->hidden = 1; t->can_open = t->can_close = 0; }   /* may still grow */
            }
            i += k; ts = i;
            continue;
        }
        if (c == '[' || (c == '!' && i + 1 < n && s[i + 1] == '[')) {
            int k = c == '!' ? 2 : 1;
            MD_FLUSH();
            md_tok *t = md_add(&T, TK_LOPEN, s + i, k);
            if (t) {
                t->image = c == '!';
                if (nb < 32) stack[nb++] = T.n - 1;
                else t->kind = TK_TXT;
            }
            i += k; ts = i;
            continue;
        }
        if (c == ']') {
            MD_FLUSH();
            const char *url = NULL;
            int ulen = 0, end = i + 1;
            int st = md_link_dest(s, n, i + 1, &url, &ulen, &end);
            int ob = nb > 0 ? stack[nb - 1] : -1;
            bool pending = tail && st < 0;
            if (ob >= 0 && nl < link_cap && (st == 1 || pending)) {
                md_link *L = &links[nl];
                L->url = url; L->len = ulen; L->pending = st != 1;
                L->from = T.t[ob].p; L->to = s + (st == 1 ? end : n); L->text_to = s + i;
                T.t[ob].link = nl;
                md_tok *t = md_add(&T, TK_LCLOSE, s + i, 0);
                if (t) t->link = nl;
                nl++;
                bool image = T.t[ob].image;
                nb--;
                if (!image) {   /* links do not nest: earlier [ become text */
                    int keep = 0;
                    for (int q = 0; q < nb; q++) if (T.t[stack[q]].image) stack[keep++] = stack[q];
                    nb = keep;
                }
                i = st == 1 ? end : n;
            } else {
                if (ob >= 0) nb--;
                md_add(&T, TK_TXT, s + i, 1);
                i++;
            }
            ts = i;
            continue;
        }
        if (c == '<') {
            int e;
            if (!no_comment && md_comment_mark(s + i, n - i)) {
                e = md_comment_end(s, n, i + 2);
                if (e > 0 && source) { i = e; continue; }   /* marks in it are none */
                if (e > 0 || tail) {
                    MD_FLUSH();
                    bool gap = i == 0 || md_ws((unsigned char)s[i - 1]);
                    i = e > 0 ? e : n;
                    while (gap && i < n && md_sp(s[i])) i++;   /* one of the spaces around it is enough */
                    ts = i;
                    continue;
                }
                no_comment = true;
            }
            e = md_br_tag(s, n, i);
            if (e > 0) { MD_FLUSH(); md_add(&T, TK_BR, s + i, 0); i = e; ts = i; continue; }
            e = md_autolink(s, n, i);
            if (e > 0 && nl < link_cap) {
                MD_FLUSH();
                md_tok *t = md_add(&T, TK_AUTO, s + i + 1, e - i - 1);
                if (t) {
                    links[nl].url = s + i + 1; links[nl].len = e - i - 1; links[nl].autolink = true;
                    links[nl].from = s + i; links[nl].to = s + e + 1;
                    t->link = nl++;
                }
                i = e + 1; ts = i;
                continue;
            }
        }
        if (c == '&') {
            static const char *const ent[][2] = { { "&amp;", "&" }, { "&lt;", "<" }, { "&gt;", ">" }, { "&quot;", "\"" },
                                                 { "&#39;", "'" }, { "&nbsp;", "\xc2\xa0" } };
            int hit = -1;
            for (int k = 0; k < CUI_COUNTOF(ent); k++) {
                int el = (int)strlen(ent[k][0]);
                if (n - i >= el && !strncmp(s + i, ent[k][0], (size_t)el)) { hit = k; break; }
            }
            if (hit >= 0) {
                MD_FLUSH();
                md_tok *t = md_add(&T, TK_TXT, ent[hit][1], (int)strlen(ent[hit][1]));
                if (t) { t->src = s + i; t->src_len = (int)strlen(ent[hit][0]); }
                i += (int)strlen(ent[hit][0]); ts = i;
                continue;
            }
        }
        if ((c == 'h' || c == 'w') && (i == 0 || md_url_lead((unsigned char)s[i - 1]))) {
            bool www = false;
            int e = md_bare_url(s, n, i, &www);
            if (e > i && nl < link_cap) {
                MD_FLUSH();
                md_tok *t = md_add(&T, TK_AUTO, s + i, e - i);
                if (t) {
                    links[nl].url = s + i; links[nl].len = e - i; links[nl].www = www; links[nl].autolink = true;
                    links[nl].from = s + i; links[nl].to = s + e;
                    t->link = nl++;
                }
                i = e; ts = i;
                continue;
            }
        }
        i++;
    }
    MD_FLUSH();
#undef MD_FLUSH
    /* an unclosed [ at the end may still become a link: hold it back */
    if (tail) for (int q = 0; q < nb; q++) T.t[stack[q]].hidden = 1;

    /* emphasis: each closer looks back for the nearest opener of its kind */
    int *dl = cui__frame_alloc(ui, sizeof(int) * (size_t)(T.n + 1)), nd = 0;
    for (int k = 0; k < T.n; k++) if (T.t[k].kind == TK_DELIM && (T.t[k].can_open || T.t[k].can_close)) dl[nd++] = k;
    for (int ci = 0; ci < nd; ci++) {
        md_tok *C = &T.t[dl[ci]];
        if (!C->can_close) continue;
        while (C->count > 0) {
            int found = -1;
            for (int oi = ci - 1; oi >= 0 && ci - oi <= MD_WINDOW; oi--) {
                md_tok *O = &T.t[dl[oi]];
                if (O->ch != C->ch || !O->can_open || O->count <= 0) continue;
                if (C->ch == '~') { if (O->count < 2 || C->count < 2) continue; }
                else if ((O->can_close || C->can_open) && (O->orig + C->orig) % 3 == 0 && !(O->orig % 3 == 0 && C->orig % 3 == 0)) continue;
                found = oi;
                break;
            }
            if (found < 0) break;
            md_tok *O = &T.t[dl[found]];
            int use = C->ch == '~' ? 2 : (O->count >= 2 && C->count >= 2 ? 2 : 1);
            int st = C->ch == '~' ? 2 : (use == 2 ? 0 : 1);
            O->post[st]++; C->pre[st]++;
            O->count = (int16_t)(O->count - use); C->count = (int16_t)(C->count - use);
            for (int k = found + 1; k < ci; k++) T.t[dl[k]].can_open = T.t[dl[k]].can_close = 0;
        }
    }
    if (tail) {   /* openers still waiting for their closer style the rest of the text */
        for (int k = 0; k < nd; k++) {
            md_tok *O = &T.t[dl[k]];
            if (!O->can_open || O->count <= 0) continue;
            if (O->ch == '~') { if (O->count >= 2) O->post[2]++; }
            else { if (O->count >= 2) O->post[0]++; if (O->count % 2 == 1) O->post[1]++; }
            O->count = 0;
        }
    }

    /* runs */
    md_run *runs = cui__frame_alloc(ui, sizeof(md_run) * (size_t)(T.n + 1));
    int nr = 0, cnt[3] = { 0, 0, 0 }, cur = -1;
    for (int k = 0; k < T.n; k++) {
        md_tok *t = &T.t[k];
        for (int q = 0; q < 3; q++) cnt[q] -= t->pre[q];
        int style = (cnt[0] > 0 ? MS_STRONG : 0) | (cnt[1] > 0 ? MS_EM : 0) | (cnt[2] > 0 ? MS_STRIKE : 0);
        switch (t->kind) {
        case TK_TXT:
            md_emit(runs, &nr, t->p, t->len, style, cur);
            if (t->src) { runs[nr - 1].src = t->src; runs[nr - 1].src_len = t->src_len; }
            break;
        case TK_DELIM: if (!t->hidden && t->count > 0) md_emit(runs, &nr, t->p, t->count, style, cur); break;
        case TK_CODE: md_emit(runs, &nr, t->p, t->len, style | MS_CODE, cur); break;
        case TK_BR: md_emit(runs, &nr, t->p, 0, MS_BREAK, -1); break;
        case TK_LOPEN:
            if (t->link >= 0) cur = t->link;
            else if (!t->hidden) md_emit(runs, &nr, t->p, t->len, style, cur);
            break;
        case TK_LCLOSE: cur = -1; break;
        case TK_AUTO: md_emit(runs, &nr, t->p, t->len, style, cur >= 0 ? cur : t->link); break;
        default: break;
        }
        for (int q = 0; q < 3; q++) cnt[q] += t->post[q];
    }
    out.runs = runs; out.nruns = nr; out.links = links; out.nlinks = nl;
    return out;
}

/* The style of each byte of s, of which in was parsed. */
static void md_styles(const md_inline *in, const char *s, int n, uint8_t *out) {
    memset(out, CUI__MD_MARK, (size_t)n);
    for (int k = 0; k < in->nruns; k++) {
        const md_run *R = &in->runs[k];
        if (R->style & MS_BREAK) continue;
        memset(out + ((R->src ? R->src : R->p) - s), (R->style & 15) | (R->link >= 0 ? CUI__MD_LINK : 0), (size_t)(R->src ? R->src_len : R->len));
    }
}

/* ---- HTML in the text ---- */


typedef struct { const char *s; const uint8_t *style; uint8_t *out; } md_html;   /* style: NULL when it is plain text */

static bool md_letter(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }

/* Byte i of a paragraph that ends at e, 0 at its end. Line ends are spaces, and so are the > marks of a quote's further lines. */
static char md_html_ch(const md_html *H, int i, int e) {
    if (i >= e) return 0;
    char c = H->s[i];
    return (H->style && (H->style[i] & CUI__MD_PREFIX)) || md_sp(c) || c == '\n' || c == '\r' ? ' ' : c;
}

static int md_html_gap(const md_html *H, int i, int e) {
    while (md_html_ch(H, i, e) == ' ') i++;
    return i;
}

/* The end of the value of an attribute that starts at i; -1: none. */
static int md_html_value(const md_html *H, int i, int e) {
    char q = md_html_ch(H, i, e), c;
    int j = i;
    if (q == '"' || q == '\'') {
        for (j++; (c = md_html_ch(H, j, e)) != q; j++) if (!c) return -1;
        return j + 1;
    }
    while ((c = md_html_ch(H, j, e)) && !strchr(" \"'=<>`", c)) j++;
    return j > i ? j : -1;
}

/* The end of the tag that starts at i, by the rules of CommonMark; -1: it is none, like a < b or <https://a.b>. */
static int md_html_tag(const md_html *H, int i, int e) {
    char c;
    bool closing = md_html_ch(H, i + 1, e) == '/';
    int j = i + 1 + closing;
    if (!md_letter(md_html_ch(H, j, e))) return -1;
    while (md_letter(c = md_html_ch(H, j, e)) || (c >= '0' && c <= '9') || c == '-') j++;
    for (;;) {
        int name = md_html_gap(H, j, e);
        c = md_html_ch(H, name, e);
        if (c == '>') return name + 1;
        if (closing) return -1;
        if (c == '/') return md_html_ch(H, name + 1, e) == '>' ? name + 2 : -1;
        if (name == j || !(md_letter(c) || c == '_' || c == ':')) return -1;
        for (j = name; md_letter(c = md_html_ch(H, j, e)) || (c >= '0' && c <= '9') || (c && strchr("_:.-", c)); j++) {}
        int eq = md_html_gap(H, j, e);
        if (md_html_ch(H, eq, e) == '=' && (j = md_html_value(H, md_html_gap(H, eq + 1, e), e)) < 0) return -1;
    }
}

/* The end of the comment, <?...?>, <![CDATA[...]]> or <!DOCTYPE ...> that starts at i; -1: it is none.
 * unclosed: the kinds that do not end any more, so a text full of them is not searched again for each. */
static int md_html_block(const md_html *H, int i, int e, unsigned *unclosed) {
    static const struct { const char *open, *close; } kinds[] = { { "<!--", "-->" }, { "<?", "?>" }, { "<![CDATA[", "]]>" }, { "<!", ">" } };
    for (int k = 0; k < CUI_COUNTOF(kinds); k++) {
        int open = (int)strlen(kinds[k].open), close = (int)strlen(kinds[k].close);
        if (e - i < open || memcmp(H->s + i, kinds[k].open, (size_t)open)) continue;
        if (open == 2 && close == 1 && !md_letter(md_html_ch(H, i + 2, e))) continue;
        if (*unclosed & (1u << k)) return -1;
        for (int j = i + open; j + close <= e; j++)
            if (!(H->style[j] & CUI__MD_PREFIX) && !memcmp(H->s + j, kinds[k].close, (size_t)close)) return j + close;
        *unclosed |= 1u << k;
        return -1;
    }
    return -1;
}

void cui__md_html_line(const char *s, int a, int b, int *state, uint8_t *out) {
    cui__tok toks[256];
    int nt = cui__tokenize_lang("html", s + a, b - a, state, toks, CUI_COUNTOF(toks));
    for (int t = 0; t < nt; t++) if (toks[t].kind) memset(out + a + toks[t].start, toks[t].kind, (size_t)toks[t].len);
}

/* The length of the name of a tag. */
static int md_html_name(const char *s, int i, int to) {
    int e = i;
    while (e < to && !md_sp(s[e]) && !strchr("/>\r\n", s[e])) e++;
    return e - i;
}
static bool md_same_name(const char *a, const char *b, int n) {
    for (int i = 0; i < n; i++) if (cui__ascii_lower((unsigned char)a[i]) != cui__ascii_lower((unsigned char)b[i])) return false;
    return true;
}
/* Marks what is in [a, b) and no tag as text in HTML. */
static void md_html_text(const uint8_t *style, int a, int b, uint8_t *out) {
    for (; a < b; a++) if (!out[a] && !(style[a] & CUI__MD_PREFIX)) out[a] = CUI__MD_IN_HTML;
}

void cui__md_html(const char *s, const uint8_t *style, int from, int to, int block, uint8_t *out) {
    struct { int name, len, end; } open_tags[16];   /* the last ones that are not closed */
    int depth = 0;
    md_html html = { s, style, out }, *H = &html;
    unsigned unclosed = 0;
    for (int i = from; i < to;) {
        uint8_t st = style[i];
        bool br = to - i > 3 && (s[i + 1] | 32) == 'b' && (s[i + 2] | 32) == 'r';   /* the one tag that is a mark to the view */
        bool open = s[i] == '<' && i + 1 < to && !(st & (CUI__MD_CODE | CUI__MD_PREFIX)) && (!(st & CUI__MD_MARK) || br) &&   /* a mark: [a](<b>) */
                    !(i > from && s[i - 1] == '\\' && (style[i - 1] & CUI__MD_MARK));
        int end = !open ? -1 : s[i + 1] == '!' || s[i + 1] == '?' ? md_html_block(H, i, to, &unclosed) : md_html_tag(H, i, to);
        if (end < 0) { i++; continue; }
        bool closing = s[i + 1] == '/';
        int name = i + 1 + closing, len = md_html_name(s, name, end);
        if (!closing && s[name] != '!' && s[name] != '?') {
            if (depth == CUI_COUNTOF(open_tags)) memmove(open_tags, open_tags + 1, sizeof *open_tags * (size_t)--depth);
            open_tags[depth].name = name; open_tags[depth].len = len; open_tags[depth++].end = end;
        } else if (closing) {
            int k = depth - 1;
            while (k >= 0 && !(open_tags[k].len == len && md_same_name(s + open_tags[k].name, s + name, len))) k--;
            if (k >= 0) { md_html_text(style, open_tags[k].end, i, out); depth = k; }
        }
        memset(out + i, CUI__MD_IN_TAG, (size_t)(end - i));
        for (int state = 0; i < end;) {   /* line by line, as the lexer wants it */
            int j = i;
            while (j < end && !(style[j] & CUI__MD_PREFIX) && s[j] != '\n' && s[j] != '\r') j++;
            cui__md_html_line(s, i, j, &state, out);
            if (j < end && (style[j] & CUI__MD_PREFIX)) out[j] = 0;
            i = j < end ? j + 1 : j;
        }
    }
    md_html_text(style, block, to, out);
}

#define MD_KEY  16   /* with a token kind: in a <kbd> */
#define MD_HIDE 32   /* instead of one: not shown */

static bool md_space_char(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }

/* Marks what is in <kbd> as a key and hides its tags, but those that nothing closes. With one in another, only the inner
 * ones are keys. tail: the text goes on, and so does a <kbd> at its end; a part of a tag there is hidden. */
static void md_keys(const char *s, const uint8_t *style, int n, bool tail, uint8_t *html) {
    struct { int at, end; bool outer; } open_keys[8];
    const md_html H = { s, style, html };
    unsigned unclosed = 0;
    int depth = 0;
    if (tail) {
        int q = n - 1;
        while (q >= 0 && s[q] != '<' && s[q] != '>') q--;
        if (q >= 0 && s[q] == '<' && !html[q] && !(style[q] & (CUI__MD_CODE | CUI__MD_MARK))) {
            int k = q + 1, m = 0;
            if (k < n && s[k] == '/') k++;
            while (k < n && m < 3 && (s[k] | 32) == "kbd"[m]) { k++; m++; }
            if (k == n || (m == 3 && md_sp(s[k]))) memset(html + q, MD_HIDE, (size_t)(n - q));
        }
    }
    for (int i = 0; i <= n;) {
        int end = i;
        bool tag = i < n && s[i] == '<' && html[i] && html[i] != CUI__MD_IN_HTML && html[i] != MD_HIDE, closing = tail && i == n && depth > 0;
        if (i < n && !tag) { i++; continue; }
        if (tag) {
            end = s[i + 1] == '!' || s[i + 1] == '?' ? md_html_block(&H, i, n, &unclosed) : md_html_tag(&H, i, n);
            if (end < 0) { i++; continue; }
            closing = s[i + 1] == '/';
            int name = i + 1 + closing;
            if (md_html_name(s, name, end) != 3 || !md_same_name(s + name, "kbd", 3)) { i = end; continue; }
            if (!closing) {
                if (depth == CUI_COUNTOF(open_keys)) memmove(open_keys, open_keys + 1, sizeof *open_keys * (size_t)--depth);
                open_keys[depth].at = i; open_keys[depth].end = end; open_keys[depth++].outer = false;
            }
        }
        if (closing && depth > 0) {
            int a = open_keys[--depth].end, b = i;
            memset(html + open_keys[depth].at, MD_HIDE, (size_t)(a - open_keys[depth].at));
            memset(html + i, MD_HIDE, (size_t)(end - i));
            if (!open_keys[depth].outer) {
                while (a < b && md_space_char(s[a])) html[a++] = MD_HIDE;
                while (b > a && md_space_char(s[b - 1])) html[--b] = MD_HIDE;
                for (; a < b; a++) if (html[a] != MD_HIDE) html[a] |= MD_KEY;
            }
            if (depth > 0) open_keys[depth - 1].outer = true;
            if (i == n && depth > 0) continue;   /* the one around it ends here too */
        }
        i = CUI_MAX(end, i + 1);
    }
}

static void md_run_html(md_run *R, uint8_t html, int key) {
    if (html & MD_KEY) {
        R->style = (uint8_t)((R->style & ~MS_CODE) | MS_KEY);
        R->pads = 0; R->key = key;
        html &= ~MD_KEY;
    }
    if (!html) return;
    R->style |= html == CUI__MD_IN_HTML ? MS_IN_HTML : MS_HTML;
    R->html = html & ~(CUI__MD_IN_TAG | CUI__MD_IN_HTML);
}

/* Splits the runs of the text s where its HTML tags begin and end, and the parts of these, for their font and colors. */
static void md_split_html(cui_ctx *ui, md_inline *in, const char *s, int n, int block, bool tail) {
    if (n <= 0 || !memchr(s, '<', (size_t)n)) return;
    uint8_t *style = cui__frame_alloc(ui, (size_t)n * 2), *html = style + n;
    md_styles(in, s, n, style);
    memset(html, 0, (size_t)n);
    cui__md_html(s, style, 0, n, block, html);
    md_keys(s, style, n, tail, html);
    int parts = in->nruns;
    for (int i = 1; i < n; i++) parts += html[i] != html[i - 1];
    if (parts == in->nruns && !html[0]) return;
    md_run *runs = cui__frame_alloc(ui, sizeof *runs * (size_t)parts);
    int nr = 0, key = 1;
    for (int k = 0; k < in->nruns; k++) {
        md_run R = in->runs[k];
        const uint8_t *h = html + ((R.src ? R.src : R.p) - s);
        if ((R.style & MS_BREAK) || R.src || (R.style & MS_CODE)) {
            if (h[0] == MD_HIDE) { key += nr > 0 && runs[nr - 1].key == key; continue; }
            if (R.style & MS_BREAK) { runs[nr++] = R; continue; }
            if (R.src || (h[0] & MD_KEY)) md_run_html(&R, h[0], key);
            runs[nr++] = R;
            continue;
        }
        for (int i = 0, j; i < R.len; i = j) {
            for (j = i + 1; j < R.len && h[j] == h[i];) j++;
            if (h[i] == MD_HIDE) { key += nr > 0 && runs[nr - 1].key == key; continue; }
            runs[nr] = R;
            runs[nr].p = R.p + i; runs[nr].len = j - i;
            md_run_html(&runs[nr++], h[i], key);
        }
    }
    for (int k = 0; k < nr; k++) {
        if (!runs[k].key) continue;
        if (k == 0 || runs[k - 1].key != runs[k].key) runs[k].pads |= 1;
        if (k + 1 == nr || runs[k + 1].key != runs[k].key) runs[k].pads |= 2;
    }
    in->runs = runs; in->nruns = nr;
}

static char *md_plain(cui_ctx *ui, const md_inline *in) {
    int total = 0;
    for (int k = 0; k < in->nruns; k++) total += (in->runs[k].style & MS_BREAK) ? 1 : in->runs[k].len;
    char *out = cui__frame_alloc(ui, (size_t)total + 1);
    int o = 0;
    for (int k = 0; k < in->nruns; k++) {
        if (in->runs[k].style & MS_BREAK) { out[o++] = ' '; continue; }
        memcpy(out + o, in->runs[k].p, (size_t)in->runs[k].len);
        o += in->runs[k].len;
    }
    out[o] = 0;
    return out;
}

/* ---- links to a heading ---- */

static uint32_t md_lower_cp(uint32_t c) {
    if ((c >= 'A' && c <= 'Z') || (c >= 0xC0 && c <= 0xDE && c != 0xD7) || (c >= 0x391 && c <= 0x3A9) || (c >= 0x410 && c <= 0x42F)) return c + 32;
    if (c >= 0x400 && c <= 0x40F) return c + 80;
    if ((c >= 0x100 && c <= 0x137) || (c >= 0x14A && c <= 0x177)) return c | 1;
    if ((c >= 0x139 && c <= 0x148) || (c >= 0x179 && c <= 0x17E)) return c + (c & 1);
    return c;
}

/* What a name is made of: letters, digits, - and _, in lower case, with - for each space. 0: nothing. */
static uint32_t md_name_cp(uint32_t c) {
    if (c == ' ' || c == '\t' || c == '\n') return '-';
    if (c < 0x80 && !md_letter((char)c) && !(c >= '0' && c <= '9') && c != '-' && c != '_') return 0;
    if ((c >= 0x80 && c < 0xC0 && c != 0xAA && c != 0xB5 && c != 0xBA) || c == 0xD7 || c == 0xF7 || (c >= 0x2000 && c <= 0x206F) || (c >= 0x2190 && c <= 0x2BFF) ||
        (c >= 0x3000 && c <= 0x303F) || (c >= 0xFE00 && c <= 0xFE0F) || (c >= 0x1F000 && c <= 0x1FAFF)) return 0;   /* punctuation and emoji */
    return md_lower_cp(c);
}

/* The name of a heading; not ended by a NUL. */
static cui__md_title md_name(cui_ctx *ui, cui__md_title t) {
    md_inline in = md_parse_inline(ui, t.s, t.n, false, false);
    md_split_html(ui, &in, t.s, t.n, t.n, false);
    char *out = cui__frame_alloc(ui, (size_t)t.n * 3 + 1);   /* a byte that is no UTF-8 becomes U+FFFD, which has three */
    int o = 0;
    for (int k = 0; k < in.nruns; k++) {
        const md_run *R = &in.runs[k];
        if (R->style & (MS_HTML | MS_BREAK)) { if ((R->style & MS_BREAK) && *R->p == '\n') out[o++] = '-'; continue; }
        for (int i = 0; i < R->len;) {
            uint32_t c;
            i += cui__utf8_decode(R->p + i, R->len - i, &c);
            if ((c = md_name_cp(c)) != 0) o += cui__utf8_encode(c, out + o);
        }
    }
    return (cui__md_title){ out, o };
}

static int md_hex(char c) { return c >= '0' && c <= '9' ? c - '0' : (c | 32) >= 'a' && (c | 32) <= 'f' ? (c | 32) - 'a' + 10 : -1; }

/* Which of the first n names is this one, or -1. */
static int md_named(const cui__md_title *names, int n, cui__md_title name) {
    for (int q = 0; q < n; q++) if (names[q].n == name.n && !memcmp(names[q].s, name.s, (size_t)name.n)) return q;
    return -1;
}

int cui__md_anchor(cui_ctx *ui, const char *link, const cui__md_title *titles, int n) {
    if (*link++ != '#') return -1;
    int len = (int)strlen(link), b = 0, w = 0;
    char *bytes = cui__frame_alloc(ui, (size_t)len + 1), *want = cui__frame_alloc(ui, (size_t)len * 4 + 1);
    for (int i = 0; i < len; i++) {   /* %C3%A9 */
        int hi = link[i] == '%' && i + 2 < len ? md_hex(link[i + 1]) : -1, lo = hi >= 0 ? md_hex(link[i + 2]) : -1;
        bytes[b++] = lo >= 0 ? (char)(hi * 16 + lo) : link[i];
        if (lo >= 0) i += 2;
    }
    for (int i = 0; i < b;) {
        uint32_t c;
        i += cui__utf8_decode(bytes + i, b - i, &c);
        w += cui__utf8_encode(md_lower_cp(c), want + w);
    }
    cui__md_title *names = cui__frame_alloc(ui, sizeof *names * (size_t)(n + 1));
    int *used = cui__frame_alloc(ui, sizeof *used * (size_t)(n + 1));   /* the last number that was tried behind each name */
    for (int k = 0; k < n; k++) {
        const cui__md_title name = names[k] = md_name(ui, titles[k]);
        used[k] = 0;
        if (name.n == 0) continue;
        for (int q = md_named(names, k, name), at = q; at >= 0; at = md_named(names, k, names[k])) {   /* the second one of a name is name-1, or the next that is free */
            char *t = cui__frame_printf(ui, "%.*s-%d", name.n, name.s, ++used[q]);
            names[k] = (cui__md_title){ t, (int)strlen(t) };
        }
        if (names[k].n == w && !memcmp(want, names[k].s, (size_t)w)) return k;
    }
    return w == 0 || (w == 3 && !memcmp(want, "top", 3)) ? n : -1;
}

/* ------------------------------------------------------------------------ */
/* Inline layout                                                            */
/* ------------------------------------------------------------------------ */

typedef struct {
    cui_font reg, bold, mono;
    float size, mono_size, lh;   /* points, scaled */
    float pad;                   /* inline code: padding inside its tint */
} md_font;

typedef struct { const char *p; int len; float x, w, lead; int line, run, link, key; uint8_t style, html; } md_seg;   /* lead: the room in front of its text */
typedef struct { md_seg *seg; int n, cap; int lines; float widest; } md_lay;

static cui_font md_font_of(const md_font *f, int style) { return (style & (MS_CODE | MS_HTML | MS_IN_HTML | MS_KEY)) ? f->mono : (style & MS_STRONG) ? f->bold : f->reg; }
static float md_size_of(const md_font *f, int style) { return (style & (MS_CODE | MS_HTML | MS_IN_HTML | MS_KEY)) ? f->mono_size : f->size; }
/* Whether a line can end at byte i of a run; the text on a key stays together. */
static bool md_gap_at(const md_run *R, int i) { return !R->key && md_space_char(R->p[i]); }
/* The room beside the text in the box of code or a key, and a little around a key. */
static float md_run_pad(const md_font *f, const md_run *R) { return f->pad + (R->key ? 1 : 0); }

static float md_piece_w(cui_ctx *ui, const md_font *f, const md_run *R, int b, int e) {
    float w = cui__text_width(ui, md_font_of(f, R->style), md_size_of(f, R->style), R->p + b, e - b, false);
    if ((R->pads & 1) && b == 0) w += md_run_pad(f, R);
    if ((R->pads & 2) && e == R->len) w += md_run_pad(f, R);
    return w;
}

/* One line width per hard break, nothing wrapped: the natural width. */
static float md_runs_width(cui_ctx *ui, const md_inline *in, const md_font *f) {
    float w = 0, best = 0;
    for (int k = 0; k < in->nruns; k++) {
        const md_run *R = &in->runs[k];
        if (R->style & MS_BREAK) { best = CUI_MAX(best, w); w = 0; continue; }
        w += md_piece_w(ui, f, R, 0, R->len);
    }
    return CUI_MAX(best, w);
}

static void md_seg_add(cui_ctx *ui, md_lay *L, const md_font *f, const md_inline *in, int run, const char *p, int len, float x, float w) {
    const md_run *R = &in->runs[run];
    if (L->n > 0) {
        md_seg *q = &L->seg[L->n - 1];
        if (q->line == L->lines && q->run == run && q->p + q->len == p) { q->len += len; q->w = x + w - q->x; return; }
    }
    if (L->n == L->cap) {
        int ncap = L->cap ? L->cap * 2 : 32;
        md_seg *ns = cui__frame_alloc(ui, sizeof(md_seg) * (size_t)ncap);
        if (L->n) memcpy(ns, L->seg, sizeof(md_seg) * (size_t)L->n);
        L->seg = ns; L->cap = ncap;
    }
    md_seg *s = &L->seg[L->n++];
    s->p = p; s->len = len; s->x = x; s->w = w; s->line = L->lines; s->run = run; s->link = R->link;
    s->style = R->style; s->html = R->html; s->key = R->key;
    s->lead = (R->pads & 1) && p == R->p ? md_run_pad(f, R) : 0;
}

static void md_finish_line(md_lay *L, int *first, float x, float W, int align) {
    if ((align == CUI_TEXT_CENTER || align == CUI_TEXT_RIGHT) && W > x) {   /* left and start stay put */
        float dx = (W - x) * (align == CUI_TEXT_CENTER ? 0.5f : 1.0f);
        for (int k = *first; k < L->n; k++) L->seg[k].x += dx;
    }
    L->widest = CUI_MAX(L->widest, x);
    L->lines++;
    *first = L->n;
}

/* Greedy word wrap across runs. Words wider than the line break between characters. */
static void md_layout(cui_ctx *ui, const md_inline *in, const md_font *f, float W, int align, md_lay *L) {
    memset(L, 0, sizeof *L);
    float x = 0, from = 0;   /* from: where the line begins */
    int first = 0, ri = 0, bi = 0, sp_run = -1, spaces = 0;
    bool indents = false;    /* spaces after a line end of the text, which only HTML has, move the line in */
    const char *sp_p = NULL;
    while (ri < in->nruns) {
        const md_run *R = &in->runs[ri];
        if (R->style & MS_BREAK) { md_finish_line(L, &first, x, W, align); x = from = 0; sp_run = -1; spaces = 0; indents = *R->p == '\n'; ri++; bi = 0; continue; }
        if (bi >= R->len) { ri++; bi = 0; continue; }
        if (md_gap_at(R, bi)) {
            if (sp_run < 0) { sp_run = ri; sp_p = R->p + bi; }
            while (bi < R->len && md_gap_at(R, bi)) { bi++; spaces++; }
            continue;
        }
        float ww = 0;
        for (int rj = ri, bj = bi; rj < in->nruns; rj++, bj = 0) {
            const md_run *Q = &in->runs[rj];
            if (Q->style & MS_BREAK) break;
            int e = bj;
            while (e < Q->len && !md_gap_at(Q, e)) e++;
            if (e > bj) ww += md_piece_w(ui, f, Q, bj, e);
            if (e < Q->len) break;
        }
        float sw = 0;
        if (sp_run >= 0 && x > 0) {
            const md_run *S = &in->runs[sp_run];
            sw = cui__text_width(ui, md_font_of(f, S->style), md_size_of(f, S->style), " ", 1, false);
        }
        if (indents && spaces) x = from = CUI_MIN((float)spaces * cui__text_width(ui, f->mono, f->mono_size, " ", 1, false), W * 0.5f);
        indents = false; spaces = 0;
        if (x > from && x + sw + ww > W) { md_finish_line(L, &first, x, W, align); x = from; sw = 0; }
        if (sw > 0) { md_seg_add(ui, L, f, in, sp_run, *sp_p == ' ' ? sp_p : " ", 1, x, sw); x += sw; }
        sp_run = -1;
        bool split = ww > W - x;
        while (ri < in->nruns) {
            const md_run *Q = &in->runs[ri];
            if (Q->style & MS_BREAK) break;
            int e = bi;
            while (e < Q->len && !md_gap_at(Q, e)) e++;
            if (e > bi) {
                if (!split) {
                    float pw = md_piece_w(ui, f, Q, bi, e);
                    md_seg_add(ui, L, f, in, ri, Q->p + bi, e - bi, x, pw);
                    x += pw;
                } else {
                    cui_font qf = md_font_of(f, Q->style);
                    float qs = md_size_of(f, Q->style);
                    float x0 = x;
                    if ((Q->pads & 1) && bi == 0) x += md_run_pad(f, Q);
                    int chunk = bi, k = bi;
                    while (k < e) {
                        int nk = cui__utf8_next(Q->p, e, k);
                        if (nk <= k) nk = k + 1;
                        float cw = cui__text_width(ui, qf, qs, Q->p + k, nk - k, false);
                        if (x + cw > W && x > 0 && k > chunk) {
                            md_seg_add(ui, L, f, in, ri, Q->p + chunk, k - chunk, x0, x - x0);
                            md_finish_line(L, &first, x, W, align);
                            x = 0; x0 = 0; chunk = k;
                        }
                        x += cw;
                        k = nk;
                    }
                    if ((Q->pads & 2) && e == Q->len) x += md_run_pad(f, Q);
                    md_seg_add(ui, L, f, in, ri, Q->p + chunk, e - chunk, x0, x - x0);
                }
            }
            if (e < Q->len) { bi = e; break; }
            ri++; bi = 0;
        }
    }
    if (L->n > first) md_finish_line(L, &first, x, W, align);
}

/* ------------------------------------------------------------------------ */
/* Painting                                                                 */
/* ------------------------------------------------------------------------ */

typedef struct {
    const md_seg *seg; int n;
    md_font f;
    cui_color fg, link_c, code_bg, key_bg, key_edge;
    const cui_color *tokens;      /* of HTML tags, by token kind; NULL: these are as the text */
    const float *hover, *focus;   /* per link of the block */
    bool underline_rest;          /* links keep a full underline (text on a colored surface) */
} md_paint;

static void md_paint_inline(cui_ctx *ui, cui_node *n, void *data) {
    md_paint *p = data;
    const md_font *f = &p->f;
    float fh = cui__font_line_height(ui, f->reg, f->size), asc = cui__font_ascent(ui, f->reg, f->size);
    float th = CUI_MAX(1.0f, f->size / 13.0f);
    float from = 0;   /* where the link begins in this line */
    for (int k = 0; k < p->n; k++) {
        const md_seg *s = &p->seg[k];
        float top = n->rect.y + (float)s->line * f->lh;
        float base = top + (f->lh - fh) * 0.5f + asc;
        float x = n->rect.x + s->x;
        cui_font font = md_font_of(f, s->style);
        float size = md_size_of(f, s->style);
        cui_color col = (s->style & MS_HTML) && p->tokens ? p->tokens[s->html] : s->link >= 0 ? p->link_c : p->fg;
        float hv = s->link >= 0 ? p->hover[s->link] : 0;
        if (s->style & MS_CODE) {
            float ch = f->mono_size * 1.5f;
            cui_draw_rect(ui, (cui_rect){ x, top + (f->lh - ch) * 0.5f, s->w, ch }, CUI_CORNERS(4), p->code_bg);
        }
        if (s->key && (k == 0 || s[-1].key != s->key || s[-1].line != s->line)) {   /* under all pieces of it in this line */
            int q = k;
            while (q + 1 < p->n && p->seg[q + 1].key == s->key && p->seg[q + 1].line == s->line) q++;
            float kh = f->mono_size * 1.5f;
            cui_rect r = { x + 1, top + (f->lh - kh) * 0.5f, p->seg[q].x + p->seg[q].w - s->x - 2, kh };
            cui_draw_rect_border(ui, r, CUI_CORNERS(5), p->key_bg, s->link >= 0 ? cui_mix(p->key_edge, col, 0.35f + 0.65f * hv) : p->key_edge, 1);
        }
        float tx = x + s->lead;
        int v0 = ui->dl.vtx_count;
        cui__draw_text_line(ui, font, size, tx, base - cui__font_ascent(ui, font, size), col, s->p, s->len, false);
        if (s->style & MS_EM) cui__shear_text(ui, v0, base);
        if (s->style & MS_STRIKE) cui_draw_rect(ui, (cui_rect){ x, base - f->size * 0.3f, s->w, th }, CUI_CORNERS(0), col);
        if (s->link >= 0) {   /* a key has no underline, its edge shows the link */
            float a = s->key ? 0 : p->underline_rest ? 0.8f + 0.2f * hv : 0.35f + 0.65f * hv;
            cui_draw_rect(ui, (cui_rect){ x, base + CUI_MAX(1.5f, size * 0.14f), s->w, th }, CUI_CORNERS(0), cui_alpha(col, a));
            /* one ring around all pieces of the link in this line */
            if (k == 0 || s[-1].link != s->link || s[-1].line != s->line) from = x;
            bool ends = k + 1 == p->n || s[1].link != s->link || s[1].line != s->line;
            float fo = p->focus[s->link];
            if (ends && fo > 0.01f) cui__draw_focus_ring(ui, (cui_rect){ from - 2, top + 1, x + s->w - from + 4, f->lh - 2 }, CUI_CORNERS(4), fo);
        }
    }
}

typedef struct { int kind; int depth; cui_color c; const char *num; md_font f; } md_mark_paint;   /* kind 0 bullet, 1 number */

static void md_paint_marker(cui_ctx *ui, cui_node *n, void *data) {
    md_mark_paint *p = data;
    cui_rect r = n->rect;
    float u = p->f.size / 13.0f;
    if (p->kind == 1) {
        float w = cui__text_width(ui, p->f.reg, p->f.size, p->num, -1, true);
        float fh = cui__font_line_height(ui, p->f.reg, p->f.size);
        cui__draw_text_line(ui, p->f.reg, p->f.size, r.x + r.w - 7 * u - w, r.y + (p->f.lh - fh) * 0.5f, p->c, p->num, -1, true);
        return;
    }
    cui_vec2 c = { r.x + 6 * u, r.y + p->f.lh * 0.5f };
    int shape = p->depth % 3;
    if (shape == 0) cui_draw_circle(ui, c, 2.5f * u, p->c);
    else if (shape == 1) {
        float rr = 2.75f * u;
        cui_draw_rect_border(ui, (cui_rect){ c.x - rr, c.y - rr, rr * 2, rr * 2 }, CUI_CORNERS(rr), cui__rgba(0, 0, 0, 0), p->c, 1.1f * u);
    } else {
        float rr = 2.25f * u;
        cui_draw_rect(ui, (cui_rect){ c.x - rr, c.y - rr, rr * 2, rr * 2 }, CUI_CORNERS(0.75f), p->c);
    }
}

static void md_paint_rail(cui_ctx *ui, cui_node *n, void *data) {
    cui_color *c = data;
    float w = 3.0f * CUI_MAX(0.8f, n->pad[3] / 14.0f);
    cui_draw_rect(ui, (cui_rect){ n->rect.x, n->rect.y, w, n->rect.h }, CUI_CORNERS(w * 0.5f), *c);
}

/* What a view keeps to share its place in the text through .scroll. */
typedef struct {
    float line;                  /* the shared place as it was last heeded or told */
    float y;                     /* where the scroll area was then */
    float told;                  /* the place that the scroll area has moved to */
    bool follow, moved, laid;    /* it has to go to line; it went to told; its latest layout had the right width */
    uint64_t frame;              /* built last */
} md_scroll;

/* A place in the text that is at the top or the bottom of a node. */
typedef struct md_mark { int off, node; float line; bool bottom; struct md_mark *prev; } md_mark;

typedef struct {
    float w;
    md_scroll *scroll;           /* NULL: not shared */
    cui_id area;
    const md_mark *marks;        /* the last one first */
    int nmarks;
    float lines;                 /* of the whole text */
} md_root_paint;

/* Finds v in the rising numbers of `from` and the same place in `to`. */
static float md_map(const float *from, const float *to, int n, float v) {
    int k = 0;
    while (k + 1 < n && from[k + 1] <= v) k++;
    if (k + 1 == n || v <= from[k]) return to[k];
    return to[k] + (to[k + 1] - to[k]) * (v - from[k]) / (from[k + 1] - from[k]);
}

/* Goes to the shared place, or finds the one that the scroll area went to. That is the line as far down the view as the
 * area is scrolled, so that the start and the end of the text are also those of what follows. */
static void md_share_scroll(cui_ctx *ui, const cui_node *n, const md_root_paint *p) {
    md_scroll *st = p->scroll;
    cui_scroll_state *ss = cui_state(ui, p->area, sizeof *ss);
    float max = ss->content_h - ss->view_h, h = n->rect.h;
    if (max < 1 || h <= 0) { st->follow = false; st->y = ss->laid_y; return; }
    if (!st->follow && fabsf(ss->laid_y - st->y) < 0.5f) return;
    int k = p->nmarks + 2;
    float *line = cui__frame_alloc(ui, sizeof(float) * (size_t)k * 2), *y = line + k;
    line[--k] = p->lines; y[k] = h;
    for (const md_mark *m = p->marks; m; m = m->prev) {
        const cui_rect *r = &ui->nodes[m->node].rect;
        line[--k] = m->line;
        y[k] = CUI_MIN(r->y - n->rect.y + (m->bottom ? r->h : 0), y[k + 1]);
    }
    line[0] = y[0] = 0;
    k = p->nmarks + 2;
    if (st->follow) {
        float at = st->line <= 0 ? 0 : st->line >= p->lines ? max : md_map(line, y, k, st->line) / h * max;
        st->follow = false;
        st->y = ss->y = ss->ty = cui__clampf(at, 0, max);
    } else {
        st->y = ss->laid_y;
        st->told = st->y < 0.5f ? 0 : st->y > max - 0.5f ? p->lines : md_map(y, line, k, st->y / max * h);
        st->moved = true;
    }
    cui_request_redraw(ui);
}

static void md_paint_root(cui_ctx *ui, cui_node *n, void *data) {
    md_root_paint *p = data;
    /* laid out for another width than it got: build once more at this one */
    bool right = fabsf(n->rect.w - p->w) <= 0.5f;
    if (!right) ui->animating = true;
    if (!p->scroll) return;
    p->scroll->laid = right;
    if (right) md_share_scroll(ui, n, p);
}

/* ------------------------------------------------------------------------ */
/* Blocks                                                                   */
/* ------------------------------------------------------------------------ */

typedef struct {
    cui_ctx *ui;
    cui_id id;
    const char *src;
    int len, content_end;
    bool streaming, compact, fit, custom_color;
    float body;                  /* unscaled body size */
    float u;                     /* spacing unit: body / 13 */
    cui_color fg, fg2, link_c, code_bg, key_bg, key_edge, marker_c, rule_c, rail_c;
    cui_color *tokens;           /* NULL with a custom color */
    int link_seq, code_seq, table_seq;
    int comments_end;            /* where the last comment of the text ends, -1 until it is needed */
    struct md_title *titles;     /* the headings so far, the last one first */
    int ntitles;
    cui_id title_id;             /* of the heading that is being built */
    cui_id fold;                 /* the closed details that are being built, 0 outside of them */
    int fold_seq;
    const char *jump;            /* a clicked link to one of them, or NULL */
    bool share;                  /* keeps marks: where the blocks are in the text */
    md_mark *marks;              /* the last one first */
    int nmarks;
    cui_id jump_link, going;     /* the link of jump; one of an earlier frame that is still on its way */
    cui_markdown_result *res;
} md_ctx;

typedef struct md_title { cui__md_title text; cui_id id, fold; struct md_title *prev; } md_title;   /* fold: closed details around it, or 0 */
typedef struct { float w; int depth; bool tight; cui_color fg; bool alerts; } md_box;   /* alerts: in no list or quote, where quotes can be alerts */

enum { BK_NONE, BK_PARA, BK_HEADING, BK_CODE, BK_LIST, BK_QUOTE, BK_HR, BK_TABLE, BK_DETAILS };

static md_font md_make_font(md_ctx *c, float size, cui_font reg, cui_font bold, float lh_mul) {
    md_font f;
    f.reg = reg; f.bold = bold; f.mono = CUI_FONT_MONO;
    f.size = cui__fs(c->ui, size);
    f.mono_size = f.size * (12.0f / 13.0f);
    f.lh = f.size * lh_mul;
    f.pad = 4.0f * f.size / 13.0f;
    return f;
}
static md_font md_body(md_ctx *c) { return md_make_font(c, c->body, CUI_FONT_BODY, CUI_FONT_MEDIUM, c->compact ? 1.5f : 1.6f); }

static bool md_tail(md_ctx *c, md_line last) { return c->streaming && last.off + last.len >= c->content_end; }
static bool md_open_line(md_ctx *c, md_line L) { return c->streaming && L.off + L.len >= c->len; }

static void md_space(md_ctx *c, float h) {
    if (h > 0) cui__leaf(c->ui, 0, CUI_PX(1), CUI_PX(h));
}

static float md_gap_before(md_ctx *c, const md_box *b, int prev, int kind, int level) {
    if (prev == BK_NONE) return 0;
    float g = b->tight ? 4 : (c->compact ? 8 : 12);
    if (kind == BK_HEADING) g = c->compact ? 12 : (level <= 2 ? 24 : 18);
    else if (prev == BK_HEADING) g = c->compact ? 4 : 8;
    if (kind == BK_HR || prev == BK_HR) g = c->compact ? 10 : 16;
    return g * c->u;
}

static cui_id md_link_id(md_ctx *c, int seq) { return cui__hash(&seq, sizeof seq, c->id ^ 0x3D11Au); }

/* Builds a laid out inline block: one painted node, a hit box per link piece. */
static const char *md_link_url(cui_ctx *ui, const md_link *l) {
    return l->www ? cui__frame_printf(ui, "http://%.*s", l->len, l->url) : cui__frame_strdup(ui, l->url, l->len);
}

static float md_inline_emit(md_ctx *c, const md_inline *in, const md_font *f, cui_color fg, int align, float W) {
    cui_ctx *ui = c->ui;
    md_lay L;
    md_layout(ui, in, f, CUI_MAX(W, 24.0f), align, &L);
    int base = c->link_seq;
    c->link_seq += in->nlinks;
    float *hover = cui__frame_alloc(ui, sizeof(float) * (size_t)(in->nlinks * 2 + 1)), *focus = hover + in->nlinks;
    cui_id *ids = cui__frame_alloc(ui, sizeof(cui_id) * (size_t)(in->nlinks + 1));
    for (int k = 0; k < in->nlinks; k++) {
        const md_link *lk = &in->links[k];
        bool shown = false;
        for (int q = 0; q < L.n && !shown; q++) shown = L.seg[q].link == k;
        ids[k] = 0;
        if (!shown || lk->pending) continue;   /* nothing to click yet */
        cui_id id = md_link_id(c, base + k);
        ids[k] = id;
        cui_interact r = cui__interact(ui, id, CUI_IF_FOCUSABLE);
        float *st = cui_state(ui, id, sizeof(float) * 2);
        cui__tween(ui, &st[0], r.hovered ? 1.0f : 0.0f, CUI__T_HOVER);
        cui__tween(ui, &st[1], r.focus_visible ? 1.0f : 0.0f, CUI__T_FOCUS);
        hover[k] = st[0]; focus[k] = st[1];
        const char *url = NULL;
        if (r.hovered || r.clicked || id == c->going) url = md_link_url(ui, lk);
        if (r.hovered) { cui__set_cursor(ui, CUI_CURSOR_HAND); c->res->hovered_link = url; }
        if ((r.clicked || id == c->going) && *url == '#') { c->jump = url; c->jump_link = id; }
        else if (r.clicked) c->res->link = url;
        if (!lk->autolink) { ui->last_id = id; cui_tooltip(ui, r.hovered && url ? url : ""); }
    }
    int leaf = cui__leaf(ui, c->title_id, CUI_FILL, CUI_PX((float)L.lines * f->lh));
    c->title_id = 0;
    md_paint *p = cui__frame_alloc(ui, sizeof *p);
    p->seg = L.seg; p->n = L.n; p->f = *f;
    p->fg = fg; p->link_c = c->custom_color ? fg : c->link_c; p->code_bg = c->code_bg; p->tokens = c->tokens;
    p->key_bg = c->key_bg; p->key_edge = c->key_edge;
    p->hover = hover; p->focus = focus;
    p->underline_rest = c->custom_color;
    ui->nodes[leaf].paint = md_paint_inline;
    ui->nodes[leaf].paint_data = p;
    if (in->nlinks > 0) {
        cui__open(ui, leaf);
        for (int q = 0; q < L.n; q++) {
            const md_seg *s = &L.seg[q];
            if (s->link < 0 || !ids[s->link]) continue;
            float x0 = s->x, x1 = s->x + s->w;
            while (q + 1 < L.n && L.seg[q + 1].link == s->link && L.seg[q + 1].line == s->line) { q++; x1 = L.seg[q].x + L.seg[q].w; }
            int a = cui__absolute(ui, ids[s->link], x0, (float)s->line * f->lh, CUI_MAX(1.0f, x1 - x0), f->lh);
            cui__mark_interactive(ui, a, CUI_IF_FOCUSABLE);
        }
        cui__close(ui);
    }
    return c->fit ? md_runs_width(ui, in, f) : 0;
}

static float md_inline_block(md_ctx *c, const char *s, int n, const md_font *f, cui_color fg, bool tail, float W) {
    md_inline in = md_parse_inline(c->ui, s, n, tail, false);
    md_split_html(c->ui, &in, s, n, n, tail);
    return md_inline_emit(c, &in, f, fg, CUI_TEXT_LEFT, W);
}

/* Whether a line begins a block of HTML, by the rules of CommonMark: with a tag that lays out a page, or, unless it goes
 * on with a paragraph, with any tag that has the line to itself; but not with <kbd>, whose tags do not show. */
static bool md_html_begins(md_line L, bool para) {
    static const char names[] = " address article aside base basefont blockquote body caption center col colgroup dd details dialog dir div dl dt fieldset "
        "figcaption figure footer form frame frameset h1 h2 h3 h4 h5 h6 head header hr html iframe legend li link main menu menuitem nav noframes ol optgroup "
        "option p param pre script search section style summary table tbody td textarea tfoot th thead title tr track ul ";
    if (md_indent(L, NULL) >= 4) return false;
    md_line T = md_trim(L);
    if (T.len < 2 || *T.s != '<') return false;
    if (T.s[1] == '?' || (T.s[1] == '!' && T.len > 2 && (md_letter(T.s[2]) || T.s[2] == '['))) return true;
    char name[16] = " ";
    int i = T.s[1] == '/' ? 2 : 1, n = 1;
    for (; i < T.len && n < 14 && (md_letter(T.s[i]) || (T.s[i] >= '0' && T.s[i] <= '9')); i++) name[n++] = (char)(T.s[i] >= 'A' && T.s[i] <= 'Z' ? T.s[i] + 32 : T.s[i]);
    name[n] = ' '; name[n + 1] = 0;
    if (n > 1 && (i == T.len || md_sp(T.s[i]) || T.s[i] == '>' || T.s[i] == '/') && strstr(names, name)) return true;
    return !para && strcmp(name, " kbd ") && md_html_tag(&(md_html){ T.s, NULL, NULL }, 0, T.len) == T.len;
}

bool cui__md_html_begins(const char *s, int n, bool para) { return md_html_begins((md_line){ s, n, 0 }, para); }

/* Joins paragraph lines: soft breaks become spaces, hard breaks and those of a block of HTML '\n', with the spaces that
 * its lines have in front beyond the first one. *block: where that begins, the length without one. */
static const char *md_join(md_ctx *c, const md_line *L, int n, int *out_len, int *block) {
    if (n == 1) {
        md_line T = md_trim(L[0]);
        *out_len = T.len;
        *block = md_html_begins(L[0], false) ? 0 : T.len;
        return T.s;
    }
    int total = n, html = 0;   /* html: the line that begins it */
    while (html < n && !md_html_begins(L[html], html > 0)) html++;
    for (int k = 0; k < n; k++) total += L[k].len + (k > html ? md_indent(L[k], NULL) : 0);
    char *buf = cui__frame_alloc(c->ui, (size_t)total + 1);
    int o = 0;
    for (int k = 0; k < n; k++) {
        int b, in = md_indent(L[k], &b);
        if (k == html) *block = o;
        if (k > html) for (in -= md_indent(L[html], NULL); in > 0; in--) buf[o++] = ' ';
        md_line T = md_skip(L[k], b);
        int e = T.len, sp = 0;
        while (e > 0 && md_sp(T.s[e - 1])) { e--; sp++; }
        bool last = k == n - 1, hard = false;
        if (!last) {
            if (sp >= 2 || k + 1 >= html) hard = true;
            else if (sp == 0 && e > 0 && T.s[e - 1] == '\\') { hard = true; e--; }
        }
        memcpy(buf + o, T.s, (size_t)e);
        o += e;
        if (!last) buf[o++] = hard ? '\n' : ' ';
    }
    buf[o] = 0;
    *out_len = o;
    if (html == n) *block = o;
    return buf;
}

static float md_paragraph(md_ctx *c, const md_box *b, const md_line *L, int n) {
    int len, block;
    const char *s = md_join(c, L, n, &len, &block);
    md_font f = md_body(c);
    bool tail = md_tail(c, L[n - 1]);
    md_inline in = md_parse_inline(c->ui, s, len, tail, false);
    md_split_html(c->ui, &in, s, len, block, tail);
    return md_inline_emit(c, &in, &f, b->fg, CUI_TEXT_LEFT, b->w);
}

static cui_id md_title_add(md_ctx *c, const char *s, int len, cui_id fold) {
    md_title *t = cui__frame_alloc(c->ui, sizeof *t);
    *t = (md_title){ { s, len }, cui__hash(&c->ntitles, sizeof c->ntitles, c->id ^ 0x3D717Eu), fold, c->titles };
    c->titles = t; c->ntitles++;
    return t->id;
}

static float md_heading(md_ctx *c, const md_box *b, int level, const char *s, int len, bool tail) {
    cui_theme *t = &c->ui->theme;
    float scale = c->body / t->text_body;
    float size;
    if (c->compact) size = level == 1 ? t->heading[3] : level == 2 ? t->text_lg : t->text_body;
    else size = level == 1 ? t->heading[1] : level == 2 ? t->heading[2] : level == 3 ? t->heading[3] : level == 4 ? t->text_lg : t->text_body;
    size *= scale;
    cui_font font = size >= 26 ? CUI_FONT_DISPLAY : CUI_FONT_MEDIUM;
    md_font f = md_make_font(c, size, font, font, size >= 26 ? 1.2f : 1.35f);
    c->title_id = md_title_add(c, s, len, c->fold);
    return md_inline_block(c, s, len, &f, level >= 6 ? c->fg2 : b->fg, tail, b->w);
}

static void md_lower(char *d, const char *s, int n) {
    for (int k = 0; k < n; k++) d[k] = (s[k] >= 'A' && s[k] <= 'Z') ? (char)(s[k] - 'A' + 'a') : s[k];
    d[n] = 0;
}

static float md_code(md_ctx *c, const md_line *L, int n, int strip, md_line lang, md_line title) {
    cui_ctx *ui = c->ui;
    int total = n + 1;
    for (int k = 0; k < n; k++) total += L[k].len;
    char *buf = cui__frame_alloc(ui, (size_t)total);
    int o = 0;
    float widest = 0;
    for (int k = 0; k < n; k++) {
        md_line T = md_strip_cols(L[k], strip);
        memcpy(buf + o, T.s, (size_t)T.len);
        o += T.len;
        if (k < n - 1) buf[o++] = '\n';
        if (c->fit) widest = CUI_MAX(widest, cui__text_width(ui, CUI_FONT_MONO, cui__fs(ui, c->body), T.s, T.len, true));
    }
    buf[o] = 0;
    char *lg = cui__frame_alloc(ui, 24);
    if (lang.len > 0 && lang.len < 24) md_lower(lg, lang.s, lang.len);
    else memcpy(lg, "text", 5);
    cui_code_opts co;
    memset(&co, 0, sizeof co);
    co.lang = lg;
    if (title.len > 0) co.title = cui__frame_strdup(ui, title.s, title.len);
    co.size = c->body;
    cui_code_block_ex(ui, cui__frame_printf(ui, "code%d", c->code_seq++), buf, &co);
    return c->fit ? widest + 42 : 0;
}

/* ---- block starts ---- */

typedef struct { bool ordered; char ch; int num, w; } md_marker;

static bool md_list_marker(md_line T, md_marker *m) {
    if (T.len < 1) return false;
    char c0 = T.s[0];
    if (c0 == '-' || c0 == '*' || c0 == '+') {
        if (T.len > 1 && !md_sp(T.s[1])) return false;
        m->ordered = false; m->ch = c0; m->num = 0; m->w = 1;
        return true;
    }
    int i = 0, num = 0;
    while (i < T.len && i < 9 && T.s[i] >= '0' && T.s[i] <= '9') { num = num * 10 + (T.s[i] - '0'); i++; }
    if (i == 0 || i >= T.len || (T.s[i] != '.' && T.s[i] != ')')) return false;
    if (i + 1 < T.len && !md_sp(T.s[i + 1])) return false;
    m->ordered = true; m->ch = T.s[i]; m->num = num; m->w = i + 1;
    return true;
}

static bool md_hrule(md_line T) {
    char ch = 0;
    int k = 0;
    for (int i = 0; i < T.len; i++) {
        char x = T.s[i];
        if (md_sp(x)) continue;
        if (!ch) { if (x != '-' && x != '*' && x != '_') return false; ch = x; }
        else if (x != ch) return false;
        k++;
    }
    return k >= 3;
}

/* setext underline: 1 for ===, 2 for ---, else 0 */
static int md_setext(md_line T) {
    T = md_trim(T);
    if (T.len < 1 || (T.s[0] != '=' && T.s[0] != '-')) return 0;
    for (int i = 0; i < T.len; i++) if (T.s[i] != T.s[0]) return 0;
    return T.s[0] == '=' ? 1 : 2;
}

static bool md_atx(md_line T, int *level, md_line *content) {
    int k = 0;
    while (k < T.len && T.s[k] == '#') k++;
    if (k < 1 || k > 6 || (k < T.len && !md_sp(T.s[k]))) return false;
    md_line C = md_trim(md_skip(T, k));
    int h = C.len;
    while (h > 0 && C.s[h - 1] == '#') h--;
    if (h < C.len && (h == 0 || md_sp(C.s[h - 1]))) { C.len = h; while (C.len > 0 && md_sp(C.s[C.len - 1])) C.len--; }
    *level = k; *content = C;
    return true;
}

/* Whether title= stands at i. */
static bool md_title_attr(md_line I, int i) { return I.len - i > 6 && !memcmp(I.s + i, "title=", 6); }

/* The title="..." on the line of a fence, in quotes of either kind or without them when it is one word; empty when there is none. */
static md_line md_fence_title(md_line T) {
    const md_html H = { T.s, NULL, NULL };
    int i = 0, e;
    while (i < T.len && T.s[i] == T.s[0]) i++;
    for (i = md_html_gap(&H, i, T.len); i < T.len; i = md_html_gap(&H, i, T.len)) {
        if (md_title_attr(T, i) && (e = md_html_value(&H, i + 6, T.len)) >= 0) {
            bool quoted = T.s[i + 6] == '"' || T.s[i + 6] == '\'';
            T.len = e - quoted;
            return md_trim(md_skip(T, i + 6 + quoted));
        }
        for (; i < T.len && !md_sp(T.s[i]); i++)   /* another word, which can have a value in quotes */
            if (T.s[i] == '=' && (e = md_html_value(&H, i + 1, T.len)) >= 0) i = e - 1;
    }
    return md_skip(T, T.len);
}

static bool md_fence(md_line T, char *ch, int *flen, md_line *info) {
    if (T.len < 3 || (T.s[0] != '`' && T.s[0] != '~')) return false;
    int k = 0;
    while (k < T.len && T.s[k] == T.s[0]) k++;
    if (k < 3) return false;
    md_line I = md_trim(md_skip(T, k));
    if (T.s[0] == '`' && md_has(I, '`')) return false;
    int w = 0;
    while (w < I.len && !md_sp(I.s[w])) w++;
    I.len = md_title_attr(I, 0) ? 0 : w;
    *ch = T.s[0]; *flen = k; *info = I;
    return true;
}

static bool md_fence_close(md_line L, char ch, int flen) {
    int b;
    if (md_indent(L, &b) >= 4) return false;
    md_line T = md_skip(L, b);
    int k = 0;
    while (k < T.len && T.s[k] == ch) k++;
    return k >= flen && md_blank(md_skip(T, k));
}

/* Whether T begins a comment that is a block: it has its lines for itself. */
static bool md_comment_open(md_line T) {
    if (!md_comment_mark(T.s, T.len)) return false;
    int e = md_comment_end(T.s, T.len, 2);
    return e < 0 || md_blank(md_skip(T, e));
}

/* Does line L start a block that ends a paragraph? */
/* The next tag <name or </name from i on, but not one in a code span or a comment: where it is, or -1. No comment ends
 * behind the offset comments_end, so what begins one there is text. */
static int md_tag_at(md_line L, int i, const char *name, int comments_end, bool *closing, bool *comment) {
    while (i < L.len) {
        if (*comment) {
            if ((i = md_comment_end(L.s, L.len, i)) < 0) return -1;
            *comment = false;
        } else if (L.s[i] == '`') {
            int k = i, e;
            while (k < L.len && L.s[k] == '`') k++;
            for (e = k; e < L.len;) {   /* the run that closes it has the same length */
                int q = e;
                while (q < L.len && L.s[q] == '`') q++;
                if (q - e == k - i) { k = q; break; }
                e = q > e ? q : e + 1;
            }
            i = k;
        } else if (L.s[i] == '\\') i += 2;
        else if (L.s[i] != '<') i++;
        else if (L.off + i < comments_end && md_comment_mark(L.s + i, L.len - i)) { *comment = true; i += 2; }
        else {
            *closing = i + 1 < L.len && L.s[i + 1] == '/';
            int j = i + 1 + *closing, k = 0;
            while (name[k] && j < L.len && (L.s[j] | 32) == name[k]) { j++; k++; }
            if (!name[k] && (j == L.len || md_sp(L.s[j]) || L.s[j] == '>' || L.s[j] == '/')) return i;
            i++;
        }
    }
    return -1;
}
static int md_tag_end(md_line L, int i) { return md_html_tag(&(md_html){ L.s, NULL, NULL }, i, L.len); }

/* The length of the <details> tag that a line begins with, or 0; *open: whether it has the attribute of that name. */
static int md_details_tag(md_line T, bool *open) {
    bool closing, comment = false;
    *open = false;
    if (T.len < 9 || T.s[0] != '<' || (T.s[1] | 32) != 'd' || md_tag_at(T, 0, "details", 0, &closing, &comment) != 0 || closing) return 0;
    int e = md_tag_end(T, 0);
    if (e < 0) return 0;
    const md_html H = { T.s, NULL, NULL };
    for (int i = md_html_gap(&H, 8, e); i < e - 1;) {
        int a = i;
        while (i < e - 1 && !strchr(" \t=/", T.s[i])) i++;
        if (i - a == 4 && (T.s[a] | 32) == 'o' && (T.s[a + 1] | 32) == 'p' && (T.s[a + 2] | 32) == 'e' && (T.s[a + 3] | 32) == 'n') *open = true;
        i = md_html_gap(&H, i, e);
        if (T.s[i] == '=') i = md_html_gap(&H, md_html_value(&H, md_html_gap(&H, i + 1, e), e), e);
        else if (T.s[i] == '/') i++;
    }
    return e;
}

static bool md_interrupts(md_line L) {
    int b;
    if (md_blank(L) || md_indent(L, &b) >= 4) return false;
    md_line T = md_skip(L, b), I;
    char ch;
    int k;
    bool open;
    if (md_fence(T, &ch, &k, &I) || md_atx(T, &k, &I) || T.s[0] == '>' || md_hrule(T) || md_comment_open(T) || md_details_tag(T, &open)) return true;
    md_marker m;
    if (md_list_marker(T, &m)) return !md_blank(md_skip(T, m.w)) && (!m.ordered || m.num == 1);
    return false;
}

/* ------------------------------------------------------------------------ */
/* Markdown source, for the markdown editor                                 */
/* ------------------------------------------------------------------------ */

void cui__md_inline_styles(cui_ctx *ui, const char *s, int n, uint8_t *out) {
    if (n <= 0) return;
    md_inline in = md_parse_inline(ui, s, n, false, true);
    md_styles(&in, s, n, out);
    for (int i = 0; i < n;) {
        if (!(out[i] & CUI__MD_MARK)) { i++; continue; }
        int j = i;
        while (j < n && (out[j] & CUI__MD_MARK)) j++;
        uint8_t before = i > 0 ? out[i - 1] : 0, after = j < n ? out[j] : 0;
        /* the backticks around code, with the spaces they set off */
        for (int k = i; (before & CUI__MD_CODE) && k < j && (s[k] == '`' || (s[k] == ' ' && k == i)); k++) out[k] |= CUI__MD_CODE;
        for (int k = j - 1; (after & CUI__MD_CODE) && k >= i && (s[k] == '`' || (s[k] == ' ' && k == j - 1)); k--) out[k] |= CUI__MD_CODE;
        /* marks inside a styled span belong to it */
        uint8_t around = before & after & (CUI__MD_STRONG | CUI__MD_EM | CUI__MD_STRIKE | CUI__MD_LINK);
        for (int k = i; k < j; k++) out[k] |= around;
        if (s[j - 1] == '\\' && j < n) out[j - 1] |= after & (CUI__MD_STRONG | CUI__MD_EM | CUI__MD_STRIKE | CUI__MD_LINK);   /* and an escape to its character */
        i = j;
    }
}

const char *cui__md_link_at(cui_ctx *ui, const char *s, int n, int at) {
    if (at < 0 || at >= n) return NULL;
    md_inline in = md_parse_inline(ui, s, n, false, true);
    const md_link *best = NULL;
    for (int k = 0; k < in.nlinks; k++) {
        const md_link *l = &in.links[k];
        if (l->len > 0 && s + at >= l->from && s + at < l->to && (!best || l->to - l->from < best->to - best->from)) best = l;
    }
    return best ? md_link_url(ui, best) : NULL;
}

bool cui__md_link_parts(cui_ctx *ui, const char *s, int n, int a, int b, cui__md_link_source *out) {
    memset(out, 0, sizeof *out);
    if (a < 0 || b > n) return false;
    md_inline in = md_parse_inline(ui, s, n, false, true);
    const md_link *best = NULL;
    for (int k = 0; k < in.nlinks; k++) {
        const md_link *l = &in.links[k];
        bool around = a == b ? s + a > l->from && s + a < l->to : s + a >= l->from && s + b <= l->to;
        if (!around) continue;
        if (*l->from == '!') { out->image = true; out->from = (int)(l->from - s); out->to = (int)(l->to - s); }
        else if ((*l->from == '[' || *l->from == '<') && (!best || l->to - l->from < best->to - best->from)) best = l;
    }
    if (!best) return false;
    out->from = (int)(best->from - s); out->to = (int)(best->to - s);
    bool text = !best->autolink && best->text_to > best->from + 1;
    out->a = text ? out->from + 1 : best->len > 0 ? (int)(best->url - s) : out->to;
    out->b = text ? (int)(best->text_to - s) : out->a + best->len;
    return true;
}

bool cui__md_links_in(cui_ctx *ui, const char *s, int n, int a, int b) {
    md_inline in = md_parse_inline(ui, s, n, false, true);
    for (int k = 0; k < in.nlinks; k++) if (*in.links[k].from != '!' && in.links[k].from < s + b && in.links[k].to > s + a) return true;
    return false;
}

/* The > marks at the start of T, each with its space; what follows them. first: how far the first may be indented. */
static md_line md_quotes(md_line T, int max, int first, int *depth) {
    int b;
    for (*depth = 0; *depth < max; ++*depth) {
        if (md_indent(T, &b) >= (*depth ? 4 : first) || b >= T.len || T.s[b] != '>') break;
        T = md_skip(T, b + 1);
        if (T.len > 0 && T.s[0] == ' ') T = md_skip(T, 1);
    }
    return T;
}

/* How many of the open items a line indented by ind columns is in. */
static int md_items_at(const cui__md_scan *st, int q, int ind) {
    int n = st->items[q];
    while (n > 0 && st->cols[q][n - 1] > ind) n--;
    return n;
}

/* A list marker at the start of T, ind columns in: fills in the item and returns its text. */
static md_line md_scan_item(cui__md_scan *st, cui__md_source_line *out, md_line T, const md_marker *m, int ind) {
    out->list = true; out->ordered = m->ordered; out->ch = m->ch; out->num = m->num;
    out->marker = T.off; out->marker_end = T.off + m->w;
    md_line R = md_skip(T, m->w);
    int bytes, sp = md_indent(R, &bytes);
    bool empty = md_blank(R), apart = !empty && sp <= 4;   /* more than four spaces: code after one of them */
    out->content_col = ind + m->w + (apart ? sp : 1);
    R = md_skip(R, empty ? R.len : apart ? bytes : 1);
    out->box = R.off;
    if (R.len >= 3 && R.s[0] == '[' && R.s[2] == ']' && (R.s[1] == ' ' || R.s[1] == 'x' || R.s[1] == 'X') && (R.len == 3 || md_sp(R.s[3]))) {
        out->task = true; out->checked = R.s[1] != ' ';
        R = md_skip(R, 4);
    }
    int q = st->quote > 0;
    if (st->items[q] < CUI_COUNTOF(st->cols[q])) st->items[q]++;
    st->cols[q][st->items[q] - 1] = out->content_col;
    st->para = false;
    return R;
}

static const struct { const char *mark, *name, *icon; cui_tone tone; } md_alerts[] = {
    { "[!note]", "Note", CUI_ICON_INFO, CUI_TONE_INFO },
    { "[!tip]", "Tip", CUI_ICON_LIGHTBULB, CUI_TONE_SUCCESS },
    { "[!important]", "Important", CUI_ICON_MESSAGE_SQUARE, CUI_TONE_VIOLET },
    { "[!warning]", "Warning", CUI_ICON_TRIANGLE_ALERT, CUI_TONE_WARNING },
    { "[!caution]", "Caution", CUI_ICON_CIRCLE_ALERT, CUI_TONE_DANGER },
};

/* Which alert the first line of a quote makes of it, 0 when it is a plain one. *open: the line is the
 * beginning of a mark, which the text still to come may finish. */
static uint8_t md_alert(md_line T, bool *open) {
    T = md_trim(T);
    if (open) *open = false;
    for (int k = 0; k < CUI_COUNTOF(md_alerts); k++) {
        const char *mark = md_alerts[k].mark;
        int i = 0;
        while (i < T.len && mark[i] && cui__ascii_lower((unsigned char)T.s[i]) == mark[i]) i++;
        if (i < T.len) continue;
        if (!mark[i]) return (uint8_t)(k + 1);
        if (open && i > 0) *open = true;
    }
    return 0;
}

cui_color cui__md_alert_color(cui_ctx *ui, int alert) { return cui__tone_color(ui, md_alerts[alert - 1].tone); }

/* Whether the line [s, s + n) is a mark of front matter: --- and nothing else, or ... at its end. */
static bool md_front_mark(const char *s, int n, bool end) {
    while (n > 0 && (md_sp(s[n - 1]) || s[n - 1] == '\r')) n--;
    return n == 3 && (!memcmp(s, "---", 3) || (end && !memcmp(s, "...", 3)));
}

/* An empty line after the first --- makes that a rule. */
int cui__md_front_end(const char *text, int len) {
    const char *s = text, *end = s + len;
    for (int k = 0; s <= end; k++) {
        const char *nl = memchr(s, '\n', (size_t)(end - s));
        int n = (int)((nl ? nl : end) - s), i = 0;
        if (k == 0 && !md_front_mark(s, n, false)) return 0;
        while (i < n && (md_sp(s[i]) || s[i] == '\r')) i++;
        if (k == 1 && (i == n || md_front_mark(s, n, true))) return 0;
        if (k > 1 && md_front_mark(s, n, true)) return (int)(s - text) + n;
        if (!nl) return 0;
        s = nl + 1;
    }
    return 0;
}

/* Whether a comment that is open at s ends before the text does. */
static bool md_scan_closes(cui__md_scan *st, const char *s) {
    if (!st->unclosed && st->end && md_comment_end(s, (int)(st->end - s), 0) < 0) st->unclosed = true;
    return st->end && !st->unclosed;
}

void cui__md_scan_line(cui__md_scan *st, const char *s, int n, cui__md_source_line *out) {
    memset(out, 0, sizeof *out);
    md_line L = { s, n, 0 }, T;
    int depth, b, outer = st->items[0] ? st->cols[0][st->items[0] - 1] : 0;   /* a quote in an item is indented by it */
    if (st->fence || st->comment) {
        T = md_quotes(L, st->quote, 4 + outer, &depth);
        if (depth == st->quote && (md_blank(T) || md_indent(T, NULL) >= st->fence_col)) {
            bool close = st->comment ? md_comment_end(T.s, T.len, 0) >= 0 : md_fence_close(md_strip_cols(T, st->fence_col), st->fence, st->fence_len);
            out->kind = st->comment ? CUI__MDL_COMMENT : close ? CUI__MDL_FENCE : CUI__MDL_CODE;
            out->quote = (uint8_t)depth;
            out->quote_end = out->content = out->text = T.off;
            out->text_end = n;
            out->indent = md_indent(T, NULL);
            out->alert = st->alert;
            out->closes = close && !st->comment;
            if (close) { st->fence = 0; st->comment = false; }
            return;
        }
        st->fence = 0;
        st->comment = false;   /* the quote or the item it was in ended */
    }
    T = md_quotes(L, MD_MAX_DEPTH, 4 + outer, &depth);
    md_marker m;
    bool item = st->items[0] && md_indent(T, &b) < 4 + outer && md_list_marker(md_skip(T, b), &m);   /* the next one of the list around the quote */
    if (depth < st->quote && st->para && !md_blank(T) && !md_interrupts(T) && !item) {   /* goes on with the quote's paragraph without its mark */
        out->kind = CUI__MDL_TEXT;
        out->quote = (uint8_t)depth;
        out->quote_end = T.off;
        out->indent = md_indent(T, &b);
        out->content = out->text = T.off + b;
        out->text_end = n;
        return;
    }
    if (depth != st->quote) { st->items[1] = 0; st->para = false; }
    if (depth > 0) st->items[0] = md_items_at(st, 0, md_indent(L, NULL));   /* a quote may be in an item, which goes on after it */
    bool mark = depth == 1 && st->quote == 0 && !st->items[0] && md_indent(T, NULL) < 4 && (st->alert = md_alert(T, NULL)) != 0;   /* only a quote's first line */
    if (depth == 0) st->alert = 0;
    st->quote = depth;
    out->alert = st->alert;
    out->quote = (uint8_t)depth;
    out->quote_end = out->content = out->text = T.off;
    out->text_end = n;
    if (mark) { out->kind = CUI__MDL_ALERT; return; }
    if (md_blank(T)) { out->kind = CUI__MDL_BLANK; out->content = n; st->para = false; return; }

    int ind = out->indent = md_indent(T, &b);
    int q = depth > 0, in = md_items_at(st, q, ind);
    bool in_list = st->items[q] > 0;
    int rel = in ? ind - st->cols[q][in - 1] : in_list ? CUI_MIN(ind, 3) : ind;
    if (rel >= 4 && !st->para) { out->kind = CUI__MDL_CODE; out->indented = true; return; }
    T = md_skip(T, b);
    /* a lone - or = is not taken for an underline: it may become a list item, and the line above would jump */
    int setext = st->para && rel < 4 && (in || !in_list) && md_trim(T).len > 1 ? md_setext(T) : 0;
    bool was_para = st->para;
    if (setext) { out->kind = CUI__MDL_UNDERLINE; out->level = (uint8_t)setext; st->para = false; return; }
    if (rel < 4 && md_hrule(T)) { out->kind = CUI__MDL_RULE; st->para = false; st->items[q] = in; return; }
    if (rel < 4 && md_list_marker(T, &m) && (!was_para || in_list || (!md_blank(md_skip(T, m.w)) && (!m.ordered || m.num == 1)))) {
        st->items[q] = in;
        T = md_scan_item(st, out, T, &m, ind);
        if (!out->task && md_indent(T, NULL) >= 4) { out->kind = CUI__MDL_CODE; out->indented = true; out->content = out->text = T.off; return; }
    } else if (!was_para || (rel < 4 && md_interrupts(T))) st->items[q] = in;
    out->content = out->text = T.off;

    int level, len;
    char ch;
    md_line C;
    if (rel < 4 && md_atx(T, &level, &C)) {
        out->kind = CUI__MDL_HEADING; out->level = (uint8_t)level;
        out->text = C.len > 0 ? C.off : n; out->text_end = C.len > 0 ? C.off + C.len : n;
        st->para = false;
    } else if (rel < 4 && md_fence(T, &ch, &len, &C)) {
        out->kind = CUI__MDL_FENCE;
        out->lang = C.off; out->lang_len = C.len;
        st->fence = ch; st->fence_len = len; st->fence_col = out->list ? out->content_col : in ? st->cols[q][in - 1] : 0;
        st->para = false;
    } else if (rel < 4 && md_comment_open(T) && ((len = md_comment_end(T.s, T.len, 2)) >= 0 || md_scan_closes(st, s + n))) {
        out->kind = CUI__MDL_COMMENT;
        out->starts = true;
        st->comment = len < 0;
        st->fence_col = out->list ? out->content_col : in ? st->cols[q][in - 1] : 0;
        st->para = false;
    } else {
        out->kind = CUI__MDL_TEXT;
        out->starts = !st->para;
        st->para = T.len > 0;
    }
}

/* A | separates two cells, unless a \ stands in front of it. */
static bool md_pipe(const char *s, int i) { return s[i] == '|' && !(i > 0 && s[i - 1] == '\\'); }

static int md_cells(md_line T, md_line *cells, int max) {
    T = md_trim(T);
    int i = 0, n = T.len;
    if (i < n && T.s[i] == '|') i++;
    if (n > i && md_pipe(T.s, n - 1)) n--;
    int count = 0, st = i;
    for (int k = i; k <= n; k++) {
        if (k == n || md_pipe(T.s, k)) {
            if (count < max) {
                md_line C = { T.s + st, k - st, T.off + st };
                cells[count] = md_trim(C);
            }
            count++;
            st = k + 1;
        }
    }
    return count;
}

/* Alignment row: column count, or 0. partial accepts an unfinished last cell. */
static int md_delim_row(md_line T, uint8_t *align, int max, bool partial) {
    md_line cells[MD_MAX_COLS];
    if (!md_has(T, '|') || (!md_has(T, '-') && !partial)) return 0;
    int n = md_cells(T, cells, MD_MAX_COLS);
    for (int k = 0; k < n && k < MD_MAX_COLS; k++) {
        md_line C = cells[k];
        bool left = C.len > 0 && C.s[0] == ':', right = C.len > 1 && C.s[C.len - 1] == ':';
        int dashes = 0;
        for (int q = left ? 1 : 0; q < C.len - (right ? 1 : 0); q++) { if (C.s[q] != '-') return 0; dashes++; }
        if (!dashes && !(partial && k == n - 1)) return 0;
        if (k < max) align[k] = (uint8_t)(left && right ? CUI_TEXT_CENTER : right ? CUI_TEXT_RIGHT : CUI_TEXT_LEFT);
    }
    return n;
}

/* A table starts at line i: header cells and their alignments. */
static int md_table_at(md_ctx *c, const md_line *L, int n, int i, uint8_t *align) {
    md_line H = L[i];
    if (md_blank(H) || md_indent(H, NULL) >= 4 || !md_has(H, '|')) return 0;
    md_line cells[MD_MAX_COLS];
    int nh = md_cells(H, cells, MD_MAX_COLS);
    for (int k = 0; k < MD_MAX_COLS; k++) align[k] = CUI_TEXT_LEFT;
    if (i + 1 < n && md_indent(L[i + 1], NULL) < 4) {
        bool partial = md_open_line(c, L[i + 1]);
        int nd = md_delim_row(L[i + 1], align, MD_MAX_COLS, partial);
        if (nd == nh || (partial && nd > 0 && nd <= nh)) return nh;
    }
    /* still arriving: a header row that waits for its alignment row */
    if (md_open_line(c, H) && md_trim(H).s[0] == '|') return nh;
    return 0;
}

int cui__md_table_cols(const char *head, int nh, const char *delim, int nd, uint8_t *align) {
    md_line L[2] = { { head, nh, 0 }, { delim, nd, nh + 1 } };
    md_ctx c;
    memset(&c, 0, sizeof c);
    return md_table_at(&c, L, 2, 0, align);
}

int cui__md_row_cells(const char *s, int n, cui__md_row *row) {
    md_line T = md_trim((md_line){ s, n, 0 });
    int np = 0;
    row->lead = row->trail = false;
    for (int i = T.off; i < T.off + T.len; i++) {
        if (!md_pipe(s, i)) continue;
        if (np == CUI_COUNTOF(row->pipes)) return 0;
        row->pipes[np++] = i;
    }
    row->npipes = np;
    row->lead = np > 0 && row->pipes[0] == T.off;
    row->trail = np > row->lead && row->pipes[np - 1] == T.off + T.len - 1;
    row->n = np - row->lead - row->trail + 1;
    for (int c = 0; c < row->n; c++) {
        int a = c + row->lead > 0 ? row->pipes[c + row->lead - 1] + 1 : T.off, b = c + row->lead < np ? row->pipes[c + row->lead] : T.off + T.len;
        md_line C = md_trim((md_line){ s + a, b - a, a });
        row->cells[c].from = a; row->cells[c].to = b;
        row->cells[c].a = C.len > 0 ? C.off : a + (b > a);
        row->cells[c].b = row->cells[c].a + C.len;
    }
    return row->n;
}

/* ---- a block line by line ---- */

/* Where a line stands among the blocks around it, as md_blocks will have it, without building them. Zero at the start. */
typedef struct {
    struct { int ind, col; } in[MD_MAX_DEPTH + 1];   /* the quotes (col 0) and list items it is in; of these the columns of the marker and the text */
    struct { int html, strip; } at[MD_MAX_DEPTH + 2];   /* for the lines in so many of them: how many details are open whose tag no empty line
                                 * ended yet, and the columns their text is further in, which make no code (-1 not known yet) */
    int depth, flen;
    char fence;                 /* in a fenced code block */
    bool para, comment;         /* in a paragraph, in a comment that is a block */
    bool begins, indented;      /* of the last line: it begins its paragraph; it is code by its indentation */
} md_walk;

/* Whether a comment ends behind the offset off. */
static bool md_comment_ends(md_ctx *c, int off) {
    if (c->comments_end < 0)
        for (c->comments_end = c->len; c->comments_end > 0; c->comments_end--)
            if (c->comments_end >= 3 && !memcmp(c->src + c->comments_end - 3, "-->", 3)) break;
    return off < c->comments_end;
}

/* A line at depth k without the columns that the text of details is further in. */
static md_line md_walk_strip(md_walk *W, int k, md_line T) {
    if (md_blank(T)) W->at[k].html = 0;
    if (!W->at[k].html) return T;
    if (W->at[k].strip < 0) W->at[k].strip = md_indent(T, NULL);
    return md_strip_cols(T, W->at[k].strip);
}

/* Takes the next line. Returns what it is: BK_PARA, BK_HEADING (# or the line below its text), BK_CODE, BK_HR, BK_DETAILS for
 * its tags and BK_NONE when it is empty or a comment. *out is the line without the marks of what it is in. */
static int md_walk_line(md_ctx *c, md_walk *W, md_line L, md_line *out) {
    md_line T = L, C;
    md_marker m;
    int k = 0, b, ind, level;
    W->begins = W->indented = false;
    for (;; k++) {
        T = md_walk_strip(W, k, T);
        if (k == W->depth) break;
        ind = md_indent(T, &b);
        if (!W->in[k].col) {
            if (ind >= 4 || b >= T.len || T.s[b] != '>') break;
            T = md_skip(T, b + 1);
            if (T.len > 0 && md_sp(T.s[0])) T = md_skip(T, 1);
        } else if (ind >= W->in[k].col) T = md_strip_cols(T, W->in[k].col);
        else if (md_blank(T) || (ind > W->in[k].ind && ind < W->in[k].ind + 4 && md_list_marker(md_skip(T, b), &m))) T = md_skip(T, b);
        else break;
    }
    *out = T;
    if (k < W->depth) {
        md_line R = md_skip(T, md_indent_bytes(T));
        if (W->para && !md_blank(T) && !md_interrupts(T) && !(W->in[k].col && md_list_marker(R, &m))) {   /* a paragraph goes on without the marks */
            *out = R;
            if (md_indent(T, NULL) >= 4 || !md_setext(T)) return BK_PARA;
            W->para = false;
            return BK_HEADING;
        }
        W->depth = k;
        W->para = W->comment = false;
        W->fence = 0;
    }
    if (W->fence) {
        if (md_fence_close(T, W->fence, W->flen)) W->fence = 0;
        return BK_CODE;
    }
    if (W->comment) { W->comment = md_comment_end(T.s, T.len, 0) < 0; return BK_NONE; }
    if (md_blank(T)) { W->para = false; return BK_NONE; }
    for (;;) {
        ind = md_indent(T, &b);
        *out = md_skip(T, b);
        if (W->depth == CUI_COUNTOF(W->in)) break;   /* too deep: text */
        if (ind >= 4 && W->para) return BK_PARA;
        if (ind >= 4) { W->indented = true; return BK_CODE; }
        T = *out;
        if (W->para && md_setext(T)) { W->para = false; return BK_HEADING; }
        if (T.s[0] == '>') {
            W->in[W->depth].ind = W->in[W->depth].col = 0;
            T = md_skip(T, 1);
            if (T.len > 0 && md_sp(T.s[0])) T = md_skip(T, 1);
        } else if (!md_hrule(T) && md_list_marker(T, &m) && !(W->para && !md_interrupts(T))) {
            T = md_skip(T, m.w);
            int sp = md_indent(T, &b);
            bool apart = !md_blank(T) && sp <= 4;
            W->in[W->depth].ind = ind;
            W->in[W->depth].col = ind + m.w + (apart ? sp : 1);
            T = md_skip(T, apart ? b : 1);
        } else break;
        W->at[++W->depth].html = 0;
        W->para = false;
        *out = T;
        if (md_blank(T)) return BK_NONE;
    }
    T = *out;
    const bool para = W->para, deep = W->depth == CUI_COUNTOF(W->in);
    W->para = false;
    if (!deep && md_fence(T, &W->fence, &W->flen, &C)) return BK_CODE;
    W->fence = 0;
    if (!deep && md_atx(T, &level, &C)) return BK_HEADING;
    if (!deep && md_hrule(T)) return BK_HR;
    if (!deep && md_comment_open(T) && (c->streaming || md_comment_ends(c, T.off + 4))) {
        W->comment = md_comment_end(T.s, T.len, 2) < 0;
        return BK_NONE;
    }
    bool closing, comment = false;
    const int details = md_tag_at(T, 0, "details", 0, &closing, &comment);
    if (details == 0 || (details > 0 && closing) || md_tag_at(T, 0, "summary", 0, &closing, &comment) == 0) {
        int *html = &W->at[W->depth].html;
        *html = details < 0 ? CUI_MAX(*html, 1) : closing ? CUI_MAX(*html - 1, 0) : *html + 1;
        W->at[W->depth].strip = -1;
        return BK_DETAILS;
    }
    W->begins = !para;
    W->para = true;
    return BK_PARA;
}

static float md_blocks(md_ctx *c, const md_line *L, int n, const md_box *b);

static int md_list(md_ctx *c, const md_box *b, const md_line *L, int n, int i, float *nat) {
    cui_ctx *ui = c->ui;
    typedef struct { int start, end, content_col; md_line first; bool task, checked; int task_off; } md_item;
    md_item *items = cui__frame_alloc(ui, sizeof(md_item) * (size_t)(n - i + 1));
    int count = 0;
    bool loose = false;
    md_marker m0;
    memset(&m0, 0, sizeof m0);
    int j = i;
    while (j < n) {
        int bytes, ind = md_indent(L[j], &bytes);
        md_line T = md_skip(L[j], bytes);
        md_marker m;
        if (ind >= 4 || !md_list_marker(T, &m)) break;
        if (count > 0 && (m.ordered != m0.ordered || m.ch != m0.ch)) break;
        if (count == 0) m0 = m;
        md_item *it = &items[count++];
        md_line R = md_skip(T, m.w);
        int sb, sp = md_indent(R, &sb);
        if (md_blank(R)) { it->content_col = ind + m.w + 1; R = md_skip(R, R.len); }
        else if (sp > 4) { it->content_col = ind + m.w + 1; R = md_skip(R, 1); }
        else { it->content_col = ind + m.w + sp; R = md_skip(R, sb); }
        /* task item: [ ], [x] or [X] then a space or the end */
        it->task = false;
        if (R.len >= 3 && R.s[0] == '[' && R.s[2] == ']' && (R.s[1] == ' ' || R.s[1] == 'x' || R.s[1] == 'X') && (R.len == 3 || md_sp(R.s[3]))) {
            it->task = true; it->checked = R.s[1] != ' '; it->task_off = R.off + 1;
            R = md_skip(R, R.len > 3 ? 4 : 3);
        }
        it->first = R;
        it->start = j;
        int last = j;
        md_walk W = { 0 };
        md_line in;
        md_walk_line(c, &W, R, &in);
        j++;
        while (j < n) {
            if (md_blank(L[j])) { md_walk_line(c, &W, md_skip(L[j], L[j].len), &in); j++; continue; }
            int ib, indj = md_indent(L[j], &ib);
            md_line Tj = md_skip(L[j], ib);
            md_marker mj;
            bool marker = indj < 4 + ind && md_list_marker(Tj, &mj);
            if (indj >= it->content_col) {}
            else if (marker && indj > ind) {}                 /* nested a little short of the content column */
            else if (W.para && !md_interrupts(L[j]) && !marker) {}   /* lazy continuation */
            else break;
            md_walk_line(c, &W, md_strip_cols(L[j], CUI_MIN(indj, it->content_col)), &in);
            last = j;
            j++;
        }
        it->end = last + 1;
        for (int q = it->start + 1; q < it->end; q++) if (md_blank(L[q])) loose = true;
        /* the next item follows, maybe after blank lines */
        int k = it->end;
        while (k < n && md_blank(L[k])) k++;
        if (k >= n) { j = it->end; break; }
        int kb, indk = md_indent(L[k], &kb);
        md_marker mk;
        if (indk >= 4 || !md_list_marker(md_skip(L[k], kb), &mk) || mk.ordered != m0.ordered || mk.ch != m0.ch) { j = it->end; break; }
        if (k > it->end) loose = true;
        j = k;
    }
    if (count == 0) return i + 1;
    md_font f = md_body(c);
    float u = c->u;
    bool any_task = false;
    for (int k = 0; k < count; k++) any_task |= items[k].task;
    float colw = 18 * u;
    const char *last_num = NULL;
    if (m0.ordered) {
        last_num = cui__frame_printf(ui, "%d%c", m0.num + count - 1, m0.ch);
        colw = CUI_MAX(colw, cui__text_width(ui, f.reg, f.size, last_num, -1, true) + 9 * u);
    }
    if (any_task) colw = CUI_MAX(colw, 26.0f * CUI_MAX(1.0f, u));
    int list = cui__node_new(ui, 0);
    ui->nodes[list].w = CUI_FILL;
    ui->nodes[list].gap = (loose ? 10 : (c->compact ? 3 : 4)) * u;
    cui__open(ui, list);
    float best = 0;
    for (int k = 0; k < count; k++) {
        md_item *it = &items[k];
        int row = cui__node_new(ui, 0);
        cui_node *rn = &ui->nodes[row];
        rn->dir = CUI_ROW; rn->align = CUI_ALIGN_START; rn->w = CUI_FILL;
        cui__open(ui, row);
        int mk = cui__leaf(ui, 0, CUI_PX(colw), CUI_PX(f.lh));
        if (it->task) {
            cui_node *mn = &ui->nodes[mk];
            mn->dir = CUI_ROW; mn->align = CUI_ALIGN_CENTER;
            cui__open(ui, mk);
            bool v = it->checked;
            if (cui_checkbox_ex(ui, cui__frame_printf(ui, "##task%d", it->task_off), &v, NULL)) {
                c->res->task_offset = it->task_off;
                c->res->task_checked = v;
                int line = 1;
                for (int q = 0; q < it->task_off && q < c->len; q++) if (c->src[q] == '\n') line++;
                c->res->task_line = line;
            }
            cui__close(ui);
        } else {
            md_mark_paint *mp = cui__frame_alloc(ui, sizeof *mp);
            mp->kind = m0.ordered ? 1 : 0;
            mp->depth = b->depth;
            mp->c = c->marker_c;
            mp->f = f;
            if (m0.ordered) mp->num = cui__frame_printf(ui, "%d%c", m0.num + k, m0.ch);
            ui->nodes[mk].paint = md_paint_marker;
            ui->nodes[mk].paint_data = mp;
        }
        /* the item's lines with the list prefix removed */
        int nl = it->end - it->start;
        md_line *sub = cui__frame_alloc(ui, sizeof(md_line) * (size_t)nl);
        sub[0] = it->first;
        for (int q = 1; q < nl; q++) {
            md_line Lq = L[it->start + q];
            int qi = md_indent(Lq, NULL);
            sub[q] = md_blank(Lq) ? md_skip(Lq, Lq.len) : md_strip_cols(Lq, CUI_MIN(qi, it->content_col));
        }
        int col = cui__node_new(ui, 0);
        ui->nodes[col].w = CUI_FILL;
        cui__open(ui, col);
        md_box cb = { b->w - colw, b->depth + 1, !loose, it->task && it->checked ? c->fg2 : b->fg, false };
        float w = md_blocks(c, sub, nl, &cb);
        cui__close(ui);
        cui__close(ui);
        best = CUI_MAX(best, w + colw);
    }
    cui__close(ui);
    if (nat) *nat = best;
    return j;
}

/* The name of an alert with its icon. */
static float md_alert_title(md_ctx *c, int alert, cui_color color, float W) {
    cui_ctx *ui = c->ui;
    const char *name = md_alerts[alert - 1].name;
    md_font f = md_body(c);
    f.reg = f.bold;
    float icon = f.size * 1.15f, gap = 6 * c->u;
    int row = cui__node_new(ui, 0);
    cui_node *rn = &ui->nodes[row];
    rn->dir = CUI_ROW; rn->align = CUI_ALIGN_CENTER; rn->w = CUI_FILL; rn->gap = gap;
    cui__open(ui, row);
    cui_icon(ui, md_alerts[alert - 1].icon, icon, color);
    float w = md_inline_block(c, name, (int)strlen(name), &f, color, false, W - icon - gap);
    cui__close(ui);
    return w + icon + gap;
}

static int md_quote(md_ctx *c, const md_box *b, const md_line *L, int n, int i, float *nat) {
    cui_ctx *ui = c->ui;
    int alert = 0;
    bool held = false;
    md_line *sub = cui__frame_alloc(ui, sizeof(md_line) * (size_t)(n - i));
    int count = 0, j = i;
    md_walk W = { 0 };
    md_line in;
    while (j < n) {
        int bytes, ind = md_indent(L[j], &bytes);
        md_line T = md_skip(L[j], bytes);
        if (ind < 4 && T.len > 0 && T.s[0] == '>') {
            T = md_skip(T, 1);
            if (T.len > 0 && md_sp(T.s[0])) T = md_skip(T, 1);
            if (j == i && b->alerts && md_indent(T, NULL) < 4) {   /* an alert, but not in a list or another quote */
                alert = md_alert(T, &held);
                held = held && md_open_line(c, L[j]);
            }
            if (!(j == i && (alert || held))) { sub[count++] = T; md_walk_line(c, &W, T, &in); }
        } else if (W.para && !md_blank(L[j]) && !md_interrupts(L[j])) {
            sub[count++] = L[j];   /* lazy continuation of a quoted paragraph */
        } else break;
        j++;
    }
    float u = c->u;
    int q = cui__node_new(ui, 0);
    cui_node *qn = &ui->nodes[q];
    qn->w = CUI_FILL;
    qn->pad[3] = 14 * u;
    cui_color *rc = cui__frame_alloc(ui, sizeof *rc);
    *rc = alert && !c->custom_color ? cui__md_alert_color(ui, alert) : c->rail_c;
    qn->paint = md_paint_rail;
    qn->paint_data = rc;
    cui__open(ui, q);
    md_box qb = { b->w - 14 * u, b->depth + 1, false, alert ? b->fg : c->fg2, false };
    float title = 0;
    if (alert) {
        title = md_alert_title(c, alert, c->custom_color ? c->fg : *rc, qb.w);
        bool more = false;
        for (int k = 0; k < count; k++) more |= !md_blank(sub[k]);
        if (more) md_space(c, 4 * u);
    } else if (held) md_space(c, md_body(c).lh);   /* what the line is going to be is not known yet */
    float w = md_blocks(c, sub, count, &qb);
    cui__close(ui);
    if (nat) *nat = CUI_MAX(w, title) + 14 * u;
    return j;
}

static int md_table(md_ctx *c, const md_box *b, const md_line *L, int n, int i, int ncols, const uint8_t *align, float *nat) {
    cui_ctx *ui = c->ui;
    if (ncols > MD_MAX_COLS) ncols = MD_MAX_COLS;
    bool has_delim = i + 1 < n && md_delim_row(L[i + 1], (uint8_t[MD_MAX_COLS]){ 0 }, MD_MAX_COLS, md_open_line(c, L[i + 1])) > 0;
    int j = i + (has_delim ? 2 : 1);
    while (j < n && !md_blank(L[j]) && md_has(L[j], '|') && !md_comment_open(md_skip(L[j], md_indent_bytes(L[j])))) j++;
    int nrows = j - i - (has_delim ? 2 : 1);
    md_font f = md_body(c);
    md_font hf = md_make_font(c, c->ui->theme.text_sm * c->body / c->ui->theme.text_body, CUI_FONT_MEDIUM, CUI_FONT_MEDIUM, 1.3f);
    md_inline *cells = cui__frame_alloc(ui, sizeof(md_inline) * (size_t)((nrows + 1) * ncols));
    int *rowc = cui__frame_alloc(ui, sizeof(int) * (size_t)(nrows + 1));
    float *colw = cui__frame_alloc(ui, sizeof(float) * (size_t)ncols * 2), *floor_w = colw + ncols;
    md_line raw[MD_MAX_COLS];
    for (int r = 0; r <= nrows; r++) {
        md_line R = L[r == 0 ? i : i + (has_delim ? 2 : 1) + r - 1];
        int nc = md_cells(R, raw, MD_MAX_COLS);
        rowc[r] = CUI_MIN(nc, ncols);
        bool tail = r == nrows && md_tail(c, R);
        for (int k = 0; k < rowc[r]; k++) {
            md_inline *in = &cells[r * ncols + k];
            bool last = tail && k == rowc[r] - 1;
            *in = md_parse_inline(ui, raw[k].s, raw[k].len, last, false);
            md_split_html(ui, in, raw[k].s, raw[k].len, raw[k].len, last);
            for (int q = 0; r == 0 && q < in->nruns; q++) {   /* the titles are plain text, but without the tags of a key */
                in->runs[q].style &= (uint8_t)~(MS_HTML | MS_IN_HTML | MS_KEY);
                if (in->runs[q].key) in->runs[q].pads = in->runs[q].key = 0;
            }
            float w = md_runs_width(ui, in, r == 0 ? &hf : &f);
            if (r == 0) { floor_w[k] = w + 16; colw[k] = w + 16; }
            else colw[k] = CUI_MAX(colw[k], w + 16);
        }
    }
    float total = 18, u = c->u;
    for (int k = 0; k < ncols; k++) {
        floor_w[k] = CUI_MAX(floor_w[k], 48.0f * u);
        colw[k] = cui__clampf(colw[k], 48.0f * u, 360.0f * u);
        total += colw[k];
    }
    float natural = total;
    float avail = b->w;
    if (total < avail) {   /* fill the width, wider columns taking more */
        float extra = avail - total, sum = total - 18;
        for (int k = 0; k < ncols; k++) colw[k] += extra * colw[k] / sum;
    } else if (total > avail) {   /* narrow: long cells wrap first, then the table scrolls */
        for (int pass = 0; pass < 4 && total > avail + 0.5f; pass++) {
            float give = 0;
            for (int k = 0; k < ncols; k++) give += CUI_MAX(0.0f, colw[k] - CUI_MAX(floor_w[k], 120.0f * u));
            if (give <= 0) break;
            float need = CUI_MIN(give, total - avail);
            total = 18;
            for (int k = 0; k < ncols; k++) {
                float g = CUI_MAX(0.0f, colw[k] - CUI_MAX(floor_w[k], 120.0f * u));
                colw[k] -= need * g / give;
                total += colw[k];
            }
        }
    }
    cui_table_column *cols = cui__frame_alloc(ui, sizeof(cui_table_column) * (size_t)ncols);
    for (int k = 0; k < ncols; k++) {
        cols[k].title = k < rowc[0] ? md_plain(ui, &cells[k]) : "";
        cols[k].width = CUI_PX(colw[k]);
        cols[k].align = (cui_text_align)align[k];
    }
    cui_table_opts to;
    memset(&to, 0, sizeof to);
    to.compact = true;
    cui_table_begin_ex(ui, cui__frame_printf(ui, "table%d", c->table_seq++), cols, ncols, &to);
    for (int r = 1; r <= nrows; r++) {
        cui_table_row(ui, false);
        for (int k = 0; k < ncols; k++) {
            cui_table_cell(ui);
            if (k < rowc[r]) md_inline_emit(c, &cells[r * ncols + k], &f, b->fg, align[k], colw[k] - 16);
        }
    }
    cui_table_end(ui);
    if (nat) *nat = natural;
    return j;
}

/* Front matter at the top of the text, drawn as YAML. Returns how many lines it took. */
static int md_front(md_ctx *c, const md_line *L, int n, float *nat) {
    int end = cui__md_front_end(c->src, c->len), k = 0;
    if (!end && c->streaming && n > 0 && md_front_mark(L[0].s, L[0].len, false)) {
        /* its end may still come: the first line tells it from a rule with text below */
        if (n == 1 || (md_open_line(c, L[1]) && !md_blank(L[1]) && !md_has(L[1], ':'))) return n;
        if (md_has(L[1], ':')) end = c->len + 1;
    }
    while (k < n && L[k].off < end) k++;
    if (k > 0) *nat = md_code(c, L + 1, end > c->len ? k - 1 : k - 2, 0, (md_line){ "yaml", 4, 0 }, (md_line){ "", 0, 0 });
    return k;
}

/* The line behind the comment that line i begins, and in *rest what follows the comment on its last line;
 * 0 when it does not end. One that is still arriving is not shown either. */
static int md_comment(const md_ctx *c, const md_line *L, int n, int i, md_line *rest) {
    for (int j = i; j < n; j++) {
        int e = md_comment_end(L[j].s, L[j].len, j == i ? md_indent_bytes(L[j]) + 2 : 0);
        if (e < 0) continue;
        *rest = md_skip(L[j], e);
        return j + 1;
    }
    *rest = (md_line){ "", 0, 0 };
    return c->streaming ? n : 0;
}

/* Notes that a place in the text is at the top or the bottom of a node that is known later, when the view shares its scroll. */
static md_mark *md_mark_add(md_ctx *c, int off, bool bottom) {
    if (!c->share) return NULL;
    md_mark *m = cui__frame_alloc(c->ui, sizeof *m);
    *m = (md_mark){ off, c->ui->node_count, 0, bottom, c->marks };   /* the node is this one or comes later */
    c->marks = m; c->nmarks++;
    return m;
}
/* A block is built: its node is the last one. It ends in line `last`, or where the text behind it on that line begins. */
static void md_mark_end(md_ctx *c, md_mark *top, md_line last, const md_line *rest) {
    if (!top) return;
    cui_ctx *ui = c->ui;
    int node = ui->nodes[cui__current(ui)].last;
    if (node < top->node) {      /* nothing to see, as of a comment */
        c->marks = top->prev; c->nmarks--;
        return;
    }
    top->node = node;
    md_mark *m = md_mark_add(c, rest ? rest->off : last.off, true);
    m->node = top->node;
    m->line = rest ? 0 : 1;      /* behind that line */
}

/* ---- details ---- */

typedef struct { cui__fold_state f; bool open, given; } md_fold;   /* given: how the text has it */

/* The headings of details that are closed and not built, so that a link finds them and opens it. */
static void md_fold_titles(md_ctx *c, const md_line *L, int n, cui_id fold) {
    md_walk W = { 0 };
    md_line *para = cui__frame_alloc(c->ui, sizeof *para * (size_t)(n + 1)), T, content;   /* the paragraph so far: a line below makes it a heading */
    for (int i = 0, count = 0; i < n; i++) {
        int kind = md_walk_line(c, &W, L[i], &T), level, len, block;
        if (kind == BK_PARA) {
            if (W.begins) count = 0;
            para[count++] = T;
            continue;
        }
        if (kind == BK_HEADING && md_atx(T, &level, &content)) md_title_add(c, content.s, content.len, fold);
        else if (kind == BK_HEADING && count) {
            const char *s = md_join(c, para, count, &len, &block);
            md_title_add(c, s, len, fold);
        }
        count = 0;
    }
}

/* Whether the last line of a text that still arrives can become a <details> tag. */
static bool md_details_held(md_ctx *c, md_line L) {
    md_line T = md_trim(L);
    int k = 0;
    if (!md_open_line(c, L) || md_indent(L, NULL) >= 4 || T.len < 1) return false;
    while (k < T.len && k < 8 && (k ? T.s[k] | 32 : T.s[k]) == "<details"[k]) k++;
    return k == T.len || (k == 8 && md_sp(T.s[8]) && !md_has(T, '>'));
}

/* Cuts a </details> or </summary> off the end of a text that still arrives when only a part of it is there. */
static void md_cut_partial(md_line *L) {
    int q = L->len - 1, k = 1;
    while (q >= 0 && L->len - q < 10 && L->s[q] != '<') q--;
    if (q < 0 || L->s[q] != '<') return;
    while (q + k < L->len && k < 10 && ((L->s[q + k] | 32) == ("</details>"[k] | 32) || (L->s[q + k] | 32) == ("</summary>"[k] | 32))) k++;
    if (q + k == L->len) L->len = q;
}

/* The text of details whose tag ends where `first` begins, in line i: *count lines in frame memory. Returns the line behind
 * the details, *rest is what stands after </details>. Without that, *ends is false and it goes on to the end. */
static int md_details_text(md_ctx *c, const md_line *L, int n, int i, md_line first, md_line **text, int *count, bool *ends, md_line *rest) {
    md_comment_ends(c, 0);
    md_walk W = { .at[0] = { 1, -1 } };
    md_line T;
    bool closing, comment = false;
    int depth = 1, j = i, cut = 0;
    *rest = (md_line){ "", 0, 0 };
    for (; j < n; j++) {
        md_line P = j == i ? first : L[j];
        /* a comment in a paragraph can go over lines that would be blocks; an empty line behind the tag is no end of its block yet */
        if ((!comment || W.comment) && (j > i || !md_blank(P)) && md_walk_line(c, &W, P, &T) == BK_CODE && !W.indented) continue;
        for (int q = 0; depth > 0 && (q = md_tag_at(P, q, "details", c->comments_end, &closing, &comment)) >= 0;) {
            int e = md_tag_end(P, q);
            if (e >= 0 && (depth += closing ? -1 : 1) == 0) { cut = q; *rest = md_skip(P, e); }
            q = e >= 0 ? e : q + 1;
        }
        if (depth == 0) break;
    }
    *ends = depth == 0;
    *count = j - i + *ends;
    *text = cui__frame_alloc(c->ui, sizeof **text * (size_t)*count);
    memcpy(*text, L + i, sizeof **text * (size_t)*count);
    (*text)[0] = first;
    md_line *last = &(*text)[*count - 1];
    if (*ends) last->len = cut;
    else if (md_open_line(c, *last)) md_cut_partial(last);
    return j + *ends;
}

/* Takes the <summary> off the n lines of details. Returns how many of them it had, which leaves the text from there on, with
 * the name in *name and *names. *held: it has not arrived as a whole. Without </summary> it is one line. */
static int md_summary(md_ctx *c, md_line *L, int n, bool ends, md_line **name, int *names, bool *held) {
    const bool growing = c->streaming && !ends;
    bool closing, comment = false;
    int i = 0, e = -1, q = -1, to;
    *name = NULL; *names = 0; *held = false;
    while (i < n && md_blank(L[i])) i++;
    if (i == n) { *held = growing; return n; }
    md_line S = md_skip(L[i], md_indent_bytes(L[i]));
    if (md_tag_at(S, 0, "summary", c->comments_end, &closing, &comment) == 0 && !closing) e = md_tag_end(S, 0);
    if (e < 0) {
        *held = growing && md_open_line(c, S) && *S.s == '<' && !md_has(S, '>');
        return *held ? n : i;
    }
    L[i] = md_skip(S, e);
    for (to = i; to < n; to++) if ((q = md_tag_at(L[to], 0, "summary", c->comments_end, &closing, &comment)) >= 0) break;
    const bool closed = q >= 0 && closing && (e = md_tag_end(L[to], q)) >= 0;
    *held = !closed && growing;
    if (!closed) to = *held ? n - 1 : i;
    *name = cui__frame_alloc(c->ui, sizeof **name * (size_t)(to - i + 1));
    for (int k = i; k <= to; k++) {
        md_line T = L[k];
        if (closed && k == to) T.len = q;
        if (!md_blank(T)) (*name)[(*names)++] = T;
    }
    if (!closed) return to + 1;
    L[to] = md_skip(L[to], e);
    return to;
}

/* <details>: a row with its <summary> that opens the text below. L[i] begins with the tag of `tag` bytes. Returns the line
 * behind it; *rest is what stands after </details>. */
static int md_details(md_ctx *c, const md_box *b, const md_line *L, int n, int i, int tag, bool given, float *nat, md_line *rest) {
    cui_ctx *ui = c->ui;
    md_line *sub, *name;
    int count, names;
    bool ends, held;
    const int next = md_details_text(c, L, n, i, md_skip(L[i], md_indent_bytes(L[i]) + tag), &sub, &count, &ends, rest);
    int from = md_summary(c, sub, count, ends, &name, &names, &held);
    while (from < count && md_blank(sub[from])) from++;
    /* up to an empty line this is a block of HTML, where text that is further in is no code */
    if (from < count && (sub[from].off != L[i + from].off || !md_blank(L[i + from - 1])))
        for (int k = from, in = md_indent(sub[from], NULL); k < count && !md_blank(sub[k]); k++) sub[k] = md_strip_cols(sub[k], in);

    cui_id id = cui__hash(&c->fold_seq, sizeof c->fold_seq, c->id ^ 0xDE7A1u);
    c->fold_seq++;
    md_fold *st = cui_state(ui, id, sizeof *st);
    cui_interact r = cui__interact(ui, id, CUI_IF_FOCUSABLE);
    if (!st->f.init || st->given != given) st->open = st->given = given;
    if (r.clicked) st->open = !st->open;
    if (!st->f.init) { st->f.t.x = st->open ? 1.0f : 0.0f; st->f.init = true; }
    cui__spring(ui, &st->f.t, st->open ? 1.0f : 0.0f, CUI__SPRING_EXPAND);
    cui__tween(ui, &st->f.hover, r.hovered ? 1.0f : 0.0f, CUI__T_HOVER);
    const float indent = 18 * c->u;
    md_font f = md_body(c);
    int wrap = cui__node_new(ui, 0);
    ui->nodes[wrap].w = CUI_FILL;
    cui__open(ui, wrap);
    int head = cui__node_new(ui, id);
    cui_node *hn = &ui->nodes[head];
    hn->dir = CUI_ROW; hn->align = CUI_ALIGN_START; hn->w = CUI_FILL;
    hn->radius = CUI_CORNERS(CUI__R_ITEM(ui));
    cui__mark_interactive(ui, head, CUI_IF_FOCUSABLE);
    if (r.hovered) cui__set_cursor(ui, CUI_CURSOR_HAND);
    cui__open(ui, head);
    int mark = cui__leaf(ui, 0, CUI_PX(indent), CUI_PX(f.lh));
    ui->nodes[mark].dir = CUI_ROW; ui->nodes[mark].align = CUI_ALIGN_CENTER;
    cui__open(ui, mark);
    cui__chevron_node(ui, (cui__clampf(st->f.t.x, 0, 1) - 1) * CUI_PI * 0.5f, 14 * c->u, cui_mix(c->marker_c, c->fg, st->f.hover));
    cui__close(ui);
    int len = names || held ? 0 : 7, block;
    const char *s = names ? md_join(c, name, names, &len, &block) : "Details";
    float w = md_inline_block(c, s, len, &f, b->fg, names && md_tail(c, name[names - 1]), b->w - indent);
    cui__close(ui);
    cui__focus_ring(ui, head, r.focus_visible ? 1.0f : 0.0f);
    if (cui__fold_body_begin(ui, id, &st->f, st->open, indent)) {
        ui->nodes[cui__current(ui)].gap = 0;
        /* ids of its own, or those behind it would change as it opens */
        md_ctx outer = *c;
        c->id = id;
        c->link_seq = c->code_seq = c->table_seq = c->fold_seq = 0;
        if (!c->fold && !st->open) c->fold = id;
        cui_push_id_int(ui, (int)id);
        md_box box = { b->w - indent, b->depth + 1, false, b->fg, b->alerts };
        float body = md_blocks(c, sub + from, count - from, &box);
        w = CUI_MAX(w, body);
        cui_pop_id(ui);
        c->id = outer.id; c->fold = outer.fold;
        c->link_seq = outer.link_seq; c->code_seq = outer.code_seq; c->table_seq = outer.table_seq; c->fold_seq = outer.fold_seq;
        cui__fold_body_end(ui, st->open);
    } else md_fold_titles(c, sub + from, count - from, c->fold ? c->fold : id);
    cui__close(ui);
    if (nat) *nat = w + indent;
    return next;
}

static float md_blocks(md_ctx *c, const md_line *L, int n, const md_box *b) {
    cui_ctx *ui = c->ui;
    float best = 0;
    if (b->depth > MD_MAX_DEPTH) {   /* too deep: the rest is text */
        md_line *keep = cui__frame_alloc(ui, sizeof(md_line) * (size_t)(n + 1));
        int k = 0;
        for (int q = 0; q < n; q++) if (!md_blank(L[q])) keep[k++] = L[q];
        if (k) best = md_paragraph(c, b, keep, k);
        return best;
    }
    md_mark *top = md_mark_add(c, n > 0 ? L[0].off : 0, false);
    int i = b->depth == 0 ? md_front(c, L, n, &best) : 0, prev = i > 0 ? BK_CODE : BK_NONE, next;
    bool unclosed = false, open;   /* unclosed: no comment ends from here on */
    md_line *own = NULL;
    if (i > 0) md_mark_end(c, top, L[i - 1], NULL);
    else if (top) { c->marks = top->prev; c->nmarks--; }
    while (i < n) {
        md_line Li = L[i];
        if (md_blank(Li)) { i++; continue; }
        top = md_mark_add(c, Li.off, false);
        const md_line *rest = NULL;
        int bytes, ind = md_indent(Li, &bytes);
        md_line T = md_skip(Li, bytes), info, content;
        float w = 0;
        char fch;
        int flen, level;
        uint8_t align[MD_MAX_COLS];
        md_marker m;
        if (ind >= 4) {   /* indented code */
            int j = i, last = i;
            while (j < n && (md_blank(L[j]) || md_indent(L[j], NULL) >= 4)) { if (!md_blank(L[j])) last = j; j++; }
            md_space(c, md_gap_before(c, b, prev, BK_CODE, 0));
            md_line none = { "", 0, 0 };
            w = md_code(c, L + i, last - i + 1, 4, none, none);
            prev = BK_CODE;
            i = last + 1;
        } else if (md_fence(T, &fch, &flen, &info)) {
            int j = i + 1;
            while (j < n && !md_fence_close(L[j], fch, flen)) j++;
            md_space(c, md_gap_before(c, b, prev, BK_CODE, 0));
            w = md_code(c, L + i + 1, j - i - 1, ind, info, md_fence_title(T));
            prev = BK_CODE;
            i = j < n ? j + 1 : n;
        } else if (md_atx(T, &level, &content)) {
            md_space(c, md_gap_before(c, b, prev, BK_HEADING, level));
            w = md_heading(c, b, level, content.s, content.len, md_tail(c, Li));
            prev = BK_HEADING;
            i++;
        } else if (md_hrule(T)) {
            md_space(c, md_gap_before(c, b, prev, BK_HR, 0));
            int r = cui__leaf(ui, 0, CUI_FILL, CUI_PX(1));
            ui->nodes[r].bg = c->rule_c;
            prev = BK_HR;
            i++;
        } else if (T.s[0] == '>') {
            md_space(c, md_gap_before(c, b, prev, BK_QUOTE, 0));
            i = md_quote(c, b, L, n, i, &w);
            prev = BK_QUOTE;
        } else if (md_list_marker(T, &m)) {
            md_space(c, md_gap_before(c, b, prev, BK_LIST, 0));
            i = md_list(c, b, L, n, i, &w);
            prev = BK_LIST;
        } else if ((level = md_details_tag(T, &open)) > 0) {
            md_space(c, md_gap_before(c, b, prev, BK_DETAILS, 0));
            i = md_details(c, b, L, n, i, level, open, &w, &content);
            prev = BK_DETAILS;
            if (!md_blank(content)) {   /* the text behind it is a line of its own */
                if (!own) { own = cui__frame_alloc(ui, sizeof *own * (size_t)n); memcpy(own, L, sizeof *own * (size_t)n); L = own; }
                own[--i] = content;
                rest = &own[i];
            }
        } else if (md_details_held(c, Li)) {
            md_space(c, md_gap_before(c, b, prev, BK_DETAILS, 0) + md_body(c).lh);
            i++;
        } else if (!unclosed && md_comment_open(T) && (next = md_comment(c, L, n, i, &content)) > 0) {
            if (!md_blank(content)) {
                md_space(c, md_gap_before(c, b, prev, BK_PARA, 0));
                w = md_paragraph(c, b, &content, 1);
                prev = BK_PARA;
            }
            i = next;
        } else if ((level = md_table_at(c, L, n, i, align)) > 0) {
            md_space(c, md_gap_before(c, b, prev, BK_TABLE, 0));
            i = md_table(c, b, L, n, i, level, align, &w);
            prev = BK_TABLE;
        } else {   /* paragraph, or a setext heading */
            unclosed |= md_comment_open(T);
            int j = i + 1, setext = 0;
            while (j < n && !md_blank(L[j])) {
                if (md_indent(L[j], NULL) < 4 && (setext = md_setext(L[j])) > 0) break;
                if (md_interrupts(L[j]) || md_details_held(c, L[j]) || md_table_at(c, L, n, j, align)) break;
                j++;
            }
            if (setext && md_open_line(c, L[j])) {   /* the underline may still be a list or a rule: wait for its line */
                md_space(c, md_gap_before(c, b, prev, BK_PARA, 0));
                w = md_paragraph(c, b, L + i, j - i);
                prev = BK_PARA;
                i = j + 1;
            } else if (setext) {
                int len, block;
                const char *s = md_join(c, L + i, j - i, &len, &block);
                md_space(c, md_gap_before(c, b, prev, BK_HEADING, setext));
                w = md_heading(c, b, setext, s, len, false);
                prev = BK_HEADING;
                i = j + 1;
            } else {
                md_space(c, md_gap_before(c, b, prev, BK_PARA, 0));
                w = md_paragraph(c, b, L + i, j - i);
                prev = BK_PARA;
                i = j;
            }
        }
        md_mark_end(c, top, L[i > 0 ? i - 1 : 0], rest);
        best = CUI_MAX(best, w);
    }
    return best;
}

/* The scroll area that the view is in, or -1. */
static int md_area(cui_ctx *ui) {
    int area = cui__current(ui);
    while (area >= 0 && !(ui->nodes[area].flags & CUI_NF_SCROLL_Y)) area = ui->nodes[area].parent;
    return area;
}

typedef struct { cui_id link; uint64_t frame; } md_going;   /* a clicked link whose heading is laid out only at that frame */

/* Follows the clicked link to a heading in the scroll area that the view is in; without one, or a heading of that name,
 * the link is the caller's. */
static void md_jump(md_ctx *c) {
    cui_ctx *ui = c->ui;
    int area = md_area(ui), n = c->ntitles;
    cui__md_title *titles = cui__frame_alloc(ui, sizeof *titles * (size_t)(n + 1));
    cui_id *ids = cui__frame_alloc(ui, sizeof *ids * (size_t)(n + 1) * 2), *folds = ids + n + 1;
    ids[n] = c->id; folds[n] = 0;
    for (const md_title *t = c->titles; t; t = t->prev) { titles[--n] = t->text; ids[n] = t->id; folds[n] = t->fold; }
    int to = area >= 0 ? cui__md_anchor(ui, c->jump, titles, c->ntitles) : -1;
    md_going *g = cui__state_lazy(ui, c->id ^ 0x601A6u, sizeof *g, false);
    bool on_way = g && g->link == c->jump_link;
    if (to >= 0 && folds[to]) {   /* in closed details: open them, and go there once they are laid out */
        md_fold *st = cui_state(ui, folds[to], sizeof *st);
        st->open = true;
        st->f.t.x = 1; st->f.t.v = 0;
        g = cui_state(ui, c->id ^ 0x601A6u, sizeof *g);
        g->link = c->jump_link;
        g->frame = ui->frame + 2;
        cui_request_redraw(ui);
        return;
    }
    if (to >= 0 && on_way && ui->frame < g->frame) { cui_request_redraw(ui); return; }
    if (g) g->link = 0;
    if (to >= 0) cui__scroll_to_row(ui, ui->nodes[area].id, ids[to], 12 * c->u);
    else if (!on_way) c->res->link = c->jump;
}

/* ------------------------------------------------------------------------ */
/* Public                                                                   */
/* ------------------------------------------------------------------------ */

cui_markdown_result cui_markdown_ex(cui_ctx *ui, const char *id_str, const char *text, const cui_markdown_opts *o) {
    cui_markdown_opts d;
    memset(&d, 0, sizeof d);
    if (!o) o = &d;
    cui_markdown_result res;
    memset(&res, 0, sizeof res);
    res.task_offset = -1;
    if (!text) text = "";
    if (!id_str) id_str = "markdown";
    int len = o->length > 0 ? o->length : (int)strlen(text);
    cui_id id = cui_make_id(ui, id_str);

    md_ctx c;
    memset(&c, 0, sizeof c);
    c.ui = ui; c.id = id; c.src = text; c.len = len; c.res = &res;
    md_going *going = cui__state_lazy(ui, id ^ 0x601A6u, sizeof *going, false);
    if (going) c.going = going->link;
    c.streaming = o->streaming; c.compact = o->compact; c.fit = o->fit_content;
    c.comments_end = -1;
    c.body = o->size > 0 ? o->size : ui->theme.text_body;
    c.u = c.body / 13.0f;
    c.content_end = len;
    while (c.content_end > 0 && md_ws((unsigned char)text[c.content_end - 1])) c.content_end--;
    c.custom_color = cui__color_set(o->color);
    if (c.custom_color) {
        c.fg = cui_color_of(ui, o->color);
        c.fg2 = cui_alpha(c.fg, 0.78f);
        c.link_c = c.fg;
        c.code_bg = cui_alpha(c.fg, 0.14f);
        c.key_bg = cui__rgba(0, 0, 0, 0);
        c.key_edge = cui_alpha(c.fg, 0.34f);
        c.marker_c = cui_alpha(c.fg, 0.7f);
        c.rule_c = cui_alpha(c.fg, 0.22f);
        c.rail_c = cui_alpha(c.fg, 0.35f);
    } else {
        c.tokens = cui__frame_alloc(ui, sizeof *c.tokens * CUI__TK_COUNT);
        cui__syntax_colors(ui, c.tokens);
        c.fg = CUI_C(ui, FOREGROUND);
        c.fg2 = CUI_C(ui, TEXT_SECONDARY);
        c.link_c = cui_mix(CUI_C(ui, ACCENT_STRONG), CUI_C(ui, FOREGROUND), ui->accent == CUI_ACCENT_NEUTRAL ? 1.0f : 0.0f);
        c.code_bg = CUI_C(ui, ACTIVE);
        c.key_bg = CUI_C(ui, SURFACE);
        c.key_edge = cui__quiet_edge(ui, 0.35f);   /* as cui_kbd */
        c.marker_c = CUI_C(ui, TEXT_SECONDARY);
        c.rule_c = CUI_C(ui, BORDER);
        c.rail_c = cui_mix(CUI_C(ui, BORDER), CUI_C(ui, BORDER_STRONG), 0.45f);
    }

    /* wrap at the width of the latest layout (exact when the width is fixed) */
    float W;
    cui_rect pr = cui__prev_rect(ui, id);
    if (o->width.kind == CUI_SIZE_FIXED) W = o->width.value;
    else if (cui__has_prev_rect(ui, id) && pr.w > 0) W = pr.w;
    else { W = CUI_MIN(ui->vw, 640.0f); ui->animating = true; }
    res.height = pr.h;

    int root = cui__node_new(ui, id);
    cui_node *rn = &ui->nodes[root];
    if (c.fit) { rn->w = CUI_FIT; rn->self_align = CUI__ALIGN_NOSTRETCH; }
    else rn->w = o->width.kind != CUI_SIZE_FIT ? o->width : CUI_FILL;
    md_root_paint *rp = cui__frame_alloc(ui, sizeof *rp);
    memset(rp, 0, sizeof *rp);
    rp->w = W;
    int area = o->scroll ? md_area(ui) : -1;
    if (area >= 0) {
        md_scroll *sc = rp->scroll = cui_state(ui, id ^ 0x5C4011u, sizeof *sc);
        bool fresh = sc->frame + 1 != ui->frame;   /* not there in the last frame */
        sc->frame = ui->frame;
        if (isnan(*o->scroll)) *o->scroll = 0;
        if (!fresh && *o->scroll == sc->line) {
            if (sc->moved) *o->scroll = sc->line = sc->told;
        } else {
            sc->line = *o->scroll;
            sc->follow = true;
        }
        sc->moved = false;
        if (sc->follow && (fresh || !sc->laid)) {   /* it can go there once it is laid out: do not show it at another place */
            rn->opacity = 0.001f;
            cui_request_redraw(ui);
        }
        rp->area = ui->nodes[area].id;
        c.share = true;
    }
    rn->paint = md_paint_root;
    rn->paint_data = rp;
    cui__open(ui, root);
    cui_push_id(ui, id_str);

    int nlines = 1;
    for (int k = 0; k < len; k++) if (text[k] == '\n') nlines++;
    md_line *lines = cui__frame_alloc(ui, sizeof(md_line) * (size_t)nlines);
    int n = 0, st = 0;
    for (int k = 0; k <= len; k++) {
        if (k < len && text[k] != '\n') continue;
        int e = k;
        if (e > st && text[e - 1] == '\r') e--;
        if (!(k == len && st == len && n > 0)) { lines[n].s = text + st; lines[n].len = e - st; lines[n].off = st; n++; }
        st = k + 1;
    }
    md_box box = { W, 0, false, c.fg, true };
    float natural = md_blocks(&c, lines, len > 0 ? n : 0, &box);

    cui_pop_id(ui);
    cui__close(ui);
    if (c.share) {   /* from offsets to lines; both go down */
        int at = n - 1;
        for (md_mark *m = c.marks; m; m = m->prev) {
            while (at > 0 && lines[at].off > m->off) at--;
            m->line += (float)at;
        }
        rp->marks = c.marks; rp->nmarks = c.nmarks; rp->lines = (float)nlines;
    }
    if (c.jump) md_jump(&c);
    else if (going) going->link = 0;
    if (c.fit) ui->nodes[root].pref_hint = CUI_MAX(1.0f, CUI_MIN(natural, 1e6f));
    ui->last_id = id;
    return res;
}

bool cui_markdown_apply_task(char *text, const cui_markdown_result *r) {
    if (!text || !r || r->task_offset < 1) return false;
    int off = r->task_offset;
    for (int k = 0; k <= off; k++) if (!text[k]) return false;   /* past the end */
    if (text[off - 1] != '[' || text[off + 1] != ']') return false;
    if (text[off] != ' ' && text[off] != 'x' && text[off] != 'X') return false;
    text[off] = r->task_checked ? 'x' : ' ';
    return true;
}
