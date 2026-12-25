#version 460
// GX pixel uber-shader: up to 16 TEV stages in integer arithmetic, konst colours, swap tables,
// alpha test, EFB format quantisation (YAGCD "TEV"; BP 0x28-0x2F order, 0xC0-0xDF combiners,
// 0xE0-0xE7 registers / konst, 0xF3 alpha test, 0xF6-0xFD konst / swap selection).
// Indirect texturing (YAGCD "TEV" / "Indirect texture"; component order and fixed-point units as
// Dolphin's documentation describes them): GEN_MODE bits 16-18 stages, BP 0x27 IREF (map, coord
// per stage), 0x25 / 0x26 coordinate scales, 0x06-0x0E three 2x3 matrices (11-bit 1.10 entries,
// scale 2^(s - 17)), 0x10 + stage IND_CMD (bt, format, bias, bump alpha, matrix, wraps, add
// previous). Offsets are in 1/128 texel of the stage's texture.
// Not yet: bump alpha (logged by the renderer).
#extension GL_GOOGLE_include_directive : require
#include "gx_common.glsl"

// The draw state that decides which code runs (stages, combiners, swap / konst selection, alpha
// test functions, fog type ...), read through SB(). Uber pipelines (SPEC 0) read it from the BP
// snapshot; specialised ones (renderer.cpp, WRC_SHADER_SPEC) have it as constants, so the driver
// drops everything the material does not use. Values (colours, references, matrices) always
// come from BP(). Slots: renderer.cpp spec_state, in the same order.
layout(constant_id = 0) const uint SPEC = 0u;
layout(constant_id = 1) const uint P0 = 0u;
layout(constant_id = 2) const uint P1 = 0u;
layout(constant_id = 3) const uint P2 = 0u;
layout(constant_id = 4) const uint P3 = 0u;
layout(constant_id = 5) const uint P4 = 0u;
layout(constant_id = 6) const uint P5 = 0u;
layout(constant_id = 7) const uint P6 = 0u;
layout(constant_id = 8) const uint P7 = 0u;
layout(constant_id = 9) const uint P8 = 0u;
layout(constant_id = 10) const uint P9 = 0u;
layout(constant_id = 11) const uint P10 = 0u;
layout(constant_id = 12) const uint P11 = 0u;
layout(constant_id = 13) const uint P12 = 0u;
layout(constant_id = 14) const uint P13 = 0u;
layout(constant_id = 15) const uint P14 = 0u;
layout(constant_id = 16) const uint P15 = 0u;
layout(constant_id = 17) const uint P16 = 0u;
layout(constant_id = 18) const uint P17 = 0u;
layout(constant_id = 19) const uint P18 = 0u;
layout(constant_id = 20) const uint P19 = 0u;
layout(constant_id = 21) const uint P20 = 0u;
layout(constant_id = 22) const uint P21 = 0u;
layout(constant_id = 23) const uint P22 = 0u;
layout(constant_id = 24) const uint P23 = 0u;
layout(constant_id = 25) const uint P24 = 0u;
layout(constant_id = 26) const uint P25 = 0u;
layout(constant_id = 27) const uint P26 = 0u;
layout(constant_id = 28) const uint P27 = 0u;
layout(constant_id = 29) const uint P28 = 0u;
layout(constant_id = 30) const uint P29 = 0u;
layout(constant_id = 31) const uint P30 = 0u;
layout(constant_id = 32) const uint P31 = 0u;
layout(constant_id = 33) const uint P32 = 0u;
layout(constant_id = 34) const uint P33 = 0u;
layout(constant_id = 35) const uint P34 = 0u;
layout(constant_id = 36) const uint P35 = 0u;
layout(constant_id = 37) const uint P36 = 0u;
layout(constant_id = 38) const uint P37 = 0u;
layout(constant_id = 39) const uint P38 = 0u;
layout(constant_id = 40) const uint P39 = 0u;
layout(constant_id = 41) const uint P40 = 0u;
layout(constant_id = 42) const uint P41 = 0u;
layout(constant_id = 43) const uint P42 = 0u;
layout(constant_id = 44) const uint P43 = 0u;
layout(constant_id = 45) const uint P44 = 0u;
layout(constant_id = 46) const uint P45 = 0u;
layout(constant_id = 47) const uint P46 = 0u;
layout(constant_id = 48) const uint P47 = 0u;
layout(constant_id = 49) const uint P48 = 0u;
layout(constant_id = 50) const uint P49 = 0u;
layout(constant_id = 51) const uint P50 = 0u;
layout(constant_id = 52) const uint P51 = 0u;
layout(constant_id = 53) const uint P52 = 0u;
layout(constant_id = 54) const uint P53 = 0u;
layout(constant_id = 55) const uint P54 = 0u;
layout(constant_id = 56) const uint P55 = 0u;
layout(constant_id = 57) const uint P56 = 0u;
layout(constant_id = 58) const uint P57 = 0u;
layout(constant_id = 59) const uint P58 = 0u;
layout(constant_id = 60) const uint P59 = 0u;
layout(constant_id = 61) const uint P60 = 0u;
layout(constant_id = 62) const uint P61 = 0u;
layout(constant_id = 63) const uint P62 = 0u;
layout(constant_id = 64) const uint P63 = 0u;
layout(constant_id = 65) const uint P64 = 0u;
layout(constant_id = 66) const uint P65 = 0u;
layout(constant_id = 67) const uint P66 = 0u;
layout(constant_id = 68) const uint P67 = 0u;
layout(constant_id = 69) const uint P68 = 0u;
layout(constant_id = 70) const uint P69 = 0u;
layout(constant_id = 71) const uint P70 = 0u;
layout(constant_id = 72) const uint P71 = 0u;
uint SP[72] = uint[72](P0, P1, P2, P3, P4, P5, P6, P7, P8, P9, P10, P11, P12, P13, P14, P15, P16, P17, P18, P19, P20, P21, P22, P23, P24, P25, P26, P27, P28, P29, P30, P31, P32, P33, P34, P35, P36, P37, P38, P39, P40, P41, P42, P43, P44, P45, P46, P47, P48, P49, P50, P51, P52, P53, P54, P55, P56, P57, P58, P59, P60, P61, P62, P63, P64, P65, P66, P67, P68, P69, P70, P71);
uint SB(uint reg) {
  if (SPEC == 0u) return BP(reg);
  if (reg >= 0xF6u) return SP[64u + reg - 0xF6u];                  // 0xF6-0xFD
  if (reg >= 0xC0u && reg <= 0xDFu) return SP[28u + reg - 0xC0u];
  if (reg >= 0x25u && reg <= 0x2Fu) return SP[17u + reg - 0x25u];
  if (reg >= 0x10u && reg <= 0x1Fu) return SP[1u + reg - 0x10u];
  return reg == 0x00u ? SP[0] : reg == 0x43u ? SP[60] : reg == 0xF1u ? SP[61] : reg == 0xF3u ? SP[62] : SP[63];  // 0xF5
}

