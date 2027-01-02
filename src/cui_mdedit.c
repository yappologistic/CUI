/* Markdown editor: the source of a markdown text, styled in place. The caller's
 * buffer is the document and holds what was typed: headings are larger, bold
 * text bold and code in the mono font, with their marks still there, in a quieter
 * color. It runs on the text fields' engine (cui_textedit.c: undo history,
 * insertion, word motion) and the markdown view's rules (cui_markdown.c), so both
 * agree on what is bold.
 *
 * The layout is kept between frames: one entry per source line, its wrapped rows
 * and a style per byte. An edit lays out again only the paragraphs it touched, and
 * only the lines in view are drawn. */
#include "cui_internal.h"

#define CUI__MDE_SALT   0x3DED1700u
#define CUI__MDE_LAYOUT 0x3DED1A70u
#define CUI__MDE_PAD_X  14.0f     /* around the text */
#define CUI__MDE_PAD_Y  10.0f
#define CUI__MDE_BAR    12.0f     /* scrollbar zone along the right edge */
#define CUI__MDE_ANY    255       /* more > marks than a line has */

typedef struct {
    cui_edit_state ed;          /* first: caret, anchor and undo history, as in every text field */
    double sy;                  /* scroll, points */
    float pref_x;               /* x kept by up and down, -1 none */
    bool eol;                   /* the caret is at the end of a wrapped row, not at the start of the next */
    int drag, drag_a, drag_b;   /* pointer drag unit (1 char, 2 word, 3 line) and the unit pressed */
    bool bar_drag;
    float bar_grab, bar_t, focus_t;
    double last_activity;
    bool tab_free;              /* Esc released Tab: the next one moves focus */
    float line; double line_sy; /* the place shared through .scroll as last heeded or told, and sy then */
    uint64_t line_frame;        /* the last frame with .scroll */
    bool line_again;            /* go there again: the layout was not sure yet */
    bool init;
} cui__mde_state;

#define CUI__MDE_PIPE   128       /* a | between the cells of a table */
#define CUI__MDE_SPACE (CUI__MDE_PIPE | CUI__MD_PREFIX)   /* the spaces between a | and the text of a cell */

/* What is drawn in one go: a wrapped line has one for each of its lines on the screen, a table one for each in each of its cells. */
typedef struct {
    int a, b;                   /* bytes from the start of the line */
    int down;                   /* how many lines below the first one of its line */
    float x;
    float left, right;          /* the edges of its column: both the same in front of the first one, 0 behind the last one */
} cui__mde_row;
enum { CUI__MDE_HEAD = 1, CUI__MDE_DASHES, CUI__MDE_CELLS };   /* the lines of a table */

typedef struct {
    int start, end;             /* without the newline */
    cui__md_source_line m;
    int para, para_end;         /* first line of the paragraph this one is in; last one of the paragraph it begins, or itself */
    bool front;                 /* of the front matter */
    uint8_t table;              /* CUI__MDE_HEAD and the like, 0 when it is in none */
    int fence;                  /* code: the line of its opening fence, -1 none */
    int lex;                    /* code: lexical state at the start of the line */
    bool in_item, in_list;      /* belongs to a list outside of quotes, which later lines may go on with; to one beside it */
    int row0, nrows, tall;      /* tall: how many lines it takes up on the screen */
    float pad, below, lh;       /* space above and below, height of one of these */
    double y;
    bool grid;                  /* of a table that is drawn as one, which has these edges */
    float left, right;
    int was;                    /* 1 + the line it was taken from unchanged, 0: laid out anew */
} cui__mde_line;

/* What is kept of the text between frames. */
typedef struct {
    char *text; uint8_t *style; int len;
    uint8_t *html;              /* per byte: as cui__md_html finds it, 0 in other text */
    cui__mde_line *lines; int nlines;
    cui__mde_row *rows; int nrows, rows_cap;
    float width, size, probe;
    double height;
    bool valid;
} cui__mde_layout;

/* One frame of editing. */
typedef struct {
    cui_ctx *ui;
    const cui_markdown_editor_opts *o;
    const char *id_str;
    bool unshaped;              /* how text outside of the editor is drawn */
    cui__mde_state *st;
    cui__mde_layout *L;
    cui_id id, body_id, sid;    /* the editor, its text, its scroll */
    char *buf;
    size_t cap;
    int len;
    float width, size;          /* of the text */
    cui_rect br; bool known;    /* the text's box with its padding, last frame (known: it has one) */
    double view_h, max_sy;
    bool over_bar;
    int mods; bool shift, prim, word_mod, line_mod;
    cui_interact in;
    bool changed, refused, reveal;
    bool joined;                /* between cui__mde_begin and cui__mde_end */
    bool edited;                /* since cui__mde_keep_spaces: in between the first edit_from and the last edit_tail bytes */
    int edit_from, edit_tail;
    bool full;                  /* an edit did not fit */
    const char *clicked_link;
} cui__mde;

/* ------------------------------------------------------------------------ */
/* Measuring                                                                */
/* ------------------------------------------------------------------------ */

static bool cui__mde_space(char c) { return c == ' ' || c == '\t'; }
static bool cui__mde_pipe(uint8_t style) { return (style & CUI__MDE_SPACE) == CUI__MDE_PIPE; }
static bool cui__mde_code(const cui__mde_line *l) { return l->m.kind == CUI__MDL_CODE || l->m.kind == CUI__MDL_FENCE; }

static float cui__mde_line_size(cui_ctx *ui, float body, const cui__mde_line *l) {
    const cui_theme *t = &ui->theme;
    if (l->m.kind != CUI__MDL_HEADING) return body;
    float s = l->m.level <= 3 ? t->heading[l->m.level] : l->m.level == 4 ? t->text_lg : t->text_body;
    return s * body / t->text_body;
}

/* HTML has the font of code, as in the markdown view. */
static cui_font cui__mde_font(const cui__mde_line *l, float line_size, uint8_t style, bool html, float *size) {
    bool code = cui__mde_code(l), mono = (style & CUI__MD_CODE) || html;
    *size = mono && !code ? line_size * (12.0f / 13.0f) : line_size;
    if (code || mono) return CUI_FONT_MONO;
    if (l->m.kind == CUI__MDL_HEADING) return line_size >= 26 ? CUI_FONT_DISPLAY : CUI_FONT_MEDIUM;
    return (style & CUI__MD_STRONG) || l->table == CUI__MDE_HEAD ? CUI_FONT_MEDIUM : CUI_FONT_BODY;
}

/* End of the piece of [i, b) that is drawn at once: one style and font, a tab, or the | of a table. */
static int cui__mde_piece(const cui__mde_layout *L, int i, int b) {
    const char *s = L->text;
    const uint8_t *style = L->style, *html = L->html;
    bool space = (style[i] & CUI__MDE_SPACE) == CUI__MDE_SPACE;
    if (!space && (s[i] == '\t' || s[i] == '\r' || (style[i] & CUI__MDE_PIPE))) return i + 1;
    int j = i + 1;
    if (space) while (j < b && style[j] == style[i]) j++;
    else while (j < b && style[j] == style[i] && !html[j] == !html[i] && s[j] != '\t' && s[j] != '\r') j++;
    return j;
}

/* How far the text of a cell is from the lines beside it. */
static float cui__mde_cell_pad(float size) { return roundf(size * 0.7f); }

/* Width of n spaces beside the text of a cell: in a table that is drawn as one they are in the room that is there anyway. */
static float cui__mde_space_w(cui_ctx *ui, float size, int n, bool grid) {
    float w = (float)n * cui__text_width(ui, CUI_FONT_BODY, size, " ", 1, false);
    return grid ? CUI_MIN(w, cui__mde_cell_pad(size) - 2) : w;
}

/* Width of one piece that starts at x: tabs go to the next stop, four spaces apart. */
static float cui__mde_piece_w(cui_ctx *ui, const cui__mde_layout *L, const cui__mde_line *l, float line_size, int i, int j, float x) {
    const char *s = L->text;
    const uint8_t *style = L->style;
    if (s[i] == '\r') return 0;
    if ((style[i] & CUI__MDE_SPACE) == CUI__MDE_SPACE) return cui__mde_space_w(ui, line_size, j - i, l->grid);
    if (l->grid && (style[i] & CUI__MDE_PIPE)) return 0;   /* a line of the table is in its place */
    float size;
    cui_font font = cui__mde_font(l, line_size, L->style[i], L->html[i], &size);
    if (s[i] == '\t') {
        float stop = CUI_MAX(1.0f, cui__text_width(ui, font, size, "    ", 4, font == CUI_FONT_MONO));
        return (floorf(x / stop + 0.01f) + 1) * stop - x;
    }
    return cui__text_width(ui, font, size, s + i, j - i, font == CUI_FONT_MONO);
}

static float cui__mde_advance(cui_ctx *ui, const cui__mde_layout *L, const cui__mde_line *l, float line_size, int a, int b, float x) {
    while (a < b) {
        int j = cui__mde_piece(L, a, b);
        x += cui__mde_piece_w(ui, L, l, line_size, a, j, x);
        a = j;
    }
    return x;
}

/* ------------------------------------------------------------------------ */
/* Layout                                                                   */
/* ------------------------------------------------------------------------ */

static void cui__mde_layout_dtor(cui_ctx *ui, void *data) {
    cui__mde_layout *L = data;
    cui__free(ui, L->text); cui__free(ui, L->style); cui__free(ui, L->html); cui__free(ui, L->lines); cui__free(ui, L->rows);
    memset(L, 0, sizeof *L);
}

static void cui__mde_add_row(cui_ctx *ui, cui__mde_layout *L, cui__mde_row row) {
    if (L->nrows == L->rows_cap) {
        L->rows_cap = L->rows_cap ? L->rows_cap * 2 : 64;
        L->rows = cui__realloc(ui, L->rows, sizeof *L->rows * (size_t)L->rows_cap);
    }
    L->rows[L->nrows++] = row;
}

/* A rule stands in the middle, with a line on both sides of its dashes. */
static float cui__mde_rule_x(cui_ctx *ui, const cui__mde_layout *L, const cui__mde_line *l) {
    int e = l->end;
    if (l->m.kind != CUI__MDL_RULE || l->m.quote || l->nrows > 1) return 0;
    while (e > l->start && cui__mde_space(L->text[e - 1])) e--;
    return CUI_MAX(0.0f, (L->width - cui__mde_advance(ui, L, l, cui__mde_line_size(ui, L->size, l), l->start, e, 0)) * 0.5f);
}

/* Breaks [a, e) of a line into rows, the first one as wide as first and the others as rest: after spaces, and within
 * a word that is too long for a row, but not in front of text, where the line's own words begin. */
static void cui__mde_break(cui_ctx *ui, cui__mde_layout *L, const cui__mde_line *l, int a, int text, int e, float first, float rest) {
    const char *s = L->text;
    float size = cui__mde_line_size(ui, L->size, l), x = 0, W = first;
    int row = a, i = a, down = 0;
    while (i < e) {
        int w0 = i;
        while (i < e && !cui__mde_space(s[i])) i++;
        float wx = cui__mde_advance(ui, L, l, size, w0, i, x);
        if (wx > W && w0 > row && w0 > text) {
            cui__mde_add_row(ui, L, (cui__mde_row){ row - l->start, w0 - l->start, down++, 0, 0, 0 });
            row = w0; x = 0; W = rest;
            wx = cui__mde_advance(ui, L, l, size, w0, i, 0);
        }
        if (wx > W) {
            for (int k = w0; k < i;) {
                int nk = cui__utf8_next(s, i, k);
                float cw = cui__mde_piece_w(ui, L, l, size, k, nk, x);
                if (x + cw > W && k > row) {
                    cui__mde_add_row(ui, L, (cui__mde_row){ row - l->start, k - l->start, down++, 0, 0, 0 });
                    row = k; x = 0; W = rest;
                }
                x += cw;
                k = nk;
            }
        } else x = wx;
        int sp = i;
        while (i < e && cui__mde_space(s[i])) i++;
        x = cui__mde_advance(ui, L, l, size, sp, i, x);
    }
    cui__mde_add_row(ui, L, (cui__mde_row){ row - l->start, e - l->start, down, 0, 0, 0 });
}

/* Greedy word wrap of one line, its rows indented under the text of its list item or quote. Spaces
 * at a break stay at the end of the row. Words wider than the row break between characters. */
static void cui__mde_wrap(cui_ctx *ui, cui__mde_layout *L, cui__mde_line *l) {
    int text = l->start + l->m.content;
    if (l->m.kind == CUI__MDL_CODE) while (text < l->end && cui__mde_space(L->text[text])) text++;
    float hang = CUI_MIN(cui__mde_advance(ui, L, l, cui__mde_line_size(ui, L->size, l), l->start, text, 0), L->width * 0.5f);
    l->row0 = L->nrows;
    cui__mde_break(ui, L, l, l->start, text, l->end, L->width, L->width - hang);
    l->nrows = l->tall = L->nrows - l->row0;
    for (int k = 1; k < l->nrows; k++) L->rows[l->row0 + k].x = hang;
    L->rows[l->row0].x = cui__mde_rule_x(ui, L, l);
}

/* The language of the fenced code that line k opens, in lower case; "" when it names none. */
static void cui__mde_lang(const cui__mde_layout *L, int k, char out[24]) {
    const cui__mde_line *l = &L->lines[k];
    if (l->front) { memcpy(out, "yaml", 5); return; }
    int n = l->m.lang_len < 24 ? l->m.lang_len : 0;
    for (int c = 0; c < n; c++) out[c] = (char)cui__ascii_lower((unsigned char)L->text[l->start + l->m.lang + c]);
    out[n] = 0;
}

/* The cells of line l, as offsets from l->start + l->m.content. */
static int cui__mde_cells(const cui__mde_layout *L, const cui__mde_line *l, cui__md_row *row) {
    return cui__md_row_cells(L->text + l->start + l->m.content, l->end - l->start - l->m.content, row);
}

/* Whether line k is in a table. The row of dashes tells that it begins with the line above; after it come
 * the lines with a | in them, whatever else they look like. was: the state in front of line k. Each of them is a paragraph. */
static bool cui__mde_scan_table(cui__mde_layout *L, int k, cui__md_scan *scan, const cui__md_scan *was) {
    cui__mde_line *l = &L->lines[k], *p = l - 1;
    const char *s = L->text + l->start;
    int n = l->end - l->start, q = l->m.quote > 0;
    if (k == 0 || l->front || p->front || l->m.quote != p->m.quote || l->m.kind == CUI__MDL_BLANK || l->m.kind == CUI__MDL_COMMENT) return false;
    bool text = l->m.kind == CUI__MDL_TEXT && !l->m.list;
    if (!p->table) {
        if (!text || l->m.starts || p->m.kind != CUI__MDL_TEXT || p->m.list) return false;
        /* in an item the columns count from its text */
        int from = was->items[q] ? l->m.content : l->m.quote_end, head = was->items[q] ? p->m.content : p->m.quote_end;
        uint8_t align[CUI__MD_MAX_COLS];
        if (!cui__md_table_cols(L->text + p->start + head, p->end - p->start - head, s + from, n - from, align)) return false;
        if (p->para < k - 1) L->lines[p->para].para_end = k - 2;
        p->para = p->para_end = k - 1;
        p->table = CUI__MDE_HEAD;
        l->table = CUI__MDE_DASHES;
    } else {
        if (p->table == CUI__MDE_HEAD || !memchr(s + l->m.quote_end, '|', (size_t)(n - l->m.quote_end)) || (!text && was->items[q])) return false;
        if (!text) {
            cui__md_source_line m = { .kind = CUI__MDL_TEXT, .quote = l->m.quote, .alert = l->m.alert, .quote_end = l->m.quote_end, .text_end = n };
            m.content = m.quote_end;
            while (m.content < n && cui__mde_space(s[m.content])) m.content++;
            m.text = m.content;
            l->m = m;
            *scan = *was;
        }
        l->table = CUI__MDE_CELLS;
    }
    scan->para = false;
    return true;
}

/* Splits the text into lines and finds what each one is. */
static void cui__mde_scan(cui_ctx *ui, cui__mde_layout *L) {
    const char *s = L->text, *end = s + L->len;
    int n = 1;
    for (const char *p = s; (p = memchr(p, '\n', (size_t)(end - p))) != NULL; p++) n++;
    L->lines = cui__alloc(ui, sizeof *L->lines * (size_t)n);
    memset(L->lines, 0, sizeof *L->lines * (size_t)n);
    L->nlines = n;
    cui__md_scan scan;
    memset(&scan, 0, sizeof scan);
    scan.end = end;
    int at = 0, first = 0, fence = -1, lex = 0, front = cui__md_front_end(s, L->len);
    char lang[24] = "";
    for (int k = 0; k < n; k++) {
        cui__mde_line *l = &L->lines[k];
        const char *nl = memchr(s + at, '\n', (size_t)(L->len - at));
        l->start = at;
        l->end = nl ? (int)(nl - s) : L->len;
        at = l->end + 1;
        if (l->end > l->start && s[l->end - 1] == '\r') l->end--;
        l->front = l->start < front;
        if (l->front) {
            l->m.kind = k == 0 || at > front ? CUI__MDL_FENCE : CUI__MDL_CODE;
            l->m.closes = k > 0 && at > front;
            l->m.text_end = l->end - l->start;
        }
        cui__md_scan was = scan;
        if (!l->front) cui__md_scan_line(&scan, s + l->start, l->end - l->start, &l->m);
        bool table = cui__mde_scan_table(L, k, &scan, &was);
        l->para_end = k;
        l->fence = -1;
        l->in_item = scan.items[0] > 0;
        l->in_list = scan.items[l->m.quote > 0] > 0;
        if (l->m.kind == CUI__MDL_TEXT && !l->m.starts && !table) L->lines[first].para_end = k;
        else first = k;
        l->para = first;
        if (l->m.kind == CUI__MDL_UNDERLINE) {   /* the paragraph above is a heading */
            for (int h = L->lines[k - 1].para; h < k; h++) { L->lines[h].m.kind = CUI__MDL_HEADING; L->lines[h].m.level = l->m.level; }
        }
        if (l->m.kind == CUI__MDL_FENCE && (l->front ? k == 0 : scan.fence != 0)) {
            cui__mde_lang(L, k, lang);
            fence = k;
            lex = 0;
        } else if (l->m.kind == CUI__MDL_CODE && !l->m.indented) {
            l->fence = fence;
            l->lex = lex;
            lex = cui__lex_state_lang(*lang ? lang : NULL, s + l->start + l->m.quote_end, l->end - l->start - l->m.quote_end, lex);
        }
    }
}

/* The inline text number c of the paragraph that line k begins: all of it, or a cell of a table. False when it has none. */
static bool cui__mde_inline_span(const cui__mde_layout *L, int k, int c, int *a, int *b) {
    const cui__mde_line *l = &L->lines[k];
    if (l->table) {
        cui__md_row row;
        if (l->table == CUI__MDE_DASHES || c >= cui__mde_cells(L, l, &row)) return false;
        *a = l->start + l->m.content + row.cells[c].a;
        *b = l->start + l->m.content + row.cells[c].b;
        return true;
    }
    *a = l->start + l->m.text;
    *b = l->para_end > k ? L->lines[l->para_end].end : l->start + l->m.text_end;
    return c == 0 && (l->m.kind == CUI__MDL_TEXT || l->m.kind == CUI__MDL_HEADING);
}
/* On to the next one, maybe of the next paragraph. */
static void cui__mde_next_span(const cui__mde_layout *L, int *k, int *c) {
    int a, b;
    if (L->lines[*k].table && cui__mde_inline_span(L, *k, *c + 1, &a, &b)) { ++*c; return; }
    *k = L->lines[*k].para_end + 1;
    *c = 0;
}
/* The one that the byte pos of line k is in. */
static int cui__mde_span_at(const cui__mde_layout *L, int k, int pos) {
    const cui__mde_line *l = &L->lines[k];
    cui__md_row row;
    int c = 0, n = l->table ? cui__mde_cells(L, l, &row) : 0;
    while (c + 1 < n && l->start + l->m.content + row.cells[c].to < pos) c++;
    return c;
}

