# Rendering

CUI turns every shape into a 40-byte record, and polygons, meshes and dither into vertices of a single format, in a few draw commands. A renderer needs one fragment shader, with a vertex shader for records and one for triangles.

## Draw data

```c
typedef struct cui_draw_data {
    const cui_vertex *vertices;
    int vertex_count;
    const uint32_t *indices;         /* triangles */
    int index_count;
    const cui_draw_cmd *commands;
    int command_count;
    const cui_instance *instances;   /* shapes, lines and arcs */
    int instance_count;
    int width_px, height_px;         /* framebuffer size */
    cui_color clear_color;           /* the theme background */
    cui_texture font_atlas;
} cui_draw_data;

typedef struct cui_draw_cmd {
    cui_rect clip;                   /* scissor in pixels, top left origin */
    cui_texture texture;             /* 0 = font atlas */
    uint32_t index_offset;
    uint32_t index_count;            /* triangles, or */
    uint32_t instance_offset;
    uint32_t instance_count;         /* instances: never both */
} cui_draw_cmd;
```

Draw commands in order. Each command changes at most the scissor and the texture, so a typical frame is a handful of draw calls.

## Vertex format (64 bytes)

| Field | Type | Meaning |
|---|---|---|
| `x, y` | float | Position in pixels |
| `u, v` | float | Texture coordinate |
| `lx, ly` | float | Position relative to the shape's center, pixels |
| `hw, hh` | float | Half width and half height of the shape |
| `r_tl, r_tr, r_br, r_bl` | float | Corner radii |
| `border` | float | Border width (rounded rectangles) or blur sigma (shadows) |
| `mode` | float | Shading mode, see below |
| `color` | 4 × u8 | Fill color, straight alpha, interpolated |
| `border_color` | 4 × u8 | Border color, constant per shape |

All fields except `x, y, u, v, lx, ly, color` are the same for every vertex of a shape and can be `flat` in shading languages.

| Mode | Value | Shading |
|---|---|---|
| `CUI_SHADE_TEXT` | 0 | `color` × atlas red channel (coverage) |
| `CUI_SHADE_RRECT` | 1 | Signed distance rounded rectangle with optional border |
| `CUI_SHADE_SHADOW` | 2 | Gaussian blurred rounded rectangle |
| `CUI_SHADE_IMAGE` | 3 | RGBA texture × `color`, masked by the rounded rectangle |
| `CUI_SHADE_SOLID` | 4 | `color` (anti-aliasing is in the geometry) |
| `CUI_SHADE_DITHER` | 5 | Ordered dither: `border_color` where `border` ≤ the 8×8 Bayer threshold of cell `floor(u, v)` < `color.a`, masked by the rounded rectangle |
| `CUI_SHADE_LINE` | 6 | Rounded segment signed distance field along a stroke (records) |
| `CUI_SHADE_ARC` | 7 | Stroked circular arc or ring signed distance field (records) |

Dither vertices carry the cell grid in `u, v` (in cells, interpolated), the density in `color.a` (interpolated) and a floor in `border`. Each cell is either the dot color or nothing, so the dither components (the dither progress bar, the pattern meter, dither area fills and the veil) look the same in every renderer. A renderer that skips mode 5 still draws everything else.

## Instances (40 bytes)

An axis-aligned shape (a rounded rectangle, a shadow, an image, a glyph) is one `cui_instance` in `cui_draw_data.instances`, as is each line segment and arc, and a draw command holds records or triangles, never both.

| Field | Type | Meaning |
|---|---|---|
| `x0, y0, x1, y1` | 4 × int16 | The shape's bounds to the nearest quarter pixel, clamped to ±8191 pixels |
| `u0, v0, u1, v1` | 4 × uint16 | Its texture rectangle in 65536ths of the texture (exact on the glyph atlas, whose sides are powers of two), so an image's `uv` past 0 or 1 is clamped to the edge. `RRECT` and `SHADOW` have no texture and keep the bounds' fractions here |
| `r_tl, r_tr, r_br, r_bl` | 4 × uint16 | Corner radii, as a length (below) |
| `param` | uint16 | Border width (RRECT) or blur sigma (SHADOW), as a length |
| `mode` | uint8 | `CUI_SHADE_TEXT`, `RRECT`, `SHADOW`, `IMAGE`, `LINE` or `ARC` |
| `shear` | int8 | Slant in 128ths: the quad leans right by `shear / 128` of its height above the bottom edge. Zero is upright |
| `color_top`, `color_bottom` | 2 × RGBA8 | The fill at the top and bottom edge (the same for a plain fill) |
| `border_color` | RGBA8 | The border of an `RRECT`. `TEXT`, `IMAGE` and `LINE` keep the bounds' fractions here; `ARC` keeps its centre's fractions in `r, g` |