layout(location = 0) in vec4 in_col0;
layout(location = 1) in vec4 in_col1;
layout(location = 2) in vec3 in_tc[8];
layout(location = 0) out vec4 out_color;
#ifdef WRC_GBUF  // second target: view-space normal * 0.5 + 0.5 (runtime/gpu/rt.cpp)
layout(location = 10) in vec3 in_vn;
layout(location = 11) in vec3 in_vp;
layout(location = 1) out vec4 out_normal;
// third target (bound for ray-traced shadows): RGB what is left of the pixel's colour when the
// draw's local lights are blocked (the TEV run a second time with colour channel 0 without them,
// over the result with them), A the light's number in the frame's list / 255 (0: no local light)
layout(location = 12) in vec3 in_rest;
layout(location = 2) out vec4 out_share;
#ifdef WRC_MAT
// fourth target (ray-traced reflections; its own shader variant, so that runs without them do not
// pay for the target): the draw's material, R reflectance looking straight on, G roughness, B class (+ 8: from the table), A the draw's position matrix slot
layout(location = 3) out vec4 out_mat;
#endif
#endif

ivec4 reg_pair(uint lo, uint hi) {  // lo: R (0-10) A (12-22), hi: B (0-10) G (12-22), signed 11 bit
  ivec4 v = ivec4(int(lo & 0x7FFu), int((hi >> 12) & 0x7FFu), int(hi & 0x7FFu), int((lo >> 12) & 0x7FFu));
  return (v << 21) >> 21;
}