/* Styles the bytes of the paragraph that line k begins. */
static void cui__mde_style(cui_ctx *ui, cui__mde_layout *L, int k) {
    cui__mde_line *l = &L->lines[k];
    int a = l->start, e = L->lines[l->para_end].end;
    uint8_t *st = L->style;
    memset(st + a, CUI__MD_MARK, (size_t)(e - a));
    if (l->m.kind == CUI__MDL_COMMENT) {
        int state = !l->m.starts;
        memset(st + a + l->m.content, 0, (size_t)(e - a - l->m.content));
        cui__md_html_line(L->text, a + l->m.content, e, &state, L->html);
    }
    if (l->m.kind == CUI__MDL_CODE) memset(st + a + l->m.content, 0, (size_t)(e - a - l->m.content));
    if (l->m.kind == CUI__MDL_ALERT) memset(st + a + l->m.text + 2, CUI__MD_STRONG, strcspn(L->text + a + l->m.text + 2, "]"));
    int from, to;
    if (l->table) {
        cui__md_row row;
        int n = cui__mde_cells(L, l, &row), at = a + l->m.content;
        if (!n) { memset(st + at, 0, (size_t)(e - at)); return; }   /* too many of them */
        for (int p = 0; p < row.npipes; p++) st[at + row.pipes[p]] = CUI__MD_MARK | CUI__MDE_PIPE;
        for (int c = 0; c < n; c++) {
            from = at + row.cells[c].a; to = at + row.cells[c].b;
            memset(st + at + row.cells[c].from, CUI__MD_MARK | CUI__MDE_SPACE, (size_t)(row.cells[c].to - row.cells[c].from));
            if (l->table == CUI__MDE_DASHES) { memset(st + from, CUI__MD_MARK, (size_t)(to - from)); continue; }
            cui__md_inline_styles(ui, L->text + from, to - from, st + from);
            cui__md_html(L->text, L->style, from, to, to, L->html);
        }
        return;
    }
    if (!cui__mde_inline_span(L, k, 0, &from, &to)) return;
    cui__md_inline_styles(ui, L->text + from, to - from, st + from);
    for (int q = k + 1; q <= l->para_end; q++)   /* the > marks of a quote's further lines are not its text */
        if (L->lines[q].m.quote) {
            const cui__mde_line *m = &L->lines[q];
            memset(st + m->start, CUI__MD_MARK | CUI__MD_PREFIX, (size_t)m->m.content);
        }
    int html = l->para_end + 1, block = to;   /* the line that begins a block of HTML, and where it does */
    for (int q = k; q < html && l->m.kind == CUI__MDL_TEXT; q++) {
        int at = L->lines[q].start + L->lines[q].m.content;
        if (cui__md_html_begins(L->text + at, L->lines[q].end - at, q > k)) { html = q; block = at; }
    }
    cui__md_html(L->text, L->style, from, to, block, L->html);
    /* the space in front of a line is that of text, but of HTML when it is in beyond the first line of the block */
    for (int q = k + 1; q <= l->para_end; q++) {
        const cui__mde_line *m = &L->lines[q];
        int in = q > html ? CUI_MIN(m->m.content, L->lines[html].m.content) : m->m.content;
        memset(L->html + m->start, 0, (size_t)in);
        for (int i = m->start + in; i < m->start + m->m.content; i++) if (!(st[i] & CUI__MD_PREFIX)) L->html[i] = CUI__MD_IN_HTML;
    }
}

static bool cui__mde_same_line(const cui__mde_line *a, const cui__mde_line *b) {
    const cui__md_source_line *m = &a->m, *n = &b->m;
    return a->end - a->start == b->end - b->start && a->table == b->table && m->kind == n->kind && m->starts == n->starts && m->level == n->level && m->quote == n->quote && m->content == n->content &&
           m->text == n->text && m->text_end == n->text_end;
}

/* Takes the styles and rows of the paragraph at line k from the layout before the edit, when it is
 * the same there. same0 and same1: how many bytes at the start and the end of the text did not change. */
static bool cui__mde_reuse(cui_ctx *ui, cui__mde_layout *L, const cui__mde_layout *old, int k, int same0, int same1, int *cursor) {
    cui__mde_line *l = &L->lines[k];
    int count = l->para_end - k + 1, a = l->start, e = L->lines[l->para_end].end, from;
    if (e < same0) from = a;
    else if (a > L->len - same1) from = a - L->len + old->len;
    else return false;
    int c = *cursor;
    while (c < old->nlines && old->lines[c].start < from) c++;
    *cursor = c;
    if (c + count > old->nlines || old->lines[c].start != from || old->lines[c].para != c || old->lines[c].para_end != c + count - 1) return false;
    for (int q = 0; q < count; q++) if (!cui__mde_same_line(&L->lines[k + q], &old->lines[c + q])) return false;
    memcpy(L->style + a, old->style + from, (size_t)(e - a));
    memcpy(L->html + a, old->html + from, (size_t)(e - a));
    for (int q = 0; q < count; q++) {
        const cui__mde_line *o = &old->lines[c + q];
        L->lines[k + q].grid = o->grid;
        L->lines[k + q].left = o->left;
        L->lines[k + q].right = o->right;
        L->lines[k + q].was = c + q + 1;
        L->lines[k + q].row0 = L->nrows;
        L->lines[k + q].nrows = o->nrows;
        L->lines[k + q].tall = o->tall;
        for (int r = 0; r < o->nrows; r++) cui__mde_add_row(ui, L, old->rows[o->row0 + r]);
    }
    return true;
}

/* Shares the width among n columns that need this much for their longest texts. Each gets what it needs and more when
 * there is room; otherwise the narrow ones get what they need and the others the same each, in which their texts wrap.
 * Returns whether that leaves them wide enough to read. */
static bool cui__mde_share(float *need, int n, float width, float least) {
    float sum = 0;
    for (int c = 0; c < n; c++) sum += need[c];
    if (sum <= width) return true;
    float rest = width, share = 0;
    bool settled[CUI__MD_MAX_COLS] = { false };
    for (int left = n, was = 0; left != was;) {
        was = left;
        share = rest / (float)left;
        for (int c = 0; c < n; c++) if (!settled[c] && need[c] <= share) { settled[c] = true; rest -= need[c]; left--; }
    }
    for (int c = 0; c < n; c++) if (!settled[c]) need[c] = share;
    return share >= least;
}

/* The rows of one line of a table: what is in front of its first cell, the cells, and what is behind the last one. */
static void cui__mde_grid_line(cui_ctx *ui, cui__mde_layout *L, cui__mde_line *l, const float *edge, const float *text, const uint8_t *align) {
    cui__md_row row;
    int n = cui__mde_cells(L, l, &row), at = l->start + l->m.content;
    float pad = cui__mde_cell_pad(L->size);
    l->row0 = L->nrows; l->tall = 1;
    float begin = CUI_MAX(edge[0], cui__mde_advance(ui, L, l, L->size, l->start, at, 0));   /* behind the marks of a quote */
    if (at + row.cells[0].from > l->start) cui__mde_add_row(ui, L, (cui__mde_row){ 0, at + row.cells[0].from - l->start, 0, 0, begin, begin });
    for (int c = 0; c < n; c++) {
        int a = at + row.cells[c].a, b = at + row.cells[c].b, from = at + row.cells[c].from, r0 = L->nrows;
        float room = edge[c + 1] - edge[c] - 2 * pad, in = cui__mde_space_w(ui, L->size, a - from, true);
        bool wraps = text[c] > room + 1 && l->table != CUI__MDE_DASHES;   /* dashes may go on below the next line instead */
        if (wraps) cui__mde_break(ui, L, l, from, a, b, room + 1 + in, room + 1);
        else cui__mde_add_row(ui, L, (cui__mde_row){ from - l->start, b - l->start, 0, 0, 0, 0 });
        for (int k = r0; k < L->nrows; k++) {
            cui__mde_row *r = &L->rows[k];
            int i = CUI_MAX(a, l->start + r->a), e = l->start + r->b;
            while (wraps && e > i && cui__mde_space(L->text[e - 1])) e--;
            float w = wraps ? cui__mde_advance(ui, L, l, L->size, i, e, 0) : text[c];
            r->x = edge[c] + pad + CUI_MAX(0.0f, room - w) * (align[c] == CUI_TEXT_RIGHT ? 1.0f : align[c] == CUI_TEXT_CENTER ? 0.5f : 0.0f) - (k == r0 ? in : 0);
            r->left = c ? edge[c] : begin; r->right = edge[c + 1];
        }
        L->rows[L->nrows - 1].b = at + row.cells[c].to + (c < n - 1 || row.trail) - l->start;   /* with its | */
        l->tall = CUI_MAX(l->tall, L->nrows - r0);
    }
    if (row.trail) cui__mde_add_row(ui, L, (cui__mde_row){ at + row.cells[n - 1].to + 1 - l->start, l->end - l->start, 0, edge[n] + 4, 0, 0 });
    l->nrows = L->nrows - l->row0;
}

/* Lays out the table whose header is line k: its cells in columns, and the table as wide as the editor. One with too many
 * columns for the width stays text that wraps. Returns the line after it. */
static int cui__mde_table(cui_ctx *ui, cui__mde_layout *L, const cui__mde_layout *old, int k) {
    cui__mde_line *head = &L->lines[k];
    int n = 2, nc = 0, was = head->was - 1;
    while (k + n < L->nlines && head[n].table == CUI__MDE_CELLS) n++;
    bool same = was >= 0 && !(was + n < old->nlines && old->lines[was + n].table == CUI__MDE_CELLS);
    for (int q = 0; same && q < n; q++) same = head[q].was == was + q + 1;
    if (same) return k + n;
    float pad = cui__mde_cell_pad(L->size), need[CUI__MD_MAX_COLS] = { 0 }, left = 0;
    float *text = cui__alloc(ui, sizeof *text * (size_t)n * CUI__MD_MAX_COLS);   /* width of what is in each cell */
    cui__md_row row;
    bool fits = true, lead = false;
    float dashes = cui__text_width(ui, CUI_FONT_BODY, L->size, "---", 3, false);   /* more of them need no room */
    for (int q = 0; q < n && fits; q++) {
        cui__mde_line *l = &head[q];
        int cols = cui__mde_cells(L, l, &row), at = l->start + l->m.content;
        fits = cols > 0 && cols <= CUI__MD_MAX_COLS;
        left = CUI_MAX(left, cui__mde_advance(ui, L, l, L->size, l->start, at, 0));
        lead |= row.lead;
        nc = CUI_MAX(nc, cols);
        for (int c = 0; c < cols && fits; c++) {
            float w = text[q * CUI__MD_MAX_COLS + c] = cui__mde_advance(ui, L, l, L->size, at + row.cells[c].a, at + row.cells[c].b, 0);
            need[c] = CUI_MAX(need[c], l->table == CUI__MDE_DASHES ? CUI_MIN(w, dashes) : w);
        }
    }
    if (!lead) left -= pad;
    float most = L->width + (lead ? -1 : pad), edge[CUI__MD_MAX_COLS + 1];
    fits = fits && cui__mde_share(need, nc, most - left - 2 * pad * (float)nc, L->size * 3);
    uint8_t align[CUI__MD_MAX_COLS];
    if (fits) {   /* over the whole width, as in the view: wider columns take more of what is left */
        float sum = 0, at = 0;
        for (int c = 0; c < nc; c++) sum += need[c] + 2 * pad;
        for (int c = 0; c < nc; c++) { edge[c] = roundf(left + at * (most - left) / sum); at += need[c] + 2 * pad; }
        edge[0] = left; edge[nc] = most;
        cui__md_table_cols(L->text + head->start + head->m.content, head->end - head->start - head->m.content,
                           L->text + head[1].start + head[1].m.content, head[1].end - head[1].start - head[1].m.content, align);
    }
    for (int q = 0; q < n; q++) {
        cui__mde_line *l = &head[q];
        l->grid = fits;
        l->left = fits ? left : 0; l->right = fits ? most : 0;
        if (!fits) { cui__mde_wrap(ui, L, l); continue; }
        cui__mde_grid_line(ui, L, l, edge, text + q * CUI__MD_MAX_COLS, align);
    }
    cui__free(ui, text);
    return k + n;
}

/* Brings the layout up to date with the buffer, the width and the fonts. */
static void cui__mde_update(cui__mde *E) {
    cui_ctx *ui = E->ui;
    cui__mde_layout *L = E->L;
    /* a stand-in for the fonts: another family, scale or hinting measures differently */
    float probe = cui__text_width(ui, CUI_FONT_BODY, 97, "Wim", 3, false) + cui__text_width(ui, CUI_FONT_MEDIUM, 89, "Wim", 3, false) * 3 +
                  cui__text_width(ui, CUI_FONT_MONO, 83, "Wim", 3, false) * 7 + cui__text_width(ui, CUI_FONT_DISPLAY, 79, "Wim", 3, false) * 11 +
                  ui->theme.text_lg + ui->theme.heading[1] * 3 + ui->theme.heading[2] * 7 + ui->theme.heading[3] * 11 + ui->scale * 13;
    bool metrics = L->valid && L->width == E->width && L->size == E->size && L->probe == probe;
    if (metrics && L->len == E->len && !memcmp(L->text, E->buf, (size_t)E->len)) return;
    cui__mde_layout old = *L;
    int same0 = 0, same1 = 0;
    if (metrics) {
        int most = CUI_MIN(old.len, E->len);
        while (same0 < most && old.text[same0] == E->buf[same0]) same0++;
        while (same1 < most - same0 && old.text[old.len - 1 - same1] == E->buf[E->len - 1 - same1]) same1++;
    }
    memset(L, 0, sizeof *L);
    L->len = E->len;
    L->width = E->width; L->size = E->size; L->probe = probe;
    L->text = cui__alloc(ui, (size_t)E->len + 1);
    memcpy(L->text, E->buf, (size_t)E->len);
    L->text[E->len] = 0;
    L->style = cui__alloc(ui, (size_t)E->len + 1);
    memset(L->style, 0, (size_t)E->len + 1);
    L->html = cui__alloc(ui, (size_t)E->len + 1);
    memset(L->html, 0, (size_t)E->len + 1);
    cui__mde_scan(ui, L);
    int cursor = 0;
    for (int k = 0; k < L->nlines; k = L->lines[k].para_end + 1) {
        if (metrics && cui__mde_reuse(ui, L, &old, k, same0, same1, &cursor)) continue;
        cui__mde_style(ui, L, k);
        for (int q = k; q <= L->lines[k].para_end && !L->lines[k].table; q++) cui__mde_wrap(ui, L, &L->lines[q]);
    }
    for (int k = 0; k < L->nlines;) k = L->lines[k].table ? cui__mde_table(ui, L, &old, k) : k + 1;
    double y = 0;
    for (int k = 0; k < L->nlines; k++) {
        cui__mde_line *l = &L->lines[k];
        float size = cui__mde_line_size(ui, L->size, l);
        bool heading = l->m.kind == CUI__MDL_HEADING;
        l->lh = roundf(size * (l->grid && l->table == CUI__MDE_DASHES ? 1.25f : !heading ? 1.6f : size >= 26 ? 1.25f : 1.35f));
        l->pad = heading && k > 0 && L->lines[k - 1].m.kind != CUI__MDL_HEADING ? roundf(size * 0.3f) : 0;
        if (l->grid && l->table != CUI__MDE_DASHES) l->pad = l->below = roundf(size * 0.15f);
        l->y = y;
        y += l->pad + l->lh * (float)l->tall + l->below;
    }
    L->height = y;
    L->valid = true;
    cui__mde_layout_dtor(ui, &old);
}

/* ------------------------------------------------------------------------ */
/* Places                                                                   */
/* ------------------------------------------------------------------------ */

static int cui__mde_line_of(const cui__mde_layout *L, int pos) {
    int lo = 0, hi = L->nlines - 1;
    while (lo < hi) {
        int mid = (lo + hi + 1) / 2;
        if (L->lines[mid].start <= pos) lo = mid; else hi = mid - 1;
    }
    return lo;
}

static int cui__mde_line_at_y(const cui__mde_layout *L, double y) {
    int lo = 0, hi = L->nlines - 1;
    while (lo < hi) {
        int mid = (lo + hi + 1) / 2;
        if (L->lines[mid].y <= y) lo = mid; else hi = mid - 1;
    }
    return lo;
}

/* The row of pos in its line. eol: at a break, the row that ends there. */
static int cui__mde_row_of(const cui__mde_layout *L, const cui__mde_line *l, int pos, bool eol) {
    const cui__mde_row *r = L->rows + l->row0;
    int k = l->nrows - 1, at = pos - l->start;
    while (k > 0 && r[k].a > at) k--;
    return eol && k > 0 && r[k].a == at ? k - 1 : k;
}

/* Whether the next row goes on with the text of this one below it. */
static bool cui__mde_row_wraps(const cui__mde_layout *L, const cui__mde_line *l, int row) {
    const cui__mde_row *r = &L->rows[l->row0 + row];
    return row + 1 < l->nrows && r[1].down > r->down;
}

/* The row of a line at x, down lines below its first one: in a table the nearest one of the cell there. */
static int cui__mde_row_at(const cui__mde_layout *L, const cui__mde_line *l, float x, int down) {
    const cui__mde_row *r = L->rows + l->row0;
    if (!l->grid) return CUI_CLAMP(down, 0, l->nrows - 1);
    int k = 0;
    while (k + 1 < l->nrows && x >= r[k].right) k++;
    while (r[k].down < down && cui__mde_row_wraps(L, l, k)) k++;
    while (r[k].down > CUI_MAX(down, 0)) k--;
    return k;
}

static float cui__mde_x(cui_ctx *ui, const cui__mde_layout *L, const cui__mde_line *l, int row, int pos) {
    const cui__mde_row *r = &L->rows[l->row0 + row];
    int b = CUI_CLAMP(pos, l->start + r->a, l->start + r->b);
    float x = r->x + cui__mde_advance(ui, L, l, cui__mde_line_size(ui, L->size, l), l->start + r->a, b, 0);
    return l->table == CUI__MDE_DASHES && r->right > r->left ? CUI_MIN(x, r->right - 2) : x;   /* more dashes than there is room for */
}

/* The place for the caret at or near pos that is not in the spaces around the text of a cell: dir < 0 the end of the text
 * before them, > 0 the start of the one after, 0 in the same cell. Only in a table that is drawn as one. */
static int cui__mde_cell_at(const cui__mde_layout *L, const cui__mde_line *l, int pos, int dir) {
    cui__md_row row;
    int n = l->grid ? cui__mde_cells(L, l, &row) : 0, at = l->start + l->m.content, p = pos - at;
    if (!n || p < row.cells[0].from || p > row.cells[n - 1].to) return pos;
    int c = 0;
    while (c + 1 < n && row.cells[c].to < p) c++;
    if (dir > 0 && p > row.cells[c].b) return c + 1 < n ? at + row.cells[c + 1].a : row.trail ? at + row.cells[c].to + 1 : l->end;
    if (dir < 0 && p < row.cells[c].a) return c > 0 ? at + row.cells[c - 1].b : at;
    return at + CUI_CLAMP(p, row.cells[c].a, row.cells[c].b);
}

/* The place in a row nearest to x; *eol when that is the end of a row that wraps. */
static int cui__mde_hit_row(cui_ctx *ui, const cui__mde_layout *L, const cui__mde_line *l, int row, float x, bool *eol) {
    const cui__mde_row *r = &L->rows[l->row0 + row];
    int i = l->start + r->a, b = l->start + r->b;
    float at = 0, line_size = cui__mde_line_size(ui, L->size, l);
    x -= r->x;
    if (l->grid && b > i && cui__mde_pipe(L->style[b - 1])) b--;
    while (i < b) {
        int j = cui__mde_piece(L, i, b);
        float w = cui__mde_piece_w(ui, L, l, line_size, i, j, at);
        if (x < at + w) {
            if (L->text[i] == '\t') { if (x >= at + w * 0.5f) i = j; break; }
            float size;
            cui_font font = cui__mde_font(l, line_size, L->style[i], L->html[i], &size);
            i += cui__text_hit(ui, font, size, L->text + i, j - i, x - at);
            break;
        }
        at += w;
        i = j;
    }
    *eol = i == b && cui__mde_row_wraps(L, l, row);
    return cui__mde_cell_at(L, l, i, 0);
}

/* The place nearest to a point of the text. */
static int cui__mde_hit(const cui__mde *E, float x, double y, bool *eol) {
    const cui__mde_layout *L = E->L;
    *eol = false;
    if (y < 0) return 0;
    if (y >= L->height) return L->len;
    const cui__mde_line *l = &L->lines[cui__mde_line_at_y(L, y)];
    return cui__mde_hit_row(E->ui, L, l, cui__mde_row_at(L, l, x, (int)floor((y - l->y - l->pad) / l->lh)), x, eol);
}

/* ------------------------------------------------------------------------ */
/* Editing                                                                  */
/* ------------------------------------------------------------------------ */

/* Replace [a, b) with t, byte for byte. An edit that does not fit in the buffer is refused whole and reported;
 * the caret lands after the new text. kind: as for cui__edit_undo_push, or 0 to go with the edit before. */
static bool cui__mde_put(cui__mde *E, int a, int b, const char *t, int n, int kind) {
    if ((size_t)(E->len - (b - a) + n) + 1 > E->cap) { E->full = true; E->refused |= kind != 0; return false; }
    if (n == 0 && b == a) return false;
    cui_edit_state *e = &E->st->ed;
    if (kind && !E->joined) cui__edit_undo_push(E->ui, e, E->buf, kind);
    memmove(E->buf + a + n, E->buf + b, (size_t)(E->len - b) + 1);
    memcpy(E->buf + a, t, (size_t)n);
    E->len += n - (b - a);
    E->edit_from = E->edited ? CUI_MIN(E->edit_from, a) : a;
    E->edit_tail = E->edited ? CUI_MIN(E->edit_tail, E->len - a - n) : E->len - a - n;
    E->edited = true;
    e->cursor = e->anchor = e->last_cursor = a + n;
    E->changed = E->reveal = true;
    E->st->pref_x = -1;
    E->st->eol = false;
    cui__mde_update(E);
    return true;
}
/* The same with text that was typed or pasted, which comes in without its \r. */
static bool cui__mde_replace(cui__mde *E, int a, int b, const char *t, int n, int kind) {
    if (n > 0 && memchr(t, '\r', (size_t)n)) {
        char *clean = cui__frame_alloc(E->ui, (size_t)n);
        int m = 0;
        for (int i = 0; i < n; i++) if (t[i] != '\r') clean[m++] = t[i];
        t = clean;
        n = m;
    }
    return cui__mde_put(E, a, b, t, n, kind);
}

