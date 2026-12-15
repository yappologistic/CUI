/* Draw list: every shape becomes vertices of one format. Rounded rectangles
 * and shadows are signed distance fields evaluated per pixel, so corners
 * stay smooth at any size and DPI. Paths use feathered geometry. */
#include "cui_internal.h"

static CUI__NOINLINE cui_draw_cmd *cui__cmd_of(cui_ctx *ui, bool instanced) {
    cui_draw_list *dl = &ui->dl;
    cui_rect clip = dl->clip_stack[dl->clip_depth - 1];
    dl->inst_open = instanced;
    if (dl->cmd_count > 0) {
        cui_draw_cmd *c = &dl->cmd[dl->cmd_count - 1];
        bool same_kind = instanced ? c->index_count == 0 : c->instance_count == 0;
        if (same_kind && c->texture == dl->cur_tex && memcmp(&c->clip, &clip, sizeof clip) == 0) return c;
        if (c->index_count == 0 && c->instance_count == 0) { c->texture = dl->cur_tex; c->clip = clip; return c; }
    }
    CUI__GROW(ui, dl->cmd, dl->cmd_count, dl->cmd_cap, 1);
    cui_draw_cmd *c = &dl->cmd[dl->cmd_count++];
    c->clip = clip;
    c->texture = dl->cur_tex;
    c->index_offset = (uint32_t)dl->idx_count;
    c->index_count = 0;
    c->instance_offset = (uint32_t)dl->inst_count;
    c->instance_count = 0;
    return c;
}

static cui_draw_cmd *cui__cmd(cui_ctx *ui) { return cui__cmd_of(ui, false); }

void cui__draw_reset(cui_ctx *ui) {
    cui_draw_list *dl = &ui->dl;
    dl->vtx_count = dl->idx_count = dl->cmd_count = dl->inst_count = 0;
    dl->clip_depth = 1;
    dl->clip_overflow = 0;
    dl->inst_open = false;
    cui_rect full = { 0, 0, ui->vw * ui->scale, ui->vh * ui->scale };
    dl->clip_stack[0] = full;
    dl->xform_depth = 1;
    cui_xform id = { 1, 0, 0, 1, 0, 0 };
    dl->xform_stack[0] = id;
    dl->cur_tex = 0;
    dl->shear = 0;
    dl->shear_base = 0;
}

/* Composite transform: p' = p * scale + (tx, ty) (stored in ox/oy), alpha. */
void cui__push_xform(cui_ctx *ui, float s, float ox, float oy, float alpha, float tx, float ty) {
    cui_draw_list *dl = &ui->dl;
    if (dl->xform_depth >= 32) return;
    cui_xform p = dl->xform_stack[dl->xform_depth - 1];
    float sc = ui->scale;
    ox *= sc; oy *= sc; tx *= sc; ty *= sc;
    float bx = ox - ox * s + tx, by = oy - oy * s + ty;
    cui_xform n;
    n.scale = s * p.scale;
    n.ox = bx * p.scale + p.ox;
    n.oy = by * p.scale + p.oy;
    n.alpha = alpha * p.alpha;
    n.tx = n.ty = 0;
    dl->xform_stack[dl->xform_depth++] = n;
}

void cui__pop_xform(cui_ctx *ui) { if (ui->dl.xform_depth > 1) ui->dl.xform_depth--; }

static inline cui_xform cui__xf(cui_ctx *ui) { return ui->dl.xform_stack[ui->dl.xform_depth - 1]; }
static inline bool cui__xf_identity(cui_xform x) { return x.scale == 1 && x.ox == 0 && x.oy == 0 && x.alpha == 1; }

static inline cui_color cui__xa(cui_color c, float a) {
    if (a >= 1) return c;
    c.a = (uint8_t)(c.a * a + 0.5f);
    return c;
}

void cui_push_clip(cui_ctx *ui, cui_rect r) {
    cui_draw_list *dl = &ui->dl;
    cui_xform x = cui__xf(ui);
    float s = ui->scale;
    cui_rect px = { r.x * s * x.scale + x.ox, r.y * s * x.scale + x.oy, r.w * s * x.scale, r.h * s * x.scale };
    /* snap to whole pixels outward */
    float x0 = floorf(px.x), y0 = floorf(px.y), x1 = ceilf(px.x + px.w), y1 = ceilf(px.y + px.h);
    px.x = x0; px.y = y0; px.w = x1 - x0; px.h = y1 - y0;
    cui_rect cur = dl->clip_stack[dl->clip_depth - 1];
    if (dl->clip_depth < CUI_COUNTOF(dl->clip_stack)) dl->clip_stack[dl->clip_depth++] = cui__rect_intersect(cur, px);
    else dl->clip_overflow++;   /* drawing stays inside the parent clip until the matching pop */
    dl->inst_open = false;
}

void cui_pop_clip(cui_ctx *ui) {
    cui_draw_list *dl = &ui->dl;
    if (dl->clip_overflow > 0) dl->clip_overflow--;
    else if (dl->clip_depth > 1) dl->clip_depth--;
    dl->inst_open = false;
}

static inline void cui__set_texture(cui_ctx *ui, cui_texture t) { if (ui->dl.cur_tex != t) { ui->dl.cur_tex = t; ui->dl.inst_open = false; } }

/* Reserve vertices/indices in the current command. */
static cui_vertex *cui__reserve(cui_ctx *ui, int nv, int ni, uint32_t *base) {
    cui_draw_list *dl = &ui->dl;
    cui_draw_cmd *c = cui__cmd(ui);
    CUI__GROW(ui, dl->vtx, dl->vtx_count, dl->vtx_cap, nv);
    CUI__GROW(ui, dl->idx, dl->idx_count, dl->idx_cap, ni);
    *base = (uint32_t)dl->vtx_count;
    cui_vertex *v = &dl->vtx[dl->vtx_count];
    memset(v, 0, sizeof(cui_vertex) * (size_t)nv);
    dl->vtx_count += nv;
    c->index_count += (uint32_t)ni;
    return v;
}

static uint32_t *cui__idx(cui_ctx *ui, int ni) {
    cui_draw_list *dl = &ui->dl;
    uint32_t *p = &dl->idx[dl->idx_count];
    dl->idx_count += ni;
    return p;
}

static bool cui__clip_rejects(cui_ctx *ui, float x0, float y0, float x1, float y1) {
    cui_rect c = ui->dl.clip_stack[ui->dl.clip_depth - 1];
    return x1 < c.x || y1 < c.y || x0 > c.x + c.w || y0 > c.y + c.h || c.w <= 0 || c.h <= 0;
}

/* ---- instances ---- */

typedef char cui__instance_is_40_bytes[sizeof(cui_instance) == 40 ? 1 : -1];

static bool cui__quarter(float v, float lo, float hi, int *out) {
    float q = v * 4.0f;
    q = q < 0 ? q - 0.5f : q + 0.5f;
    if (!(q >= lo && q <= hi)) return false;
    *out = (int)q;
    return true;
}

static int cui__unit16(float v) { return CUI_MIN((int)(CUI_CLAMP(v, 0.0f, 1.0f) * 65536.0f + 0.5f), 65535); }   /* 65536ths: atlas texels exact */
static int cui__quarter_in(float v, int lo, int hi) {
    if (!isfinite(v)) return 0;
    float q = v * 4.0f;
    q = q < 0 ? q - 0.5f : q + 0.5f;
    return q <= (float)lo ? lo : q >= (float)hi ? hi : (int)q;
}

/* Opens a command for records with the clip and texture set now, and makes room for n more. */
static CUI__NOINLINE void cui__instances_room(cui_ctx *ui, int n) {
    cui_draw_list *dl = &ui->dl;
    if (!dl->inst_open) cui__cmd_of(ui, true);
    CUI__GROW(ui, dl->inst, dl->inst_count, dl->inst_cap, n);
}

static inline cui_instance *cui__reserve_instances(cui_ctx *ui, int n) {
    cui_draw_list *dl = &ui->dl;
    if (!dl->inst_open || dl->inst_count + n > dl->inst_cap) cui__instances_room(ui, n);
    cui_instance *in = &dl->inst[dl->inst_count];
    dl->inst_count += n;
    dl->cmd[dl->cmd_count - 1].instance_count += (uint32_t)n;
    return in;
}
static inline cui_instance *cui__reserve_instance(cui_ctx *ui) { return cui__reserve_instances(ui, 1); }

/* The values of one shape as quarter pixels and texture fractions; f: the bounds' rests. */
typedef struct { int x0, y0, x1, y1, u0, v0, u1, v1, r[4], param, f[4]; } cui__packed;

