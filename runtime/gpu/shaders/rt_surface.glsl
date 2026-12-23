// The normal a reflection is taken about (rt_refl_trace.comp, rt_ao_apply.comp). Included after the
// push constants (pc.proj0, proj1, vp, inv_scale, up) and depth_tex (internal resolution).
//
// The game's vertex normals are made for its lighting, not for mirrors. On floors they lean a few
// degrees from tile to tile, and some are bent on purpose: a stretch of the marble floor in level
// 04_01 has normals that point down and lean up to 64 degrees along the corridor (they shape the
// game's own gloss, a lit-sphere lookup). Mirror rays about those went into the floor: a pale,
// leaf-shaped patch of the floor's own texture in its reflection (live run visrefl5).
// So the surface's own orientation is taken from the depth picture around the pixel:
//   - it faces up: the reflection is about the world's up direction (floors are flat);
//   - else the vertex normal (smooth shading of columns and other curved things). Taking the
//     surface's orientation wherever the vertex normal is far off it was tried and dropped: the
//     rounded corners of the train in level 01_04 are few flat faces with smooth normals, and
//     mirrored the lit advertisement in speckles.
// At an edge (the two sides of the pixel disagree) the depth picture says nothing: vertex normal.

// View-space position of an internal-resolution pixel; z = 1 where nothing was drawn.
vec3 rt_view_pos(ivec2 fp) {
  ivec2 q = clamp(fp, ivec2(0), textureSize(depth_tex, 0) - 1);
  float d = texelFetch(depth_tex, q, 0).r;
  float den = d - pc.proj1.w + pc.proj1.z * pc.proj1.x;
  if (d >= 1.0 || den > -1e-9) return vec3(0.0, 0.0, 1.0);
  float z = -pc.proj1.z * pc.proj1.y / den;
  vec2 e = (vec2(q) + 0.5) * pc.inv_scale;  // EFB pixel coordinate
  return vec3(((e.x - pc.vp.z) / pc.vp.x * -z - pc.proj0.y * z) / pc.proj0.x,
              ((e.y - pc.vp.w) / pc.vp.y * -z - pc.proj0.w * z) / pc.proj0.z, z);
}

// fp: the pixel, P: its view-space position, n: its vertex normal, facing the viewer.
vec3 rt_refl_normal(ivec2 fp, vec3 P, vec3 n) {
  vec3 up = pc.up.xyz;
  vec3 l = rt_view_pos(fp - ivec2(1, 0)), r = rt_view_pos(fp + ivec2(1, 0));
  vec3 t = rt_view_pos(fp - ivec2(0, 1)), b = rt_view_pos(fp + ivec2(0, 1));
  if (l.z < 0.0 && r.z < 0.0 && t.z < 0.0 && b.z < 0.0) {
    vec3 n0 = cross(P - l, P - t), n1 = cross(r - P, b - P);
    float l0 = dot(n0, n0), l1 = dot(n1, n1);
    if (l0 > 0.0 && l1 > 0.0) {
      n0 *= inversesqrt(l0);
      n1 *= inversesqrt(l1);
      if (dot(n0, n1) > 0.98) {
        vec3 ng = normalize(n0 + n1);
        if (dot(ng, P) > 0.0) ng = -ng;
        if (dot(ng, up) > 0.97) return up;
      }
    }
  }
  return dot(n, up) > 0.97 ? up : n;
}