/* For an edit in two steps, where the second may not fit: what was there before the first. */
typedef struct { const char *text; int len, cursor, anchor; float pref_x; bool eol, changed; } cui__mde_before;
static cui__mde_before cui__mde_begin(cui__mde *E) {
    E->full = false;
    E->joined = true;
    return (cui__mde_before){ cui__frame_strdup(E->ui, E->buf, E->len), E->len, E->st->ed.cursor, E->st->ed.anchor, E->st->pref_x, E->st->eol, E->changed };
}
/* done: the first step was. When the second did not fit, the first is taken back and the edit is refused
 * whole; the history gets an entry only now, so that a refused edit leaves what can be redone alone. */
static void cui__mde_end(cui__mde *E, cui__mde_before was, bool done) {
    cui_edit_state *e = &E->st->ed;
    E->joined = false;
    if (!done) return;
    if (!E->full) {
        int cursor = e->cursor;
        e->cursor = was.cursor;   /* where undoing puts it */
        cui__edit_undo_push(E->ui, e, was.text, 3);
        e->cursor = cursor;
        return;
    }
    E->len = was.len;
    memcpy(E->buf, was.text, (size_t)was.len + 1);
    e->cursor = e->last_cursor = was.cursor;
    e->anchor = was.anchor;
    E->st->pref_x = was.pref_x;
    E->st->eol = was.eol;
    E->changed = was.changed;
    E->edited = false;
    E->refused = true;
    cui__mde_update(E);
}

/* A place the caret can be at: within the text, at the start of a character and not inside of \r\n. */
static int cui__mde_snap(const cui__mde *E, int pos) {
    pos = CUI_CLAMP(pos, 0, E->len);
    while (pos > 0 && ((unsigned char)E->buf[pos] & 0xC0) == 0x80) pos--;
    return pos > 0 && E->buf[pos] == '\n' && E->buf[pos - 1] == '\r' ? pos - 1 : pos;
}
static int cui__mde_prev(const cui__mde *E, int pos) { return cui__mde_snap(E, cui__utf8_prev(E->buf, pos)); }
static int cui__mde_next(const cui__mde *E, int pos) {
    return pos + 1 < E->len && E->buf[pos] == '\r' && E->buf[pos + 1] == '\n' ? pos + 2 : cui__utf8_next(E->buf, E->len, pos);
}

static void cui__mde_move(cui__mde *E, int to, bool extend) {
    cui_edit_state *e = &E->st->ed;
    e->cursor = cui__mde_snap(E, to);
    if (!extend) e->anchor = e->cursor;
    E->st->eol = false;
    E->reveal = true;
}

/* The word at pos, or what stands there when it is none (double-click). */
static void cui__mde_word_at(const cui__mde *E, int pos, int *a, int *b) {
    const char *s = E->buf;
    int i = pos, j = pos;
    while (i > 0 && cui__edit_is_word((unsigned char)s[i - 1])) i--;
    while (j < E->len && cui__edit_is_word((unsigned char)s[j])) j++;
    if (i == j && j < E->len && s[j] != '\n') j = cui__utf8_next(s, E->len, j);
    *a = i; *b = j;
}

static void cui__mde_line_at(const cui__mde *E, int pos, int *a, int *b) {
    int k = cui__mde_line_of(E->L, pos);
    *a = E->L->lines[k].start;
    *b = k + 1 < E->L->nlines ? E->L->lines[k + 1].start : E->len;
}

/* An edit being written out, which keeps the caret and the anchor on the text they were at. */
typedef struct { char *t; int n, src[2], map[2]; } cui__mde_out;

static cui__mde_out cui__mde_out_new(cui__mde *E, int room) {
    const cui_edit_state *e = &E->st->ed;
    return (cui__mde_out){ .t = cui__frame_alloc(E->ui, (size_t)room + 1), .src = { e->cursor, e->anchor }, .map = { -1, -1 } };
}
/* The bytes [a, b) are left out: an end in them goes to what comes next. */
static void cui__mde_out_skip(cui__mde_out *w, int a, int b) { for (int k = 0; k < 2; k++) if (w->src[k] >= a && w->src[k] < b && w->map[k] < 0) w->map[k] = w->n; }
static void cui__mde_out_at(cui__mde_out *w, int pos) { cui__mde_out_skip(w, pos, pos + 1); }
static void cui__mde_out_fill(cui__mde_out *w, char c, int n) { memset(w->t + w->n, c, (size_t)n); w->n += n; }
static void cui__mde_out_copy(cui__mde_out *w, const char *s, int a, int b) {
    if (b <= a) return;
    for (int k = 0; k < 2; k++) if (w->src[k] >= a && w->src[k] < b && w->map[k] < 0) w->map[k] = w->n + w->src[k] - a;
    memcpy(w->t + w->n, s + a, (size_t)(b - a));
    w->n += b - a;
}
/* Puts it in place of [a, b); ends outside of it stay on their text. */
static bool cui__mde_out_done(cui__mde *E, cui__mde_out *w, int a, int b, int kind) {
    cui_edit_state *e = &E->st->ed;
    if (w->n == b - a && !memcmp(w->t, E->buf + a, (size_t)w->n)) return false;
    if (!cui__mde_put(E, a, b, w->t, w->n, kind)) return false;
    int at[2];
    for (int k = 0; k < 2; k++) at[k] = w->map[k] >= 0 ? a + w->map[k] : w->src[k] <= a ? w->src[k] : w->src[k] - (b - a) + w->n;
    e->cursor = e->last_cursor = at[0];
    e->anchor = at[1];
    e->last_edit = 0;
    return true;
}

/* The comment of the text that [a, b) is in, marks and all; a mark that opens one again in it is text. */
static bool cui__mde_comment_around(const cui__mde *E, int a, int b, int *from, int *to) {
    const char *s = E->buf;
    const uint8_t *html = E->L->html;
    for (int i = CUI_MIN(a, E->len - 4); i >= 0; i--) {
        if (html[i] != CUI__TK_COMMENT || memcmp(s + i, "<!--", 4)) continue;
        for (int j = i + 4; j + 3 <= E->len; j++) {
            if (memcmp(s + j, "-->", 3)) continue;
            *from = i;
            *to = j + 3;
            for (int q = i - 1; q >= 0 && (q + 3 > i || memcmp(s + q, "-->", 3)); q--) if (html[q] == CUI__TK_COMMENT && !memcmp(s + q, "<!--", 4)) *from = q;
            return *to >= b;
        }
        return false;
    }
    return false;
}

/* The same in the code below the fence, which is read from its start: what stands in a string, or in the attribute of a tag,
 * begins no comment. */
static bool cui__mde_code_comment(const cui__mde *E, int a, int b, int fence, const char *open, const char *close, int *from, int *to) {
    const cui__mde_line *lines = E->L->lines;
    const char *s = E->buf;
    const bool markup = *open == '<';
    int no = (int)strlen(open), nc = (int)strlen(close), last = fence;
    while (last + 1 < E->L->nlines && lines[last + 1].fence == fence) last++;
    const int end = lines[last].end;
    char quote = 0;
    bool tag = false;
    for (int i = CUI_MIN(lines[fence].end + 1, end); i <= a && i < end; i++) {
        char c = s[i];
        if (c == '\n') {   /* go on behind the > marks */
            const cui__mde_line *l = &lines[cui__mde_line_of(E->L, i + 1)];
            i = l->start + l->m.quote_end - 1;
            if (!markup) quote = 0;
        } else if (quote) {
            if (c == quote) quote = 0;
            else if (c == '\\' && !markup && i + 1 < end && s[i + 1] != '\n') i++;
        } else if (i + no <= end && !memcmp(s + i, open, (size_t)no)) {
            int j = i + no;
            while (j + nc <= end && memcmp(s + j, close, (size_t)nc)) j++;
            if (j + nc > end) return false;
            *from = i;
            *to = j + nc;
            if (*to >= b) return true;
            i = *to - 1;
        } else if (c == '"' || c == '\'') quote = !markup || tag ? c : 0;
        else if (c == '<' && i + 1 < end) tag = s[i + 1] == '/' || ((s[i + 1] | 32) >= 'a' && (s[i + 1] | 32) <= 'z');   /* one with a space behind it is text */
        else if (c == '>') tag = false;
    }
    return false;
}

/* Whether [a, b) is in a comment of the text, where styles and links are none. */
static bool cui__mde_in_comment(const cui__mde *E, int a, int b) {
    int from, to;
    return cui__mde_comment_around(E, a, b, &from, &to) && (a == b ? a > from && b < to : a > from || b < to);
}

/* ---- tables ---- */

/* Whether s would begin a list or a heading with a space behind it. */
static bool cui__mde_block_mark(const char *s, int n) {
    int i = 0;
    while (i < n && s[i] == ' ') i++;
    s += i; n -= i;
    if (n == 1 && (*s == '-' || *s == '+' || *s == '*')) return true;
    for (i = 0; i < n && s[i] == '#';) i++;
    if (n > 0 && i == n) return n <= 6;
    for (i = 0; i < n && s[i] >= '0' && s[i] <= '9';) i++;
    return i > 0 && i < 10 && i == n - 1 && (s[i] == '.' || s[i] == ')');
}

/* How many spaces row l of a table lacks beside its | marks; w: writes the line with them. */
static int cui__mde_row_spaces(const cui__mde *E, const cui__mde_line *l, cui__mde_out *w) {
    cui__md_row row;
    int n = l->table ? cui__mde_cells(E->L, l, &row) : 0, at = l->start + l->m.content, done = l->start, lacks = 0;
    for (int c = 0; c < n; c++) {
        int from = at + row.cells[c].from, to = at + row.cells[c].to;
        bool front = (c > 0 || row.lead) && !(from < l->end && cui__mde_space(E->buf[from]));
        bool back = (c < n - 1 || row.trail) && !(to > from && cui__mde_space(E->buf[to - 1])) && !(c == 0 && !row.lead && cui__mde_block_mark(E->buf + from, to - from));
        lacks += front + back;
        if (!w) continue;
        if (front) {
            cui__mde_out_copy(w, E->buf, done, from);
            cui__mde_out_fill(w, ' ', 1);
            done = from;
        }
        if (back) {
            cui__mde_out_copy(w, E->buf, done, to);
            cui__mde_out_at(w, to);
            cui__mde_out_fill(w, ' ', 1);
            done = to;
        }
    }
    if (w) cui__mde_out_copy(w, E->buf, done, l->end);
    return lacks;
}

/* Puts a space beside each | of the tables that were edited where there is none, as a part of the edit. When there is no room
 * for all of them they stay out, and the edit stands: a full note could not be edited in such a table otherwise. */
static void cui__mde_keep_spaces(cui__mde *E) {
    if (!E->edited) return;
    E->edited = false;
    const cui__mde_line *lines = E->L->lines;
    int k0 = cui__mde_line_of(E->L, E->edit_from), k1 = cui__mde_line_of(E->L, E->len - E->edit_tail), lacks = 0;
    while (lines[k0].table && lines[k0].table != CUI__MDE_HEAD) k0--;
    while (k1 + 1 < E->L->nlines && lines[k1 + 1].table > CUI__MDE_HEAD) k1++;
    for (int k = k0; k <= k1; k++) lacks += cui__mde_row_spaces(E, &lines[k], NULL);
    if (!lacks) return;
    int a = lines[k0].start, b = lines[k1].end;
    cui__mde_out w = cui__mde_out_new(E, b - a + lacks);
    for (int k = k0; k <= k1; k++) {
        cui__mde_row_spaces(E, &lines[k], &w);
        if (k < k1) cui__mde_out_copy(&w, E->buf, lines[k].end, lines[k + 1].start);
    }
    cui__mde_out_at(&w, b);
    double last = E->st->ed.last_edit;
    cui__mde_out_done(E, &w, a, b, 0);
    E->st->ed.last_edit = last;   /* typing goes on */
    E->edited = false;
}

/* Keeps what Backspace (dir < 0) or Delete takes from the caret, [*a, *b), in the text of its cell: the spaces and lines
 * around it stay. Behind the last | of a row Backspace takes that, with the spaces after it. */
static void cui__mde_keep_cell(const cui__mde *E, int dir, int *a, int *b) {
    int pos = dir < 0 ? *b : *a;
    const cui__mde_line *l = &E->L->lines[cui__mde_line_of(E->L, pos)];
    cui__md_row row;
    int n = l->table ? cui__mde_cells(E->L, l, &row) : 0, at = l->start + l->m.content, p = pos - at, c = 0;
    if (!n || p < row.cells[0].from) return;
    if (row.npipes && p > row.pipes[row.npipes - 1]) {
        int last = at + row.pipes[row.npipes - 1], i = last + 1;
        while (i < l->end && cui__mde_space(E->buf[i])) i++;
        if (i == l->end) { if (dir < 0) *a = CUI_MIN(*a, last); return; }
    }
    while (c + 1 < n && row.cells[c].to < p) c++;
    if (dir < 0 && (c > 0 || row.lead)) *a = CUI_MIN(*b, CUI_MAX(*a, at + row.cells[c].a));
    if (dir > 0 && (c < n - 1 || row.trail)) *b = CUI_MAX(*a, CUI_MIN(*b, at + row.cells[c].b));
}

/* ---- bold, italic, code and links ---- */

/* Whether byte i has the style. Between two lines of a paragraph that is up to the text in front. */
static bool cui__mde_has(const cui__mde *E, int i, uint8_t flag) {
    while (i > 0 && ((E->L->style[i] & CUI__MDE_SPACE) == CUI__MD_PREFIX || E->buf[i] == '\n' || E->buf[i] == '\r')) i--;
    uint8_t s = E->L->style[i];
    return (s & flag) && !(flag == CUI__MD_CODE && (s & CUI__MD_MARK));
}
/* A mark that may begin or end the style. */
static bool cui__mde_delim(const cui__mde *E, int i, uint8_t flag) {
    uint8_t s = E->L->style[i];
    if (flag == CUI__MD_CODE) return (s & CUI__MD_CODE) && (s & CUI__MD_MARK);
    return (s & CUI__MD_MARK) && (flag == CUI__MD_STRIKE ? E->buf[i] == '~' : E->buf[i] == '*' || E->buf[i] == '_');
}

static bool cui__mde_escaped(const cui__mde *E, int i) { return i > 0 && E->buf[i - 1] == '\\' && (E->L->style[i - 1] & CUI__MD_MARK); }

/* Whether a mark put at i would be escaped by the \ in front, which is text so far: that one needs a \ too. */
static bool cui__mde_slash(const cui__mde *E, int i) {
    return i > 0 && E->buf[i - 1] == '\\' && !(E->L->style[i - 1] & (CUI__MD_CODE | CUI__MD_MARK)) && !cui__mde_escaped(E, i - 1);
}

/* Bytes that a style does not begin or end with: spaces, newlines and marks. */
static bool cui__mde_gap(const cui__mde *E, int i) {
    char c = E->buf[i];
    return cui__mde_space(c) || c == '\n' || c == '\r' || (E->L->style[i] & CUI__MD_MARK);
}

typedef struct { int a, b, lo, hi; bool any, on; } cui__mde_part;   /* of one paragraph: what the style covers, and its limits */

/* Where the span around place i begins (dir -1) or ends (dir 1), with its mark. */
static int cui__mde_span_end(const cui__mde *E, const cui__mde_part *p, int i, uint8_t flag, int dir) {
    const char *s = E->buf;
    const uint8_t *style = E->L->style;
    int at = dir < 0 ? -1 : 0, lim = dir < 0 ? p->lo : p->hi;   /* i + at: the byte to take next */
    while (i != lim && cui__mde_has(E, i + at, flag)) i += dir;
    if (flag != CUI__MD_LINK) {
        int most = flag == CUI__MD_CODE ? E->len : flag == CUI__MD_EM ? 1 : 2;
        while (i != lim && most-- > 0 && cui__mde_delim(E, i + at, flag)) i += dir;
    } else if (dir < 0) {
        if (i > lim && (style[i - 1] & CUI__MD_MARK) && (s[i - 1] == '[' || s[i - 1] == '<')) i--;
        if (i > lim && (style[i - 1] & CUI__MD_MARK) && s[i - 1] == '!') i--;
    } else if (i < lim && (style[i] & CUI__MD_MARK)) {
        if (s[i] == '>') i++;
        else if (i + 1 < lim && s[i] == ']' && s[i + 1] == '(') {
            int open = 0;
            do { i++; open += s[i] == '(' ? 1 : s[i] == ')' ? -1 : 0; } while (open > 0 && i + 1 < lim && (style[i + 1] & CUI__MD_MARK));
            i++;
        }
    }
    return i;
}

/* Spans nest and do not cross, and marks in code are text: the part takes in all of a span that it has a
 * piece of but is not inside of, and of code. It joins a span of its own style that it touches. */
static void cui__mde_widen(const cui__mde *E, cui__mde_part *p, uint8_t flag) {
    static const uint8_t flags[] = { CUI__MD_STRONG, CUI__MD_EM, CUI__MD_STRIKE, CUI__MD_LINK, CUI__MD_CODE };
    if (p->a > p->lo && (E->L->style[p->a - 1] & CUI__MD_MARK) && E->buf[p->a - 1] == '\\') p->a--;   /* an escaped character */
    for (int a = -1, b = -1; a != p->a || b != p->b;) {
        a = p->a; b = p->b;
        int i = a, j = b;
        while (i > p->lo && cui__mde_delim(E, i - 1, flag)) i--;
        while (j < p->hi && cui__mde_delim(E, j, flag)) j++;
        if (i < a && i > p->lo && cui__mde_has(E, i - 1, flag)) p->a = cui__mde_span_end(E, p, i, flag, -1);
        if (j > b && j < p->hi && cui__mde_has(E, j, flag)) p->b = cui__mde_span_end(E, p, j, flag, 1);
        for (int k = 0; k < CUI_COUNTOF(flags); k++) {
            uint8_t f = flags[k];
            bool inside = f != CUI__MD_CODE;
            for (i = p->a; inside && i < p->b; i++) inside = (E->L->style[i] & CUI__MD_MARK) || cui__mde_has(E, i, f);
            if (!inside && cui__mde_has(E, p->a, f)) p->a = cui__mde_span_end(E, p, p->a, f, -1);
            if (!inside && cui__mde_has(E, p->b - 1, f)) p->b = cui__mde_span_end(E, p, p->b, f, 1);
        }
    }
}

/* The part in [s0, s1) of inline text c of the paragraph that line k begins, out to the whole marks at its ends. */
static cui__mde_part cui__mde_part_of(const cui__mde *E, int k, int c, int s0, int s1, uint8_t flag) {
    cui__mde_part p = { .on = true };
    if (!cui__mde_inline_span(E->L, k, c, &p.lo, &p.hi)) return p;
    p.a = CUI_MAX(s0, p.lo); p.b = CUI_MIN(s1, p.hi);
    while (p.a < p.b && cui__mde_gap(E, p.a)) p.a++;
    while (p.b > p.a && cui__mde_gap(E, p.b - 1)) p.b--;
    for (int i = p.a; i < p.b; i++) {
        if (cui__mde_gap(E, i)) continue;
        p.any = true;
        p.on &= cui__mde_has(E, i, flag);
    }
    if (!p.any) return p;
    if (!p.on) { cui__mde_widen(E, &p, flag); return p; }
    /* a span that begins or ends outside comes along, with its marks */
    while (p.a > p.lo && cui__mde_has(E, p.a - 1, flag)) p.a--;
    while (p.a > p.lo && cui__mde_delim(E, p.a - 1, flag)) p.a--;
    while (p.b < p.hi && cui__mde_has(E, p.b, flag)) p.b++;
    while (p.b < p.hi && cui__mde_delim(E, p.b, flag)) p.b++;
    return p;
}

/* How many bytes at i are marks of the style that go away: those where it begins or ends. */
static int cui__mde_drop(const cui__mde *E, const cui__mde_part *p, int i, uint8_t flag) {
    if (!cui__mde_delim(E, i, flag)) return 0;
    if (flag == CUI__MD_CODE) return 1;
    int r0 = i, r1 = i, c0 = i, c1 = i;
    while (r0 > p->lo && cui__mde_delim(E, r0 - 1, flag)) r0--;
    while (r1 < p->hi && cui__mde_delim(E, r1, flag)) r1++;
    if ((r0 > p->lo && cui__mde_has(E, r0 - 1, flag)) == (r1 < p->hi && cui__mde_has(E, r1, flag))) return 0;
    /* **_ holds marks of both kinds: two of a character are bold, one is italic, three are both */
    while (c0 > r0 && E->buf[c0 - 1] == E->buf[i]) c0--;
    while (c1 < r1 && E->buf[c1] == E->buf[i]) c1++;
    int run = c1 - c0, width = flag == CUI__MD_EM ? 1 : 2;
    if (i != c0 || (flag == CUI__MD_EM ? run % 2 == 0 : run < 2)) return 0;
    return width;
}

