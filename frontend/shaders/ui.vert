// Launcher UI (frontend/vk_ui.cpp): one pipeline for every shape. Positions in window pixels.
#version 450

layout(push_constant) uniform PC {
  vec2 viewport;  // window size in pixels
  float time;     // seconds since start
  float scale;    // UI scale (window pixels per layout unit)
} pc;

layout(location = 0) in vec2 in_pos;
layout(location = 1) in vec2 in_uv;
layout(location = 2) in vec4 in_color;
layout(location = 3) in vec4 in_p;  // x = mode, then per-mode parameters
layout(location = 4) in vec4 in_q;

layout(location = 0) out vec2 v_uv;
layout(location = 1) out vec4 v_color;
layout(location = 2) flat out vec4 v_p;
layout(location = 3) flat out vec4 v_q;
layout(location = 4) out vec2 v_px;

void main() {
  v_uv = in_uv;
  v_color = in_color;
  v_p = in_p;
  v_q = in_q;
  v_px = in_pos;
  gl_Position = vec4(in_pos / pc.viewport * 2.0 - 1.0, 0.0, 1.0);
}