/* A position in 1024ths of a pixel: a record keeps the quarter and, where it has room, the rest. */
static inline int cui__p1024(float e) { return (int)((double)e * 1024.0 + 8388608.5) - 8388608; }
static inline int cui__p65536(float e) { return (int)((double)e * 65536.0 + 536870912.5) - 536870912; }   /* for a 16 bit field */
static inline int cui__p65536_up(float e) { return (int)((double)e * 65536.0 + 536870912.5); }               /* the same, 2^29 higher */
/* A glyph's edge just past a pixel centre stays past it, or the glyph would move a whole pixel. */
static inline int cui__p1024_glyph(float e) { int s = cui__p1024(e); return (s & 1023) == 512 && e * 1024.0f > (float)s ? s + 1 : s; }
#define CUI__QUARTER(s) (((s) + 128) >> 8)
#define CUI__REST(s, q) ((s) - (q) * 256)
static inline cui_color cui__rest_color(const int f[4]) { return (cui_color){ (uint8_t)f[0], (uint8_t)f[1], (uint8_t)f[2], (uint8_t)f[3] }; }

static inline int cui__len16_of(float v) {   /* what cui__len16 reads back */
    if (!(v > 0)) return 0;
    if (v < 511.99f) return (int)(v * 64.0f + 0.5f);
    float q = (v - 512.0f) * 4.0f + 0.5f;
    return q <= 0 ? 32768 : q >= 32767.0f ? 65535 : 32768 + (int)q;
}

/* a shape past a record's range keeps its visible part: edges are clamped, the texture follows */
static void cui__pack(cui__packed *p, float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1,
                      const float r[4], float param) {
    if (x0 > -8191.0f && y0 > -8191.0f && x1 < 8191.0f && y1 < 8191.0f && x0 <= x1 && y0 <= y1 &&
        r[0] >= 0 && r[1] >= 0 && r[2] >= 0 && r[3] >= 0 && param >= 0) {
        int sx0 = cui__p65536(x0), sy0 = cui__p65536(y0), sx1 = cui__p65536(x1), sy1 = cui__p65536(y1);   /* the common case: everything fits */
        p->x0 = (sx0 + 8192) >> 14; p->y0 = (sy0 + 8192) >> 14;
        p->x1 = CUI_MAX((sx1 + 8192) >> 14, p->x0 + 1); p->y1 = CUI_MAX((sy1 + 8192) >> 14, p->y0 + 1);
        p->f[0] = sx0 - p->x0 * 16384; p->f[1] = sy0 - p->y0 * 16384;
        p->f[2] = CUI_MAX(sx1 - p->x1 * 16384, -8192); p->f[3] = CUI_MAX(sy1 - p->y1 * 16384, -8192);
        p->u0 = cui__unit16(u0); p->v0 = cui__unit16(v0); p->u1 = cui__unit16(u1); p->v1 = cui__unit16(v1);
        p->r[0] = cui__len16_of(r[0]);   /* (the corners are most often one radius) */
        p->r[1] = r[1] == r[0] ? p->r[0] : cui__len16_of(r[1]); p->r[2] = r[2] == r[0] ? p->r[0] : cui__len16_of(r[2]); p->r[3] = r[3] == r[0] ? p->r[0] : cui__len16_of(r[3]);
        p->param = cui__len16_of(param);
        return;
    }
    if (!isfinite(x0) || !isfinite(y0) || !isfinite(x1) || !isfinite(y1)) { x0 = y0 = x1 = y1 = 0; }
    float lim = 8191.75f, cx0 = cui__clampf(x0, -lim, lim), cx1 = cui__clampf(x1, -lim, lim), cy0 = cui__clampf(y0, -lim, lim), cy1 = cui__clampf(y1, -lim, lim);
    if ((cx0 != x0 || cx1 != x1) && x1 > x0) { float du = (u1 - u0) / (x1 - x0); u1 = u0 + (cx1 - x0) * du; u0 += (cx0 - x0) * du; }
    if ((cy0 != y0 || cy1 != y1) && y1 > y0) { float dv = (v1 - v0) / (y1 - y0); v1 = v0 + (cy1 - y0) * dv; v0 += (cy0 - y0) * dv; }
    p->x0 = cui__quarter_in(cx0, -32768, 32766); p->y0 = cui__quarter_in(cy0, -32768, 32766);
    p->x1 = CUI_MAX(cui__quarter_in(cx1, -32768, 32767), p->x0 + 1); p->y1 = CUI_MAX(cui__quarter_in(cy1, -32768, 32767), p->y0 + 1);
    p->u0 = cui__unit16(u0); p->v0 = cui__unit16(v0); p->u1 = cui__unit16(u1); p->v1 = cui__unit16(v1);
    for (int i = 0; i < 4; i++) { p->r[i] = cui__len16_of(r[i]); p->f[i] = 0; }
    p->param = cui__len16_of(param);
}

/* The record's shear in 128ths; *dx: how far a quad with this bottom edge moves. 0 if unsheared. */
static int cui__shear_of(cui_ctx *ui, float bottom, float *dx) {
    if (ui->dl.shear == 0) { *dx = 0; return 0; }
    int q = (int)lroundf(ui->dl.shear * 128.0f);
    q = CUI_CLAMP(q, -127, 127);
    *dx = (float)q / 128.0f * (ui->dl.shear_base - bottom);
    return q;
}

static void cui__emit_instance(cui_ctx *ui, const cui__packed *p, int mode, int shear, cui_color top, cui_color bottom, cui_color border) {
    cui_instance *in = cui__reserve_instance(ui);
    *in = (cui_instance){ .x0 = (int16_t)p->x0, .y0 = (int16_t)p->y0, .x1 = (int16_t)p->x1, .y1 = (int16_t)p->y1,
                          .u0 = (uint16_t)p->u0, .v0 = (uint16_t)p->v0, .u1 = (uint16_t)p->u1, .v1 = (uint16_t)p->v1,
                          .r_tl = (uint16_t)p->r[0], .r_tr = (uint16_t)p->r[1], .r_br = (uint16_t)p->r[2], .r_bl = (uint16_t)p->r[3],
                          .param = (uint16_t)p->param, .mode = (uint8_t)mode, .shear = (int8_t)shear,
                          .color_top = top, .color_bottom = bottom, .border_color = border };
}

void cui_instance_vertices(const cui_instance *in, cui_vertex v[4]) {
    memset(v, 0, sizeof(cui_vertex) * 4);
    float x0 = in->x0 * 0.25f, y0 = in->y0 * 0.25f, x1 = in->x1 * 0.25f, y1 = in->y1 * 0.25f;
    if (in->mode == CUI_SHADE_LINE) {
        const float fine = 0.25f / 256.0f;
        x0 += (int8_t)in->border_color.r * fine; y0 += (int8_t)in->border_color.g * fine;
        x1 += (int8_t)in->border_color.b * fine; y1 += (int8_t)in->border_color.a * fine;
        /* a box along the stroke, each end run on by its own amount, half a pixel out for the soft edge */
        float dx = x1 - x0, dy = y1 - y0, len = sqrtf(dx * dx + dy * dy);
        if (len > 0) { dx /= len; dy /= len; } else { dx = 1; dy = 0; }
        float r0 = cui__len16(in->r_tl), r1 = cui__len16(in->r_tr), e0 = cui__len16(in->r_bl), e1 = cui__len16(in->r_br);
        float hl = (len + e0 + e1) * 0.5f, ht = CUI_MAX(cui__len16(in->param) * 0.5f, 0.5f);
        float mx = (x0 + x1) * 0.5f + dx * (e1 - e0) * 0.5f, my = (y0 + y1) * 0.5f + dy * (e1 - e0) * 0.5f;
        float m0x = (int16_t)in->u0 * (1.0f / 2048.0f), m0y = (int16_t)in->v0 * (1.0f / 2048.0f);
        float m1x = (int16_t)in->u1 * (1.0f / 2048.0f), m1y = (int16_t)in->v1 * (1.0f / 2048.0f);
        for (int i = 0; i < 4; i++) {
            bool end1 = i == 1 || i == 2;
            float lx = (end1 ? 1.0f : -1.0f) * (hl + 0.5f), c = (i >= 2 ? 1.0f : -1.0f) * (ht + 0.5f);
            float px = mx + dx * lx - dy * c, py = my + dy * lx + dx * c;
            if (!end1 && (in->u0 || in->v0)) { px = x0 + m0x * c; py = y0 + m0y * c; }
            if (end1 && (in->u1 || in->v1)) { px = x1 + m1x * c; py = y1 + m1y * c; }
            v[i].x = px; v[i].y = py;
            v[i].lx = (px - mx) * dx + (py - my) * dy; v[i].ly = (px - mx) * -dy + (py - my) * dx;
            v[i].hw = hl; v[i].hh = ht;
            v[i].r_tl = v[i].r_bl = r0; v[i].r_tr = v[i].r_br = r1;
            v[i].mode = (float)CUI_SHADE_RRECT;
            v[i].color = in->color_top;
            v[i].border_color = in->color_top;
        }
        return;
    }
    if (in->mode == CUI_SHADE_ARC) {   /* only its quad: no vertex mode shades an arc */
        float px[4] = { x0, x1, x1, x0 }, py[4] = { y0, y0, y1, y1 };
        for (int i = 0; i < 4; i++) {
            v[i].x = px[i]; v[i].y = py[i];
            v[i].mode = (float)CUI_SHADE_ARC;
            v[i].color = in->color_top;
        }
        return;
    }
    float u0 = in->u0 / 65536.0f, v0 = in->v0 / 65536.0f, u1 = in->u1 / 65536.0f, v1 = in->v1 / 65536.0f;
    cui_color bc = in->border_color;
    if (in->mode == CUI_SHADE_RRECT || in->mode == CUI_SHADE_SHADOW) {   /* no texture: its rectangle holds the edges' fractions */
        const float fine = 0.25f / 16384.0f;
        x0 += (int16_t)in->u0 * fine; y0 += (int16_t)in->v0 * fine; x1 += (int16_t)in->u1 * fine; y1 += (int16_t)in->v1 * fine;
        u0 = v0 = u1 = v1 = 0;
    } else {                                                             /* no border: its color holds them */
        const float fine = 0.25f / 256.0f;
        x0 += (int8_t)bc.r * fine; y0 += (int8_t)bc.g * fine; x1 += (int8_t)bc.b * fine; y1 += (int8_t)bc.a * fine;
        bc = in->color_top;
    }
    float cx = (x0 + x1) * 0.5f, cy = (y0 + y1) * 0.5f, hw = (x1 - x0) * 0.5f, hh = (y1 - y0) * 0.5f;
    float param = cui__len16(in->param);
    float pad = in->mode == CUI_SHADE_SHADOW ? param * 3.0f : (in->mode == CUI_SHADE_RRECT || in->mode == CUI_SHADE_IMAGE) ? 1.0f : 0.0f;
    float px[4] = { x0 - pad, x1 + pad, x1 + pad, x0 - pad }, py[4] = { y0 - pad, y0 - pad, y1 + pad, y1 + pad };
    for (int i = 0; i < 4; i++) {
        v[i].x = px[i] + in->shear / 128.0f * (y1 - py[i]); v[i].y = py[i];
        v[i].lx = px[i] - cx; v[i].ly = py[i] - cy;
        v[i].hw = hw; v[i].hh = hh;
        v[i].u = u0 + (v[i].lx + hw) / (2 * hw) * (u1 - u0);
        v[i].v = v0 + (v[i].ly + hh) / (2 * hh) * (v1 - v0);
        v[i].r_tl = cui__len16(in->r_tl); v[i].r_tr = cui__len16(in->r_tr); v[i].r_br = cui__len16(in->r_br); v[i].r_bl = cui__len16(in->r_bl);
        v[i].border = param;
        v[i].mode = (float)in->mode;
        v[i].color = i < 2 ? in->color_top : in->color_bottom;
        v[i].border_color = bc;
    }
}