/* Without a selection or a word: both marks with the caret between them, or none again. Bold and italic
 * are there together in three stars. */
static void cui__mde_empty_marks(cui__mde *E, const char *mark) {
    cui_edit_state *e = &E->st->ed;
    int k = (int)strlen(mark), at = e->cursor, run = 0;
    const uint8_t *style = E->L->style;
    if (at > 0 && at < E->len && (style[at - 1] & style[at] & CUI__MD_CODE)) return;   /* in code they would be just that */
    while (run < at && at + run < E->len && E->buf[at - 1 - run] == *mark && E->buf[at + run] == *mark && !cui__mde_escaped(E, at - 1 - run)) run++;
    if (*mark == '*' && k == 1 ? run % 2 == 1 : run >= k) {
        cui__mde_replace(E, at - k, at + k, "", 0, 3);
    } else {
        int slash = cui__mde_slash(E, at);
        if (cui__mde_replace(E, at, at, cui__frame_printf(E->ui, "%s%s%s", slash ? "\\" : "", mark, mark), slash + 2 * k, 3))
            e->cursor = e->anchor = e->last_cursor = at + slash + k;
    }
    e->last_edit = 0;
}

/* Gives the selection, or the word at the caret, a style, or takes it away when all of it has it. Each
 * paragraph and cell of a table gets marks of its own, since a style ends with it. */
static void cui__mde_toggle(cui__mde *E, uint8_t flag, const char *mark) {
    cui_edit_state *e = &E->st->ed;
    int s0 = CUI_MIN(e->cursor, e->anchor), s1 = CUI_MAX(e->cursor, e->anchor);
    if (cui__mde_in_comment(E, s0, s1)) return;
    if (s0 == s1) {
        if (cui__mde_code(&E->L->lines[cui__mde_line_of(E->L, s0)])) return;
        while (s0 > 0 && cui__edit_is_word((unsigned char)E->buf[s0 - 1]) && !(E->L->style[s0 - 1] & CUI__MD_MARK)) s0--;
        while (s1 < E->len && cui__edit_is_word((unsigned char)E->buf[s1]) && !(E->L->style[s1] & CUI__MD_MARK)) s1++;
        if (s0 == s1) { cui__mde_empty_marks(E, mark); return; }
    }
    const cui__mde_line *lines = E->L->lines;
    int k0 = lines[cui__mde_line_of(E->L, s0)].para, k1 = cui__mde_line_of(E->L, s1), a = -1, b = 0, parts = 0;
    bool on = true;
    for (int k = k0, c = 0; k <= k1; cui__mde_next_span(E->L, &k, &c)) {
        cui__mde_part p = cui__mde_part_of(E, k, c, s0, s1, flag);
        if (!p.any) continue;
        parts++;
        on &= p.on;
        if (a < 0) a = p.a;
        b = p.b;
    }
    if (a < 0) return;
    cui__mde_out w = cui__mde_out_new(E, 3 * (b - a) + parts * 10);
    int at = a;
    for (int k = k0, c = 0; k <= k1; cui__mde_next_span(E->L, &k, &c)) {
        cui__mde_part p = cui__mde_part_of(E, k, c, s0, s1, flag);
        if (!p.any) continue;
        cui__mde_out_copy(&w, E->buf, at, p.a);
        int count = (int)strlen(mark), apart = 0;
        if (!on && flag == CUI__MD_CODE) {   /* code with backticks in it needs more of them around it, set off by a space */
            int run = 0, most = 0;
            for (int i = p.a; i < p.b; i++) {
                run = E->buf[i] == '`' && !cui__mde_delim(E, i, flag) ? run + 1 : 0;
                most = CUI_MAX(most, run);
            }
            count += most;
            apart = most > 0;
        }
        if (!on) {
            cui__mde_out_fill(&w, '\\', cui__mde_slash(E, p.a));
            cui__mde_out_fill(&w, *mark, count);
            cui__mde_out_fill(&w, ' ', apart);
        }
        for (int i = p.a; i < p.b;) {
            int drop = CUI_MIN(cui__mde_drop(E, &p, i, flag), p.b - i);
            if (drop) cui__mde_out_skip(&w, i, i + drop); else cui__mde_out_copy(&w, E->buf, i, i + 1);
            i += CUI_MAX(drop, 1);
        }
        if (!on && flag != CUI__MD_CODE) cui__mde_out_fill(&w, '\\', cui__mde_slash(E, p.b));   /* in code a \ is just that */
        cui__mde_out_at(&w, p.b);
        if (!on) { cui__mde_out_fill(&w, ' ', apart); cui__mde_out_fill(&w, *mark, count); }
        at = p.b;
    }
    cui__mde_out_done(E, &w, a, b, 3);
}

static bool cui__mde_is_url(const char *s, int n) {
    if (!(n > 8 && !strncmp(s, "https://", 8)) && !(n > 7 && !strncmp(s, "http://", 7))) return false;
    for (int i = 0; i < n; i++) if (cui__mde_space(s[i]) || s[i] == '\n') return false;
    return true;
}

/* Takes the marks into a part that is all of what stands between them. */
static void cui__mde_take_marks(const cui__mde *E, cui__mde_part *p) {
    static const uint8_t flags[] = { CUI__MD_STRONG, CUI__MD_EM, CUI__MD_STRIKE };
    const uint8_t *style = E->L->style;
    int a = p->a, b = p->b;   /* the text in it, without the marks at its ends */
    while (a < b && (style[a] & CUI__MD_MARK)) a++;
    while (b > a && (style[b - 1] & CUI__MD_MARK)) b--;
    if (a == b) return;
    uint8_t taken = 0;
    for (int k = 0; k < CUI_COUNTOF(flags); k++) {
        uint8_t f = flags[k];
        if ((taken & f) || !cui__mde_has(E, a, f) || !cui__mde_has(E, b - 1, f)) continue;
        int i = p->a, j = p->b;   /* past all the marks that touch: the style has to end there */
        while (i > p->lo && (style[i - 1] & CUI__MD_MARK)) i--;
        while (j < p->hi && (style[j] & CUI__MD_MARK)) j++;
        if ((i > p->lo && cui__mde_has(E, i - 1, f)) || (j < p->hi && cui__mde_has(E, j, f))) continue;
        i = cui__mde_span_end(E, p, p->a, f, -1);
        j = cui__mde_span_end(E, p, p->b, f, 1);
        if (i == p->a || j == p->b) continue;   /* its marks are further out, or in the part already */
        p->a = i; p->b = j;
        taken |= f;
        k = -1;   /* the next ones may be those of any style */
    }
}

/* The link that the selection or the caret is in, by its place in the text. image: it is inside of an
 * image; when all of one is selected, from and to are its place. */
static bool cui__mde_link_around(const cui__mde *E, cui__md_link_source *link) {
    memset(link, 0, sizeof *link);
    const cui_edit_state *e = &E->st->ed;
    int s0 = CUI_MIN(e->cursor, e->anchor), s1 = CUI_MAX(e->cursor, e->anchor), a = s0, b = s1, lo, hi;
    while (a < b && cui__mde_gap(E, a)) a++;
    while (b > a && cui__mde_gap(E, b - 1)) b--;
    if (a == b) { a = s0; b = s1; }   /* in the address there are only marks */
    int k = E->L->lines[cui__mde_line_of(E->L, a)].para;
    if (!cui__mde_inline_span(E->L, k, cui__mde_span_at(E->L, k, a), &lo, &hi) || a < lo || b > hi) return false;
    bool in = cui__md_link_parts(E->ui, E->buf + lo, hi - lo, a - lo, b - lo, link);
    link->from += lo; link->to += lo; link->a += lo; link->b += lo;
    link->image &= s0 > link->from || s1 < link->to;
    return in;
}

/* The bytes [a, b) as the text of a link, in frame memory: a bracket without its other half would end or
 * begin the link elsewhere, and a \ at the end would take the bracket after it, so these get a \. */
static const char *cui__mde_link_text(const cui__mde *E, int a, int b) {
    int n = b - a, w = 0;
    char *t = cui__frame_alloc(E->ui, (size_t)n * 2 + 1);
    bool *lone = cui__frame_alloc(E->ui, (size_t)n + 1);
    memset(lone, 0, (size_t)n + 1);
    for (int dir = 1; dir >= -1; dir -= 2) {   /* forward for each ], then back for each [ */
        int open = 0;
        for (int k = 0; k < n; k++) {
            int i = dir > 0 ? k : n - 1 - k;
            char c = E->buf[a + i];
            if ((c != '[' && c != ']') || (E->L->style[a + i] & (CUI__MD_CODE | CUI__MD_MARK)) || cui__mde_escaped(E, a + i)) continue;
            if (c == (dir > 0 ? '[' : ']')) open++;
            else if (open > 0) open--;
            else lone[i] = true;
        }
    }
    lone[n - 1] |= cui__mde_slash(E, b);
    for (int i = 0; i < n; i++) { if (lone[i]) t[w++] = '\\'; t[w++] = E->buf[a + i]; }
    t[w] = 0;
    return t;
}

/* Text that came to the start of a line may read as a list, a heading or the like: a \ keeps it text. Part of
 * the edit before. kind, content: what the line was. */
static void cui__mde_keep_text(cui__mde *E, int at, int kind, int content) {
    const cui__mde_line *l = &E->L->lines[cui__mde_line_of(E->L, at)];
    cui__md_scan scan;
    cui__md_source_line m;   /* what it would be by itself: a line may begin with two marks */
    memset(&scan, 0, sizeof scan);
    cui__md_scan_line(&scan, E->buf + at, l->end - at, &m);
    bool same = l->m.kind == kind && l->m.content == content, text = !m.list && !m.quote && m.kind == CUI__MDL_TEXT;
    if (same && (text || kind == CUI__MDL_HEADING)) return;
    cui_edit_state *e = &E->st->ed;
    int cursor = e->cursor, anchor = e->anchor;
    while (E->buf[at] >= '0' && E->buf[at] <= '9') at++;   /* 1\. */
    if (!cui__mde_replace(E, at, at, "\\", 1, 0)) return;
    e->cursor = e->last_cursor = cursor + (cursor > at);
    e->anchor = anchor + (anchor > at);
}

/* [selection](), the caret where the address goes; around an address, where the text goes. In a link:
 * leaves its text, or its address when it has none. */
static void cui__mde_link(cui__mde *E) {
    cui__md_link_source link;
    if (cui__mde_link_around(E, &link)) {
        cui__mde_out w = cui__mde_out_new(E, link.to - link.from);
        cui__mde_out_skip(&w, link.from, link.a);
        cui__mde_out_copy(&w, E->buf, link.a, link.b);
        cui__mde_out_skip(&w, link.b, link.to);
        const cui__mde_line *l = &E->L->lines[cui__mde_line_of(E->L, link.from)];
        int kind = link.from == l->start + l->m.content && link.b > link.a ? l->m.kind : -1, content = l->m.content;
        if (cui__mde_out_done(E, &w, link.from, link.to, 3) && kind >= 0) cui__mde_keep_text(E, link.from, kind, content);
        return;
    }
    if (link.image) return;
    cui_edit_state *e = &E->st->ed;
    const uint8_t *style = E->L->style;
    int s0 = CUI_MIN(e->cursor, e->anchor), s1 = CUI_MAX(e->cursor, e->anchor);
    if (cui__mde_in_comment(E, s0, s1)) return;
    if (s0 == s1) cui__mde_word_at(E, s0, &s0, &s1);
    if (s0 < s1 && !cui__edit_is_word((unsigned char)E->buf[s0]) && e->cursor == e->anchor) s0 = s1 = e->cursor;
    const cui__mde_line *l = &E->L->lines[cui__mde_line_of(E->L, s0)];
    if (cui__mde_code(l) || l->m.kind == CUI__MDL_ALERT || s0 < l->start + l->m.content) return;
    bool url = cui__mde_is_url(E->buf + s0, s1 - s0) && !cui__mde_has(E, s0, CUI__MD_CODE);
    if (s0 == s1) {
        if (s0 > l->start && cui__mde_has(E, s0 - 1, CUI__MD_CODE) && cui__mde_has(E, s0, CUI__MD_CODE)) return;
    } else if (!url) {
        cui__mde_part p = cui__mde_part_of(E, l->para, cui__mde_span_at(E->L, l->para, s0), s0, s1, CUI__MD_LINK);
        if (link.to > link.from) { p.any = true; p.a = link.from; p.b = link.to; }   /* an image */
        else if (p.any && p.on) { p.a = cui__mde_span_end(E, &p, p.a, CUI__MD_LINK, -1); p.b = cui__mde_span_end(E, &p, p.b, CUI__MD_LINK, 1); }   /* several */
        if (!p.any || s1 > p.hi) return;
        cui__mde_take_marks(E, &p);
        s0 = p.a; s1 = p.b;
        if (cui__md_links_in(E->ui, E->buf + p.lo, p.hi - p.lo, s0 - p.lo, s1 - p.lo)) return;   /* links do not nest */
    }
    const char *t;
    int from = s0;
    if (s0 > l->start && E->buf[s0 - 1] == '!' && !(style[s0 - 1] & CUI__MD_CODE) && !cui__mde_escaped(E, s0 - 1)) from--;   /* ![ would begin an image */
    const char *front = from < s0 ? "\\!" : cui__mde_slash(E, s0) ? "\\" : "";
    if (url) {
        int open = 0;
        for (int i = s0; i < s1 && open >= 0; i++) open += E->buf[i] == '(' ? 1 : E->buf[i] == ')' ? -1 : 0;
        t = cui__frame_printf(E->ui, open ? "%s[](<%.*s>)" : "%s[](%.*s)", front, s1 - s0, E->buf + s0);
    } else {
        t = cui__frame_printf(E->ui, "%s[%s]()", front, s0 < s1 ? cui__mde_link_text(E, s0, s1) : "");
    }
    if (!cui__mde_put(E, from, s1, t, (int)strlen(t), 3)) return;
    e->cursor = e->anchor = e->last_cursor = url ? from + (int)strlen(front) + 1 : e->cursor - 1;
    e->last_edit = 0;
}

/* ---- lists ---- */

/* Whether line q may belong to the list around line k: a list goes on over the quotes in its items. */
static bool cui__mde_list_goes(const cui__mde_layout *L, int k, int q) {
    return L->lines[k].m.quote ? L->lines[q].m.quote == L->lines[k].m.quote && L->lines[q].in_list : L->lines[q].in_item;
}

/* The columns in front of a line, seen from a list that is in so many quotes. */
static int cui__mde_line_indent(const cui__mde_layout *L, const cui__mde_line *l, int quotes) {
    if (l->m.quote <= quotes) return l->m.indent;
    int col = 0;
    for (const char *s = L->text + l->start; cui__mde_space(*s); s++) col = *s == '\t' ? (col / 4 + 1) * 4 : col + 1;
    return col;
}

/* Writes line l up to its text, moved by some columns, for a list in so many quotes; returns where it goes on. */
static int cui__mde_out_shift(const cui__mde *E, cui__mde_out *w, const cui__mde_line *l, int quotes, int cols) {
    int i = l->start + (l->m.quote <= quotes ? l->m.quote_end : 0);
    cui__mde_out_copy(w, E->buf, l->start, i);
    if (i == l->end || cols == 0) return i;
    if (E->st->ed.cursor != E->st->ed.anchor) cui__mde_out_at(w, i);   /* a selection keeps the whole line */
    if (cols > 0) cui__mde_out_fill(w, ' ', cols);
    for (int col = 0; i < l->end && col < -cols && cui__mde_space(E->buf[i]); i++) {
        col = E->buf[i] == '\t' ? (col / 4 + 1) * 4 : col + 1;
        cui__mde_out_skip(w, i, i + 1);
    }
    return i;
}

/* Counts the numbered items on from line k, an item that came in there or moved, and moves what is in an
 * item when its number gets wider or narrower; part of the edit that did it. moved: the last line that
 * moved, -1 when none did; a list that begins there or with the item after it, inside of another, begins at 1. */
static void cui__mde_renumber(cui__mde *E, int k, int moved) {
    enum { MOST = 16 };   /* levels, and columns a line moves */
    const cui__mde_layout *L = E->L;
    /* the lists around the line. was: the number of the item before the edit; same: all items have one number */
    struct { int indent, content, num, was, count, wider; char ch; bool same; } lv[MOST], *v = lv;
    int top = k, end = k, depth = 0, quotes = L->lines[k].m.quote;
    while (top > 0 && cui__mde_list_goes(L, k, top - 1)) top--;
    while (end < L->nlines && cui__mde_list_goes(L, k, end)) end++;
    if (end == k) return;
    int a = L->lines[k].start, b = L->lines[end - 1].end;
    cui__mde_out w = cui__mde_out_new(E, b - a + (end - k) * (MOST + 10));
    for (int q = top; q < end; q++) {
        const cui__mde_line *l = &L->lines[q];
        const cui__md_source_line *m = &l->m;
        bool item = m->list && m->quote == quotes;
        int num = m->num, shift = 0, indent = cui__mde_line_indent(L, l, quotes);
        if (item) {
            while (depth && lv[depth - 1].indent > m->indent) depth--;
            bool level = depth && lv[depth - 1].indent == m->indent, sibling = level && lv[depth - 1].ch == m->ch;
            if (!level && depth++ == MOST) return;
            v = &lv[depth - 1];
            /* a 1 after an empty line was meant as a list of its own */
            if (sibling && m->num == 1 && !v->same && L->lines[q - 1].m.kind == CUI__MDL_BLANK) v->count = 0;
            else if (!sibling) {
                v->indent = m->indent; v->ch = m->ch; v->count = 0; v->same = false;
                if (q >= k && moved >= 0 && depth > 1) num = 1;
            } else {
                if (v->count == 1 && q != k) v->same = m->num == v->was;
                if (q >= k) num = v->same || v->num >= 999999999 ? v->num : v->num + 1;
            }
            v->num = num; v->was = m->num;
            v->count++;
            if (q > moved) moved = -1;
        }
        for (int d = 0; d < depth - item; d++) if (indent >= lv[d].content) shift += lv[d].wider;
        char digits[16];
        int n = snprintf(digits, sizeof digits, "%d", num);
        if (item) {
            v->content = m->content_col;
            v->wider = m->ordered && num != m->num ? n - (m->marker_end - 1 - m->marker) : 0;
        }
        if (q < k) continue;
        int from = cui__mde_out_shift(E, &w, l, quotes, CUI_MIN(shift, MOST));
        if (item && m->ordered && num != m->num) {
            cui__mde_out_copy(&w, E->buf, from, l->start + m->marker);
            from = l->start + m->marker_end - 1;
            cui__mde_out_skip(&w, l->start + m->marker, from);
            memcpy(w.t + w.n, digits, (size_t)n); w.n += n;
        }
        cui__mde_out_copy(&w, E->buf, from, q + 1 < end ? L->lines[q + 1].start : b);
    }
    cui__mde_out_at(&w, b);
    cui__mde_out_done(E, &w, a, b, 0);
}

/* Whether the item on line k and the one before or after it have one number, in a list that leaves the
 * counting to the view. */
static bool cui__mde_uncounted(const cui__mde *E, int k) {
    const cui__mde_layout *L = E->L;
    const cui__md_source_line *m = &L->lines[k].m;
    for (int dir = -1; dir <= 1; dir += 2) {
        for (int q = k + dir; q >= 0 && q < L->nlines && cui__mde_list_goes(L, k, q) && L->lines[q].m.kind != CUI__MDL_BLANK; q += dir) {
            const cui__md_source_line *o = &L->lines[q].m;
            if (!o->list || o->quote != m->quote || o->indent > m->indent) continue;
            if (o->indent == m->indent && o->ch == m->ch && o->num == m->num) return true;
            break;
        }
    }
    return false;
}

/* Writes what a new line after the first `text` bytes of line l begins with, to go on with its list, quote or
 * indentation; returns its length. under: the line comes below, so in the code that begins in an item, not as an item. */
static int cui__mde_lead(const cui__mde *E, const cui__mde_line *l, int text, bool under, char *t) {
    const cui__md_source_line *m = &l->m;
    const char *s = E->buf + l->start;
    int n = 0, lead = m->list ? m->marker : m->quote_end;
    if (text < (m->list ? m->content : m->quote_end)) return 0;
    while (!m->list && lead < text && cui__mde_space(s[lead])) lead++;
    memcpy(t, s, (size_t)lead); n += lead;
    if (m->list && under && cui__mde_code(l)) {
        memset(t + n, ' ', (size_t)(m->content_col - m->indent)); n += m->content_col - m->indent;
    } else if (m->list) {
        if (m->ordered) n += snprintf(t + n, 16, "%d", m->num);   /* counted on by the caller */
        t[n++] = m->ch;
        int gap = m->box - m->marker_end;
        if (gap > 0) { memcpy(t + n, s + m->marker_end, (size_t)gap); n += gap; } else t[n++] = ' ';
        if (m->task) { memcpy(t + n, "[ ] ", 4); n += 4; }
    }
    return n;
}