ivec4 swap(ivec4 c, uint table) {  // swap table n: BP 0xF6 + 2n bits 0-3 (r, g), 0xF7 + 2n (b, a)
  uint a = SB(0xF6u + 2u * table), b = SB(0xF7u + 2u * table);
  int s[4] = int[4](c.r, c.g, c.b, c.a);
  return ivec4(s[a & 3u], s[(a >> 2) & 3u], s[b & 3u], s[(b >> 2) & 3u]);
}

int konst_frac(uint sel) {  // 0-7: 1, 7/8, 3/4, 5/8, 1/2, 3/8, 1/4, 1/8
  int f[8] = int[8](255, 223, 191, 159, 128, 96, 64, 32);
  return f[sel & 7u];
}

ivec3 konst_c(uint sel, ivec4 k[4]) {
  if (sel < 8u) return ivec3(konst_frac(sel));
  if (sel >= 0x0Cu && sel <= 0x0Fu) return k[sel - 0x0Cu].rgb;
  if (sel >= 0x10u) {
    ivec4 kk = k[(sel - 0x10u) & 3u];
    uint comp = (sel - 0x10u) >> 2;
    return ivec3(comp == 0u ? kk.r : comp == 1u ? kk.g : comp == 2u ? kk.b : kk.a);
  }
  return ivec3(0);
}
int konst_a(uint sel, ivec4 k[4]) {
  if (sel < 8u) return konst_frac(sel);
  if (sel >= 0x10u) {
    ivec4 kk = k[(sel - 0x10u) & 3u];
    uint comp = (sel - 0x10u) >> 2;
    return comp == 0u ? kk.r : comp == 1u ? kk.g : comp == 2u ? kk.b : kk.a;
  }
  return 0;
}

int tev_op(int a, int b, int c, int d, uint bias, bool sub, uint scale) {
  a &= 255; b &= 255; c &= 255;
  c += c >> 7;  // 0-255 -> 0-256
  int lerp = a * (256 - c) + b * c;
  int v = (d << 8) + (sub ? -lerp : lerp);
  if (bias == 1u) v += 128 << 8;
  else if (bias == 2u) v -= 128 << 8;
  if (scale == 1u) v <<= 1;
  else if (scale == 2u) v <<= 2;
  else if (scale == 3u) v >>= 1;
  return (v + 128) >> 8;
}

bool alpha_cmp(uint f, int a, int ref) {
  switch (f) {
    case 0u: return false;
    case 1u: return a < ref;
    case 2u: return a == ref;
    case 3u: return a <= ref;
    case 4u: return a > ref;
    case 5u: return a != ref;
    case 6u: return a >= ref;
    default: return true;
  }
}

