#version 460
// GX vertex uber-shader: position / normal matrices, projection, viewport, lighting channels,
// texture coordinate generation (YAGCD "XF"; matrix and register addresses in gx_common.glsl).
#extension GL_GOOGLE_include_directive : require
#include "gx_common.glsl"

layout(location = 0) in vec3 in_pos;
layout(location = 1) in vec3 in_nrm;
layout(location = 2) in vec3 in_bin;
layout(location = 3) in vec3 in_tan;
layout(location = 4) in vec4 in_col0;
layout(location = 5) in vec4 in_col1;
layout(location = 6) in vec4 in_tc01;
layout(location = 7) in vec4 in_tc23;
layout(location = 8) in vec4 in_tc45;
layout(location = 9) in vec4 in_tc67;
layout(location = 10) in uvec3 in_mtx;  // pn | t0 << 8 | t1 << 16 | t2 << 24, t3..t6, t7 (0xFF: default)

layout(location = 0) out vec4 out_col0;
layout(location = 1) out vec4 out_col1;
layout(location = 2) out vec3 out_tc[8];
#ifdef WRC_GBUF  // the variant that also writes view-space normals (runtime/gpu/rt.cpp)
layout(location = 10) out vec3 out_vn;
layout(location = 11) out vec3 out_vp;
layout(location = 12) out vec3 out_rest;  // ray-traced shadows: colour channel 0 without its local lights
#endif

vec4 xrow(uint a) { return vec4(XFf(a), XFf(a + 1u), XFf(a + 2u), XFf(a + 3u)); }
vec4 unpack_rgba(uint v) { return vec4((v >> 24) & 255u, (v >> 16) & 255u, (v >> 8) & 255u, v & 255u) / 255.0; }

uint mtx_index(uint slot) {  // slot 0: position, 1-8: texture 0-7
  uint pv;
  if (slot == 0u) pv = in_mtx.x & 255u;
  else if (slot <= 3u) pv = (in_mtx.x >> (8u * slot)) & 255u;
  else if (slot <= 7u) pv = (in_mtx.y >> (8u * (slot - 4u))) & 255u;
  else pv = in_mtx.z & 255u;
  if (pv != 255u) return pv & 63u;
  uint a = XF(0x1018u), b = XF(0x1019u);  // MATINDEX A (pos, tex0-3) / B (tex4-7), 6 bits each
  if (slot <= 4u) return (a >> (6u * slot)) & 63u;
  return (b >> (6u * (slot - 5u))) & 63u;
}

vec4 vtx_color(uint i) {
  if ((pc.flags & (i == 0u ? kHasCol0 : kHasCol1)) != 0u) return i == 0u ? in_col0 : in_col1;
  return vec4(1.0);
}

// Lighting channel ctrl (XF 0x100E-0x1011): bit 0 material from vertex, 1 lighting, 2-5 lights
// 0-3, 6 ambient from vertex, 7-8 diffuse (none / sign / clamp), 9-10 attenuation (none, spec,
// dir, spot), 11-14 lights 4-7. Lights: XF 0x600 + 16 * n: +3 colour, +4 cos att A0-A2,
// +7 dist att K0-K2, +10 position, +13 direction.
// One light's term of a channel. local: a light whose strength falls with distance (a lamp in the
// scene, not a far fill light): what ray-traced shadows shadow (rt.cpp light_slot: the same test).
vec4 light_term(uint ctrl, uint l, vec3 P, vec3 N, out bool local) {
  uint dfn = (ctrl >> 7) & 3u, attn_fn = (ctrl >> 9) & 3u;
  uint base = 0x600u + 16u * l;
  vec4 lcol = unpack_rgba(XF(base + 3u));
  vec3 A = vec3(XFf(base + 4u), XFf(base + 5u), XFf(base + 6u));
  vec3 K = vec3(XFf(base + 7u), XFf(base + 8u), XFf(base + 9u));
  vec3 lpos = vec3(XFf(base + 10u), XFf(base + 11u), XFf(base + 12u));
  vec3 ldir = vec3(XFf(base + 13u), XFf(base + 14u), XFf(base + 15u));
  vec3 L;
  float attn = 1.0;
  local = false;
  if (attn_fn == 1u) {  // specular
    L = normalize(lpos);
    float c = dot(N, L) >= 0.0 ? max(0.0, dot(N, ldir)) : 0.0;
    attn = max(0.0, (A.x + A.y * c + A.z * c * c) / (K.x + K.y * c + K.z * c * c));
  } else if (attn_fn == 3u) {  // spot
    vec3 d = lpos - P;
    float dist2 = dot(d, d), dist = sqrt(dist2);
    L = d / max(dist, 1e-20);
    float c = max(0.0, dot(L, ldir));
    attn = max(0.0, A.x + A.y * c + A.z * c * c) / (K.x + K.y * dist + K.z * dist2);
    local = K.y != 0.0 || K.z != 0.0;
  } else {
    vec3 d = lpos - P;
    L = dot(d, d) > 0.0 ? normalize(d) : N;
  }
  float df = dfn == 0u ? 1.0 : dfn == 1u ? dot(N, L) : max(0.0, dot(N, L));
  return attn * df * lcol;
}