**A shape is drawn where it was put, not on the nearest quarter pixel:** what a quarter pixel rounds away is kept in a field the mode does not use (`u0, v0, u1, v1` for `RRECT` and `SHADOW`, `border_color` for `TEXT`, `IMAGE`, `LINE` and an `ARC`'s centre).

**A length** (a radius, a border width, a blur, a line's thickness and how far its ends run on) is a uint16 in 64ths of a pixel below 32768, and `512 + (value - 32768) / 4` pixels from there, which reaches as far as the bounds do.

The quad a record stands for is its shape grown by a margin its mode decides, and `cui_instance_vertices`, which writes its four corners out as vertices, is the definition.

A `LINE` record is one segment of a stroke: `x0, y0` and `x1, y1` are its ends, `param` its thickness, `r_bl` and `r_br` how far it runs on past each end, and `r_tl` and `r_tr` how round those ends are.

The two records of a joint share its corners exactly, from the miter vector each keeps in `u0, v0` and `u1, v1` (int16 in 2048ths, zero at an open end), so no pixel is drawn twice where segments meet. A joint on a segment too short for its miters is left uncut (zero vectors) and the two records overlap there, which shows in a translucent stroke.

An `ARC` record is one stroked arc: `u0, v0` its centre in quarter pixels (int16), `u1, v1` the direction of its middle and `r_tr, r_br` the sine and cosine of half its sweep (all four int16 scaled by 32767), `r_tl` its radius, `param` its thickness and `r_bl` 1 for a full ring. `cui_instance_vertices` writes only an arc's quad, so the reference shader's mode 7 takes the rest from the record: `a_local` is the corner less the centre, which is `(u0, v0) / 4` plus `border_color.r, g` read as int8 over 1024, `a_half` is `(r_tl, max(param / 2, 0.5))` in pixels, `a_radii` is `(u1, v1, r_tr, r_br) / 32767` and `a_params.x` is `r_bl`.

Every renderer draws records as they are:

- **Vulkan, OpenGL (3.3 and ES 3.0), Direct3D 12 and Metal** upload each record once and draw it as an instanced quad, the corner picked by the vertex index (four copies with no instancing were [tried and dropped](performance-experiments.md#records-drawn-without-instancing)).
- **The software renderer** reads each record through the rasterizer its quads use.
- **The documentation site's WebGL 2 renderer** (`web/site/js/gl.js`) uploads the records as a texture and draws each as an instance that reads it with `texelFetch`.

## Reference shader (GLSL 330)

```glsl
// vertex
in vec2 a_pos, a_uv, a_local, a_half; in vec4 a_radii; in vec2 a_params;   // params = (border, mode)
in vec4 a_color, a_bcolor;                                                  // normalized u8
uniform vec2 u_viewport;                                                    // framebuffer size in pixels
out vec2 v_uv, v_local; flat out vec2 v_half; flat out vec4 v_radii; flat out vec2 v_params;
out vec4 v_color; flat out vec4 v_bcolor;
void main() {
    v_uv = a_uv; v_local = a_local; v_half = a_half; v_radii = a_radii; v_params = a_params;
    v_color = a_color; v_bcolor = a_bcolor;
    gl_Position = vec4(a_pos.x / u_viewport.x * 2.0 - 1.0, 1.0 - a_pos.y / u_viewport.y * 2.0, 0.0, 1.0);
}

// fragment
uniform sampler2D u_tex;
float sd_rrect(vec2 p, vec2 b, vec4 r) {           // r = (tl, tr, br, bl), y down
    float rr = p.x < 0.0 ? (p.y < 0.0 ? r.x : r.w) : (p.y < 0.0 ? r.y : r.z);
    rr = min(rr, min(b.x, b.y));
    vec2 q = abs(p) - b + rr;
    return min(max(q.x, q.y), 0.0) + length(max(q, 0.0)) - rr;
}
float erf_(float x) {                              // Abramowitz and Stegun 7.1.26
    float s = sign(x); x = abs(x);
    float t = 1.0 / (1.0 + 0.3275911 * x);
    return s * (1.0 - (((((1.061405429 * t - 1.453152027) * t) + 1.421413741) * t - 0.284496736) * t + 0.254829592) * t * exp(-x * x));
}
float bayer8(vec2 p) {                             // 8x8 Bayer threshold of cell p, from the bits of x ^ y and y
    ivec2 q = ivec2(mod(floor(p), 8.0));
    int a = q.x ^ q.y, y = q.y;
    int m = ((a & 1) << 5) | ((y & 1) << 4) | ((a & 2) << 2) | ((y & 2) << 1) | ((a & 4) >> 1) | ((y & 4) >> 2);
    return (float(m) + 0.5) / 64.0;
}
float sd_arc(vec2 p, vec2 m, vec2 sc, float r, float ht, bool closed) {
    vec2 q = vec2(abs(p.x * m.y - p.y * m.x), dot(p, m));
    if (closed || sc.y * q.x <= sc.x * q.y) return abs(length(q) - r) - ht;
    vec2 b = vec2(dot(q, vec2(sc.y, -sc.x)) - 0.5, abs(dot(q, sc) - r) - ht);
    return min(max(b.x, b.y), 0.0) + length(max(b, 0.0));
}
void main() {
    int mode = int(v_params.y + 0.5);
    vec4 c = v_color;
    if (mode == 6) {
        float rr = min(v_local.x < 0.0 ? v_radii.x : v_radii.y, min(v_half.x, v_half.y));
        vec2 q = abs(v_local) - v_half + rr;
        float d = q.x > 0.0 && q.y > 0.0 ? length(q) - rr : max(q.x, q.y) - rr;
        float a = c.a * clamp(0.5 - d, 0.0, 1.0);
        frag = vec4(c.rgb * a, a);
        return;
    }
    if (mode == 7) {
        float a = c.a * clamp(0.5 - sd_arc(v_local, v_radii.xy, v_radii.zw, v_half.x, v_half.y, v_params.x > 0.5), 0.0, 1.0);
        frag = vec4(c.rgb * a, a);
        return;
    }
    if (mode == 4) { frag = vec4(c.rgb * c.a, c.a); return; }
    if (mode == 0) { float a = c.a * texture(u_tex, v_uv).r; frag = vec4(c.rgb * a, a); return; }
    float d = sd_rrect(v_local, v_half, v_radii);
    if (mode == 1) {
        float outer = clamp(0.5 - d, 0.0, 1.0);
        float inner = v_params.x > 0.0 ? clamp(0.5 - (d + v_params.x), 0.0, 1.0) : outer;
        float fa = c.a * inner, ba = v_bcolor.a * (outer - inner);
        frag = vec4(c.rgb * fa + v_bcolor.rgb * ba, fa + ba);
    } else if (mode == 2) {
        float a = c.a * 0.5 * (1.0 - erf_(d / (max(v_params.x, 0.01) * 1.41421356)));
        frag = vec4(c.rgb * a, a);
    } else if (mode == 5) {
        float t = bayer8(v_uv);
        float k = t >= v_params.x && t < c.a ? v_bcolor.a * clamp(0.5 - d, 0.0, 1.0) : 0.0;
        frag = vec4(v_bcolor.rgb * k, k);
    } else {
        float k = c.a * clamp(0.5 - d, 0.0, 1.0);
        vec4 t = texture(u_tex, v_uv);
        frag = vec4(t.rgb * t.a * c.rgb * k, t.a * k);
    }
}
```

The output is premultiplied. Blend with `ONE, ONE_MINUS_SRC_ALPHA`. Sample textures with linear filtering and clamp to edge. The software renderer in `src/render/cui_render_sw.c` implements the same math in C and is a good second reference.