void main() {
  ivec4 r[4];  // PREV, C0, C1, C2
  for (uint i = 0u; i < 4u; ++i) r[i] = reg_pair(BP(0xE0u + 2u * i), BP(0xE1u + 2u * i));
  ivec4 k[4];
  for (uint i = 0u; i < 4u; ++i) k[i] = reg_pair(KONST(2u * i), KONST(2u * i + 1u)) & 255;
  ivec4 ras0 = ivec4(round(clamp(in_col0, 0.0, 1.0) * 255.0)), ras1 = ivec4(round(clamp(in_col1, 0.0, 1.0) * 255.0));

  uint gen = SB(0x00u);
  uint stages = ((gen >> 10) & 15u) + 1u;

  // indirect texture lookups
  ivec4 indtex[4] = ivec4[4](ivec4(0), ivec4(0), ivec4(0), ivec4(0));
  uint nind = (gen >> 16) & 7u;
  for (uint i = 0u; i < nind && i < 4u; ++i) {
    uint iref = SB(0x27u) >> (6u * i);
    uint imap = iref & 7u, icoord = (iref >> 3) & 7u;
    uint ss = SB(i < 2u ? 0x25u : 0x26u) >> (8u * (i & 1u));
    vec3 t = in_tc[icoord];
    vec2 uv = (t.z != 0.0 ? t.xy / t.z : t.xy) / vec2(float(1u << (ss & 15u)), float(1u << ((ss >> 4) & 15u)));
    if (TEXI(imap) != 0xFFFFu) indtex[i] = ivec4(round(texture(textures[nonuniformEXT(TEXI(imap))], uv) * 255.0));
  }
  ivec2 prev_tc = ivec2(0);  // the previous stage's texture coordinate (1/128 texel), for add previous
  ivec4 last_tex = ivec4(0);  // the last stage's texel: Z textures use it
#ifdef WRC_GBUF
  // Draws lit by a local light: the stages run twice, first with the channel colour that is left
  // without that light (its result is kept), then as the game set them up.
  ivec4 r_first[4] = r;
  ivec4 ras0_lit = ras0;
  ivec3 unlit = ivec3(0);
  int npass = pc.rt_light != 0u ? 2 : 1;
  if (npass == 2) ras0.rgb = ivec3(round(clamp(in_rest, 0.0, 1.0) * 255.0));
  for (int pass = 0; pass < npass; ++pass) {
  if (pass == 1) {
    unlit = clamp(r[0].rgb, 0, 255);
    r = r_first;
    prev_tc = ivec2(0);
    ras0 = ras0_lit;
  }
#endif
  for (uint s = 0u; s < stages; ++s) {
    uint ord = SB(0x28u + s / 2u) >> ((s & 1u) != 0u ? 12u : 0u);
    uint map = ord & 7u, coord = (ord >> 3) & 7u, chan = (ord >> 7) & 7u;
    bool tex_on = (ord & 0x40u) != 0u;
    uint cc = SB(0xC0u + 2u * s), ac = SB(0xC1u + 2u * s);

    ivec4 tex = ivec4(255);
    uint icmd = SB(0x10u + s);
    // Every stage has a texture coordinate, in 1/128 texel, also with the lookup disabled
    // (GX_TEX_DISABLE: the tangent / binormal stages of GXSetTevIndBumpST only compute an offset for
    // the next stage). Without a texture the size is the coordinate's scale, BP 0x30 / 0x31 + 2 *
    // coord (SU_SSIZE / SU_TSIZE, size - 1), which the SDK takes from the stage's texture map.
    bool lookup = tex_on && TEXI(map) != 0xFFFFu;
    {
      vec3 t = in_tc[coord];
      vec2 st = t.z != 0.0 ? t.xy / t.z : t.xy;
      ivec2 tsize;  // guest texels
      if (lookup) tsize = textureSize(textures[nonuniformEXT(TEXI(map))], 0) / TEXS(map);
      else tsize = ivec2(int(BP(0x30u + 2u * coord) & 0xFFFFu), int(BP(0x31u + 2u * coord) & 0xFFFFu)) + 1;
      if (icmd == 0u) {
        if (lookup) tex = ivec4(round(texture(textures[nonuniformEXT(TEXI(map))], st) * 255.0));
        prev_tc = ivec2(st * vec2(tsize) * 128.0);
      } else {
        uint bt = icmd & 3u, fmt = (icmd >> 2) & 3u, bias = (icmd >> 4) & 7u, mid = (icmd >> 9) & 15u;
        uint sw = (icmd >> 13) & 7u, tw = (icmd >> 16) & 7u;
        bool fb = ((icmd >> 20) & 1u) != 0u;
        ivec4 it = indtex[bt];
        ivec3 crd = ivec3(it.a, it.b, it.g);  // s, t, u
        int fmask = fmt == 0u ? 255 : fmt == 1u ? 31 : fmt == 2u ? 15 : 7;
        crd &= fmask;
        int bv = fmt == 0u ? -128 : 1;
        if ((bias & 1u) != 0u) crd.x += bv;
        if ((bias & 2u) != 0u) crd.y += bv;
        if ((bias & 4u) != 0u) crd.z += bv;
        ivec2 fix = ivec2(st * vec2(tsize) * 128.0);  // coordinate in 1/128 texel
        ivec2 off = ivec2(0);
        if (mid >= 1u && mid <= 3u) {
          uint b = 0x06u + 3u * (mid - 1u);
          uint A = BP(b), B = BP(b + 1u), C = BP(b + 2u);
          ivec3 r0 = ivec3(int(A & 0x7FFu), int(B & 0x7FFu), int(C & 0x7FFu));
          ivec3 r1 = ivec3(int((A >> 11) & 0x7FFu), int((B >> 11) & 0x7FFu), int((C >> 11) & 0x7FFu));
          r0 = (r0 << 21) >> 21;
          r1 = (r1 << 21) >> 21;
          int sc = int(((A >> 22) & 3u) | (((B >> 22) & 3u) << 2) | (((C >> 22) & 1u) << 4)) - 17;
          off = ivec2(r0.x * crd.x + r0.y * crd.y + r0.z * crd.z, r1.x * crd.x + r1.y * crd.y + r1.z * crd.z) >> 3;
          off = sc >= 0 ? off << sc : off >> (-sc);
        } else if (mid >= 5u && mid <= 7u) {  // dynamic S
          uint A = BP(0x06u + 3u * (mid - 5u)), B = BP(0x07u + 3u * (mid - 5u)), C = BP(0x08u + 3u * (mid - 5u));
          int sc = int(((A >> 22) & 3u) | (((B >> 22) & 3u) << 2) | (((C >> 22) & 1u) << 4)) - 17;
          off = (fix * crd.xx) >> 8;
          off = sc >= 0 ? off << sc : off >> (-sc);
        } else if (mid >= 9u && mid <= 11u) {  // dynamic T
          uint A = BP(0x06u + 3u * (mid - 9u)), B = BP(0x07u + 3u * (mid - 9u)), C = BP(0x08u + 3u * (mid - 9u));
          int sc = int(((A >> 22) & 3u) | (((B >> 22) & 3u) << 2) | (((C >> 22) & 1u) << 4)) - 17;
          off = (fix * crd.yy) >> 8;
          off = sc >= 0 ? off << sc : off >> (-sc);
        }
        // wrap the regular coordinate: 0 off, 1-5 256 / 128 / 64 / 32 / 16 texels, 6 zero
        if (sw == 6u) fix.x = 0;
        else if (sw != 0u) fix.x = fix.x & ((256 >> (sw - 1u)) * 128 - 1);
        if (tw == 6u) fix.y = 0;
        else if (tw != 0u) fix.y = fix.y & ((256 >> (tw - 1u)) * 128 - 1);
        // Add previous (bit 20) adds the previous stage's whole coordinate, not only its offset:
        // GXSetTevIndRepeat (no matrix, both wraps zero, add previous) samples another map at the
        // coordinate the stage before computed.
        ivec2 tc = fix + off;
        if (fb) tc += prev_tc;
        prev_tc = tc;
        if (lookup) {
          vec2 st2 = vec2(tc) / (vec2(tsize) * 128.0);
          tex = ivec4(round(textureGrad(textures[nonuniformEXT(TEXI(map))], st2, dFdx(st), dFdy(st)) * 255.0));
        }
      }
    }
    last_tex = tex;
    tex = swap(tex, (ac >> 2) & 3u);
    ivec4 ras = chan == 0u ? ras0 : chan == 1u ? ras1 : ivec4(0);
    ras = swap(ras, ac & 3u);

    uint ks = SB(0xF6u + s / 2u);
    uint kcsel = (s & 1u) != 0u ? (ks >> 14) & 31u : (ks >> 4) & 31u;
    uint kasel = (s & 1u) != 0u ? (ks >> 19) & 31u : (ks >> 9) & 31u;
    ivec3 kc = konst_c(kcsel, k);
    int ka = konst_a(kasel, k);

    // colour inputs: CPREV APREV C0 A0 C1 A1 C2 A2 TEXC TEXA RASC RASA ONE HALF KONST ZERO
    ivec3 ci[16] = ivec3[16](r[0].rgb, ivec3(r[0].a), r[1].rgb, ivec3(r[1].a), r[2].rgb, ivec3(r[2].a), r[3].rgb,
                             ivec3(r[3].a), tex.rgb, ivec3(tex.a), ras.rgb, ivec3(ras.a), ivec3(255), ivec3(128), kc,
                             ivec3(0));
    // alpha inputs: APREV A0 A1 A2 TEXA RASA KONST ZERO
    int ai[8] = int[8](r[0].a, r[1].a, r[2].a, r[3].a, tex.a, ras.a, ka, 0);

    ivec3 ca = ci[(cc >> 12) & 15u], cb = ci[(cc >> 8) & 15u], ccc = ci[(cc >> 4) & 15u], cd = ci[cc & 15u];
    int aa = ai[(ac >> 13) & 7u], ab = ai[(ac >> 10) & 7u], acc = ai[(ac >> 7) & 7u], ad = ai[(ac >> 4) & 7u];

    ivec3 cres;
    uint cbias = (cc >> 16) & 3u, cscale = (cc >> 20) & 3u;
    bool csub = ((cc >> 18) & 1u) != 0u;
    if (cbias == 3u) {  // compare: op bit 18 (0 GT, 1 EQ), scale bits select R8 / GR16 / BGR24 / RGB8
      ivec3 a8 = ca & 255, b8 = cb & 255;
      if (cscale == 3u) {
        bvec3 m = csub ? equal(a8, b8) : greaterThan(a8, b8);
        cres = cd + ivec3(m.x ? ccc.x : 0, m.y ? ccc.y : 0, m.z ? ccc.z : 0);
      } else {
        int va = cscale == 0u ? a8.r : cscale == 1u ? (a8.g << 8 | a8.r) : (a8.b << 16 | a8.g << 8 | a8.r);
        int vb = cscale == 0u ? b8.r : cscale == 1u ? (b8.g << 8 | b8.r) : (b8.b << 16 | b8.g << 8 | b8.r);
        bool m = csub ? va == vb : va > vb;
        cres = cd + (m ? ccc : ivec3(0));
      }
    } else {
      cres = ivec3(tev_op(ca.r, cb.r, ccc.r, cd.r, cbias, csub, cscale), tev_op(ca.g, cb.g, ccc.g, cd.g, cbias, csub, cscale),
                   tev_op(ca.b, cb.b, ccc.b, cd.b, cbias, csub, cscale));
    }
    if (((cc >> 19) & 1u) != 0u) cres = clamp(cres, 0, 255);
    else cres = clamp(cres, -1024, 1023);

    int ares;
    uint abias = (ac >> 16) & 3u, ascale = (ac >> 20) & 3u;
    bool asub = ((ac >> 18) & 1u) != 0u;
    if (abias == 3u) {
      int va, vb;
      if (ascale == 3u) { va = aa & 255; vb = ab & 255; }
      else {
        ivec3 a8 = ca & 255, b8 = cb & 255;
        va = ascale == 0u ? a8.r : ascale == 1u ? (a8.g << 8 | a8.r) : (a8.b << 16 | a8.g << 8 | a8.r);
        vb = ascale == 0u ? b8.r : ascale == 1u ? (b8.g << 8 | b8.r) : (b8.b << 16 | b8.g << 8 | b8.r);
      }
      bool m = asub ? va == vb : va > vb;
      ares = ad + (m ? acc : 0);
    } else {
      ares = tev_op(aa, ab, acc, ad, abias, asub, ascale);
    }
    if (((ac >> 19) & 1u) != 0u) ares = clamp(ares, 0, 255);
    else ares = clamp(ares, -1024, 1023);

    uint cdst = (cc >> 22) & 3u, adst = (ac >> 22) & 3u;
    r[cdst].rgb = cres;
    r[adst].a = ares;
  }
#ifdef WRC_GBUF
  }
#endif

  ivec4 outc = clamp(r[0], 0, 255);
  // Alpha test BP 0xF3: ref0 0-7, ref1 8-15, comp0 16-18, comp1 19-21, logic 22-23 (and or xor xnor).
  uint at = SB(0xF3u), aref = BP(0xF3u);
  bool t0 = alpha_cmp((at >> 16) & 7u, outc.a, int(aref & 255u));
  bool t1 = alpha_cmp((at >> 19) & 7u, outc.a, int((aref >> 8) & 255u));
  uint logic = (at >> 22) & 3u;
  bool pass = logic == 0u ? (t0 && t1) : logic == 1u ? (t0 || t1) : logic == 2u ? (t0 != t1) : (t0 == t1);
  if (!pass) discard;

  // Depth as the pixel engine sees it: 24-bit Z (the vertex shader writes z / 2^24).
  int z = clamp(int(round(gl_FragCoord.z * 16777216.0)), 0, 0xFFFFFF);
  // Z textures, BP 0xF4 bias / 0xF5 bits 0-1 format (Z8, Z16, Z24X8), 2-3 op (off, add,
  // replace): the last stage's texel as depth. Only fog reads it here (no depth write).
  uint zt2 = SB(0xF5u);
  uint zop = (zt2 >> 2) & 3u;
  if (zop == 1u || zop == 2u) {
    uint zf = zt2 & 3u;
    int tz = zf == 0u ? last_tex.r : zf == 1u ? (last_tex.r << 8 | last_tex.g) : (last_tex.r << 16 | last_tex.g << 8 | last_tex.b);
    int zb = int(BP(0xF4u) & 0xFFFFFFu);
    z = clamp((zop == 2u ? 0 : z) + tz + zb, 0, 0xFFFFFF);
  }
  // Fog, BP 0xEE A, 0xEF B magnitude, 0xF0 B shift, 0xF1 C + projection (bit 20) + function
  // (bits 21-23: 2 linear, 4 exp, 5 exp2, 6 backward exp, 7 backward exp2), 0xF2 colour. A and C
  // are 20-bit floats (the top of an IEEE single). Formulas as the GX SDK documents GXSetFog and
  // Dolphin's notes describe the hardware (facts only).
  uint f3 = SB(0xF1u);
  uint fsel = (f3 >> 21) & 7u;
  if (fsel >= 2u) {
    float fa = uintBitsToFloat(BP(0xEEu) << 12), fc = uintBitsToFloat((BP(0xF1u) & 0xFFFFFu) << 12);
    float ze;
    if (((f3 >> 20) & 1u) == 0u) {  // perspective
      // GXSetFog (0x8016EAA8) stores b = B_MAG * 2^(shift - 24) and A = a / 2^shift, so
      // ze = a / (b - z / 2^24) = A * 2^24 / (B_MAG - (z >> shift)).
      int bmag = int(BP(0xEFu) & 0xFFFFFFu), bsh = int(BP(0xF0u) & 31u);
      int den = bmag - (z >> bsh);
      ze = den != 0 ? fa * 16777216.0 / float(den) : 0.0;
    } else {
      ze = fa * float(z) / 16777215.0;
    }
    float f = clamp(ze - fc, 0.0, 1.0);
    if (fsel == 4u) f = 1.0 - exp2(-8.0 * f);
    else if (fsel == 5u) f = 1.0 - exp2(-8.0 * f * f);
    else if (fsel == 6u) f = exp2(-8.0 * (1.0 - f));
    else if (fsel == 7u) f = exp2(-8.0 * (1.0 - f) * (1.0 - f));
    int fi = int(round(f * 256.0));
    uint fcol = BP(0xF2u);
    ivec3 fogc = ivec3(int((fcol >> 16) & 255u), int((fcol >> 8) & 255u), int(fcol & 255u));
    outc.rgb = (outc.rgb * (256 - fi) + fogc * fi) >> 8;
#ifdef WRC_GBUF
    unlit = (unlit * (256 - fi) + fogc * fi) >> 8;
#endif
  }

#ifdef WRC_GBUF
  vec3 share = pc.rt_light != 0u ? clamp(vec3(unlit) / vec3(max(outc.rgb, ivec3(1))), 0.0, 1.0) : vec3(1.0);
#endif
  // EFB pixel format (BP 0x43 bits 0-2): 0 RGB8_Z24, 1 RGBA6_Z24, 2 RGB565_Z16.
  uint fmt = SB(0x43u) & 7u;
  if (fmt == 1u) outc = (outc >> 2) * 255 / 63;
  else if (fmt == 2u) outc = ivec4((outc.r >> 3) * 255 / 31, (outc.g >> 2) * 255 / 63, (outc.b >> 3) * 255 / 31, outc.a);
  // Formats without alpha keep the TEV alpha here: blending uses it as source alpha; the renderer
  // masks the alpha write and treats destination alpha as 1 for them.
  out_color = vec4(outc) / 255.0;
#ifdef WRC_GBUF
  // The vertex normal, turned to the side the triangle shows the viewer; the triangle's own
  // normal for draws without normals.
  vec3 ng = cross(dFdx(in_vp), dFdy(in_vp));
  ng = dot(ng, ng) > 0.0 ? normalize(ng) : vec3(0.0, 0.0, 1.0);
  if (dot(ng, in_vp) > 0.0) ng = -ng;
  vec3 n = (pc.flags & kHasNormal) != 0u && dot(in_vn, in_vn) > 1e-12 ? normalize(in_vn) : ng;
  if (dot(n, ng) < 0.0) n = -n;
  out_normal = vec4(n * 0.5 + 0.5, 1.0);
  out_share = vec4(share, float(pc.rt_light) / 255.0);
#ifdef WRC_MAT
  out_mat = vec4(float(pc.rt_mat & 255u), float((pc.rt_mat >> 8) & 255u), float((pc.rt_mat >> 16) & 255u), float(pc.rt_mat >> 24)) / 255.0;
#endif
#endif
}