vec4 lit(uint ctrl, vec4 mat, vec4 amb, vec4 vcol, vec3 P, vec3 N) {
  vec4 m = (ctrl & 1u) != 0u ? vcol : mat;
  if ((ctrl & 2u) == 0u) return m;
  vec4 sum = (ctrl & 0x40u) != 0u ? vcol : amb;
  uint mask = ((ctrl >> 2) & 15u) | (((ctrl >> 11) & 15u) << 4);
  for (uint l = 0u; l < 8u; ++l) {
    if ((mask & (1u << l)) == 0u) continue;
    bool local;
    sum += light_term(ctrl, l, P, N, local);
  }
  return m * clamp(sum, 0.0, 1.0);
}

#ifdef WRC_GBUF
// lit() without the channel's local lights: the colour where those are blocked.
vec4 lit_rest(uint ctrl, vec4 mat, vec4 amb, vec4 vcol, vec3 P, vec3 N) {
  vec4 m = (ctrl & 1u) != 0u ? vcol : mat;
  if ((ctrl & 2u) == 0u) return m;
  vec4 sum = (ctrl & 0x40u) != 0u ? vcol : amb;
  uint mask = ((ctrl >> 2) & 15u) | (((ctrl >> 11) & 15u) << 4);
  for (uint l = 0u; l < 8u; ++l) {
    if ((mask & (1u << l)) == 0u) continue;
    bool local;
    vec4 t = light_term(ctrl, l, P, N, local);
    if (!local) sum += t;
  }
  return m * clamp(sum, 0.0, 1.0);
}
#endif