/* Enter: goes on with the list, the quote or the indentation of the line. On an item or a quote
 * without text it takes the mark away instead. */
static void cui__mde_newline(cui__mde *E) {
    cui_edit_state *e = &E->st->ed;
    int s0 = CUI_MIN(e->cursor, e->anchor), s1 = CUI_MAX(e->cursor, e->anchor);
    int k = cui__mde_line_of(E->L, s0);
    const cui__mde_line *l = &E->L->lines[k];
    const cui__md_source_line *m = &l->m;
    bool count = m->ordered && !cui__mde_code(l) && s0 - l->start >= m->content && !cui__mde_uncounted(E, k);
    const char *s = E->buf + l->start;
    int text = s0 - l->start, blank = m->list ? m->content : m->quote_end;
    while (blank < l->end - l->start && cui__mde_space(s[blank])) blank++;
    if (s0 == s1 && (m->list || m->quote) && !cui__mde_code(l) && blank == l->end - l->start && text >= (m->list ? m->marker_end : m->quote_end)) {
        cui__mde_replace(E, l->start + (m->list ? m->quote_end : 0), l->end, "", 0, 3);
        e->last_edit = 0;
        return;
    }
    char *t = cui__frame_alloc(E->ui, (size_t)(l->end - l->start) + 32);
    t[0] = '\n';
    int n = 1 + cui__mde_lead(E, l, text, true, t + 1);
    cui__mde_before was = cui__mde_begin(E);
    bool done = cui__mde_replace(E, s0, s1, t, n, 3);
    if (done && count) cui__mde_renumber(E, k + 1, -1);
    cui__mde_end(E, was, done);
    e->last_edit = 0;
}

/* The selected lines; one that ends at the start of a line leaves that line alone. */
static void cui__mde_selected(const cui__mde *E, int *k0, int *k1) {
    const cui_edit_state *e = &E->st->ed;
    int s0 = CUI_MIN(e->cursor, e->anchor), s1 = CUI_MAX(e->cursor, e->anchor);
    *k0 = cui__mde_line_of(E->L, s0);
    *k1 = cui__mde_line_of(E->L, s1);
    if (*k1 > *k0 && s1 == E->L->lines[*k1].start) --*k1;
}

/* Ctrl+Enter: a new line below the one of the caret or the selection, or above it, which begins as Enter at the
 * end of that line would begin one; the line itself stays whole. */
static void cui__mde_open_line(cui__mde *E, bool above) {
    cui_edit_state *e = &E->st->ed;
    int k0, k1;
    cui__mde_selected(E, &k0, &k1);
    int k = above ? k0 : k1;
    const cui__mde_line *l = &E->L->lines[k];
    bool count = l->m.ordered && (above || !cui__mde_code(l)) && !cui__mde_uncounted(E, k);
    int at = above ? l->start : l->end;
    char *t = cui__frame_alloc(E->ui, (size_t)(l->end - l->start) + 32);
    int n = cui__mde_lead(E, l, l->end - l->start, !above, t + 1);
    t[0] = t[n + 1] = '\n';
    cui__mde_before was = cui__mde_begin(E);
    bool done = cui__mde_replace(E, at, at, above ? t + 1 : t, n + 1, 3);
    if (done && above) e->cursor = e->anchor = e->last_cursor = at + n;
    if (done && count) cui__mde_renumber(E, k + 1, -1);   /* above, the new item took the number of this one */
    cui__mde_end(E, was, done);
    e->last_edit = 0;
}

/* What Tab does here: 1 indents list items, 2 code, 0 it moves the focus on. */
static int cui__mde_tab_use(const cui__mde *E) {
    int k0, k1;
    cui__mde_selected(E, &k0, &k1);
    if (E->L->lines[k0].m.kind == CUI__MDL_CODE) return 2;
    for (int k = k0; k <= k1; k++) if (E->L->lines[k].m.list) return 1;
    return 0;
}

/* How many columns Tab moves the item on line k: in, under the text of the item above; out, back to the
 * item it is in. */
static int cui__mde_item_step(const cui__mde *E, int k, bool out) {
    const cui__md_source_line *m = &E->L->lines[k].m;
    for (int p = k - 1; p >= 0; p--) {
        const cui__md_source_line *q = &E->L->lines[p].m;
        if (!cui__mde_list_goes(E->L, k, p)) break;
        if (!q->list || q->quote != m->quote || (out ? q->indent >= m->indent : q->indent > m->indent)) continue;
        return out ? m->indent - q->indent : q->indent == m->indent ? q->content_col - m->indent : 0;   /* 0: the first of its level */
    }
    return out ? m->indent : 0;
}

/* Moves the selected items with all that is in them, or the selected lines of code, by one level. */
static void cui__mde_indent(cui__mde *E, int use, bool out) {
    int k0, k1;
    cui__mde_selected(E, &k0, &k1);
    while (use == 1 && !E->L->lines[k0].m.list) k0++;
    int step = use == 1 ? cui__mde_item_step(E, k0, out) : 4;
    if (step <= 0) return;
    int least = E->L->lines[k0].m.indent, quotes = E->L->lines[k0].m.quote;
    for (int k = k0; k <= k1; k++) if (E->L->lines[k].m.list) least = CUI_MIN(least, cui__mde_line_indent(E->L, &E->L->lines[k], quotes));
    for (int k = k1 + 1; use == 1 && k < E->L->nlines && cui__mde_list_goes(E->L, k0, k); k++) {
        if (E->L->lines[k].m.kind == CUI__MDL_BLANK) continue;
        if (cui__mde_line_indent(E->L, &E->L->lines[k], quotes) <= least) break;
        k1 = k;
    }
    int a = E->L->lines[k0].start, b = E->L->lines[k1].end;
    cui__mde_out w = cui__mde_out_new(E, b - a + (k1 - k0 + 1) * step);
    for (int k = k0; k <= k1; k++) {
        int i = cui__mde_out_shift(E, &w, &E->L->lines[k], use == 1 ? quotes : CUI__MDE_ANY, out ? -step : step);
        cui__mde_out_copy(&w, E->buf, i, k < k1 ? E->L->lines[k + 1].start : b);
    }
    cui__mde_out_at(&w, b);
    cui__mde_before was = cui__mde_begin(E);
    bool done = cui__mde_out_done(E, &w, a, b, 3);
    if (done && use == 1) cui__mde_renumber(E, k0, k1);
    cui__mde_end(E, was, done);
    E->st->ed.last_edit = 0;
}

/* The column of the text of the item that line k is in, as far as its lines from column col on can be; 0: in none. */
static int cui__mde_item_text(const cui__mde_layout *L, int k, int col) {
    const cui__mde_line *lines = L->lines;
    int item = lines[k].in_item ? k - 1 : -1;
    while (item >= 0 && lines[item].in_item && (!lines[item].m.list || lines[item].m.quote || lines[item].m.content_col > col)) item--;
    return item >= 0 && lines[item].in_item ? lines[item].m.content_col : 0;
}

/* Whether line k is code between two fences, or the fence at its end. */
static bool cui__mde_in_fence(const cui__mde_layout *L, int k) {
    return L->lines[k].m.kind == CUI__MDL_FENCE ? L->lines[k].m.closes : L->lines[k].fence >= 0;
}

/* ---- comments ---- */

/* The marks of a comment in a language; close is NULL when it ends with the line. False: none are known. */
static bool cui__mde_comment_marks(const char *lang, const char **open, const char **close) {
    static const struct { const char *langs, *open, *close; } more[] = {   /* beyond the languages that are highlighted */
        { " ruby rb hcl terraform tf crystal cr elixir ex exs perl pl r julia jl nim toml ini conf dockerfile makefile make cmake zsh fish console powershell ps1 graphql nix tcl awk ", "#", NULL },
        { " java fsharp fs kotlin kt swift scala php csharp cs c# dart zig objc objective-c groovy jsonc json5 jsx tsx scss less glsl hlsl wgsl proto d v solidity ", "//", NULL },
        { " lua plsql mysql pgsql postgresql sqlite haskell hs elm ada vhdl ", "--", NULL },
        { " lisp clojure clj scheme racket elisp asm nasm ", ";", NULL },
        { " tex latex erlang erl matlab prolog ", "%", NULL },
        { " css ", "/*", "*/" },
        { " markdown md svg vue svelte xhtml ", "<!--", "-->" },
    };
    cui__lang L = cui__lang_for(lang);
    *open = L.line_comment;
    *close = NULL;
    if (L.markup) { *open = "<!--"; *close = "-->"; }
    char word[32];
    snprintf(word, sizeof word, " %s ", lang);
    for (int k = 0; !*open && word[1] != ' ' && k < CUI_COUNTOF(more); k++) if (strstr(more[k].langs, word)) { *open = more[k].open; *close = more[k].close; }
    return *open != NULL;
}

/* The next byte of line l that is not a space, from its start or behind the > marks; its end when there is none. */
static int cui__mde_line_text(const cui__mde *E, const cui__mde_line *l, bool code) {
    int i = l->start + (code ? l->m.quote_end : 0);
    while (i < l->end && cui__mde_space(E->buf[i])) i++;
    return i;
}

/* Puts a mark like // in front of the lines from k0 to k1, all at one column, or takes it away when each has one. */
static void cui__mde_comment_lines(cui__mde *E, int k0, int k1, const char *mark) {
    const cui__mde_line *lines = E->L->lines;
    int len = (int)strlen(mark), col = INT_MAX;
    bool on = true;
    for (int k = k0; k <= k1; k++) {
        int i = cui__mde_line_text(E, &lines[k], true);
        if (i == lines[k].end && k0 < k1) continue;
        col = CUI_MIN(col, i - lines[k].start - lines[k].m.quote_end);
        on &= lines[k].end - i >= len && !memcmp(E->buf + i, mark, (size_t)len);
    }
    int a = lines[k0].start, b = lines[k1].end;
    cui__mde_out w = cui__mde_out_new(E, b - a + (k1 - k0 + 1) * (len + 1));
    for (int k = k0; k <= k1; k++) {
        int i = cui__mde_line_text(E, &lines[k], true), from = lines[k].start;
        if (i < lines[k].end || k0 == k1) {
            int at = on ? i : from + lines[k].m.quote_end + col;
            cui__mde_out_copy(&w, E->buf, from, at);
            from = at;
            if (on) {
                from += len;
                if (from < lines[k].end && E->buf[from] == ' ') from++;
                cui__mde_out_skip(&w, at, from);
            } else {
                memcpy(w.t + w.n, mark, (size_t)len);
                w.n += len;
                cui__mde_out_fill(&w, ' ', 1);
            }
        }
        cui__mde_out_copy(&w, E->buf, from, k < k1 ? lines[k + 1].start : b);
    }
    cui__mde_out_at(&w, b);
    cui__mde_out_done(E, &w, a, b, 3);
}

/* Takes the marks of the comment [a, b) away, each with its space, or with its line when it has one to itself. */
static void cui__mde_uncomment(cui__mde *E, int a, int b, int no, int nc) {
    const char *s = E->buf;
    int from = a + no, to = b - nc;
    if (to > from && s[from] == ' ') from++;
    else if (to > from && s[from] == '\r' && s[from + 1] == '\n') from += 2;
    else if (to > from && s[from] == '\n') from++;
    if (to > from && s[to - 1] == ' ') to--;
    else if (to > from && s[to - 1] == '\n') to -= to - 1 > from && s[to - 2] == '\r' ? 2 : 1;
    cui__mde_out w = cui__mde_out_new(E, b - a);
    cui__mde_out_skip(&w, a, from);
    cui__mde_out_copy(&w, s, from, to);
    cui__mde_out_skip(&w, to, b + 1);
    cui__mde_out_done(E, &w, a, b, 3);
}

/* Puts a comment around [a, b). */
static void cui__mde_comment_put(cui__mde *E, int a, int b, const char *open, const char *close) {
    int no = (int)strlen(open), nc = (int)strlen(close);
    for (int i = a; i + nc <= b; i++) if (!memcmp(E->buf + i, close, (size_t)nc)) return;   /* it would end there */
    cui__mde_out w = cui__mde_out_new(E, b - a + no + nc + 2);
    memcpy(w.t, open, (size_t)no);
    w.n = no;
    cui__mde_out_fill(&w, ' ', 1);
    cui__mde_out_copy(&w, E->buf, a, b);
    cui__mde_out_at(&w, b);
    cui__mde_out_fill(&w, ' ', 1);
    memcpy(w.t + w.n, close, (size_t)nc);
    w.n += nc;
    cui__mde_out_done(E, &w, a, b, 3);
}

static bool cui__mde_blank(char c) { return cui__mde_space(c) || c == '\r' || c == '\n'; }

/* The selection without the spaces at its ends, and without a last line of which it has only the marks in front. */
static void cui__mde_comment_trim(const cui__mde *E, bool code, int *a, int *b) {
    const cui_edit_state *e = &E->st->ed;
    int s0 = CUI_MIN(e->cursor, e->anchor), s1 = CUI_MAX(e->cursor, e->anchor);
    while (s0 < s1 && cui__mde_blank(E->buf[s0])) s0++;
    for (;;) {
        while (s1 > s0 && cui__mde_blank(E->buf[s1 - 1])) s1--;
        const cui__mde_line *l = &E->L->lines[cui__mde_line_of(E->L, s1)];
        if (l->start <= s0 || s1 > l->start + (code ? l->m.quote_end : l->m.content)) break;
        s1 = l->start;
    }
    *a = s0; *b = s1;
}

/* Whether a comment can go around [*a, *b), which is a part of its lines. In text a comment ends with the paragraph or the
 * cell, unless it begins a line, and it has to go around a whole span of code. */
static bool cui__mde_comment_part(const cui__mde *E, bool code, int *a, int *b) {
    const cui__mde_layout *L = E->L;
    const uint8_t *style = L->style;
    int s0 = *a, s1 = *b;
    const cui__mde_line *l0 = &L->lines[cui__mde_line_of(L, s0)], *l1 = &L->lines[cui__mde_line_of(L, s1)];
    if (s1 <= s0) return false;
    int first = cui__mde_line_text(E, l0, code), end = l1->end;
    while (end > first && cui__mde_space(E->buf[end - 1])) end--;
    if (!code) {
        if (cui__mde_escaped(E, s0)) s0--;
        while (s0 > l0->start && (style[s0 - 1] & CUI__MD_CODE) && (style[s0] & CUI__MD_CODE)) s0--;   /* in it a comment is none */
        while (s1 < l1->end && (style[s1 - 1] & CUI__MD_CODE) && (style[s1] & CUI__MD_CODE)) s1++;
    }
    *a = s0; *b = s1;
    if (s0 <= first && s1 >= end) return false;   /* whole lines */
    if (code) return true;
    for (int i = s0; i <= s1; i += CUI_MAX(1, s1 - s0)) if (i > 0 && L->html[i - 1] == CUI__TK_COMMENT && L->html[i] == CUI__TK_COMMENT) return false;   /* it cuts one in two */
    for (const cui__mde_line *l = l0; l <= l1; l += CUI_MAX(1, l1 - l0))
        if (cui__mde_code(l) || l->front || l->m.kind == CUI__MDL_RULE || l->m.kind == CUI__MDL_UNDERLINE || l->table == CUI__MDE_DASHES) return false;
    bool begins = s0 <= l0->start + l0->m.content, nested = l0->m.quote || l1->m.quote || (l0->in_item && (l0->m.list ? s0 > first : true)) || l1->in_item;
    if (begins && l1 > l0 && (nested || first - l0->start > 3 || memchr(E->buf + l0->start, '\t', (size_t)(first - l0->start)))) return false;   /* there it would be a block of its own, which all of its lines have to be in */
    int last = l1->start + l1->m.quote_end;
    if (l1 > l0 && cui__mde_block_mark(E->buf + last, s1 - last)) return false;   /* a * with a space behind it begins an item */
    int from, to;
    if (l0->para == l1->para && cui__mde_inline_span(L, l0->para, cui__mde_span_at(L, l0->para, s0), &from, &to) && s1 <= to && (s0 >= from || (s0 == first && !l0->table))) return true;
    return s0 == first && !l0->table && !l1->table;
}

/* Makes the selection a comment, or takes it out of the one it is in. Without one, or when it goes over more than one
 * comment can, that is its lines as a whole: in code with the marks of its language, elsewhere with those of HTML. */
static void cui__mde_comment(cui__mde *E) {
    const cui__mde_line *lines = E->L->lines;
    int k0, k1;
    cui__mde_selected(E, &k0, &k1);
    if (!lines[k1].front) while (lines[k0].front) k0++;
    while (k0 < k1 && (lines[k0].front ? lines[k0].m.kind == CUI__MDL_FENCE : cui__mde_line_text(E, &lines[k0], lines[k0].fence >= 0) == lines[k0].end)) k0++;
    while (k0 < k1 && (lines[k1].front ? lines[k1].m.kind == CUI__MDL_FENCE : cui__mde_line_text(E, &lines[k1], lines[k1].fence >= 0) == lines[k1].end)) k1--;
    bool code = true;
    for (int k = k0; k <= k1; k++) code &= lines[k].m.kind == CUI__MDL_CODE && !lines[k].m.indented;
    if (lines[k0].front && !code) return;
    const char *open = "<!--", *close = "-->";
    int fence = code ? lines[k0].fence : -1;
    if (code) {
        char lang[24];
        cui__mde_lang(E->L, fence, lang);
        if (!cui__mde_comment_marks(lang, &open, &close)) return;
        if (!close) { cui__mde_comment_lines(E, k0, k1, open); return; }
    }
    int no = (int)strlen(open), nc = (int)strlen(close), from, to;
    int a = cui__mde_line_text(E, &lines[k0], code), b = lines[k1].end;
    while (b > a && cui__mde_space(E->buf[b - 1])) b--;
    int p0, p1;
    cui__mde_comment_trim(E, code, &p0, &p1);
    if (code ? cui__mde_code_comment(E, p0, p1, fence, open, close, &from, &to) || cui__mde_code_comment(E, a, b, fence, open, close, &from, &to)
             : cui__mde_comment_around(E, p0, p1, &from, &to) || cui__mde_comment_around(E, a, b, &from, &to)) { cui__mde_uncomment(E, from, to, no, nc); return; }
    if (cui__mde_comment_part(E, code, &p0, &p1)) { cui__mde_comment_put(E, p0, p1, open, close); return; }
    if (!code) {   /* a block of code is in it as a whole */
        while (k0 > 0 && cui__mde_in_fence(E->L, k0)) k0--;
        int last = k1;
        bool more = cui__mde_in_fence(E->L, k1) ? lines[k1].fence >= 0 : lines[k1].m.kind == CUI__MDL_FENCE;
        while (more && k1 + 1 < E->L->nlines && cui__mde_in_fence(E->L, k1 + 1)) more = lines[++k1].fence >= 0;
        if (k1 > last) b = lines[k1].end;
    }
    int col = INT_MAX, at = 0;
    for (int k = k0; k <= k1; k++) {
        int i = lines[k].start + (code ? lines[k].m.quote_end : 0), c = 0, end = cui__mde_line_text(E, &lines[k], code);
        if (end == lines[k].end && k0 < k1) continue;
        for (; i < end; i++) c = E->buf[i] == '\t' ? (c / 4 + 1) * 4 : c + 1;
        col = CUI_MIN(col, c);
    }
    int item = code ? col : cui__mde_item_text(E->L, k0, col);
    if (col > item + 3) col = item;   /* further in it would be code */
    a = lines[k0].start + (code ? lines[k0].m.quote_end : 0);
    for (; a < lines[k0].end && cui__mde_space(E->buf[a]); a++) {
        at = E->buf[a] == '\t' ? (at / 4 + 1) * 4 : at + 1;
        if (at > col) break;
    }
    cui__mde_comment_put(E, a, CUI_MAX(a, b), open, close);
}

/* ---- headings, lists and quotes for whole lines, from the toolbar ---- */

typedef enum { CUI__MDE_BULLETS, CUI__MDE_NUMBERS, CUI__MDE_TASKS } cui__mde_list_kind;

static bool cui__mde_is_item(const cui__md_source_line *m, cui__mde_list_kind want) {
    return m->list && m->ordered == (want == CUI__MDE_NUMBERS) && m->task == (want == CUI__MDE_TASKS);
}

/* Whether a command for text lines changes this one. Among others an empty line stays empty. */
static bool cui__mde_takes(const cui__mde_line *l, bool alone) {
    return !l->table && !cui__mde_code(l) && l->m.kind != CUI__MDL_COMMENT && l->m.kind != CUI__MDL_RULE && l->m.kind != CUI__MDL_ALERT && l->m.kind != CUI__MDL_UNDERLINE && (alone || l->m.kind != CUI__MDL_BLANK);
}