/* A quad past the common case below, or an image: packed, then written. */
static CUI__NOINLINE void cui__sdf_quad_packed(cui_ctx *ui, float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1,
                                 const float r[4], float bw, int mode, int shear, cui_color top, cui_color bottom, cui_color bc) {
    cui__packed p;
    cui__pack(&p, x0, y0, x1, y1, u0, v0, u1, v1, r, bw);
    if (mode == CUI_SHADE_IMAGE) {                              /* no border: its color holds the bounds' fractions */
        for (int i = 0; i < 4; i++) p.f[i] = CUI_MIN((p.f[i] + 32) >> 6, 127);
        bc = cui__rest_color(p.f);
    }
    else { p.u0 = p.f[0] & 0xFFFF; p.v0 = p.f[1] & 0xFFFF; p.u1 = p.f[2] & 0xFFFF; p.v1 = p.f[3] & 0xFFFF; }   /* no texture: its rectangle holds them */
    cui__emit_instance(ui, &p, mode, shear, top, bottom, bc);
}

/* Emits one SDF quad in pixel space (before transform). */
static inline void cui__sdf_quad(cui_ctx *ui, float cx, float cy, float hw, float hh, float expand, cui_corners rad, float border,
                          int mode, cui_color top, cui_color bottom, cui_color bc, cui_texture tex, float u0, float v0, float u1, float v1) {
    cui_xform x = cui__xf(ui);
    float s = x.scale;
    float ncx = cx * s + x.ox, ncy = cy * s + x.oy;
    float nhw = hw * s, nhh = hh * s, ne = expand * s;
    if (!isfinite(ncx) || !isfinite(ncy) || !isfinite(nhw) || !isfinite(nhh) || !isfinite(ne)) return;
    if (mode == CUI_SHADE_RRECT || mode == CUI_SHADE_IMAGE) ne = CUI_MAX(ne, 1.0f);
    float lean = 0;
    int shear = 0;
    if (ui->dl.shear != 0) shear = cui__shear_of(ui, ncy + nhh, &lean);
    float x0 = ncx - nhw + lean, y0 = ncy - nhh, x1 = ncx + nhw + lean, y1 = ncy + nhh, bw = border * s;
    float s_top = (float)shear * (1.0f / 128.0f) * (2.0f * nhh);
    float pad_x = ne * (1.0f + fabsf((float)shear) * (1.0f / 128.0f));
    if (cui__clip_rejects(ui, x0 + CUI_MIN(s_top, 0.0f) - pad_x, y0 - ne, x1 + CUI_MAX(s_top, 0.0f) + pad_x, y1 + ne)) return;
    float a = x.alpha, maxr = CUI_MIN(nhw, nhh);
    cui__set_texture(ui, tex);
    float r0 = rad.tl * s, r1 = rad.tr * s, r2 = rad.br * s, r3 = rad.bl * s;
    if (mode != CUI_SHADE_SHADOW) { r0 = CUI_MIN(r0, maxr); r1 = CUI_MIN(r1, maxr); r2 = CUI_MIN(r2, maxr); r3 = CUI_MIN(r3, maxr); }
    if (a < 1) { top = cui__xa(top, a); bottom = cui__xa(bottom, a); if (mode != CUI_SHADE_IMAGE) bc = cui__xa(bc, a); }
    /* the common case goes straight into the record, with the values cui__pack would give it */
    if (mode != CUI_SHADE_IMAGE && x0 <= x1 && y0 <= y1 && fabsf(x0) < 8191.0f && fabsf(x1) < 8191.0f && fabsf(y0) < 8191.0f && fabsf(y1) < 8191.0f &&
        r0 >= 0 && r1 >= 0 && r2 >= 0 && r3 >= 0 && bw >= 0) {
        /* 65536ths, 2^29 up to stay positive: quarter pixels in the high part, the rest in the low 14 */
        int sx0 = cui__p65536_up(x0) + 8192, sy0 = cui__p65536_up(y0) + 8192, sx1 = cui__p65536_up(x1) + 8192, sy1 = cui__p65536_up(y1) + 8192;
        int qx0 = (sx0 >> 14) - 32768, qy0 = (sy0 >> 14) - 32768, qx1 = (sx1 >> 14) - 32768, qy1 = (sy1 >> 14) - 32768;
        int fx1 = (sx1 & 16383) - 8192, fy1 = (sy1 & 16383) - 8192;
        if (qx1 <= qx0) { qx1 = qx0 + 1; fx1 = -8192; }   /* no narrower than a quarter pixel */
        if (qy1 <= qy0) { qy1 = qy0 + 1; fy1 = -8192; }
        int q0 = cui__len16_of(r0);
        cui_instance *in = cui__reserve_instance(ui);
        in->x0 = (int16_t)qx0; in->y0 = (int16_t)qy0; in->x1 = (int16_t)qx1; in->y1 = (int16_t)qy1;
        in->u0 = (uint16_t)((sx0 & 16383) - 8192); in->v0 = (uint16_t)((sy0 & 16383) - 8192); in->u1 = (uint16_t)fx1; in->v1 = (uint16_t)fy1;
        in->r_tl = (uint16_t)q0; in->r_tr = (uint16_t)(r1 == r0 ? q0 : cui__len16_of(r1));
        in->r_br = (uint16_t)(r2 == r0 ? q0 : cui__len16_of(r2)); in->r_bl = (uint16_t)(r3 == r0 ? q0 : cui__len16_of(r3));
        in->param = (uint16_t)(bw > 0 ? cui__len16_of(bw) : 0);
        in->mode = (uint8_t)mode; in->shear = (int8_t)shear;
        in->color_top = top; in->color_bottom = bottom; in->border_color = bc;
        return;
    }
    float r[4] = { r0, r1, r2, r3 };
    cui__sdf_quad_packed(ui, x0, y0, x1, y1, u0, v0, u1, v1, r, bw, mode, shear, top, bottom, bc);
}

static inline cui_corners cui__scale_corners(cui_corners c, float s) { c.tl *= s; c.tr *= s; c.br *= s; c.bl *= s; return c; }