void main() {
  uint pm = mtx_index(0u);
  vec4 p4 = vec4(in_pos, 1.0);
  vec3 P = vec3(dot(xrow(pm * 4u), p4), dot(xrow(pm * 4u + 4u), p4), dot(xrow(pm * 4u + 8u), p4));
  uint na = 0x400u + (pm & 31u) * 3u;
  mat3 nm = transpose(mat3(XFf(na), XFf(na + 1u), XFf(na + 2u), XFf(na + 3u), XFf(na + 4u), XFf(na + 5u), XFf(na + 6u),
                           XFf(na + 7u), XFf(na + 8u)));
  vec3 N = (pc.flags & kHasNormal) != 0u ? normalize(nm * in_nrm) : vec3(0.0, 0.0, 1.0);
  vec3 Bn = nm * in_bin, Tn = nm * in_tan;
#ifdef WRC_GBUF
  out_vn = N;
  out_vp = P;
#endif

  // Projection XF 0x1020-0x1025, type 0x1026 (0 perspective, 1 orthographic).
  float p0 = XFf(0x1020u), p1 = XFf(0x1021u), p2 = XFf(0x1022u), p3 = XFf(0x1023u), p4p = XFf(0x1024u),
        p5 = XFf(0x1025u);
  vec4 c;
  if (XF(0x1026u) == 0u) c = vec4(p0 * P.x + p1 * P.z, p2 * P.y + p3 * P.z, p4p * P.z + p5, -P.z);
  else c = vec4(p0 * P.x + p1, p2 * P.y + p3, p4p * P.z + p5, 1.0);

  // Viewport XF 0x101A-0x101F: wd, ht, zrange, xorig, yorig, farz; BP 0x59 scissor offset (x, y in
  // 2-pixel units) moves it into EFB coordinates.
  float wd = XFf(0x101Au), ht = XFf(0x101Bu), zr = XFf(0x101Cu), xo = XFf(0x101Du), yo = XFf(0x101Eu),
        fz = XFf(0x101Fu);
  uint so = BP(0x59u);
  float xoff = float((so & 0x3FFu) * 2u), yoff = float(((so >> 10) & 0x3FFu) * 2u);
  float px = (xo - xoff) * c.w + wd * c.x;  // pixel x * w
  float py = (yo - yoff) * c.w + ht * c.y;
  float pz = (fz * c.w + zr * c.z) / 16777216.0;
  gl_Position = vec4(px / float(pc.efb_w) * 2.0 - c.w, py / float(pc.efb_h) * 2.0 - c.w, pz, c.w);

  // Colour channels (XF 0x1009 count; ambient 0x100A/B, material 0x100C/D).
  vec4 v0 = vtx_color(0u), v1 = vtx_color(1u);
  vec4 amb0 = unpack_rgba(XF(0x100Au)), amb1 = unpack_rgba(XF(0x100Bu));
  vec4 mat0 = unpack_rgba(XF(0x100Cu)), mat1 = unpack_rgba(XF(0x100Du));
  out_col0 = vec4(lit(XF(0x100Eu), mat0, amb0, v0, P, N).rgb, lit(XF(0x1010u), mat0, amb0, v0, P, N).a);
  out_col1 = vec4(lit(XF(0x100Fu), mat1, amb1, v1, P, N).rgb, lit(XF(0x1011u), mat1, amb1, v1, P, N).a);
#ifdef WRC_GBUF
  out_rest = pc.rt_light != 0u ? lit_rest(XF(0x100Eu), mat0, amb0, v0, P, N).rgb : out_col0.rgb;
#endif

  // Texgen XF 0x1040 + i: bit 1 STQ, 2 input ABC1, 4-6 type (0 regular, 1 emboss, 2 / 3 colour),
  // 7-11 source row (0 position, 1 normal, 2 colours, 3 / 4 binormals, 5-12 texcoord 0-7).
  // Post-transform (XF 0x1012 bit 0): XF 0x1050 + i bits 0-5 matrix (0x500 + 4n), bit 8 normalize.
  vec4 tcs[4] = vec4[4](in_tc01, in_tc23, in_tc45, in_tc67);
  uint ngen = XF(0x103Fu);
  for (uint i = 0u; i < 8u; ++i) {
    if (i >= ngen) {
      out_tc[i] = vec3(0.0, 0.0, 1.0);
      continue;
    }
    uint g = XF(0x1040u + i);
    uint type = (g >> 4) & 7u, src = (g >> 7) & 31u;
    vec4 s;
    if (src == 0u) s = vec4(in_pos, 1.0);
    else if (src == 1u) s = vec4(in_nrm, 1.0);
    else if (src == 3u) s = vec4(in_tan, 1.0);
    else if (src == 4u) s = vec4(in_bin, 1.0);
    else if (src >= 5u && src <= 12u) {
      uint t = src - 5u;
      vec2 st = (t & 1u) != 0u ? tcs[t >> 1].zw : tcs[t >> 1].xy;
      s = vec4(st, 1.0, 1.0);
    } else s = vec4(0.0, 0.0, 1.0, 1.0);
    if ((g & 4u) == 0u && src >= 5u) s.z = 1.0;  // AB11
    vec3 r;
    if (type == 2u) r = vec3(out_col0.rg, 1.0);
    else if (type == 3u) r = vec3(out_col1.rg, 1.0);
    else {
      uint m = mtx_index(1u + i) * 4u;
      if ((g & 2u) != 0u) r = vec3(dot(xrow(m), s), dot(xrow(m + 4u), s), dot(xrow(m + 8u), s));
      else r = vec3(dot(xrow(m), s), dot(xrow(m + 4u), s), 1.0);
    }
    if ((XF(0x1012u) & 1u) != 0u) {
      uint post = XF(0x1050u + i);
      if ((post & 0x100u) != 0u) r = normalize(r);
      uint pa = 0x500u + (post & 63u) * 4u;
      vec4 r4 = vec4(r, 1.0);
      r = vec3(dot(xrow(pa), r4), dot(xrow(pa + 4u), r4), dot(xrow(pa + 8u), r4));
    }
    out_tc[i] = r;
  }
}