/* Makes the selected lines headings of a level, or plain text again (0). */
static void cui__mde_heading(cui__mde *E, int level) {
    const cui__mde_line *lines = E->L->lines;
    bool sel = E->st->ed.cursor != E->st->ed.anchor;
    int k0, k1;
    cui__mde_selected(E, &k0, &k1);
    bool alone = k0 == k1;
    if (lines[k0].m.kind == CUI__MDL_UNDERLINE) k0 = lines[k0 - 1].para;
    if (k1 + 1 < E->L->nlines && lines[k1 + 1].m.kind == CUI__MDL_UNDERLINE) k1++;
    int a = lines[k0].start, b = lines[k1].end, at = a;
    cui__mde_out w = cui__mde_out_new(E, b - a + (k1 - k0 + 1) * (level + 1));
    for (int k = k0; k <= k1; k++) {
        const cui__mde_line *l = &lines[k];
        if (l->m.kind == CUI__MDL_UNDERLINE) { cui__mde_out_skip(&w, at, l->end); at = l->end; continue; }   /* with the newline before it */
        cui__mde_out_copy(&w, E->buf, at, l->start);
        at = l->start;
        if (cui__mde_takes(l, alone)) {
            int from = l->start + l->m.content, text = l->start + l->m.text;
            if (sel) cui__mde_out_at(&w, l->start);
            cui__mde_out_copy(&w, E->buf, at, from);
            if (level) { cui__mde_out_fill(&w, '#', level); cui__mde_out_fill(&w, ' ', 1); }
            cui__mde_out_skip(&w, from, text);
            cui__mde_out_copy(&w, E->buf, text, l->start + l->m.text_end);
            at = l->start + l->m.text_end;
            if (l->m.kind == CUI__MDL_HEADING) { cui__mde_out_skip(&w, at, l->end); at = l->end; }   /* # marks at its end */
        }
        cui__mde_out_copy(&w, E->buf, at, l->end);
        at = l->end;
    }
    cui__mde_out_at(&w, b);
    cui__mde_out_done(E, &w, a, b, 3);
}

/* Makes the selected lines items of a list, or plain text again when all of them are; what is in an item
 * moves with its text. */
static void cui__mde_list(cui__mde *E, cui__mde_list_kind want) {
    enum { MOST = 16 };
    const cui__mde_layout *L = E->L;
    bool sel = E->st->ed.cursor != E->st->ed.anchor, on = true, any = false;
    int k0, k1, depth = 0;
    cui__mde_selected(E, &k0, &k1);
    int end = k1 + 1, quotes = L->lines[k0].m.quote;
    bool items = L->lines[k0].m.list;   /* then lines without a mark are text in them */
#define CUI__MDE_TAKES(k) ((k) <= k1 && cui__mde_takes(&L->lines[k], k0 == k1) && (L->lines[k].m.list || !items || !cui__mde_list_goes(L, k0, k)))
    for (int k = k0; k <= k1; k++) if (CUI__MDE_TAKES(k)) { any = true; on &= cui__mde_is_item(&L->lines[k].m, want); }
    if (!any) return;
    while (end < L->nlines && cui__mde_list_goes(L, k1, end)) end++;
    struct { int indent, content, wider, num; } lv[MOST];
    int a = L->lines[k0].start, b = L->lines[end - 1].end;
    cui__mde_out w = cui__mde_out_new(E, b - a + (end - k0) * (MOST + 16));
    for (int k = k0; k < end; k++) {
        const cui__mde_line *l = &L->lines[k];
        const cui__md_source_line *m = &l->m;
        int indent = cui__mde_line_indent(L, l, quotes), shift = 0, next = k + 1 < end ? L->lines[k + 1].start : b;
        bool take = CUI__MDE_TAKES(k), item = take || (m->list && m->quote <= quotes);
        while (item && depth && lv[depth - 1].indent > indent) depth--;
        bool sibling = item && depth && lv[depth - 1].indent == indent;
        for (int d = 0; d < depth - sibling; d++) if (indent >= lv[d].content) shift += lv[d].wider;
        if (sel) cui__mde_out_at(&w, l->start);
        int from = cui__mde_out_shift(E, &w, l, quotes, CUI_MIN(shift, MOST));
        if (item && !sibling && depth < MOST) lv[depth++].num = 0;
        char mark[24] = "";
        int n = 0, old = m->list ? m->content_col - m->indent : 0;
        if (take && !on) n = want == CUI__MDE_NUMBERS ? snprintf(mark, sizeof mark, "%d. ", ++lv[depth - 1].num) : snprintf(mark, sizeof mark, want == CUI__MDE_TASKS ? "- [ ] " : "- ");
        if (item) {
            lv[depth - 1].indent = indent;
            lv[depth - 1].content = m->list ? m->content_col : INT_MAX;
            lv[depth - 1].wider = take ? (want == CUI__MDE_TASKS && n ? 2 : n) - old : 0;
        }
        if (take) {
            int text = l->start + m->content, at = m->list ? l->start + m->marker : text;
            cui__mde_out_copy(&w, E->buf, from, at);
            memcpy(w.t + w.n, mark, (size_t)n); w.n += n;
            cui__mde_out_skip(&w, at, text);
            from = text;
        }
        cui__mde_out_copy(&w, E->buf, from, next);
    }
#undef CUI__MDE_TAKES
    cui__mde_out_at(&w, b);
    cui__mde_before was = cui__mde_begin(E);
    bool done = cui__mde_out_done(E, &w, a, b, 3);
    if (done) cui__mde_renumber(E, k0, -1);
    cui__mde_end(E, was, done);
}

/* Puts the selected lines in a quote, or takes them out of it when all of them are in one. */
static void cui__mde_quote(cui__mde *E) {
    const cui__mde_line *lines = E->L->lines;
    bool sel = E->st->ed.cursor != E->st->ed.anchor, on = true;
    int k0, k1;
    cui__mde_selected(E, &k0, &k1);
    for (int k = k0; k <= k1; k++) {
        if (lines[k].front) return;
        on &= lines[k].m.quote > 0 || (k0 != k1 && lines[k].m.kind == CUI__MDL_BLANK);
    }
    if (!on && cui__mde_in_fence(E->L, k0)) return;   /* a > in code is code */
    if (lines[k1].fence >= 0 || (k1 + 1 < E->L->nlines && lines[k1 + 1].fence == k1)) {   /* code comes along to its end */
        do k1++; while (k1 < E->L->nlines && lines[k1].fence >= 0);
        if (k1 == E->L->nlines || lines[k1].m.kind != CUI__MDL_FENCE) k1--;
    }
    int col = lines[k0].in_item && !on ? INT_MAX : 0;   /* in an item, the quote is under its text */
    for (int k = k0; k <= k1; k++) if (lines[k].m.kind != CUI__MDL_BLANK) col = CUI_MIN(col, cui__mde_line_indent(E->L, &lines[k], 0));
    int under = cui__mde_item_text(E->L, k0, col);
    if (col == INT_MAX || !under) col = 0;
    else if (col > under + 3) col = under;   /* further in it would be code */
    int a = lines[k0].start, b = lines[k1].end;
    cui__mde_out w = cui__mde_out_new(E, b - a + (k1 - k0 + 1) * (2 + col));
    for (int k = k0; k <= k1; k++) {
        int i = lines[k].start;
        if (sel) cui__mde_out_at(&w, i);
        int from = i;
        if (!on) {
            int at = 0;
            for (; at < col && i < lines[k].end && cui__mde_space(E->buf[i]); i++) at = E->buf[i] == '\t' ? (at / 4 + 1) * 4 : at + 1;
            cui__mde_out_copy(&w, E->buf, from, i);
            cui__mde_out_fill(&w, ' ', CUI_MAX(0, col - at));
            cui__mde_out_fill(&w, '>', 1); cui__mde_out_fill(&w, ' ', 1);
        } else if (lines[k].m.quote) {
            while (E->buf[i] != '>') i++;
            if (lines[k].m.kind != CUI__MDL_BLANK) { cui__mde_out_copy(&w, E->buf, from, i); from = i; }
            i += E->buf[i + 1] == ' ' ? 2 : 1;
            cui__mde_out_skip(&w, from, i);
        }
        cui__mde_out_copy(&w, E->buf, i, k < k1 ? lines[k + 1].start : b);
    }
    cui__mde_out_at(&w, b);
    cui__mde_out_done(E, &w, a, b, 3);
}

/* ------------------------------------------------------------------------ */
/* Input                                                                    */
/* ------------------------------------------------------------------------ */

static void cui__mde_limits(cui__mde *E) { E->max_sy = CUI_MAX(0.0, E->L->height - E->view_h); }

/* Goes to the place shared through .scroll when it changed. It is the line as far down the text as the editor is scrolled,
 * as in the markdown view. */
static void cui__mde_follow_scroll(cui__mde *E) {
    cui__mde_state *st = E->st;
    const cui__mde_layout *L = E->L;
    if (!E->o->scroll) return;
    bool fresh = st->line_frame + 1 != E->ui->frame;   /* not there in the last frame: its size may have changed */
    st->line_frame = E->ui->frame;
    if (isnan(*E->o->scroll)) *E->o->scroll = 0;
    if (!fresh && !st->line_again && *E->o->scroll == st->line) return;
    st->line = *E->o->scroll;
    st->line_again = fresh || !E->known;
    if (st->line_again) cui_request_redraw(E->ui);
    if (E->max_sy > 0) {
        if (!(st->line > 0)) st->sy = 0;
        else if (st->line >= (float)L->nlines) st->sy = E->max_sy;
        else {
            const cui__mde_line *l = &L->lines[(int)st->line];
            double end = (int)st->line + 1 < L->nlines ? l[1].y : L->height;
            st->sy = (l->y + (end - l->y) * (st->line - floorf(st->line))) / L->height * E->max_sy;
        }
    }
    st->line_sy = st->sy;
}

/* Tells the place when the editor was scrolled. */
static void cui__mde_tell_scroll(cui__mde *E) {
    cui__mde_state *st = E->st;
    const cui__mde_layout *L = E->L;
    if (!E->o->scroll || E->max_sy <= 0 || fabs(st->sy - st->line_sy) < 0.5) return;
    st->line_sy = st->sy;
    st->line_again = false;
    if (st->sy < 0.5) st->line = 0;
    else if (st->sy > E->max_sy - 0.5) st->line = (float)L->nlines;
    else {
        double y = st->sy / E->max_sy * L->height;
        int k = cui__mde_line_at_y(L, y);
        double top = L->lines[k].y, end = k + 1 < L->nlines ? L->lines[k + 1].y : L->height;
        st->line = (float)(k + (end > top ? CUI_MAX(0.0, CUI_MIN(0.999, (y - top) / (end - top))) : 0));
    }
    *E->o->scroll = st->line;
}

/* A press places the caret; a double or triple click selects a word or a line. */
static void cui__mde_press(cui__mde *E, int pos, bool eol) {
    cui__mde_state *st = E->st;
    cui_edit_state *e = &st->ed;
    cui_ctx *ui = E->ui;
    st->tab_free = false;
    st->pref_x = -1;
    ui->caret_time = ui->time;
    if (E->over_bar) {
        float at, len;
        cui__ed_thumb(E->br.h - 6, E->view_h, E->max_sy, st->sy, &at, &len);
        float y = ui->my - E->br.y - 3 - at;
        st->bar_grab = y >= 0 && y <= len ? y : len * 0.5f;
        st->bar_drag = true;
        return;
    }
    st->drag = CUI_CLAMP(ui->click_count, 1, 3);
    if (st->drag == 1) {
        e->cursor = pos;
        st->eol = eol;
        if (!E->shift) e->anchor = pos;
        st->drag_a = st->drag_b = e->anchor;
    } else {
        if (st->drag == 2) cui__mde_word_at(E, pos, &st->drag_a, &st->drag_b); else cui__mde_line_at(E, pos, &st->drag_a, &st->drag_b);
        e->anchor = st->drag_a; e->cursor = st->drag_b;
        st->eol = false;
    }
}

/* Dragging a selection by characters, words or lines; past an edge the text scrolls, faster further out. */
static void cui__mde_drag(cui__mde *E, int pos, bool eol) {
    cui__mde_state *st = E->st;
    cui_edit_state *e = &st->ed;
    cui_ctx *ui = E->ui;
    float above = E->br.y - ui->my, below = ui->my - E->br.y - E->br.h;
    if (above > 0 || below > 0) {
        double step = (double)ui->dt * (160.0 + 10.0 * (double)CUI_MAX(above, below));
        st->sy = CUI_MAX(0.0, CUI_MIN(E->max_sy, st->sy + (above > 0 ? -step : step)));
        ui->animating = true;
    }
    int was = e->cursor;
    if (st->drag == 1) { e->cursor = pos; st->eol = eol; }
    else {
        int a, b;
        if (st->drag == 2) cui__mde_word_at(E, pos, &a, &b); else cui__mde_line_at(E, pos, &a, &b);
        if (a < st->drag_a) { e->anchor = st->drag_b; e->cursor = a; }
        else { e->anchor = st->drag_a; e->cursor = CUI_MAX(b, st->drag_b); }
    }
    if (e->cursor != was) ui->caret_time = ui->time;
}

/* Where the link or image under the pointer goes, NULL when there is none. */
static const char *cui__mde_link_under(const cui__mde *E) {
    const cui__mde_layout *L = E->L;
    float x = E->ui->mx - E->br.x - CUI__MDE_PAD_X;
    double y = (double)(E->ui->my - E->br.y - CUI__MDE_PAD_Y) + E->st->sy;
    if (y < 0 || y >= L->height) return NULL;
    int k = cui__mde_line_at_y(L, y), from, to;
    const cui__mde_line *l = &L->lines[k];
    int down = (int)floor((y - l->y - l->pad) / l->lh), row = cui__mde_row_at(L, l, x, down);
    const cui__mde_row *r = &L->rows[l->row0 + row];
    if (r->down != down) return NULL;
    bool eol;
    int pos = cui__mde_hit_row(E->ui, L, l, row, x, &eol);
    /* the hit is the nearest place between characters: take the character the pointer is on */
    if (x < cui__mde_x(E->ui, L, l, row, pos)) pos = cui__utf8_prev(L->text, pos);
    if (x < r->x || pos < l->start + r->a || x >= cui__mde_x(E->ui, L, l, row, l->start + r->b)) return NULL;
    k = l->para;
    return cui__mde_inline_span(L, k, cui__mde_span_at(L, k, pos), &from, &to) && pos >= from && pos < to ? cui__md_link_at(E->ui, L->text + from, to - from, pos - from) : NULL;
}

/* Goes to the heading that a link like #some-title names. Returns whether there is one. */
static bool cui__mde_jump(cui__mde *E, const char *link) {
    const cui__mde_layout *L = E->L;
    int n = 0, from, to;
    if (*link != '#') return false;
    cui__md_title *titles = cui__frame_alloc(E->ui, sizeof *titles * (size_t)L->nlines);
    int *at = cui__frame_alloc(E->ui, sizeof *at * (size_t)(L->nlines + 1));
    for (int k = 0; k < L->nlines; k = L->lines[k].para_end + 1)
        if (L->lines[k].m.kind == CUI__MDL_HEADING && cui__mde_inline_span(L, k, 0, &from, &to)) { titles[n] = (cui__md_title){ L->text + from, to - from }; at[n++] = k; }
    at[n] = 0;
    int k = cui__md_anchor(E->ui, link, titles, n);
    if (k < 0) return false;
    const cui__mde_line *l = &L->lines[at[k]];
    cui__mde_move(E, k < n ? l->start + l->m.text : 0, false);
    E->st->sy = l->y;
    E->st->last_activity = E->ui->time;
    return true;
}

static void cui__mde_pointer(cui__mde *E) {
    cui__mde_state *st = E->st;
    cui_ctx *ui = E->ui;
    E->in = cui__interact(ui, E->id, CUI_IF_FOCUSABLE | CUI_IF_DRAG | CUI_IF_TEXT);
    E->over_bar = E->known && E->max_sy > 0 && ui->mx >= E->br.x + E->br.w - CUI__MDE_BAR;
    bool opens = E->known && E->in.hovered && !E->over_bar && !st->drag && !st->bar_drag && (E->prim || E->o->read_only);
    const char *link = opens ? cui__mde_link_under(E) : NULL;
    if (E->in.hovered) cui__set_cursor(ui, link ? CUI_CURSOR_HAND : E->over_bar ? CUI_CURSOR_ARROW : CUI_CURSOR_TEXT);
    if (E->known) {
        bool eol;
        int pos = cui__mde_hit(E, ui->mx - E->br.x - CUI__MDE_PAD_X, (double)(ui->my - E->br.y - CUI__MDE_PAD_Y) + st->sy, &eol);
        if (link && ui->mpressed[0]) { if (!cui__mde_jump(E, link)) E->clicked_link = link; }   /* the caret stays, but for a heading */
        else if (E->in.hovered && ui->mpressed[0]) cui__mde_press(E, pos, eol);
        else if (st->drag && E->in.active && ui->mdown[0]) cui__mde_drag(E, pos, eol);
        if (st->bar_drag && E->in.active && ui->mdown[0]) {
            float at, len;
            cui__ed_thumb(E->br.h - 6, E->view_h, E->max_sy, st->sy, &at, &len);
            float t = (ui->my - E->br.y - 3 - st->bar_grab) / CUI_MAX(1.0f, E->br.h - 6 - len);
            st->sy = (double)cui__clampf(t, 0, 1) * E->max_sy;
            st->last_activity = ui->time;
        }
    }
    if (!ui->mdown[0]) { st->drag = 0; st->bar_drag = false; }
    float wheel = cui__take_vertical_wheel(ui, E->sid);
    if (wheel != 0) {
        st->sy -= (double)wheel * 40;
        st->last_activity = ui->time;
    }
}

/* Up, down and pages, by rows and keeping the x. */
static void cui__mde_move_rows(cui__mde *E, int rows, int pages) {
    cui__mde_state *st = E->st;
    const cui__mde_layout *L = E->L;
    int k = cui__mde_line_of(L, st->ed.cursor), row = cui__mde_row_of(L, &L->lines[k], st->ed.cursor, st->eol);
    float x = st->pref_x >= 0 ? st->pref_x : cui__mde_x(E->ui, L, &L->lines[k], row, st->ed.cursor);
    int to;
    bool eol = false;
    if (pages) {
        double step = (double)pages * CUI_MAX(E->view_h - L->lines[k].lh, (double)L->lines[k].lh);
        double y = L->lines[k].y + L->lines[k].pad + ((double)L->rows[L->lines[k].row0 + row].down + 0.5) * L->lines[k].lh + step;
        to = cui__mde_hit(E, x, y, &eol);
        st->sy += step;
    } else {
        for (; rows > 0 && k < L->nlines; rows--) {
            if (cui__mde_row_wraps(L, &L->lines[k], row)) row++;
            else row = ++k < L->nlines ? cui__mde_row_at(L, &L->lines[k], x, 0) : 0;
        }
        for (; rows < 0 && k >= 0; rows++) {
            if (L->rows[L->lines[k].row0 + row].down > 0) row--;
            else row = --k >= 0 ? cui__mde_row_at(L, &L->lines[k], x, L->lines[k].tall - 1) : 0;
        }
        to = k < 0 ? 0 : k >= L->nlines ? E->len : cui__mde_hit_row(E->ui, L, &L->lines[k], row, x, &eol);
    }
    cui__mde_move(E, to, E->shift);
    st->eol = eol;
    st->pref_x = x;
}

/* To the start or the end of the row the caret is in, in a table of the whole line. */
static void cui__mde_row_end(cui__mde *E, bool end) {
    cui__mde_state *st = E->st;
    const cui__mde_line *l = &E->L->lines[cui__mde_line_of(E->L, st->ed.cursor)];
    int row = cui__mde_row_of(E->L, l, st->ed.cursor, st->eol);
    const cui__mde_row *r = &E->L->rows[l->row0 + row];
    if (l->grid) { cui__mde_move(E, end ? l->end : l->start, E->shift); return; }
    cui__mde_move(E, l->start + (end ? r->b : r->a), E->shift);
    st->eol = end && row < l->nrows - 1;
}

/* To the left or to the right, past the spaces around the text of a cell. */
static void cui__mde_step(cui__mde *E, int to, int dir, bool extend) {
    cui__mde_move(E, to, extend);
    cui__mde_move(E, cui__mde_cell_at(E->L, &E->L->lines[cui__mde_line_of(E->L, E->st->ed.cursor)], E->st->ed.cursor, dir), extend);
}