void cui_draw_rect(cui_ctx *ui, cui_rect r, cui_corners rad, cui_color fill) {
    fill = cui_color_of(ui, fill);
    if (fill.a == 0 || r.w <= 0 || r.h <= 0) return;
    float s = ui->scale;
    cui__sdf_quad(ui, (r.x + r.w * 0.5f) * s, (r.y + r.h * 0.5f) * s, r.w * 0.5f * s, r.h * 0.5f * s, 1,
                  cui__scale_corners(rad, s), 0, CUI_SHADE_RRECT, fill, fill, fill, 0, 0, 0, 0, 0);
}

void cui_draw_rect_border(cui_ctx *ui, cui_rect r, cui_corners rad, cui_color fill, cui_color border, float bw) {
    fill = cui_color_of(ui, fill);
    border = cui_color_of(ui, border);
    if (r.w <= 0 || r.h <= 0) return;
    if (bw <= 0 || border.a == 0) { cui_draw_rect(ui, r, rad, fill); return; }
    float s = ui->scale;
    /* hairlines stay at least one device pixel wide */
    float bpx = CUI_MAX(bw * s, 1.0f);
    cui__sdf_quad(ui, (r.x + r.w * 0.5f) * s, (r.y + r.h * 0.5f) * s, r.w * 0.5f * s, r.h * 0.5f * s, 1,
                  cui__scale_corners(rad, s), bpx, CUI_SHADE_RRECT, fill, fill, border, 0, 0, 0, 0, 0);
}

void cui_draw_rect_gradient(cui_ctx *ui, cui_rect r, cui_corners rad, cui_color top, cui_color bottom) {
    top = cui_color_of(ui, top);
    bottom = cui_color_of(ui, bottom);
    if (r.w <= 0 || r.h <= 0) return;
    float s = ui->scale;
    /* vertex colors interpolate over the expanded quad; expansion is 1px so
     * the error is invisible */
    cui__sdf_quad(ui, (r.x + r.w * 0.5f) * s, (r.y + r.h * 0.5f) * s, r.w * 0.5f * s, r.h * 0.5f * s, 1,
                  cui__scale_corners(rad, s), 0, CUI_SHADE_RRECT, top, bottom, top, 0, 0, 0, 0, 0);
}

void cui_draw_shadow(cui_ctx *ui, cui_rect r, cui_corners rad, float blur, float spread, cui_vec2 off, cui_color color) {
    color = cui_color_of(ui, color);
    if (color.a == 0) return;
    float s = ui->scale;
    float sigma = CUI_MAX(blur * 0.5f, 0.5f) * s;
    float hw = (r.w * 0.5f + spread) * s, hh = (r.h * 0.5f + spread) * s;
    if (hw <= 0 || hh <= 0) return;
    cui_corners rr = cui__scale_corners(rad, s);
    rr.tl += spread * s; rr.tr += spread * s; rr.br += spread * s; rr.bl += spread * s;
    float cx = (r.x + r.w * 0.5f + off.x) * s, cy = (r.y + r.h * 0.5f + off.y) * s;
    cui__sdf_quad(ui, cx, cy, hw, hh, sigma * 3.0f, rr, sigma, CUI_SHADE_SHADOW, color, color, color, 0, 0, 0, 0, 0);
}

void cui_draw_circle(cui_ctx *ui, cui_vec2 c, float radius, cui_color color) {
    cui_rect r = { c.x - radius, c.y - radius, radius * 2, radius * 2 };
    cui_draw_rect(ui, r, CUI_CORNERS(radius), color);
}

void cui_draw_image(cui_ctx *ui, cui_texture tex, cui_rect r, cui_rect uv, cui_corners rad, cui_color tint) {
    tint = cui_color_of(ui, tint);
    if (!tint.a && !cui__is_token(tint)) tint = cui__rgba(255, 255, 255, 255);
    if (!tex || r.w <= 0 || r.h <= 0) return;
    float s = ui->scale;
    cui__sdf_quad(ui, (r.x + r.w * 0.5f) * s, (r.y + r.h * 0.5f) * s, r.w * 0.5f * s, r.h * 0.5f * s, 0,
                  cui__scale_corners(rad, s), 0, CUI_SHADE_IMAGE, tint, tint, tint, tex,
                  uv.x, uv.y, uv.x + uv.w, uv.y + uv.h);
}

CUI__NOINLINE void cui__draw_glyph_quad(cui_ctx *ui, float x0, float y0, float x1, float y1,
                          float u0, float v0, float u1, float v1, cui_color c) {
    /* coordinates are already in pixels */
    cui_xform x = cui__xf(ui);
    if (!cui__xf_identity(x)) {
        x0 = x0 * x.scale + x.ox; y0 = y0 * x.scale + x.oy;
        x1 = x1 * x.scale + x.ox; y1 = y1 * x.scale + x.oy;
        c = cui__xa(c, x.alpha);
    }
    if (!isfinite(x0) || !isfinite(y0) || !isfinite(x1) || !isfinite(y1)) return;
    float lean;
    int shear = cui__shear_of(ui, y1, &lean);
    float s_top = (float)shear * (1.0f / 128.0f) * (y1 - y0);
    if (cui__clip_rejects(ui, x0 + lean + CUI_MIN(s_top, 0.0f), y0, x1 + lean + CUI_MAX(s_top, 0.0f), y1)) return;
    cui__set_texture(ui, 0);
    if (x0 + lean > -8191.0f && y0 > -8191.0f && x1 + lean < 8191.0f && y1 < 8191.0f && x1 >= x0 && y1 >= y0) {   /* the common case */
        int sx0 = cui__p1024_glyph(x0 + lean), sy0 = cui__p1024_glyph(y0), sx1 = cui__p1024_glyph(x1 + lean), sy1 = cui__p1024_glyph(y1);
        int qx = CUI__QUARTER(sx0), qy = CUI__QUARTER(sy0), qx1 = CUI_MAX(CUI__QUARTER(sx1), qx + 1), qy1 = CUI_MAX(CUI__QUARTER(sy1), qy + 1);
        int f[4] = { CUI__REST(sx0, qx), CUI__REST(sy0, qy), CUI_MAX(CUI__REST(sx1, qx1), -128), CUI_MAX(CUI__REST(sy1, qy1), -128) };
        cui_instance *in = cui__reserve_instance(ui);
        *in = (cui_instance){ .x0 = (int16_t)qx, .y0 = (int16_t)qy, .x1 = (int16_t)qx1, .y1 = (int16_t)qy1,
                              .u0 = (uint16_t)cui__unit16(u0), .v0 = (uint16_t)cui__unit16(v0), .u1 = (uint16_t)cui__unit16(u1), .v1 = (uint16_t)cui__unit16(v1),
                              .mode = CUI_SHADE_TEXT, .shear = (int8_t)shear, .color_top = c, .color_bottom = c,
                              .border_color = cui__rest_color(f) };
        return;
    }
    static const float square[4] = { 0, 0, 0, 0 };
    cui__packed p;
    cui__pack(&p, x0 + lean, y0, x1 + lean, y1, u0, v0, u1, v1, square, 0);
    /* the size stays exact, so a glyph is not resampled when its origin lands between quarter pixels */
    if (x0 + lean >= -8191.75f && x1 + lean <= 8191.75f && p.x0 < 32767)
        p.x1 = CUI_MIN(p.x0 + cui__quarter_in(x1 - x0, 1, 65535), 32767);
    if (y0 >= -8191.75f && y1 <= 8191.75f && p.y0 < 32767)
        p.y1 = CUI_MIN(p.y0 + cui__quarter_in(y1 - y0, 1, 65535), 32767);
    cui__emit_instance(ui, &p, CUI_SHADE_TEXT, shear, c, c, (cui_color){ 0, 0, 0, 0 });
}

/* A glyph of the atlas at a pixel position: its texture rectangle stays in integers. */
CUI__NOINLINE void cui__draw_glyph(cui_ctx *ui, float x, float y, const cui_glyph *g, cui_color c) {
    if (g->w <= 0 || g->h <= 0 || !isfinite(x) || !isfinite(y)) return;
    int aw = ui->atlas_w, ah = ui->atlas_h, su = ui->atlas_su, sv = ui->atlas_sv;
    float x1 = x + g->w, y1 = y + g->h;
    if (!su || !sv || ui->dl.shear != 0 || !cui__xf_identity(cui__xf(ui)) || !(x > -8191.0f && y > -8191.0f && x1 < 8191.0f && y1 < 8191.0f)) {
        float iw = 1.0f / aw, ih = 1.0f / ah;
        cui__draw_glyph_quad(ui, x, y, x1, y1, g->ax * iw, g->ay * ih, (g->ax + g->w) * iw, (g->ay + g->h) * ih, c);
        return;
    }
    if (cui__clip_rejects(ui, x, y, x1, y1)) return;
    cui__set_texture(ui, 0);
    int sx = cui__p1024_glyph(x), sy = cui__p1024_glyph(y), qx = CUI__QUARTER(sx), qy = CUI__QUARTER(sy);
    uint8_t fx = (uint8_t)CUI__REST(sx, qx), fy = (uint8_t)CUI__REST(sy, qy);
    cui_instance *in = cui__reserve_instance(ui);   /* field by field: a struct built first is copied out slowly */
    in->x0 = (int16_t)qx; in->y0 = (int16_t)qy; in->x1 = (int16_t)CUI_MIN(qx + g->w * 4, 32767); in->y1 = (int16_t)CUI_MIN(qy + g->h * 4, 32767);
    in->u0 = (uint16_t)(g->ax * su); in->v0 = (uint16_t)(g->ay * sv);
    in->u1 = (uint16_t)CUI_MIN((g->ax + g->w) * su, 65535); in->v1 = (uint16_t)CUI_MIN((g->ay + g->h) * sv, 65535);
    in->r_tl = in->r_tr = in->r_br = in->r_bl = 0; in->param = 0;
    in->mode = CUI_SHADE_TEXT; in->shear = 0;
    in->color_top = in->color_bottom = c;
    in->border_color = (cui_color){ fx, fy, fx, fy };
}

