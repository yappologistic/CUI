// WebGL2 port of src/render/cui_render_gl.c: same shaders, same blending,
// same scissoring. Draws a cui_draw_data straight out of wasm memory.

// VS and FS are cui_render_gl.c's word for word; INST_VS reads records from a texture.
const VS = `#version 300 es
precision highp float; precision highp int;
in vec2 a_pos;
in vec2 a_uv;
in vec2 a_local;
in vec2 a_half;
in vec4 a_radii;
in vec2 a_params;
in vec4 a_color;
in vec4 a_bcolor;
uniform vec2 u_viewport;
out vec2 v_uv;
out vec2 v_local;
flat out vec2 v_half;
flat out vec4 v_radii;
flat out vec2 v_params;
out vec4 v_color;
flat out vec4 v_bcolor;
void main() {
  v_uv = a_uv; v_local = a_local; v_half = a_half; v_radii = a_radii;
  v_params = a_params; v_color = a_color; v_bcolor = a_bcolor;
  gl_Position = vec4(a_pos.x / u_viewport.x * 2.0 - 1.0, 1.0 - a_pos.y / u_viewport.y * 2.0, 0.0, 1.0);
}
`;

const INST_VS = `#version 300 es
precision highp float; precision highp int;
uniform highp usampler2D u_records;
uniform int u_first;
uniform vec2 u_viewport;
out vec2 v_uv;
out vec2 v_local;
flat out vec2 v_half;
flat out vec4 v_radii;
flat out vec2 v_params;
out vec4 v_color;
flat out vec4 v_bcolor;
vec2 joint(vec2 j, vec2 m, float c) { return j + m * c; }
uvec4 texel(int t) { return texelFetch(u_records, ivec2(t % 255, t / 255), 0); }
float lo16(uint w) { return float(w & 65535u); }
float hi16(uint w) { return float(w >> 16); }
float signed16(float v) { return v >= 32768.0 ? v - 65536.0 : v; }
float sbyte(uint w, int shift) { int b = int((w >> shift) & 255u); return float(b >= 128 ? b - 256 : b); }
float len16(float v) { return v < 32768.0 ? v / 64.0 : 512.0 + (v - 32768.0) * 0.25; }
vec4 rgba(uint w) { return vec4(float(w & 255u), float((w >> 8) & 255u), float((w >> 16) & 255u), float(w >> 24)) / 255.0; }
void main() {
  int word = (u_first + gl_InstanceID) * 10;
  int t = word / 4;
  uvec4 a = texel(t), b = texel(t + 1), c = texel(t + 2);
  bool even = word == t * 4;
  uvec4 p = even ? a : uvec4(a.zw, b.xy);
  uvec4 q = even ? b : uvec4(b.zw, c.xy);
  uvec2 r = even ? c.xy : c.zw;
  vec2 corner = vec2(float(gl_VertexID & 1), float(gl_VertexID >> 1));
  int mode = int((q.z >> 16) & 255u);
  vec4 raw_uv = vec4(signed16(lo16(p.z)), signed16(hi16(p.z)), signed16(lo16(p.w)), signed16(hi16(p.w)));
  vec4 fine = mode == 1 || mode == 2 ? raw_uv / 16384.0 : vec4(sbyte(r.y, 0), sbyte(r.y, 8), sbyte(r.y, 16), sbyte(r.y, 24)) / 256.0;
  vec4 rect = vec4(signed16(lo16(p.x)), signed16(hi16(p.x)), signed16(lo16(p.y)), signed16(hi16(p.y)));
  if (mode != 7) rect += fine;
  vec2 lo = rect.xy * 0.25, hi = rect.zw * 0.25;
  vec2 uv0 = vec2(lo16(p.z), hi16(p.z)) / 65536.0, uv1 = vec2(lo16(p.w), hi16(p.w)) / 65536.0;
  vec2 center = (lo + hi) * 0.5, half_size = (hi - lo) * 0.5;
  float param = len16(lo16(q.z));
  float pad = mode == 2 ? param * 3.0 : ((mode == 1 || mode == 3) ? 1.0 : 0.0);
  vec2 pos = mix(lo - pad, hi + pad, corner);
  v_local = pos - center;
  int lean = int(q.z >> 24);
  pos.x += float(lean > 127 ? lean - 256 : lean) / 128.0 * (hi.y - pos.y);
  vec4 radii = vec4(len16(lo16(q.x)), len16(hi16(q.x)), len16(lo16(q.y)), len16(hi16(q.y)));
  if (mode == 6) {
    vec2 m0 = raw_uv.xy / 2048.0, m1 = raw_uv.zw / 2048.0;
    vec2 along = hi - lo;
    float len = length(along);
    along = len > 0.0 ? along / len : vec2(1.0, 0.0);
    vec2 perp = vec2(-along.y, along.x);
    center += along * (radii.z - radii.w) * 0.5;
    half_size = vec2((len + radii.z + radii.w) * 0.5, max(param * 0.5, 0.5));
    float c = (corner.y * 2.0 - 1.0) * (half_size.y + 0.5);
    pos = center + along * ((corner.x * 2.0 - 1.0) * (half_size.x + 0.5)) + perp * c;
    if (corner.x < 0.5 && m0 != vec2(0.0)) pos = joint(lo, m0, c);
    if (corner.x > 0.5 && m1 != vec2(0.0)) pos = joint(hi, m1, c);
    v_local = vec2(dot(pos - center, along), dot(pos - center, perp));
    radii = radii.xyyx;
    param = 0.0;
  } else if (mode == 7) {
    v_local = pos - (raw_uv.xy + fine.xy) * 0.25;
    half_size = vec2(radii.x, max(param * 0.5, 0.5));
    radii = vec4(raw_uv.zw, signed16(hi16(q.x)), signed16(lo16(q.y))) / 32767.0;
    param = hi16(q.y);
  }
  v_half = half_size;
  v_uv = uv0 + (v_local + half_size) / (2.0 * half_size) * (uv1 - uv0);
  v_radii = radii;
  v_params = vec2(param, float(mode));
  v_color = mix(rgba(q.w), rgba(r.x), corner.y);
  v_bcolor = rgba(r.y);
  gl_Position = vec4(pos.x / u_viewport.x * 2.0 - 1.0, 1.0 - pos.y / u_viewport.y * 2.0, 0.0, 1.0);
}
`;