/* Caret motion. Returns whether the x for up and down is kept. */
static bool cui__mde_move_keys(cui__mde *E) {
    cui_edit_state *e = &E->st->ed;
    cui_ctx *ui = E->ui;
    bool shift = E->shift, whole = (E->mods & (CUI_MOD_CTRL | CUI_MOD_SUPER)) != 0;
    for (int dir = -1; dir <= 1; dir += 2) {
        for (int rep = ui->kpressed[dir < 0 ? CUI_KEY_LEFT : CUI_KEY_RIGHT]; rep > 0; rep--) {
            int s0 = CUI_MIN(e->cursor, e->anchor), s1 = CUI_MAX(e->cursor, e->anchor);
            if (E->line_mod) cui__mde_row_end(E, dir > 0);
            else if (E->word_mod) cui__mde_step(E, dir < 0 ? cui__edit_word_left(E->buf, e->cursor) : cui__edit_word_right(E->buf, E->len, e->cursor), dir, shift);
            else if (!shift && s1 > s0) cui__mde_move(E, dir < 0 ? s0 : s1, false);
            else cui__mde_step(E, dir < 0 ? cui__mde_prev(E, e->cursor) : cui__mde_next(E, e->cursor), dir, shift);
        }
    }
    int rows = (int)ui->kpressed[CUI_KEY_DOWN] - (int)ui->kpressed[CUI_KEY_UP];
    int pages = (int)ui->kpressed[CUI_KEY_PAGE_DOWN] - (int)ui->kpressed[CUI_KEY_PAGE_UP];
    bool vertical = false;
    if (E->line_mod && rows) cui__mde_move(E, rows < 0 ? 0 : E->len, shift);
    else if (rows || pages) { cui__mde_move_rows(E, rows, pages); vertical = true; }
    if (cui_key_pressed(ui, CUI_KEY_HOME)) { if (whole) cui__mde_move(E, 0, shift); else cui__mde_row_end(E, false); }
    if (cui_key_pressed(ui, CUI_KEY_END)) { if (whole) cui__mde_move(E, E->len, shift); else cui__mde_row_end(E, true); }
    if (E->prim && cui_key_pressed(ui, CUI_KEY_A)) { e->anchor = 0; e->cursor = E->len; E->st->eol = false; }
    return vertical;
}

/* Backspace and Delete: the selection, a character, a word, or back to the start of the row. */
static void cui__mde_delete_keys(cui__mde *E) {
    cui_edit_state *e = &E->st->ed;
    for (int dir = -1; dir <= 1; dir += 2) {
        for (int rep = E->ui->kpressed[dir < 0 ? CUI_KEY_BACKSPACE : CUI_KEY_DELETE]; rep > 0; rep--) {
            int s0 = CUI_MIN(e->cursor, e->anchor), s1 = CUI_MAX(e->cursor, e->anchor);
            if (s1 > s0) { cui__mde_replace(E, s0, s1, "", 0, 3); continue; }
            if (dir > 0) s1 = E->word_mod ? cui__edit_word_right(E->buf, E->len, s0) : cui__mde_next(E, s0);
            else if (E->word_mod) s0 = cui__edit_word_left(E->buf, s1);
            else if (E->line_mod) {
                const cui__mde_line *l = &E->L->lines[cui__mde_line_of(E->L, s1)];
                s0 = l->start + E->L->rows[l->row0 + cui__mde_row_of(E->L, l, s1, E->st->eol)].a;
                if (s0 == s1) s0 = cui__mde_prev(E, s1);
            } else s0 = cui__mde_prev(E, s1);
            cui__mde_keep_cell(E, dir, &s0, &s1);
            cui__mde_replace(E, s0, s1, "", 0, 2);
        }
    }
}

static bool cui__mde_can_undo(const cui__mde *E, bool redo) {
    const cui_edit_state *e = &E->st->ed;
    return redo ? e->undo_pos + 1 < e->undo_count : e->undo_pos > 0;
}

static void cui__mde_undo(cui__mde *E, bool redo) {
    cui_edit_state *e = &E->st->ed;
    if (!cui__mde_can_undo(E, redo)) return;
    if (strlen(e->undo[e->undo_pos + (redo ? 1 : -1)]) + 1 > E->cap) { E->refused = true; return; }
    if (!cui__edit_undo_step(E->ui, e, E->buf, E->cap, redo)) return;
    E->len = (int)strlen(E->buf);
    E->edited = false;
    E->changed = E->reveal = true;
    E->st->pref_x = -1;
    E->st->eol = false;
    cui__mde_update(E);
}

/* A shortcut that the editor uses up. */
static bool cui__mde_shortcut(cui__mde *E, cui_key key, bool shift) {
    if (!E->prim || E->shift != shift || (E->mods & CUI_MOD_ALT) || !cui_key_pressed(E->ui, key)) return false;
    E->ui->kpressed[key] = 0;
    return true;
}

static void cui__mde_edit_keys(cui__mde *E) {
    cui_edit_state *e = &E->st->ed;
    cui_ctx *ui = E->ui;
    if (E->prim && cui_key_pressed(ui, CUI_KEY_V) && ui->platform.get_clipboard) {
        const char *clip = ui->platform.get_clipboard(ui->platform.user);
        if (clip && *clip) cui__mde_replace(E, CUI_MIN(e->cursor, e->anchor), CUI_MAX(e->cursor, e->anchor), clip, (int)strlen(clip), 3);
        e->last_edit = 0;   /* typing after a paste is its own step */
    }
    bool z = E->prim && cui_key_pressed(ui, CUI_KEY_Z), y = E->prim && cui_key_pressed(ui, CUI_KEY_Y);
    if (z || y) cui__mde_undo(E, !z || E->shift);
    if (cui__mde_shortcut(E, CUI_KEY_B, false)) cui__mde_toggle(E, CUI__MD_STRONG, "**");
    if (cui__mde_shortcut(E, CUI_KEY_I, false)) cui__mde_toggle(E, CUI__MD_EM, "*");
    if (cui__mde_shortcut(E, CUI_KEY_X, true)) cui__mde_toggle(E, CUI__MD_STRIKE, "~~");
    if (cui__mde_shortcut(E, CUI_KEY_E, false)) cui__mde_toggle(E, CUI__MD_CODE, "`");
    if (cui__mde_shortcut(E, CUI_KEY_K, false)) cui__mde_link(E);
    if (cui__mde_shortcut(E, CUI_KEY_SLASH, E->shift && (E->mods & CUI_MOD_SUPER))) cui__mde_comment(E);   /* on many keyboards / is Shift+7, and macOS reports it as such */
    cui__mde_delete_keys(E);
    int enters = ui->kpressed[CUI_KEY_ENTER];
    if (cui__mde_shortcut(E, CUI_KEY_ENTER, E->shift)) while (enters-- > 0) cui__mde_open_line(E, E->shift);
    for (; enters > 0 && !E->prim; enters--) {
        if (E->shift) cui__mde_replace(E, CUI_MIN(e->cursor, e->anchor), CUI_MAX(e->cursor, e->anchor), "\n", 1, 3);
        else cui__mde_newline(E);
    }
    int use = cui__mde_tab_use(E);
    if (use && !E->st->tab_free && cui_key_pressed(ui, CUI_KEY_TAB) && !(E->mods & CUI_MOD_CTRL)) {
        if (use == 2 && !E->shift && e->cursor == e->anchor) cui__mde_replace(E, e->cursor, e->cursor, "    ", 4, 3);
        else cui__mde_indent(E, use, E->shift);
    }
    if (ui->text_in_len > 0 && !(E->prim && !(E->mods & CUI_MOD_ALT))) {
        int s0 = CUI_MIN(e->cursor, e->anchor), s1 = CUI_MAX(e->cursor, e->anchor);
        cui__mde_replace(E, s0, s1, ui->text_in, ui->text_in_len, s1 > s0 ? 3 : 1);
    }
}

/* The keyboard while the editor has focus. */
static void cui__mde_keys(cui__mde *E) {
    cui__mde_state *st = E->st;
    cui_edit_state *e = &st->ed;
    cui_ctx *ui = E->ui;
    ui->edit = e;   /* cui_wants_keyboard, caret blink wakeups */
#if defined(__APPLE__)
    E->word_mod = (E->mods & CUI_MOD_ALT) != 0; E->line_mod = (E->mods & CUI_MOD_SUPER) != 0;
#else
    E->word_mod = (E->mods & CUI_MOD_CTRL) != 0;
#endif
    int cursor = e->cursor, anchor = e->anchor;
    for (int k = CUI_KEY_NONE + 1; k < CUI_KEY_COUNT; k++)
        if (ui->kpressed[k] && k != CUI_KEY_TAB && k != CUI_KEY_ESCAPE) st->tab_free = false;
    if (ui->text_in_len > 0) st->tab_free = false;
    bool vertical = cui__mde_move_keys(E);
    int s0 = CUI_MIN(e->cursor, e->anchor), s1 = CUI_MAX(e->cursor, e->anchor);
    bool cut = E->prim && !E->shift && cui_key_pressed(ui, CUI_KEY_X);
    if (s1 > s0 && (cut || (E->prim && cui_key_pressed(ui, CUI_KEY_C)))) {
        if (ui->platform.set_clipboard) ui->platform.set_clipboard(ui->platform.user, cui__frame_strdup(ui, E->buf + s0, s1 - s0));
        if (cut && !E->o->read_only) cui__mde_replace(E, s0, s1, "", 0, 3);
    }
    if (!E->o->read_only) { cui__mde_edit_keys(E); cui__mde_keep_spaces(E); }
    if (cui_key_pressed(ui, CUI_KEY_ESCAPE)) {
        if (e->cursor != e->anchor) e->anchor = e->cursor;
        else st->tab_free = true;   /* the next Tab leaves the editor */
    }
    if (e->cursor != cursor || e->anchor != anchor || E->changed) {
        ui->caret_time = ui->time;
        if (!vertical) st->pref_x = -1;
    }
    if (!E->o->read_only && !st->tab_free && cui__mde_tab_use(E)) ui->tab_owner = E->id;
}

/* ------------------------------------------------------------------------ */
/* Painting                                                                 */
/* ------------------------------------------------------------------------ */

typedef struct {
    const cui__mde_layout *L;   /* kept until the next frame, with its own copy of the text */
    cui_id sid;
    double sy, max_sy, view_h;
    int s0, s1, caret_line, caret_down;
    float caret_x, bar_t;
    bool focused, bar_big;
    double caret_phase;
    const char *placeholder;
    cui_color fg, quiet, mark, link, code_bg, code_band, rail, rule, sel, caret, bar;
    cui_color tokens[CUI__TK_COUNT], alerts[5];   /* by m.alert - 1 */
} cui__mde_paint;

/* Draws [a, b) of one style and color from *x, on the baseline. */
static void cui__mde_run(cui_ctx *ui, const cui__mde_paint *p, const cui__mde_line *l, int a, int b, float x0, float *x, float base, cui_color color) {
    const cui__mde_layout *L = p->L;
    const char *s = L->text;
    const uint8_t *style = L->style;
    float line_size = cui__mde_line_size(ui, L->size, l);
    while (a < b) {
        int j = cui__mde_piece(L, a, b);
        float w = cui__mde_piece_w(ui, L, l, line_size, a, j, *x), size;
        if (s[a] != '\t' && s[a] != '\r' && !(l->grid && (style[a] & CUI__MDE_PIPE))) {
            cui_font font = cui__mde_font(l, line_size, style[a], L->html[a], &size);
            int v0 = ui->dl.vtx_count;
            cui__draw_text_line(ui, font, size, x0 + *x, base - cui__font_ascent(ui, font, size), color, s + a, j - a, font == CUI_FONT_MONO);
            if ((style[a] & CUI__MD_EM) && !(style[a] & CUI__MD_MARK)) cui__shear_text(ui, v0, base);
            if ((style[a] & CUI__MD_LINK) && !(style[a] & CUI__MD_MARK))
                cui_draw_rect(ui, (cui_rect){ x0 + *x, base + CUI_MAX(1.5f, size * 0.14f), w, CUI_MAX(1.0f, line_size / 13.0f) }, CUI_CORNERS(0), cui_alpha(color, 0.35f));
            if (style[a] & CUI__MD_STRIKE)
                cui_draw_rect(ui, (cui_rect){ x0 + *x, base - line_size * 0.3f, w, CUI_MAX(1.0f, line_size / 13.0f) }, CUI_CORNERS(0), color);
        }
        *x += w;
        a = j;
    }
}

/* A row of code, in the colors of its language. */
static void cui__mde_code_row(cui_ctx *ui, const cui__mde_paint *p, const cui__mde_line *l, int a, int b, float x0, float base) {
    const cui__mde_layout *L = p->L;
    char lang[24] = "";
    if (l->fence >= 0) cui__mde_lang(L, l->fence, lang);
    cui__tok toks[256];
    int nt = 0, state = l->lex, from = l->start + l->m.content;
    if (*lang) nt = cui__tokenize_lang(lang, L->text + from, l->end - from, &state, toks, CUI_COUNTOF(toks));
    float x = 0;
    int at = a;
    if (at < from) { int e = CUI_MIN(from, b); cui__mde_run(ui, p, l, at, e, x0, &x, base, p->mark); at = e; }
    for (int t = 0; t < nt; t++) {
        int ta = CUI_MAX(at, from + toks[t].start), tb = CUI_MIN(b, from + toks[t].start + toks[t].len);
        if (ta >= tb) continue;
        cui__mde_run(ui, p, l, at, ta, x0, &x, base, p->fg);
        cui__mde_run(ui, p, l, ta, tb, x0, &x, base, p->tokens[toks[t].kind]);
        at = tb;
    }
    cui__mde_run(ui, p, l, at, b, x0, &x, base, p->fg);
}

/* A row of text: code on its tint, links in their color, marks quiet, HTML in the colors of code. */
static void cui__mde_text_row(cui_ctx *ui, const cui__mde_paint *p, const cui__mde_line *l, int a, int b, float x0, float base) {
    const cui__mde_layout *L = p->L;
    float x = 0, line_size = cui__mde_line_size(ui, L->size, l);
    cui_color text = l->m.kind == CUI__MDL_ALERT ? p->alerts[l->m.alert - 1] : (l->m.quote && !l->m.alert) || (l->m.task && l->m.checked) || (l->m.kind == CUI__MDL_HEADING && l->m.level >= 6) ? p->quiet : p->fg;
    for (int i = a; i < b;) {
        uint8_t st = L->style[i];
        int j = i;
        if (st & CUI__MD_CODE) {
            while (j < b && (L->style[j] & CUI__MD_CODE)) j++;
            float w = cui__mde_advance(ui, L, l, line_size, i, j, x) - x, h = line_size * 1.4f;
            cui_draw_rect(ui, (cui_rect){ x0 + x - 1, base - line_size * 1.07f, w + 2, h }, CUI_CORNERS(4), p->code_bg);
        } else while (j < b && L->style[j] == st) j++;
        for (int k = i; k < j;) {
            int e = k;
            while (e < j && L->style[e] == L->style[k] && L->html[e] == L->html[k]) e++;
            uint8_t s = L->style[k];
            cui__mde_run(ui, p, l, k, e, x0, &x, base, L->html[k] && L->html[k] != CUI__MD_IN_HTML ? p->tokens[L->html[k] & ~CUI__MD_IN_TAG] : (s & CUI__MD_MARK) ? p->mark : (s & CUI__MD_LINK) ? p->link : text);
            k = e;
        }
        i = j;
    }
}

/* The lines of a table around one of its rows, the header on a tint. The one under the header goes on between the dashes. */
static void cui__mde_table_ground(cui_ctx *ui, const cui__mde_paint *p, const cui__mde_line *l, cui_rect r) {
    const cui__mde_layout *L = p->L;
    float a = r.x + l->left, b = r.x + l->right;
    r.y -= l->pad; r.h += l->pad + l->below;
    if (l->table == CUI__MDE_HEAD) {
        cui_draw_rect(ui, (cui_rect){ a, r.y, b - a, r.h }, CUI_CORNERS(0), p->code_band);
        cui_draw_rect(ui, (cui_rect){ a, r.y, b - a, 1 }, CUI_CORNERS(0), p->rule);
    } else if (l->table == CUI__MDE_CELLS) cui_draw_rect(ui, (cui_rect){ a, r.y + r.h - 1, b - a, 1 }, CUI_CORNERS(0), p->rule);
    float x = a, y = roundf(r.y + r.h * 0.5f);
    for (int k = 0; k < l->nrows; k++) {
        const cui__mde_row *row = &L->rows[l->row0 + k];
        int from = l->start + row->a, to = l->start + row->b;
        bool pipe = to > from && cui__mde_pipe(L->style[to - 1]);
        if (pipe) cui_draw_rect(ui, (cui_rect){ r.x + row->right, r.y, 1, r.h }, CUI_CORNERS(0), p->rule);
        if (l->table != CUI__MDE_DASHES || row->right <= row->left) continue;
        while (from < to && (L->style[from] & CUI__MDE_PIPE)) from++;
        while (to > from && (L->style[to - 1] & CUI__MDE_PIPE)) to--;
        float end = r.x + cui__mde_x(ui, L, l, k, from) - 3;
        if (end > x) cui_draw_rect(ui, (cui_rect){ x, y, end - x, 1 }, CUI_CORNERS(0), p->rule);
        x = r.x + cui__mde_x(ui, L, l, k, to) + 3;
    }
    if (l->table == CUI__MDE_DASHES && b > x) cui_draw_rect(ui, (cui_rect){ x, y, b - x, 1 }, CUI_CORNERS(0), p->rule);
}

/* What lies behind a line's text: the band of a code block, the rail of a quote, a rule. */
static void cui__mde_line_ground(cui_ctx *ui, const cui__mde_paint *p, int k, cui_rect r) {
    const cui__mde_line *l = &p->L->lines[k];
    float above = l->grid ? l->pad : 0;
    if (l->m.quote) cui_draw_rect(ui, (cui_rect){ r.x - 9, r.y - above, 3, r.h + above + l->below }, CUI_CORNERS(0), l->m.alert ? p->alerts[l->m.alert - 1] : p->rail);
    if (cui__mde_code(l)) {
        bool first = k == 0 || !cui__mde_code(l - 1) || (l->m.kind == CUI__MDL_FENCE && !l->m.closes);
        bool last = k == p->L->nlines - 1 || !cui__mde_code(l + 1) || (l[1].m.kind == CUI__MDL_FENCE && !l[1].m.closes);
        cui_corners c = { first ? 5.0f : 0, first ? 5.0f : 0, last ? 5.0f : 0, last ? 5.0f : 0 };
        float in = l->m.quote ? 0 : 6;
        cui_draw_rect(ui, (cui_rect){ r.x - in, r.y, r.w + in + 6, r.h }, c, p->code_band);
    }
    if (l->grid) cui__mde_table_ground(ui, p, l, r);
    if (l->m.kind == CUI__MDL_RULE) {
        float a = p->L->rows[l->row0].x - 8, b = cui__mde_x(ui, p->L, l, 0, l->end) + 8, y = roundf(r.y + r.h * 0.5f);
        if (a > 0) cui_draw_rect(ui, (cui_rect){ r.x, y, a, 1 }, CUI_CORNERS(0), p->rule);
        if (b < r.w) cui_draw_rect(ui, (cui_rect){ r.x + b, y, r.w - b, 1 }, CUI_CORNERS(0), p->rule);
    }
}

/* The selected part of a row. */
static void cui__mde_row_selection(cui_ctx *ui, const cui__mde_paint *p, const cui__mde_line *l, int row, float x0, float y) {
    const cui__mde_row *r = &p->L->rows[l->row0 + row];
    int a = l->start + r->a, b = l->start + r->b;
    bool last = row == l->nrows - 1;
    if (p->s1 <= p->s0 || p->s1 < a || p->s0 > b || (p->s1 == a && !(last && a == b)) || (p->s0 == b && !last)) return;
    if (p->s1 == a && p->s0 == a) return;
    float xa = cui__mde_x(ui, p->L, l, row, CUI_MAX(a, p->s0)), xb = cui__mde_x(ui, p->L, l, row, CUI_MIN(b, p->s1));
    float h = l->lh;
    if (r->right > r->left) {   /* what is selected on both sides of a line of the table is so up to it */
        if (p->s0 < a) xa = r->left;
        if (p->s1 > b || (p->s1 == b && !last && !cui__mde_row_wraps(p->L, l, row))) xb = r->right;
        if (r->down == 0) { y -= l->pad; h += l->pad; }
        if (!cui__mde_row_wraps(p->L, l, row)) h += l->below + (xb == r->right ? l->lh * (float)(l->tall - 1 - r->down) : 0);
    } else {
        if (last && p->s1 > b) xb += 5;   /* the newline is selected too */
        if (l->grid) { if (row && p->s0 < a) xa = l->right; y -= l->pad; h += l->pad + l->below; }
    }
    if (xb > xa) cui_draw_rect(ui, (cui_rect){ x0 + xa, y, xb - xa, h }, CUI_CORNERS(l->grid ? 0 : 2), p->sel);
}