/* The same glyph on a whole pixel, as most text is: its record waits on no float conversion. */
void cui__draw_glyph_at(cui_ctx *ui, int x, int y, const cui_glyph *g, cui_color c) {
    if (g->w <= 0 || g->h <= 0) return;
    int su = ui->atlas_su, sv = ui->atlas_sv, x1 = x + g->w, y1 = y + g->h;
    if (!su || !sv || ui->dl.shear != 0 || !cui__xf_identity(cui__xf(ui)) || !(x > -8191 && y > -8191 && x1 < 8191 && y1 < 8191)) {
        cui__draw_glyph(ui, (float)x, (float)y, g, c);
        return;
    }
    if (cui__clip_rejects(ui, (float)x, (float)y, (float)x1, (float)y1)) return;
    cui__set_texture(ui, 0);
    cui_instance *in = cui__reserve_instance(ui);
    in->x0 = (int16_t)(x * 4); in->y0 = (int16_t)(y * 4); in->x1 = (int16_t)(x1 * 4); in->y1 = (int16_t)(y1 * 4);
    in->u0 = (uint16_t)(g->ax * su); in->v0 = (uint16_t)(g->ay * sv);
    in->u1 = (uint16_t)CUI_MIN((g->ax + g->w) * su, 65535); in->v1 = (uint16_t)CUI_MIN((g->ay + g->h) * sv, 65535);
    in->r_tl = in->r_tr = in->r_br = in->r_bl = 0; in->param = 0;
    in->mode = CUI_SHADE_TEXT; in->shear = 0;
    in->color_top = in->color_bottom = c;
    in->border_color = (cui_color){ 0, 0, 0, 0 };
}

/* ---- paths (pixel space after transform) ---- */

static void cui__solid_vertex(cui_vertex *v, float x, float y, cui_color c) {
    v->x = x; v->y = y; v->mode = CUI_SHADE_SOLID; v->color = c;
}

static void cui__polyline_in(cui_ctx *ui, const cui_vec2 *pts, int n, float thick, cui_color col, bool closed);
/* a line reaching past a record's range: each segment cut to it and drawn on its own */
static void cui__polyline_cut(cui_ctx *ui, const cui_vec2 *pts, int n, float thick, cui_color col, bool closed) {
    const float lim = 8191.0f;
    int edges = closed ? n : n - 1, start = 0;
    if (closed) {
        for (int i = 0; i < n; i++)
            if (fabsf(pts[i].x) > lim || fabsf(pts[i].y) > lim) { start = i; break; }
    }
    cui_vec2 *run = cui__frame_alloc(ui, sizeof(cui_vec2) * (size_t)(edges + 2));
    int rn = 0;
    for (int s = 0; s < edges; s++) {
        int i = closed ? (start + s) % n : s;
        cui_vec2 a = pts[i], b = pts[(i + 1) % n];
        double t0 = 0, t1 = 1, d[2] = { (double)b.x - a.x, (double)b.y - a.y }, o[2] = { a.x, a.y };   /* float loses the cut past 1e8 */
        bool keep = true;
        for (int k = 0; k < 2 && keep; k++) {
            if (fabs(d[k]) < 1e-6) { keep = fabs(o[k]) <= lim; continue; }
            double u = (-lim - o[k]) / d[k], v = (lim - o[k]) / d[k];
            t0 = CUI_MAX(t0, CUI_MIN(u, v)); t1 = CUI_MIN(t1, CUI_MAX(u, v));
            keep = t0 < t1;
        }
        if (!keep) {
            if (rn >= 2) cui__polyline_in(ui, run, rn, thick, col, false);
            rn = 0;
            continue;
        }
        cui_vec2 p0 = a, p1 = b;   /* an end inside the range is kept as given */
        if (t0 > 0.0) p0 = (cui_vec2){ (float)(a.x + d[0] * t0), (float)(a.y + d[1] * t0) };
        if (t1 < 1.0) p1 = (cui_vec2){ (float)(a.x + d[0] * t1), (float)(a.y + d[1] * t1) };
        p0.x = cui__clampf(p0.x, -lim, lim); p0.y = cui__clampf(p0.y, -lim, lim);
        p1.x = cui__clampf(p1.x, -lim, lim); p1.y = cui__clampf(p1.y, -lim, lim);
        if (t0 > 0.0 || rn == 0) {
            if (rn >= 2) cui__polyline_in(ui, run, rn, thick, col, false);
            run[0] = p0; run[1] = p1; rn = 2;
        } else {
            run[rn++] = p1;
        }
        if (t1 < 1.0) {
            cui__polyline_in(ui, run, rn, thick, col, false);
            rn = 0;
        }
    }
    if (rn >= 2) cui__polyline_in(ui, run, rn, thick, col, false);
}
/* A line's point in 1024ths of a pixel, the segment leaving it, and its miter in 2048ths. */
typedef struct { int x, y; float dx, dy, len, reach, need; int16_t mx, my, qx, qy; uint8_t fx, fy; } cui__joint;

static void cui__polyline_in(cui_ctx *ui, const cui_vec2 *pts, int n, float thick, cui_color col, bool closed) {
    if (n < 2) return;
    cui__set_texture(ui, 0);
    float aa = 1.0f;
    float hw = thick * 0.5f;
    if (hw < 0.5f) { col.a = (uint8_t)(col.a * (thick > 0 ? thick : 1)); hw = 0.5f; }
    /* one record per segment; neighbours share joint corners exactly, so no pixel is drawn twice */
    cui__joint *j = cui__frame_alloc(ui, sizeof(cui__joint) * (size_t)n);
    int m = 0;
    for (int i = 0; i < n; i++) {   /* repeats dropped */
        int x = cui__p1024(pts[i].x), y = cui__p1024(pts[i].y);
        if (m && x == j[m - 1].x && y == j[m - 1].y) continue;
        int qx = CUI__QUARTER(x), qy = CUI__QUARTER(y);
        j[m].x = x; j[m].y = y; j[m].qx = (int16_t)qx; j[m].qy = (int16_t)qy; j[m].fx = (uint8_t)CUI__REST(x, qx); j[m].fy = (uint8_t)CUI__REST(y, qy);
        m++;
    }
    if (closed && m > 2 && j[0].x == j[m - 1].x && j[0].y == j[m - 1].y) m--;
    if (m < 2) return;
    int sc = closed ? m : m - 1, t = CUI_MAX(cui__len16_of(hw * 2.0f + aa), 1);
    float ht = hw + aa * 0.5f;
    float side = CUI_MAX(cui__len16((uint16_t)t) * 0.5f, 0.5f) + 0.5f;   /* a corner sits half a pixel past the edge */
    for (int i = 0; i < sc; i++) {
        int e = i + 1 == m ? 0 : i + 1;
        float dx = (float)(j[e].x - j[i].x) * (1.0f / 1024.0f), dy = (float)(j[e].y - j[i].y) * (1.0f / 1024.0f);
        float len = sqrtf(dx * dx + dy * dy);
        j[i].len = len; j[i].dx = dx / len; j[i].dy = dy / len;
    }
    bool tight = false;   /* some segment may be too short for the miters at its ends */
    for (int p = 0; p < m; p++) {
        int a = p ? p - 1 : sc - 1;
        j[p].reach = -1.0f; j[p].need = 0; j[p].mx = j[p].my = 0;
        if (closed || (p != 0 && p != m - 1)) {
            float ux = j[a].dx, uy = j[a].dy, vx = j[p].dx, vy = j[p].dy;
            float c = ux * vx + uy * vy, sn = fabsf(ux * vy - uy * vx);
            j[p].reach = c <= -0.999f ? 1e9f : sn / (1.0f + c);   /* tan of half the turn: a miter's reach in half thicknesses */
            if (j[p].reach <= 12.0f) {   /* a turn past about 170 degrees goes uncut */
                float mx = (-uy - vy) / (1.0f + c), my = (ux + vx) / (1.0f + c);   /* the left offset at the joint, per unit */
                j[p].mx = (int16_t)(mx * 2048.0f + (mx < 0 ? -0.5f : 0.5f)); j[p].my = (int16_t)(my * 2048.0f + (my < 0 ? -0.5f : 0.5f));
                j[p].need = j[p].reach + 0.002f;   /* no less than the miter runs along either segment */
            }
        }
        if (p && side * (j[a].need + j[p].need) + 0.01f >= j[a].len) tight = true;
    }
    if (closed && side * (j[sc - 1].need + j[0].need) + 0.01f >= j[sc - 1].len) tight = true;
    /* a joint whose corners would cross on a short segment's inner side goes uncut */
    for (bool changed = tight; changed;) {
        changed = false;
        for (int i = 0; i < sc; i++) {
            cui__joint *p0 = &j[i], *p1 = &j[i + 1 == m ? 0 : i + 1];
            bool c0 = p0->mx || p0->my, c1 = p1->mx || p1->my;
            if (!c0 && !c1) continue;
            float m0 = (p0->mx * p0->dx + p0->my * p0->dy) / 2048.0f;
            float m1 = (p1->mx * p0->dx + p1->my * p0->dy) / 2048.0f;
            float lo = c0 ? side * fabsf(m0) : -side, hi = p0->len - (c1 ? side * fabsf(m1) : -side);
            if (lo < hi) continue;
            p0->mx = p0->my = p1->mx = p1->my = 0;
            changed = true;
        }
    }
    cui_instance *in = cui__reserve_instances(ui, sc);
    int round = cui__len16_of(ht), r0 = 0, e0 = 0;
    for (int i = 0; i <= sc; i++) {   /* each joint's values once: the end of one record and the start of the next */
        const cui__joint *p = &j[i == m ? 0 : i];
        float k = p->reach;
        bool rounded = k > (p->mx || p->my ? 4.9f : 0.8f);   /* rounded past the miter limit, or 77 degrees uncut */
        int r1 = rounded ? round : 0, e1 = rounded ? round : cui__len16_of(CUI_MAX(k, 0.0f) * ht + aa * 0.5f);
        if (i) {
            const cui__joint *o = &j[i - 1];
            memcpy(&in->x0, &o->qx, 4); memcpy(&in->x1, &p->qx, 4);   /* x and y together, then both miter parts */
            memcpy(&in->u0, &o->mx, 4); memcpy(&in->u1, &p->mx, 4);
            in->param = (uint16_t)t;
            in->r_tl = (uint16_t)r0; in->r_tr = (uint16_t)r1; in->r_bl = (uint16_t)e0; in->r_br = (uint16_t)e1;
            in->mode = CUI_SHADE_LINE; in->shear = 0;
            in->color_top = in->color_bottom = col;
            in->border_color = (cui_color){ o->fx, o->fy, p->fx, p->fy };
            in++;
        }
        r0 = r1; e0 = e1;
    }
}