const FS = `#version 300 es
precision highp float; precision highp int;
in vec2 v_uv;
in vec2 v_local;
flat in vec2 v_half;
flat in vec4 v_radii;
flat in vec2 v_params;
in vec4 v_color;
flat in vec4 v_bcolor;
uniform sampler2D u_tex;
out vec4 frag;
float sd_rrect(vec2 p, vec2 b, vec4 r) {
  float rr = p.x < 0.0 ? (p.y < 0.0 ? r.x : r.w) : (p.y < 0.0 ? r.y : r.z);
  rr = min(rr, min(b.x, b.y));
  vec2 q = abs(p) - b + rr;
  return min(max(q.x, q.y), 0.0) + length(max(q, 0.0)) - rr;
}
float erf_(float x) {
  float s = sign(x); x = abs(x);
  float t = 1.0 / (1.0 + 0.3275911 * x);
  float y = 1.0 - (((((1.061405429 * t - 1.453152027) * t) + 1.421413741) * t - 0.284496736) * t + 0.254829592) * t * exp(-x * x);
  return s * y;
}
float bayer8(vec2 p) {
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
    float bw = v_params.x;
    float inner = bw > 0.0 ? clamp(0.5 - (d + bw), 0.0, 1.0) : outer;
    float fa = c.a * inner, ba = v_bcolor.a * (outer - inner);
    frag = vec4(c.rgb * fa + v_bcolor.rgb * ba, fa + ba);
  } else if (mode == 2) {
    float s = max(v_params.x, 0.01);
    float a = c.a * 0.5 * (1.0 - erf_(d / (s * 1.41421356)));
    frag = vec4(c.rgb * a, a);
  } else if (mode == 5) {
    float t = bayer8(v_uv);
    float k = t >= v_params.x && t < c.a ? v_bcolor.a * clamp(0.5 - d, 0.0, 1.0) : 0.0;
    frag = vec4(v_bcolor.rgb * k, k);
  } else {
    float cov = clamp(0.5 - d, 0.0, 1.0);
    vec4 t = texture(u_tex, v_uv);
    float k = c.a * cov;
    frag = vec4(t.rgb * t.a * c.rgb * k, t.a * k);
  }
}
`;