static void cui__mde_paint_text(cui_ctx *ui, cui_node *n, void *data) {
    const cui__mde_paint *p = data;
    const cui__mde_layout *L = p->L;
    cui_rect r = n->rect;
    uint32_t wheel = p->sy > 0.5 ? CUI_HIT_WHEEL_UP : 0;   /* at an end the wheel goes on to what is around */
    if (p->max_sy - p->sy > 0.5) wheel |= CUI_HIT_WHEEL_DOWN;
    if (wheel) {
        cui_rect clip = ui->dl.clip_stack[ui->dl.clip_depth - 1];
        float s = ui->scale;
        cui__paint_add_hit(ui, p->sid, cui__rect_intersect(cui__xform_rect(ui, r), (cui_rect){ clip.x / s, clip.y / s, clip.w / s, clip.h / s }), wheel);
    }
    if (fabsf(CUI_MAX(20.0f, r.w - 2 * CUI__MDE_PAD_X) - L->width) > 0.5f) cui_request_redraw(ui);   /* wrapped for another width */
    bool unshaped = ui->text_unshaped;
    float x0 = r.x + CUI__MDE_PAD_X, y0 = r.y + CUI__MDE_PAD_Y - (float)p->sy, W = r.w - 2 * CUI__MDE_PAD_X;
    cui_push_clip(ui, r);
    if (L->len == 0 && p->placeholder) {   /* shaped like any label: no caret goes in it */
        float fh = cui__font_line_height(ui, CUI_FONT_BODY, L->size);
        cui__draw_text_ellipsis(ui, CUI_FONT_BODY, L->size, x0, y0 + (L->lines[0].lh - fh) * 0.5f, W, p->mark, p->placeholder, (int)strlen(p->placeholder), false);
    }
    ui->text_unshaped = true;   /* caret positions follow the glyphs one by one */
    for (int k = cui__mde_line_at_y(L, p->sy - CUI__MDE_PAD_Y); k < L->nlines; k++) {
        const cui__mde_line *l = &L->lines[k];
        float y = y0 + (float)l->y + l->pad, size;
        if (y - l->pad > r.y + r.h) break;
        cui_font font = cui__mde_font(l, cui__mde_line_size(ui, L->size, l), 0, false, &size);
        float fh = cui__font_line_height(ui, font, size), asc = cui__font_ascent(ui, font, size);
        cui__mde_line_ground(ui, p, k, (cui_rect){ x0, y, W, l->lh * (float)l->tall });
        int from = CUI_MAX(0, (int)floorf((r.y - y) / l->lh));   /* a paragraph may be many rows taller than the view */
        for (int row = l->grid ? 0 : CUI_MIN(from, l->nrows); row < l->nrows; row++) {
            const cui__mde_row *at = &L->rows[l->row0 + row];
            float ry = y + (float)at->down * l->lh, rx = x0 + at->x, base = ry + (l->lh - fh) * 0.5f + asc;
            if (ry > r.y + r.h && !l->grid) break;
            int a = l->start + at->a, b = l->start + at->b;
            cui__mde_row_selection(ui, p, l, row, x0, ry);
            if (ry > r.y + r.h || at->down < from) continue;
            bool clip = l->grid && l->table == CUI__MDE_DASHES && at->right > at->left;
            if (clip) cui_push_clip(ui, (cui_rect){ x0 + at->left, ry, at->right - at->left, l->lh });
            if (l->m.kind == CUI__MDL_CODE) cui__mde_code_row(ui, p, l, a, b, rx, base);
            else cui__mde_text_row(ui, p, l, a, b, rx, base);
            if (clip) cui_pop_clip(ui);
        }
        if (p->focused && k == p->caret_line) {
            float blink = 0.5f + 0.5f * cosf((float)p->caret_phase * 2.0f * CUI_PI / 1.06f);
            float cx = CUI_MIN(x0 + p->caret_x, r.x + r.w - 3);   /* spaces at a break may reach past the edge */
            if (blink > 0.35f || p->caret_phase < 0.5)
                cui_draw_rect(ui, (cui_rect){ roundf(cx * ui->scale) / ui->scale - 0.75f, y + (float)p->caret_down * l->lh + (l->lh - fh) * 0.5f, 1.5f, fh },
                              CUI_CORNERS(0.75f), p->caret);
        }
    }
    if (p->bar_t > 0.01f && p->max_sy > 0) {
        float at, len, w = p->bar_big ? 8 : 6;
        cui__ed_thumb(r.h - 6, p->view_h, p->max_sy, p->sy, &at, &len);
        cui_draw_rect(ui, (cui_rect){ r.x + r.w - w - 3, r.y + 3 + at, w, len }, CUI_CORNERS(w * 0.5f), cui_alpha(p->bar, (p->bar_big ? 0.38f : 0.26f) * p->bar_t));
    }
    cui_pop_clip(ui);
    ui->text_unshaped = unshaped;
}

/* ------------------------------------------------------------------------ */
/* The editor                                                               */
/* ------------------------------------------------------------------------ */

static void cui__mde_colors(cui_ctx *ui, cui__mde_paint *p) {
    bool neutral = ui->accent == CUI_ACCENT_NEUTRAL, dark = ui->mode == CUI_THEME_DARK;
    p->fg = CUI_C(ui, FOREGROUND);
    p->quiet = CUI_C(ui, TEXT_SECONDARY);
    p->mark = CUI_C(ui, TEXT_MUTED);
    p->link = neutral ? p->fg : CUI_C(ui, ACCENT_STRONG);
    p->code_bg = CUI_C(ui, ACTIVE);
    p->code_band = dark ? cui_alpha(p->fg, 0.05f) : CUI_C(ui, SURFACE_MUTED);
    p->rail = cui_mix(CUI_C(ui, BORDER), CUI_C(ui, BORDER_STRONG), 0.45f);
    p->rule = CUI_C(ui, BORDER);
    p->sel = neutral ? cui_alpha(cui_oklch(0.6f, 0.13f, 250, 1), 0.28f) : cui_alpha(CUI_C(ui, ACCENT), 0.26f);
    if (!p->focused) p->sel = cui_alpha(p->fg, dark ? 0.12f : 0.08f);   /* resting: a quiet selection */
    p->caret = p->bar = cui__emphasis(ui);
    cui__syntax_colors(ui, p->tokens);
    for (int k = 0; k < CUI_COUNTOF(p->alerts); k++) p->alerts[k] = cui__md_alert_color(ui, k + 1);
}

/* Follows the caret after a key, keeps the scroll in range and finds where the caret is drawn. */
static void cui__mde_place_caret(cui__mde *E, cui__mde_paint *p) {
    cui__mde_state *st = E->st;
    const cui__mde_layout *L = E->L;
    cui__mde_limits(E);
    p->caret_line = cui__mde_line_of(L, st->ed.cursor);
    const cui__mde_line *l = &L->lines[p->caret_line];
    int row = cui__mde_row_of(L, l, st->ed.cursor, st->eol);
    p->caret_down = L->rows[l->row0 + row].down;
    p->caret_x = cui__mde_x(E->ui, L, l, row, st->ed.cursor);
    if (E->reveal) {
        double top = l->y + (p->caret_down ? l->pad + (double)p->caret_down * l->lh : 0), bottom = l->y + l->pad + (double)(p->caret_down + 1) * l->lh;
        if (bottom > st->sy + E->view_h) st->sy = bottom - E->view_h;
        if (top < st->sy) st->sy = top;
    }
    st->sy = CUI_MAX(0.0, CUI_MIN(E->max_sy, st->sy));
}

/* ---- toolbar ---- */

/* The styles that all of the selection has, or the text at the caret. */
static uint8_t cui__mde_styles_on(const cui__mde *E) {
    const cui_edit_state *e = &E->st->ed;
    const uint8_t *style = E->L->style;
    int a = CUI_MIN(e->cursor, e->anchor), b = CUI_MAX(e->cursor, e->anchor);
    uint8_t all = CUI__MD_STRONG | CUI__MD_EM | CUI__MD_STRIKE | CUI__MD_CODE | CUI__MD_LINK, on = all;
    if (a == b) {
        uint8_t left = a > 0 && !(style[a - 1] & CUI__MD_MARK) ? style[a - 1] : 0, right = a < E->len && !(style[a] & CUI__MD_MARK) ? style[a] : 0;
        return (left | right) & all;
    }
    bool any = false;
    for (int i = a; i < b && on; i++) if (!cui__mde_gap(E, i)) { on &= style[i]; any = true; }
    return any ? on : 0;
}

static bool cui__mde_tool(cui__mde *E, const char *icon, const char *name, cui_key_combo keys, bool on, bool off) {
    cui_tool_opts o;
    memset(&o, 0, sizeof o);
    o.tooltip = name;
    if (keys.key) o.shortcut = cui_shortcut_label(E->ui, keys);
    o.toggle = &on;
    o.disabled = off;
    cui_push_id(E->ui, name);
    bool hit = cui_toolbar_button_ex(E->ui, icon, &o);
    cui_pop_id(E->ui);
    if (hit) { E->ui->focus = E->id; E->ui->caret_time = E->ui->time; }
    return hit;
}

/* Plain text and the levels of headings, under the first button. */
static void cui__mde_heading_menu(cui__mde *E, cui_id menu, cui_id anchor, int level) {
    static const char *const names[] = { "Text", "Heading 1", "Heading 2", "Heading 3", "Heading 4" };
    cui_ctx *ui = E->ui;
    if (E->o->read_only) cui__popup_set(ui, menu, false);
    if (!cui__popup_begin(ui, menu, anchor, CUI_PLACE_BOTTOM_START, 152, 5, 0, true)) return;
    for (int k = 0; k < CUI_COUNTOF(names); k++) {
        cui_menu_item_opts o;
        memset(&o, 0, sizeof o);
        o.checked = k == level;
        o.font = k ? CUI_FONT_MEDIUM : CUI_FONT_BODY;
        if (cui_menu_item_ex(ui, names[k], &o) && !E->o->read_only) { cui__mde_heading(E, k); ui->focus = E->id; }
    }
    cui__popup_end(ui);
}

static void cui__mde_toolbar(cui__mde *E) {
    cui_ctx *ui = E->ui;
    const cui_edit_state *e = &E->st->ed;
    const int P = CUI_MOD_PRIMARY;
    const cui_key_combo none = { 0, CUI_KEY_NONE };
    const cui__mde_line *l = &E->L->lines[cui__mde_line_of(E->L, e->cursor)];
    const cui__md_source_line m = l->m;   /* the line may go when a button edits the text */
    bool ro = E->o->read_only, off = ro || (e->cursor == e->anchor && (cui__mde_code(l) || l->m.kind == CUI__MDL_COMMENT));
    uint8_t on = cui__mde_styles_on(E);
    cui__md_link_source link;
    bool in_link = (on & CUI__MD_LINK) && cui__mde_link_around(E, &link);
    bool no_link = (on & CUI__MD_LINK) && !in_link && (link.image || link.to == link.from);   /* inside of an image, or a bare address */
    bool unshaped = ui->text_unshaped;
    ui->text_unshaped = E->unshaped;
    cui_push_id(ui, E->id_str);
    cui_id bar = cui_make_id(ui, "tools"), menu = bar ^ 0x3DED4EADu, anchor = bar;
    cui_toolbar_begin(ui, "tools", NULL);
    int nodes = ui->node_count;
    cui_popup *pop = cui__popup_get(ui, menu, false);
    bool open = pop && pop->open;
    cui_id focus = ui->focus;
    if (cui__mde_tool(E, CUI_ICON_TYPE, "Text style", none, open, off)) { cui__popup_set(ui, menu, !open); ui->focus = focus; }   /* the menu takes it */
    if (ui->node_count > nodes) { anchor = ui->last_id; cui_flyout_mark(ui); }
    cui_toolbar_separator(ui);
    if (cui__mde_tool(E, CUI_ICON_BOLD, "Bold", (cui_key_combo){ P, CUI_KEY_B }, (on & CUI__MD_STRONG) != 0, off)) cui__mde_toggle(E, CUI__MD_STRONG, "**");
    if (cui__mde_tool(E, CUI_ICON_ITALIC, "Italic", (cui_key_combo){ P, CUI_KEY_I }, (on & CUI__MD_EM) != 0, off)) cui__mde_toggle(E, CUI__MD_EM, "*");
    if (cui__mde_tool(E, CUI_ICON_STRIKETHROUGH, "Strikethrough", (cui_key_combo){ P | CUI_MOD_SHIFT, CUI_KEY_X }, (on & CUI__MD_STRIKE) != 0, off)) cui__mde_toggle(E, CUI__MD_STRIKE, "~~");
    if (cui__mde_tool(E, CUI_ICON_CODE, "Code", (cui_key_combo){ P, CUI_KEY_E }, (on & CUI__MD_CODE) != 0, off)) cui__mde_toggle(E, CUI__MD_CODE, "`");
    if (cui__mde_tool(E, CUI_ICON_LINK, "Link", (cui_key_combo){ P, CUI_KEY_K }, in_link, off || no_link)) cui__mde_link(E);
    cui_toolbar_separator(ui);
    if (cui__mde_tool(E, CUI_ICON_LIST, "Bulleted list", none, cui__mde_is_item(&m, CUI__MDE_BULLETS), off)) cui__mde_list(E, CUI__MDE_BULLETS);
    if (cui__mde_tool(E, CUI_ICON_LIST_ORDERED, "Numbered list", none, cui__mde_is_item(&m, CUI__MDE_NUMBERS), off)) cui__mde_list(E, CUI__MDE_NUMBERS);
    if (cui__mde_tool(E, CUI_ICON_LIST_TODO, "Task list", none, cui__mde_is_item(&m, CUI__MDE_TASKS), off)) cui__mde_list(E, CUI__MDE_TASKS);
    if (cui__mde_tool(E, CUI_ICON_TEXT_QUOTE, "Quote", none, m.quote > 0, off)) cui__mde_quote(E);
    cui_toolbar_separator(ui);
    if (cui__mde_tool(E, CUI_ICON_UNDO_2, "Undo", (cui_key_combo){ P, CUI_KEY_Z }, false, ro || !cui__mde_can_undo(E, false))) cui__mde_undo(E, false);
    if (cui__mde_tool(E, CUI_ICON_REDO_2, "Redo", (cui_key_combo){ P | CUI_MOD_SHIFT, CUI_KEY_Z }, false, ro || !cui__mde_can_undo(E, true))) cui__mde_undo(E, true);
    cui_toolbar_end(ui);
    cui__mde_heading_menu(E, menu, anchor, m.kind == CUI__MDL_HEADING ? m.level : m.kind == CUI__MDL_TEXT ? 0 : -1);
    cui_pop_id(ui);
    ui->text_unshaped = unshaped;
}

/* Returns the node of the text, which is laid out from left to right; the toolbar is not. */
static int cui__mde_build(cui__mde *E) {
    cui__mde_state *st = E->st;
    cui_ctx *ui = E->ui;
    const cui_markdown_editor_opts *o = E->o;
    int box = cui__node_new(ui, o->toolbar ? 0 : E->id), outer = box;   /* the frame: around the toolbar and the editor, or the editor itself */
    cui_node *on = &ui->nodes[box];
    on->w = o->width.kind ? o->width : CUI_FILL;
    on->h = o->height < 0 ? CUI_FILL : CUI_PX(o->height > 0 ? o->height : 320);
    on->min_h = 80;
    on->radius = CUI_CORNERS(ui->theme.radius_control);
    on->bg = CUI_C(ui, SURFACE);
    on->border = 1;
    on->flags |= CUI_NF_CLIP;
    if (o->toolbar) {
        cui__open(ui, box);
        cui__mde_toolbar(E);
        cui__mde_keep_spaces(E);
        outer = cui__node_new(ui, E->id);
        ui->nodes[outer].w = ui->nodes[outer].h = CUI_FILL;
        ui->nodes[outer].flags |= CUI_NF_CLIP;
        on = &ui->nodes[box];   /* the nodes may have moved */
    }
    bool focused = ui->focus == E->id;
    cui__tween(ui, &st->focus_t, focused ? 1.0f : 0.0f, CUI__T_FOCUS);
    on->border_color = cui_mix(CUI_C(ui, BORDER), cui__edge_on(ui), st->focus_t * 0.7f);
    cui__mark_interactive(ui, outer, CUI_IF_FOCUSABLE | CUI_IF_DRAG);
    cui__say(ui, outer, CUI_ROLE_TEXT_FIELD, CUI_STATE_MULTILINE | (o->read_only ? CUI_STATE_READ_ONLY : 0), NULL, 0, E->L->text);
    cui__open(ui, outer);

    cui__mde_paint *p = cui__frame_alloc(ui, sizeof *p);
    memset(p, 0, sizeof *p);
    cui__mde_place_caret(E, p);
    p->L = E->L; p->sid = E->sid;
    p->sy = st->sy; p->max_sy = E->max_sy; p->view_h = E->view_h;
    p->s0 = CUI_MIN(st->ed.cursor, st->ed.anchor); p->s1 = CUI_MAX(st->ed.cursor, st->ed.anchor);
    p->focused = focused;
    p->placeholder = o->placeholder;
    p->caret_phase = ui->time - ui->caret_time;
    cui__mde_colors(ui, p);
    /* the scrollbar shows while scrolling, hovered or held */
    bool recent = st->last_activity > 0 && ui->time - st->last_activity < 0.9;
    if (recent) cui__wakeup_after(ui, (float)(0.9 - (ui->time - st->last_activity)) + 0.01f);
    bool show = recent || st->bar_drag || (E->in.hovered && E->max_sy > 0);
    cui__tween(ui, &st->bar_t, show ? 1.0f : 0.0f, show ? 0.12f : 0.3f);
    p->bar_t = st->bar_t;
    p->bar_big = st->bar_drag || (E->over_bar && E->in.hovered);
    int body = cui__leaf(ui, E->body_id, CUI_FILL, CUI_FILL);
    ui->nodes[body].paint = cui__mde_paint_text;
    ui->nodes[body].paint_data = p;

    if (focused) {
        cui__wakeup_after(ui, 0.53f);
        const cui__mde_line *l = &E->L->lines[p->caret_line];
        cui_rect at = { E->br.x + CUI__MDE_PAD_X + p->caret_x, E->br.y + CUI__MDE_PAD_Y + (float)(l->y + l->pad + (double)p->caret_down * l->lh - st->sy), 1, l->lh };
        if (ui->platform.set_text_input_rect) ui->platform.set_text_input_rect(ui->platform.user, at);
        cui__focus_ring(ui, box, ui->focus_visible ? 1.0f : 0.0f);
    }
    cui__close(ui);
    if (o->toolbar) cui__close(ui);
    ui->last_id = E->id;
    ui->last_node = box;
    return outer;
}

cui_markdown_editor_result cui_markdown_editor_ex(cui_ctx *ui, const char *id_str, char *buf, size_t cap, const cui_markdown_editor_opts *o) {
    cui_markdown_editor_opts d;
    memset(&d, 0, sizeof d);
    if (!o) o = &d;
    char empty[1] = "";
    if (!buf || cap == 0) { buf = empty; cap = 1; }
    if (!memchr(buf, 0, cap)) buf[cap - 1] = 0;   /* never read past the capacity */

    cui__mde E;
    memset(&E, 0, sizeof E);
    E.ui = ui; E.o = o; E.id_str = id_str;
    E.id = cui_make_id(ui, id_str);
    E.body_id = E.id ^ 0x3DEDB0D1u; E.sid = E.id ^ 0x3DED5C01u;
    E.buf = buf; E.cap = cap; E.len = (int)strlen(buf);
    cui__mde_state *st = E.st = cui_state(ui, E.id ^ CUI__MDE_SALT, sizeof *st);
    cui__edit_attach(ui, E.id ^ CUI__MDE_SALT, &st->ed);
    E.L = cui_state(ui, E.id ^ CUI__MDE_LAYOUT, sizeof *E.L);
    cui__state_set_dtor(ui, E.id ^ CUI__MDE_LAYOUT, cui__mde_layout_dtor);
    if (!st->init) {
        st->init = true;
        st->pref_x = -1;
        if (o->autofocus) ui->focus = E.id;
    }
    cui_edit_state *e = &st->ed;
    int *places[] = { &e->cursor, &e->anchor, &st->drag_a, &st->drag_b };
    for (int k = 0; k < CUI_COUNTOF(places); k++) *places[k] = cui__mde_snap(&E, *places[k]);

    bool unshaped = E.unshaped = ui->text_unshaped;
    ui->text_unshaped = true;
    E.size = cui__fs(ui, o->size > 0 ? o->size : ui->theme.text_body);
    E.br = cui__prev_rect(ui, E.body_id);
    E.known = cui__has_prev_rect(ui, E.body_id) && E.br.w > 0;
    if (!E.known) {
        ui->animating = true;
        E.br.w = o->width.kind == CUI_SIZE_FIXED ? o->width.value - 2 : 480;
        E.br.h = (o->height > 0 ? o->height : 320) - 2;
    }
    E.width = CUI_MAX(20.0f, E.br.w - 2 * CUI__MDE_PAD_X);
    E.view_h = CUI_MAX(20.0, (double)E.br.h - 2 * CUI__MDE_PAD_Y);
    E.mods = ui->mods;
    E.shift = (E.mods & CUI_MOD_SHIFT) != 0; E.prim = (E.mods & CUI_MOD_PRIMARY) != 0;
    cui__mde_update(&E);
    cui__mde_limits(&E);
    cui__mde_follow_scroll(&E);
    cui__mde_pointer(&E);
    if (ui->focus != E.id) st->tab_free = false;
    else if (E.in.keyboard_focused || !E.in.focused) cui__mde_keys(&E);   /* not while its menu or another popup has the keys */
    int first = cui__mde_build(&E);
    cui__mde_tell_scroll(&E);
    cui__keep_ltr(ui, first);
    ui->text_unshaped = unshaped;

    cui_markdown_editor_result r;
    memset(&r, 0, sizeof r);
    r.changed = E.changed; r.refused = E.refused;
    r.focused = ui->focus == E.id;
    r.cursor = e->cursor; r.anchor = e->anchor;
    r.length = E.len;
    r.clicked_link = E.clicked_link;
    return r;
}