static void cui__polyline_px(cui_ctx *ui, const cui_vec2 *pts, int n, float thick, cui_color col, bool closed) {
    if (n < 2 || !isfinite(thick)) return;
    bool need_cut = false;
    for (int i = 0; i < n; i++) {
        if (!isfinite(pts[i].x) || !isfinite(pts[i].y)) return;
        if (fabsf(pts[i].x) > 8191.0f || fabsf(pts[i].y) > 8191.0f) need_cut = true;
    }
    if (need_cut) cui__polyline_cut(ui, pts, n, thick, col, closed);
    else cui__polyline_in(ui, pts, n, thick, col, closed);
}

static cui_vec2 *cui__xf_points(cui_ctx *ui, const cui_vec2 *pts, int n) {
    cui_xform x = cui__xf(ui);
    float s = ui->scale * x.scale;
    cui_vec2 *o = cui__frame_alloc(ui, sizeof(cui_vec2) * (size_t)n);
    for (int i = 0; i < n; i++) { o[i].x = pts[i].x * s + x.ox; o[i].y = pts[i].y * s + x.oy; }
    return o;
}

void cui_draw_polyline(cui_ctx *ui, const cui_vec2 *pts, int n, float thick, cui_color col, bool closed) {
    col = cui_color_of(ui, col);
    if (n < 2 || col.a == 0) return;
    cui_xform x = cui__xf(ui);
    col = cui__xa(col, x.alpha);
    cui__polyline_px(ui, cui__xf_points(ui, pts, n), n, thick * ui->scale * x.scale, col, closed);
}

void cui_draw_line(cui_ctx *ui, cui_vec2 a, cui_vec2 b, float thick, cui_color col) {
    cui_vec2 p[2] = { a, b };
    cui_draw_polyline(ui, p, 2, thick, col, false);
}

void cui_draw_polygon(cui_ctx *ui, const cui_vec2 *pts, int n, cui_color col) {
    col = cui_color_of(ui, col);
    if (n < 3 || col.a == 0) return;
    cui_xform x = cui__xf(ui);
    col = cui__xa(col, x.alpha);
    cui_vec2 *p = cui__xf_points(ui, pts, n);
    for (int i = 0; i < n; i++) if (!isfinite(p[i].x) || !isfinite(p[i].y)) return;
    cui__set_texture(ui, 0);
    cui_color trans = col; trans.a = 0;
    /* orientation so that normals point outward */
    float area = 0;
    for (int i = 0; i < n; i++) { int j = (i + 1) % n; area += p[i].x * p[j].y - p[j].x * p[i].y; }
    float sign = area < 0 ? -1.0f : 1.0f;
    cui_vec2 *nrm = cui__frame_alloc(ui, sizeof(cui_vec2) * (size_t)n);
    for (int i = 0; i < n; i++) {
        int j = (i + 1) % n;
        float dx = p[j].x - p[i].x, dy = p[j].y - p[i].y;
        float l = sqrtf(dx * dx + dy * dy);
        if (l > 0) { dx /= l; dy /= l; }
        nrm[i].x = dy * sign; nrm[i].y = -dx * sign;
    }
    uint32_t base;
    cui_vertex *v = cui__reserve(ui, n * 2, (n - 2) * 3 + n * 6, &base);
    for (int i = 0; i < n; i++) {
        cui_vec2 na = nrm[(i - 1 + n) % n], nb = nrm[i];
        float mx = (na.x + nb.x) * 0.5f, my = (na.y + nb.y) * 0.5f;
        float d2 = mx * mx + my * my;
        if (d2 > 0.000001f) { float inv = 1.0f / d2; if (inv > 25.0f) inv = 25.0f; mx *= inv; my *= inv; }
        cui__solid_vertex(&v[i * 2 + 0], p[i].x - mx * 0.5f, p[i].y - my * 0.5f, col);
        cui__solid_vertex(&v[i * 2 + 1], p[i].x + mx * 0.5f, p[i].y + my * 0.5f, trans);
    }
    uint32_t *ix = cui__idx(ui, (n - 2) * 3 + n * 6);
    int k = 0;
    for (int i = 2; i < n; i++) { ix[k++] = base; ix[k++] = base + (uint32_t)(i - 1) * 2; ix[k++] = base + (uint32_t)i * 2; }
    for (int i = 0; i < n; i++) {
        uint32_t a = base + (uint32_t)i * 2, b = base + (uint32_t)((i + 1) % n) * 2;
        ix[k++] = a; ix[k++] = b; ix[k++] = b + 1;
        ix[k++] = a; ix[k++] = b + 1; ix[k++] = a + 1;
    }
}

