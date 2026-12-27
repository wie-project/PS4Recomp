// Shaders of the frame generation motion search (ps4_framegen.h). Compiled at run time.
//   fg_resize : the presented picture (any size) -> working colour (bilinear)
//   fg_luma   : working colour -> level 1 luma (half size, 2 x 2 box)
//   fg_down   : level n luma -> level n+1 (2 x 2 box)
//   fg_search : block matching at one level around 2x the coarser level's vector (or 0 at the
//               coarsest); the vector is prev - cur in that level's pixels; sub-pixel by a parabola
//               fit at level 1; a zero-motion candidate is always tried (HUD, static screens)
//   fg_median : 3 x 3 median of a vector field (per component)
//   fg_motion : level 1 vectors -> working-size motion texture (bilinear, x2: working pixels)
#pragma once

#define PS4_FRAMEGEN_MSL                                                                                       \
    "#include <metal_stdlib>\n"                                                                                \
    "using namespace metal;\n"                                                                                 \
    "constexpr sampler fg_lin(filter::linear, address::clamp_to_edge, coord::normalized);\n"                  \
    "kernel void fg_resize(texture2d<float, access::sample> src [[texture(0)]],\n"                             \
    "                      texture2d<float, access::write> dst [[texture(1)]], uint2 g [[thread_position_in_grid]]) {\n" \
    "  if (g.x >= dst.get_width() || g.y >= dst.get_height()) return;\n"                                       \
    "  float2 uv = (float2(g) + 0.5) / float2(dst.get_width(), dst.get_height());\n"                           \
    "  dst.write(float4(src.sample(fg_lin, uv).rgb, 1.0), g);\n"                                               \
    "}\n"                                                                                                      \
    "kernel void fg_luma(texture2d<float, access::sample> col [[texture(0)]],\n"                               \
    "                    texture2d<half, access::write> dst [[texture(1)]], uint2 g [[thread_position_in_grid]]) {\n" \
    "  if (g.x >= dst.get_width() || g.y >= dst.get_height()) return;\n"                                       \
    "  float2 uv = (float2(g) * 2.0 + 1.0) / float2(col.get_width(), col.get_height());\n"                     \
    "  float3 c = col.sample(fg_lin, uv).rgb;\n"                                                               \
    "  dst.write(half4(half(dot(c, float3(0.299, 0.587, 0.114)))), g);\n"                                       \
    "}\n"                                                                                                      \
    "kernel void fg_down(texture2d<half, access::read> src [[texture(0)]],\n"                                  \
    "                    texture2d<half, access::write> dst [[texture(1)]], uint2 g [[thread_position_in_grid]]) {\n" \
    "  if (g.x >= dst.get_width() || g.y >= dst.get_height()) return;\n"                                       \
    "  uint2 m = uint2(src.get_width() - 1, src.get_height() - 1);\n"                                         \
    "  uint2 b = g * 2;\n"                                                                                     \
    "  half s = src.read(min(b, m)).x + src.read(min(b + uint2(1, 0), m)).x +\n"                               \
    "           src.read(min(b + uint2(0, 1), m)).x + src.read(min(b + uint2(1, 1), m)).x;\n"                  \
    "  dst.write(half4(s * 0.25h), g);\n"                                                                      \
    "}\n"                                                                                                      \
    "struct FgSearch { int radius; int window; int prior; int subpixel; float lambda; float zero_bias; };\n"   \
    "static float fg_sad(texture2d<half, access::read> prev, thread const half *c, int2 g, int2 d, int w, int2 m) {\n" \
    "  float s = 0.0; int n = 0;\n"                                                                            \
    "  for (int y = -w; y <= w; y++) for (int x = -w; x <= w; x++) {\n"                                        \
    "    int2 q = clamp(g + d + int2(x, y), int2(0), m);\n"                                                    \
    "    s += abs(float(prev.read(uint2(q)).x) - float(c[n++]));\n"                                           \
    "  }\n"                                                                                                    \
    "  return s;\n"                                                                                            \
    "}\n"                                                                                                      \
    "kernel void fg_search(texture2d<half, access::read> cur [[texture(0)]],\n"                                \
    "                      texture2d<half, access::read> prev [[texture(1)]],\n"                               \
    "                      texture2d<half, access::read> coarse [[texture(2)]],\n"                             \
    "                      texture2d<half, access::write> flow [[texture(3)]],\n"                              \
    "                      constant FgSearch &p [[buffer(0)]], uint2 gid [[thread_position_in_grid]]) {\n"      \
    "  if (gid.x >= cur.get_width() || gid.y >= cur.get_height()) return;\n"                                   \
    "  int2 g = int2(gid); int2 m = int2(cur.get_width() - 1, cur.get_height() - 1);\n"                       \
    "  float2 pred = float2(0.0);\n"                                                                           \
    "  if (p.prior) {\n"                                                                                       \
    "    uint2 cg = min(gid / 2, uint2(coarse.get_width() - 1, coarse.get_height() - 1));\n"                   \
    "    pred = 2.0 * float2(coarse.read(cg).xy);\n"                                                           \
    "  }\n"                                                                                                    \
    "  int2 pi = int2(round(pred));\n"                                                                         \
    "  const int w = min(p.window, 2);\n"                                                                      \
    "  half c[25]; int n = 0;\n"                                                                               \
    "  for (int y = -w; y <= w; y++) for (int x = -w; x <= w; x++) c[n++] = cur.read(uint2(clamp(g + int2(x, y), int2(0), m))).x;\n" \
    "  float best = fg_sad(prev, c, g, int2(0), w, m) * (1.0 - p.zero_bias) + p.lambda * (abs(pred.x) + abs(pred.y));\n" \
    "  int2 bd = int2(0);\n"                                                                                   \
    "  for (int dy = -p.radius; dy <= p.radius; dy++) for (int dx = -p.radius; dx <= p.radius; dx++) {\n"     \
    "    int2 d = pi + int2(dx, dy);\n"                                                                        \
    "    if (d.x == 0 && d.y == 0) continue;\n"                                                                \
    "    float s = fg_sad(prev, c, g, d, w, m) + p.lambda * (abs(float(d.x) - pred.x) + abs(float(d.y) - pred.y));\n" \
    "    if (s < best) { best = s; bd = d; }\n"                                                                \
    "  }\n"                                                                                                    \
    "  float2 v = float2(bd);\n"                                                                               \
    "  if (p.subpixel) {\n"                                                                                    \
    "    float c0 = fg_sad(prev, c, g, bd, w, m);\n"                                                           \
    "    float xl = fg_sad(prev, c, g, bd + int2(-1, 0), w, m), xr = fg_sad(prev, c, g, bd + int2(1, 0), w, m);\n" \
    "    float yu = fg_sad(prev, c, g, bd + int2(0, -1), w, m), yd = fg_sad(prev, c, g, bd + int2(0, 1), w, m);\n" \
    "    float dxn = xl - 2.0 * c0 + xr, dyn = yu - 2.0 * c0 + yd;\n"                                         \
    "    if (dxn > 1e-4) v.x += clamp(0.5 * (xl - xr) / dxn, -0.5, 0.5);\n"                                    \
    "    if (dyn > 1e-4) v.y += clamp(0.5 * (yu - yd) / dyn, -0.5, 0.5);\n"                                    \
    "  }\n"                                                                                                    \
    "  flow.write(half4(half2(v), 0.0h, 0.0h), gid);\n"                                                        \
    "}\n"                                                                                                      \
    "static half fg_med9(thread half *a) {\n"                                                                  \
    "  for (int i = 0; i < 5; i++) for (int j = i + 1; j < 9; j++) if (a[j] < a[i]) { half t = a[i]; a[i] = a[j]; a[j] = t; }\n" \
    "  return a[4];\n"                                                                                         \
    "}\n"                                                                                                      \
    "kernel void fg_median(texture2d<half, access::read> src [[texture(0)]],\n"                                \
    "                      texture2d<half, access::write> dst [[texture(1)]], uint2 gid [[thread_position_in_grid]]) {\n" \
    "  if (gid.x >= src.get_width() || gid.y >= src.get_height()) return;\n"                                   \
    "  int2 g = int2(gid); int2 m = int2(src.get_width() - 1, src.get_height() - 1);\n"                       \
    "  half xs[9], ys[9]; int n = 0;\n"                                                                        \
    "  for (int y = -1; y <= 1; y++) for (int x = -1; x <= 1; x++) {\n"                                        \
    "    half2 v = src.read(uint2(clamp(g + int2(x, y), int2(0), m))).xy; xs[n] = v.x; ys[n] = v.y; n++;\n"    \
    "  }\n"                                                                                                    \
    "  dst.write(half4(fg_med9(xs), fg_med9(ys), 0.0h, 0.0h), gid);\n"                                         \
    "}\n"                                                                                                      \
    "kernel void fg_motion(texture2d<float, access::sample> flow [[texture(0)]],\n"                            \
    "                      texture2d<float, access::write> mv [[texture(1)]], constant float2 &scale [[buffer(0)]],\n" \
    "                      uint2 g [[thread_position_in_grid]]) {\n"                                           \
    "  if (g.x >= mv.get_width() || g.y >= mv.get_height()) return;\n"                                         \
    "  float2 uv = (float2(g) + 0.5) / float2(mv.get_width(), mv.get_height());\n"                             \
    "  mv.write(float4(flow.sample(fg_lin, uv).xy * scale, 0.0, 0.0), g);\n"                                   \
    "}\n"