export class GLRenderer {
  constructor(canvas) {
    const gl = canvas.getContext('webgl2', { alpha: false, antialias: false, depth: false, stencil: false,
                                             premultipliedAlpha: true, preserveDrawingBuffer: false });
    if (!gl) throw new Error('WebGL2 is not available');
    this.gl = gl;
    this.textures = new Map();
    this.nextTex = 1;
    const sh = (type, src) => {
      const s = gl.createShader(type);
      gl.shaderSource(s, src); gl.compileShader(s);
      if (!gl.getShaderParameter(s, gl.COMPILE_STATUS)) throw new Error('CUI shader: ' + gl.getShaderInfoLog(s));
      return s;
    };
    const fs = sh(gl.FRAGMENT_SHADER, FS);
    const p = gl.createProgram();
    gl.attachShader(p, sh(gl.VERTEX_SHADER, VS));
    gl.attachShader(p, fs);
    ['a_pos', 'a_uv', 'a_local', 'a_half', 'a_radii', 'a_params', 'a_color', 'a_bcolor'].forEach((n, i) => gl.bindAttribLocation(p, i, n));
    gl.linkProgram(p);
    if (!gl.getProgramParameter(p, gl.LINK_STATUS)) throw new Error('CUI program: ' + gl.getProgramInfoLog(p));
    this.program = p;
    this.uViewport = gl.getUniformLocation(p, 'u_viewport');
    this.uTex = gl.getUniformLocation(p, 'u_tex');
    // records: a four vertex strip per record, read from an RGBA32UI texture
    const ip = gl.createProgram();
    gl.attachShader(ip, sh(gl.VERTEX_SHADER, INST_VS));
    gl.attachShader(ip, fs);
    gl.linkProgram(ip);
    if (!gl.getProgramParameter(ip, gl.LINK_STATUS)) throw new Error('CUI record program: ' + gl.getProgramInfoLog(ip));
    this.instProgram = ip;
    this.iViewport = gl.getUniformLocation(ip, 'u_viewport');
    this.iTex = gl.getUniformLocation(ip, 'u_tex');
    this.iRecords = gl.getUniformLocation(ip, 'u_records');
    this.iFirst = gl.getUniformLocation(ip, 'u_first');
    this.instVao = gl.createVertexArray();
    this.instTex = gl.createTexture();
    this.instRows = 0;
    gl.bindTexture(gl.TEXTURE_2D, this.instTex);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.NEAREST);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.NEAREST);
    this.vao = gl.createVertexArray();
    this.vbo = gl.createBuffer();
    this.ebo = gl.createBuffer();
    gl.bindVertexArray(this.vao);
    gl.bindBuffer(gl.ARRAY_BUFFER, this.vbo);
    gl.bindBuffer(gl.ELEMENT_ARRAY_BUFFER, this.ebo);
    const S = 64;   // sizeof(cui_vertex), checked against the module in draw()
    const attr = (i, n, type, norm, off) => { gl.enableVertexAttribArray(i); gl.vertexAttribPointer(i, n, type, norm, S, off); };
    attr(0, 2, gl.FLOAT, false, 0);    // x, y
    attr(1, 2, gl.FLOAT, false, 8);    // u, v
    attr(2, 2, gl.FLOAT, false, 16);   // lx, ly
    attr(3, 2, gl.FLOAT, false, 24);   // hw, hh
    attr(4, 4, gl.FLOAT, false, 32);   // radii
    attr(5, 2, gl.FLOAT, false, 48);   // border, mode
    attr(6, 4, gl.UNSIGNED_BYTE, true, 56);   // color
    attr(7, 4, gl.UNSIGNED_BYTE, true, 60);   // border color
    gl.bindVertexArray(null);
  }

  // texture callbacks (called from wasm through runtime.js)
  createTexture(w, h, fmt, px) {
    const gl = this.gl, t = gl.createTexture();
    gl.bindTexture(gl.TEXTURE_2D, t);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
    gl.pixelStorei(gl.UNPACK_ALIGNMENT, 1);
    gl.pixelStorei(gl.UNPACK_ROW_LENGTH, 0);
    if (fmt === 1) gl.texImage2D(gl.TEXTURE_2D, 0, gl.R8, w, h, 0, gl.RED, gl.UNSIGNED_BYTE, px);
    else gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA8, w, h, 0, gl.RGBA, gl.UNSIGNED_BYTE, px);
    const id = this.nextTex++;
    this.textures.set(id, { t, fmt });
    return id;
  }
  updateTexture(id, x, y, w, h, px, stride) {
    const gl = this.gl, e = this.textures.get(id);
    if (!e) return;
    gl.bindTexture(gl.TEXTURE_2D, e.t);
    gl.pixelStorei(gl.UNPACK_ALIGNMENT, 1);
    gl.pixelStorei(gl.UNPACK_ROW_LENGTH, stride / e.fmt);
    gl.texSubImage2D(gl.TEXTURE_2D, 0, x, y, w, h, e.fmt === 1 ? gl.RED : gl.RGBA, gl.UNSIGNED_BYTE, px);
    gl.pixelStorei(gl.UNPACK_ROW_LENGTH, 0);
  }
  destroyTexture(id) {
    const e = this.textures.get(id);
    if (e) { this.gl.deleteTexture(e.t); this.textures.delete(id); }
  }

  // draws the instance's current cui_draw_data
  draw(mod, inst) {
    const x = mod.exports, gl = this.gl, buf = mod.memory().buffer;
    const dd = x.inst_draw_data(inst);
    const W = x.dd_width(dd), H = x.dd_height(dd);
    if (x.web_sizeof_vertex() !== 64) throw new Error('cui_vertex layout changed');
    if (x.web_sizeof_instance() !== 40) throw new Error('cui_instance layout changed');
    const cs = x.web_sizeof_cmd(), ot = x.web_offsetof_cmd_texture(), oi = x.web_offsetof_cmd_index(), on = x.web_offsetof_cmd_instance();
    gl.viewport(0, 0, W, H);
    const cc = x.dd_clear(dd);
    gl.clearColor((cc & 255) / 255, ((cc >> 8) & 255) / 255, ((cc >> 16) & 255) / 255, 1);
    gl.clear(gl.COLOR_BUFFER_BIT);
    const ic = x.dd_index_count(dd), nc = x.dd_instance_count(dd);
    if (!ic && !nc) return;
    gl.enable(gl.BLEND);
    gl.blendEquation(gl.FUNC_ADD);
    gl.blendFunc(gl.ONE, gl.ONE_MINUS_SRC_ALPHA);
    gl.disable(gl.DEPTH_TEST);
    gl.disable(gl.CULL_FACE);
    gl.enable(gl.SCISSOR_TEST);
    gl.activeTexture(gl.TEXTURE0);
    if (ic) {
      gl.useProgram(this.program);
      gl.uniform2f(this.uViewport, W, H);
      gl.uniform1i(this.uTex, 0);
      gl.bindVertexArray(this.vao);
      gl.bindBuffer(gl.ARRAY_BUFFER, this.vbo);
      gl.bufferData(gl.ARRAY_BUFFER, new Uint8Array(buf, x.dd_vertices(dd), x.dd_vertex_count(dd) * 64), gl.STREAM_DRAW);
      gl.bindBuffer(gl.ELEMENT_ARRAY_BUFFER, this.ebo);
      gl.bufferData(gl.ELEMENT_ARRAY_BUFFER, new Uint8Array(buf, x.dd_indices(dd), ic * 4), gl.STREAM_DRAW);
    }
    if (nc) {   // whole rows, then the last row's whole texels, then its last two words in a texel of their own
      const ROW = 255, words = nc * 10, rows = Math.ceil(words / (ROW * 4)), whole = Math.floor(words / (ROW * 4));
      const rest = words - whole * ROW * 4, restTexels = rest >> 2;
      const data = new Uint32Array(buf, x.dd_instances(dd), words);
      gl.activeTexture(gl.TEXTURE1);
      gl.bindTexture(gl.TEXTURE_2D, this.instTex);
      gl.pixelStorei(gl.UNPACK_ALIGNMENT, 4);
      gl.pixelStorei(gl.UNPACK_ROW_LENGTH, 0);
      if (rows > this.instRows) {
        this.instRows = Math.max(rows, Math.min(rows * 2, gl.getParameter(gl.MAX_TEXTURE_SIZE)));
        gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA32UI, ROW, this.instRows, 0, gl.RGBA_INTEGER, gl.UNSIGNED_INT, null);
      }
      if (whole) gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, ROW, whole, gl.RGBA_INTEGER, gl.UNSIGNED_INT, data.subarray(0, whole * ROW * 4));
      const last = whole * ROW * 4;
      if (restTexels) gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, whole, restTexels, 1, gl.RGBA_INTEGER, gl.UNSIGNED_INT, data.subarray(last, last + restTexels * 4));
      if (rest & 3) {
        const half = new Uint32Array([data[last + restTexels * 4], data[last + restTexels * 4 + 1], 0, 0]);
        gl.texSubImage2D(gl.TEXTURE_2D, 0, restTexels, whole, 1, 1, gl.RGBA_INTEGER, gl.UNSIGNED_INT, half);
      }
      gl.activeTexture(gl.TEXTURE0);
      gl.useProgram(this.instProgram);
      gl.uniform2f(this.iViewport, W, H);
      gl.uniform1i(this.iTex, 0);
      gl.uniform1i(this.iRecords, 1);
      gl.bindVertexArray(this.instVao);
    }
    const atlas = x.dd_font_atlas(dd);
    const cmds = x.dd_commands(dd), n = x.dd_command_count(dd);
    const f32 = new Float32Array(buf), u32 = new Uint32Array(buf);
    let bound = -1, byRecord = nc > 0;
    for (let i = 0; i < n; i++) {
      const base = cmds + i * cs;
      const count = u32[(base + oi + 4) >> 2], records = u32[(base + on + 4) >> 2];
      if (!count && !records) continue;
      if ((records > 0) !== byRecord) {
        byRecord = records > 0;
        gl.useProgram(byRecord ? this.instProgram : this.program);
        gl.bindVertexArray(byRecord ? this.instVao : this.vao);
      }
      const cx = f32[base >> 2], cy = f32[(base + 4) >> 2], cw = f32[(base + 8) >> 2], ch = f32[(base + 12) >> 2];
      const x0 = Math.floor(cx), y0 = Math.floor(cy), x1 = Math.ceil(cx + cw), y1 = Math.ceil(cy + ch);
      if (x1 <= x0 || y1 <= y0) continue;
      gl.scissor(x0, H - y1, x1 - x0, y1 - y0);
      const tid = u32[(base + ot) >> 2] || atlas;
      if (tid !== bound) { const e = this.textures.get(tid); gl.bindTexture(gl.TEXTURE_2D, e ? e.t : null); bound = tid; }
      if (byRecord) {
        gl.uniform1i(this.iFirst, u32[(base + on) >> 2]);
        gl.drawArraysInstanced(gl.TRIANGLE_STRIP, 0, 4, records);
      } else gl.drawElements(gl.TRIANGLES, count, gl.UNSIGNED_INT, u32[(base + oi) >> 2] * 4);
    }
    gl.disable(gl.SCISSOR_TEST);
    gl.bindVertexArray(null);
  }

  dispose() {
    const gl = this.gl;
    for (const e of this.textures.values()) gl.deleteTexture(e.t);
    this.textures.clear();
    gl.deleteBuffer(this.vbo); gl.deleteBuffer(this.ebo);
    gl.deleteVertexArray(this.vao); gl.deleteProgram(this.program);
    gl.deleteVertexArray(this.instVao); gl.deleteProgram(this.instProgram); gl.deleteTexture(this.instTex);
  }
}