static int16_t cui__unit_i16(float v) { return (int16_t)(v * 32767.0f + (v < 0 ? -0.5f : 0.5f)); }
/* the arc as one record, drawn as the polyline below would be: square ends run on half a pixel */
static bool cui__arc_record(cui_ctx *ui, cui_vec2 c, float r, float a0, float a1, float thick, cui_color col) {
    col = cui_color_of(ui, col);
    if (col.a == 0) return true;
    cui_xform x = cui__xf(ui);
    col = cui__xa(col, x.alpha);
    float s = ui->scale * x.scale, aa = 1.0f, px = thick * s, hw = px * 0.5f;
    if (hw < 0.5f) { col.a = (uint8_t)(col.a * (px > 0 ? px : 1)); hw = 0.5f; }
    float cx = c.x * s + x.ox, cy = c.y * s + x.oy, rad = r * s, ht = hw + aa * 0.5f;
    if (!isfinite(cx) || !isfinite(cy) || !isfinite(rad) || !isfinite(ht)) return true;
    float lo = CUI_MIN(a0, a1), hi = CUI_MAX(a0, a1), span = hi - lo;
    if (!isfinite(span)) return false;   /* a0 and a1 too far apart to subtract: the polyline draws the ring */
    bool closed = span >= 2 * CUI_PI - 0.001f;
    float wlo = lo, whi = hi;
    if (!closed && !(fabsf(lo) <= 64.0f && fabsf(hi) <= 64.0f)) {
        wlo = (float)fmod((double)lo, 6.28318530717958647692);
        if (wlo < 0.0f) wlo += 2.0f * CUI_PI;
        whi = wlo + span;
    }
    float half = span * 0.5f, mid = closed ? 0.0f : wlo + half;
    float bx0 = cx - rad, by0 = cy - rad, bx1 = cx + rad, by1 = cy + rad;
    if (!closed) {
        bx0 = by0 = 1e30f; bx1 = by1 = -1e30f;
        float ends[2] = { wlo, whi };
        for (int i = 0; i < 2; i++) {
            float ex = cx + cosf(ends[i]) * rad, ey = cy + sinf(ends[i]) * rad;
            bx0 = CUI_MIN(bx0, ex); by0 = CUI_MIN(by0, ey); bx1 = CUI_MAX(bx1, ex); by1 = CUI_MAX(by1, ey);
        }
        int k0 = (int)ceilf(wlo / (CUI_PI * 0.5f));
        for (int k = 0; k < 5; k++) {
            float q = (float)(k0 + k) * (CUI_PI * 0.5f);
            if (q > whi) break;
            float ex = cx + cosf(q) * rad, ey = cy + sinf(q) * rad;
            bx0 = CUI_MIN(bx0, ex); by0 = CUI_MIN(by0, ey); bx1 = CUI_MAX(bx1, ex); by1 = CUI_MAX(by1, ey);
        }
    }
    float grow = ht + aa + aa * 0.5f;
    bx0 -= grow; by0 -= grow; bx1 += grow; by1 += grow;
    if (cui__clip_rejects(ui, bx0, by0, bx1, by1)) return true;
    int qx0, qy0, qx1, qy1, qcx, qcy, qr, t;
    if (!(cui__quarter(bx0, -32768, 32767, &qx0) && cui__quarter(by0, -32768, 32767, &qy0) &&
          cui__quarter(bx1, -32768, 32767, &qx1) && cui__quarter(by1, -32768, 32767, &qy1) &&
          cui__quarter(cx, -32768, 32767, &qcx) && cui__quarter(cy, -32768, 32767, &qcy) &&   /* range check: set below */
          rad > 0.0f && rad < 8000.0f && hw < 4000.0f))
        return false;
    qr = cui__len16_of(rad); t = CUI_MAX(cui__len16_of(hw * 2.0f + aa), 1);
    int scx = cui__p1024(cx), scy = cui__p1024(cy);
    qcx = CUI__QUARTER(scx); qcy = CUI__QUARTER(scy);
    cui__set_texture(ui, 0);
    cui_instance *in = cui__reserve_instance(ui);
    in->x0 = (int16_t)qx0; in->y0 = (int16_t)qy0; in->x1 = (int16_t)qx1; in->y1 = (int16_t)qy1;
    in->u0 = (uint16_t)(int16_t)qcx; in->v0 = (uint16_t)(int16_t)qcy;
    in->u1 = (uint16_t)cui__unit_i16(cosf(mid)); in->v1 = (uint16_t)cui__unit_i16(sinf(mid));
    in->r_tl = (uint16_t)qr;
    in->r_tr = (uint16_t)cui__unit_i16(sinf(half)); in->r_br = (uint16_t)cui__unit_i16(cosf(half));
    in->r_bl = closed ? 1 : 0;
    in->param = (uint16_t)t;
    in->mode = CUI_SHADE_ARC; in->shear = 0;
    in->color_top = in->color_bottom = col;
    in->border_color = (cui_color){ (uint8_t)CUI__REST(scx, qcx), (uint8_t)CUI__REST(scy, qcy), 0, 0 };
    return true;
}

void cui_draw_arc(cui_ctx *ui, cui_vec2 c, float r, float a0, float a1, float thick, cui_color col) {
    if (!(r > 0.0f) || !isfinite(c.x) || !isfinite(c.y) || !isfinite(r) ||
        !isfinite(a0) || !isfinite(a1) || !isfinite(thick))
        return;
    float span = fabsf(a1 - a0);
    if (span <= 0.0001f) return;
    if (cui__arc_record(ui, c, r, a0, a1, thick, col)) return;   /* a polyline only past a record's range */
    bool closed = span >= 2 * CUI_PI - 0.001f;
    float draw_span = closed ? 2.0f * CUI_PI : span;
    float base = fabsf(a0) <= 16384.0f ? a0 : (float)fmod((double)a0, 6.28318530717958647692);
    float dir = a1 >= a0 ? draw_span : -draw_span;
    int seg = (int)cui__clampf(draw_span * r * ui->scale / 3.0f, 8.0f, 256.0f);
    cui_vec2 *p = cui__frame_alloc(ui, sizeof(cui_vec2) * (size_t)(seg + 1));
    for (int i = 0; i <= seg; i++) {
        float a = base + dir * (float)i / (float)seg;
        p[i].x = c.x + cosf(a) * r;
        p[i].y = c.y + sinf(a) * r;
    }
    cui_draw_polyline(ui, p, closed ? seg : seg + 1, thick, col, closed);
}

/* ---- composite helpers used by components ---- */

/* A lit top edge: dark surfaces read as raised when their upper rim catches
 * a little light. Fades out down the sides. */
void cui__draw_top_light(cui_ctx *ui, cui_rect r, cui_corners rad, float alpha) {
    if (r.w < 4 || r.h < 4 || alpha <= 0) return;
    /* ten nested bands, so the light thins out smoothly instead of in visible steps */
    enum { B = 10 };
    float reach = CUI_MIN(r.h * 0.5f, 60.0f);
    for (int k = 1; k <= B; k++) {
        cui_push_clip(ui, (cui_rect){ r.x - 1, r.y - 1, r.w + 2, reach * (float)k / B + 1 });
        cui_draw_rect_border(ui, r, rad, cui__rgba(0, 0, 0, 0), cui__rgba(255, 255, 255, (int)(255 * alpha / B + 0.5f)), 1);
        cui_pop_clip(ui);
    }
}

/* Sheen for solid controls: a lit upper rim that fades down the sides. */
void cui__draw_sheen(cui_ctx *ui, cui_rect r, cui_corners rad, float k) {
    if (r.w < 2 || r.h < 2 || k <= 0) return;
    /* the lit rim fades out down the sides instead of stopping at a line */
    enum { B = 8 };
    for (int i = 1; i <= B; i++) {
        cui_push_clip(ui, (cui_rect){ r.x - 1, r.y - 1, r.w + 2, r.h * 0.42f * (float)i / B + 1 });
        cui_draw_rect_border(ui, r, rad, cui__rgba(0, 0, 0, 0), cui__rgba(255, 255, 255, (int)(255 * 0.16f * k / B + 0.5f)), 1);
        cui_pop_clip(ui);
    }
}

void cui__draw_check(cui_ctx *ui, cui_rect r, float t, float thick, cui_color c) {
    if (t <= 0.001f) return;
    cui_vec2 a = { r.x + r.w * 0.22f, r.y + r.h * 0.53f };
    cui_vec2 b = { r.x + r.w * 0.42f, r.y + r.h * 0.72f };
    cui_vec2 d = { r.x + r.w * 0.78f, r.y + r.h * 0.32f };
    float l1 = hypotf(b.x - a.x, b.y - a.y), l2 = hypotf(d.x - b.x, d.y - b.y);
    float len = (l1 + l2) * cui__clampf(t, 0, 1);
    cui_vec2 pts[3] = { a, b, d };
    int n = 3;
    if (len < l1) {
        float k = len / l1;
        pts[1].x = a.x + (b.x - a.x) * k; pts[1].y = a.y + (b.y - a.y) * k;
        n = 2;
    } else {
        float k = (len - l1) / l2;
        pts[2].x = b.x + (d.x - b.x) * k; pts[2].y = b.y + (d.y - b.y) * k;
    }
    cui_draw_polyline(ui, pts, n, thick, c, false);
}

/** Paint the arc spinner and request frames only while it is moving. */
void cui__draw_spinner(cui_ctx *ui, cui_vec2 c, float radius, float thick, cui_color col) {
    bool motion = ui->theme.motion > 0;
    float t = motion ? (float)ui->time : 0;
    col = cui_color_of(ui, col);
    cui_color track = cui_alpha(col, 0.18f);
    cui_draw_arc(ui, c, radius, 0, 2 * CUI_PI, thick, track);
    float head = t * 5.2f;
    float len = 1.2f + 0.9f * sinf(t * 2.4f);
    cui_draw_arc(ui, c, radius, head, head + len, thick, col);
    if (motion) ui->animating = true;
}

void cui__draw_focus_ring(cui_ctx *ui, cui_rect r, cui_corners rad, float alpha) {
    if (alpha <= 0.01f) return;
    float o = 3;
    cui_rect rr = { r.x - o, r.y - o, r.w + 2 * o, r.h + 2 * o };
    cui_corners cr = { rad.tl + o, rad.tr + o, rad.br + o, rad.bl + o };
    cui_color c = cui_alpha(CUI_C(ui, FOCUS_RING), alpha);
    cui_draw_rect_border(ui, rr, cr, cui__rgba(0, 0, 0, 0), c, 2);
}

void cui__draw_elevation(cui_ctx *ui, cui_rect r, cui_corners rad, cui_elevation e, float alpha) {
    if (e == CUI_ELEVATION_NONE || alpha <= 0) return;
    cui_theme *t = &ui->theme;
    const cui_shadow *sh = e == CUI_ELEVATION_RESTING ? t->shadow_resting : e == CUI_ELEVATION_RAISED ? t->shadow_raised : t->shadow_floating;
    for (int i = 1; i >= 0; i--) {
        if (sh[i].alpha <= 0) continue;
        cui_vec2 off = { 0, sh[i].y };
        cui_draw_shadow(ui, r, rad, sh[i].blur, sh[i].spread, off, cui__rgba(0, 0, 0, (int)(255 * sh[i].alpha * alpha)));
    }
}

void cui__draw_triangles(cui_ctx *ui, const cui_cvert *src, int nv, const uint32_t *idx, int ni) {
    if (nv <= 0 || ni <= 0) return;
    cui_xform x = cui__xf(ui);
    float s = ui->scale * x.scale;
    cui__set_texture(ui, 0);
    uint32_t base;
    cui_vertex *v = cui__reserve(ui, nv, ni, &base);
    for (int i = 0; i < nv; i++) {
        v[i].x = src[i].x * s + x.ox;
        v[i].y = src[i].y * s + x.oy;
        v[i].mode = CUI_SHADE_SOLID;
        v[i].color = cui__xa(cui_color_of(ui, src[i].c), x.alpha);
    }
    uint32_t *ix = cui__idx(ui, ni);
    for (int i = 0; i < ni; i++) ix[i] = base + idx[i];
}

/* ---- ordered dither ---- */

/* what every dither vertex shares: the grid in pixels, the cut, the dot color and the floor */
typedef struct { float cell, gx, gy, phx, phy, cx, cy, hw, hh, fl; cui_corners rr; cui_color c; } cui__dither_px;

static bool cui__dither_setup(cui_ctx *ui, const cui__dither *d, cui__dither_px *g, cui_xform *x) {
    g->c = cui_color_of(ui, d->color);
    if (g->c.a == 0) return false;
    *x = cui__xf(ui);
    float s = ui->scale * x->scale;
    /* whole pixel cells on a whole pixel origin: a pixel center is never on a cell edge, so
     * both renderers pick the same cell for every pixel */
    g->cell = CUI_MAX(1.0f, roundf((d->cell > 0 ? d->cell : 2.0f) * s));
    g->gx = roundf(d->origin.x * s + x->ox); g->gy = roundf(d->origin.y * s + x->oy);
    g->phx = roundf(d->phase.x); g->phy = roundf(d->phase.y);
    g->cx = 0; g->cy = 0; g->hw = 1e6f; g->hh = 1e6f;
    g->rr = (cui_corners){ 0, 0, 0, 0 };
    if (d->shape.w > 0 && d->shape.h > 0) {
        g->hw = d->shape.w * 0.5f * s; g->hh = d->shape.h * 0.5f * s;
        g->cx = (d->shape.x + d->shape.w * 0.5f) * s + x->ox; g->cy = (d->shape.y + d->shape.h * 0.5f) * s + x->oy;
        float m = CUI_MIN(g->hw, g->hh);
        g->rr.tl = CUI_MIN(d->radius.tl * s, m); g->rr.tr = CUI_MIN(d->radius.tr * s, m);
        g->rr.br = CUI_MIN(d->radius.br * s, m); g->rr.bl = CUI_MIN(d->radius.bl * s, m);
    }
    g->c = cui__xa(g->c, x->alpha);
    g->fl = cui__clampf(d->floor, 0, 1);
    cui__set_texture(ui, 0);
    return true;
}

/* one vertex at pixel (px, py); `density` is the byte that the renderers compare thresholds with */
static void cui__dither_vert(cui_vertex *v, const cui__dither_px *g, float px, float py, int density) {
    v->x = px; v->y = py;
    v->u = (px - g->gx) / g->cell + g->phx; v->v = (py - g->gy) / g->cell + g->phy;
    v->lx = px - g->cx; v->ly = py - g->cy; v->hw = g->hw; v->hh = g->hh;
    v->r_tl = g->rr.tl; v->r_tr = g->rr.tr; v->r_br = g->rr.br; v->r_bl = g->rr.bl;
    v->border = g->fl;
    v->mode = CUI_SHADE_DITHER;
    v->color = cui__rgba(255, 255, 255, density);
    v->border_color = g->c;
}

static int cui__dither_byte(float density) { return (int)(cui__clampf(density, 0, 1) * 255.0f + 0.5f); }

void cui__draw_dither_mesh(cui_ctx *ui, const cui__dither *d, const cui__dvert *src, int nv, const uint32_t *idx, int ni) {
    cui__dither_px g;
    cui_xform x;
    if (nv <= 0 || ni <= 0 || !cui__dither_setup(ui, d, &g, &x)) return;
    float s = ui->scale * x.scale;
    uint32_t base;
    cui_vertex *v = cui__reserve(ui, nv, ni, &base);
    for (int i = 0; i < nv; i++) cui__dither_vert(&v[i], &g, src[i].x * s + x.ox, src[i].y * s + x.oy, cui__dither_byte(src[i].density));
    uint32_t *ix = cui__idx(ui, ni);
    for (int i = 0; i < ni; i++) ix[i] = base + idx[i];
}

void cui__draw_dither_cells(cui_ctx *ui, const cui__dither *d, int i0, int j0, int cols, int rows, const float *density) {
    cui__dither_px g;
    cui_xform x;
    if (cols <= 0 || rows <= 0 || !cui__dither_setup(ui, d, &g, &x)) return;
    /* a run of cells with the same density in a row is one quad: count them, then emit them */
    int quads = 0;
    for (int j = 0; j < rows; j++)
        for (int i = 0; i < cols;) {
            int a = cui__dither_byte(density[j * cols + i]), e = i + 1;
            while (e < cols && cui__dither_byte(density[j * cols + e]) == a) e++;
            quads += a > 0;
            i = e;
        }
    if (!quads) return;
    uint32_t base;
    cui_vertex *v = cui__reserve(ui, quads * 4, quads * 6, &base);
    uint32_t *ix = cui__idx(ui, quads * 6);
    int q = 0;
    for (int j = 0; j < rows; j++) {
        float y0 = g.gy + (float)(j0 + j) * g.cell, y1 = y0 + g.cell;
        for (int i = 0; i < cols;) {
            int a = cui__dither_byte(density[j * cols + i]), e = i + 1;
            while (e < cols && cui__dither_byte(density[j * cols + e]) == a) e++;
            if (a > 0) {
                float x0 = g.gx + (float)(i0 + i) * g.cell, x1 = g.gx + (float)(i0 + e) * g.cell;
                cui__dither_vert(&v[q * 4 + 0], &g, x0, y0, a);
                cui__dither_vert(&v[q * 4 + 1], &g, x1, y0, a);
                cui__dither_vert(&v[q * 4 + 2], &g, x1, y1, a);
                cui__dither_vert(&v[q * 4 + 3], &g, x0, y1, a);
                uint32_t b = base + (uint32_t)(q * 4);
                ix[q * 6 + 0] = b; ix[q * 6 + 1] = b + 1; ix[q * 6 + 2] = b + 2;
                ix[q * 6 + 3] = b; ix[q * 6 + 4] = b + 2; ix[q * 6 + 5] = b + 3;
                q++;
            }
            i = e;
        }
    }
}

void cui__draw_dither_rect(cui_ctx *ui, const cui__dither *d, cui_rect r, float d0, float d1, bool vertical) {
    if (r.w <= 0 || r.h <= 0 || (d0 <= 0 && d1 <= 0)) return;
    cui__dvert v[4] = { { r.x, r.y, d0 }, { r.x + r.w, r.y, vertical ? d0 : d1 },
                        { r.x + r.w, r.y + r.h, d1 }, { r.x, r.y + r.h, vertical ? d1 : d0 } };
    static const uint32_t idx[6] = { 0, 1, 2, 0, 2, 3 };
    cui__draw_dither_mesh(ui, d, v, 4, idx, 6);
}

void cui__draw_text_at(cui_ctx *ui, cui_font font, float size, float x, float y, cui__text_anchor anchor, cui_color color, const char *s, bool tab) {
    float w = cui__text_width(ui, font, size, s, -1, tab);
    float fh = cui__font_line_height(ui, font, size);
    float tx = anchor == CUI__AT_CENTER ? x - w * 0.5f : anchor == CUI__AT_RIGHT ? x - w : x;
    cui__draw_text_line(ui, font, size, tx, y - fh * 0.5f, color, s, -1, tab);
}
