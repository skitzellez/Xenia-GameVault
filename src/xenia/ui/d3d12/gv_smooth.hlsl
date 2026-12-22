// Copyright (c) 2026 Skitzelles - part of Game Vault, https://github.com/skitzellez/xbox-game-vault
// Game Vault smooth motion: a picture between two of the game's pictures, for any moment between them.
//   cs_luma0  brightness at half size          cs_down   the next smaller level (half of the one before)
//   cs_coarse steps on the smallest level      cs_fine   steps on the next larger level, starting from the smaller one's
//   cs_smooth median of the steps              cs_mid    the picture
// A step is how far (source pixels) something moves from the older picture to the newer one. It is judged at the half
// way point (older at -step/2, newer at +step/2), so the result needs no holes filled.
Texture2D<float4> tex0 : register(t0);
Texture2D<float4> tex1 : register(t1);
Texture2D<float4> tex2 : register(t2);
Texture2D<float4> tex3 : register(t3);  // 1x1: the camera's step
Texture2D<float4> tex4 : register(t4);  // half size: what stays in place on the screen (text, maps), 0..1
RWTexture2D<float4> out0 : register(u0);
SamplerState lin : register(s0);
cbuffer C : register(b0) {
  float4 c0;  // xy: size of what is read (level or source), zw: 1 / that
  float4 c1;  // x: source pixels per pixel of this level, y: search reach (pixels of this level), z: phase 0..1, w: -
};
#ifndef GRID
#define GRID 4   // a step for each GRID x GRID pixels of a level
#endif

#ifndef LUMP
#define LUMP 0.6
#endif
float lum(float3 c) { return dot(c, float3(0.299, 0.587, 0.114)); }

[numthreads(8, 8, 1)] void cs_luma0(uint3 id : SV_DispatchThreadID) {
  float2 uv = (float2(id.xy) * 2.0 + 1.0) * c0.zw;
  out0[id.xy] = pow(max(lum(tex0.SampleLevel(lin, uv, 0).rgb), 0.0001), LUMP);
}

[numthreads(8, 8, 1)] void cs_down(uint3 id : SV_DispatchThreadID) {
  float2 uv = (float2(id.xy) * 2.0 + 1.0) * c0.zw;
  out0[id.xy] = tex0.SampleLevel(lin, uv, 0).r;
}

#ifndef UNSEEN
#define UNSEEN 0.1
#endif
#ifndef EDGE
#define EDGE 5.0
#endif
#ifndef GLOB
#define GLOB 0.9
#endif
#ifndef OCCL
#define OCCL 1.5
#endif
#ifndef HUDT
#define HUDT 0.5
#endif
#ifndef SAMEV
#define SAMEV 6.0
#endif
#ifndef HUDN
#define HUDN 6.0
#endif
#ifndef CUT
#define CUT 0.067
#endif
#ifndef BAD0
#define BAD0 9.0
#endif
#ifndef BAD1
#define BAD1 10.0
#endif
#ifndef WIDE
#define WIDE 2.5
#endif
#ifndef VOTE
#define VOTE 0.02
#endif
#ifndef SAME
#define SAME 0.5
#endif
#ifndef GOOD
#define GOOD 0.004
#endif
#ifndef CAMS
#define CAMS 4
#endif
#ifndef SCANC
#define SCANC 2
#endif
#ifndef SCANF
#define SCANF 2
#endif
#ifndef PREV
#define PREV 1
#endif
#ifndef HBIG
#define HBIG 0.02
#endif
#ifndef HTOL
#define HTOL 0.5
#endif
#ifndef HUP
#define HUP 0.3
#endif
#ifndef HDOWN
#define HDOWN 0.4
#endif
#ifndef HREST
#define HREST 0.8
#endif
#ifndef GAM
#define GAM 1
#endif
#ifndef NORM
#define NORM 0
#endif
#ifndef DARK
#define DARK 0.5
#endif
#ifndef FALL0
#define FALL0 0.5
#endif
#ifndef FALL1
#define FALL1 2.0
#endif
#ifndef STILL
#define STILL 0.9
#endif
// how badly step v (pixels of this level) fits around base: 8x8 pixels, every STEPth. Pairs with one side outside the
// picture do not count; the fewer count, the closer the result is to a fixed error (so steps from around win there).
float fit(float2 base, float2 v, int stride) {
  float e = 0, n = 0;
  for (int y = -2; y < 6; y += stride) for (int x = -2; x < 6; x += stride) {
    float2 q = base + float2(x, y), a = q - v * 0.5, b = q + v * 0.5;
    float ok = all(a > 0) && all(b > 0) && all(a < c0.xy) && all(b < c0.xy) ? 1 : 0;
    e += ok * abs(tex0.SampleLevel(lin, a * c0.zw, 0).r - tex1.SampleLevel(lin, b * c0.zw, 0).r);
    n += ok;
  }
  float all_n = 64.0 / (stride * stride);
  return (e + (all_n - n) * UNSEEN) / all_n;
}
#ifndef SHORT
#define SHORT 0.0001
#endif
//  // a small preference for short steps, per pixel of the level

[numthreads(8, 8, 1)] void cs_coarse(uint3 id : SV_DispatchThreadID) {
  float2 base = float2(id.xy) * GRID + 0.5;
  int r = (int)c1.y;
  float2 bv = 0; float best = fit(base, 0, SCANC) * 0.95;
  for (int y = -r; y <= r; y++) for (int x = -r; x <= r; x++) {
    float2 v = float2(x, y);
    float e = fit(base, v, SCANC) + SHORT * length(v);
    if (e < best) { best = e; bv = v; }
  }
  if (PREV) {
    float2 c = round(tex3.Load(int3(0, 0, 0)).xy / c1.x);
    if (dot(c, c) > 0.5) for (int y2 = -4; y2 <= 4; y2++) for (int x2 = -4; x2 <= 4; x2++) {
      float2 v = c + float2(x2, y2);
      if (all(abs(v) <= r)) continue;
      float e = fit(base, v, SCANC) + SHORT * length(v);
      if (e < best) { best = e; bv = v; }
    }
  }
  if (SCANC > 1) best = fit(base, bv, 1);
  out0[id.xy] = float4(bv * c1.x, best, 0);
}

[numthreads(8, 8, 1)] void cs_fine(uint3 id : SV_DispatchThreadID) {
  uint pw, ph; tex2.GetDimensions(pw, ph);
  float2 base = float2(id.xy) * GRID + 0.5;
  int2 parent = int2(id.xy >> 1);
  int2 side = int2(id.xy & 1) * 2 - 1;
  float2 bv = 0; float best = fit(base, 0, 2) * 0.95;
  // the smaller level's steps here and around
  static const int2 near5[5] = { int2(0, 0), int2(1, 0), int2(0, 1), int2(-1, 0), int2(0, -1) };
  for (int n = 0; n < 5; n++) {
    int2 p = clamp(parent + near5[n] * (n < 3 ? side : side * int2(1, 1)), int2(0, 0), int2(pw - 1, ph - 1));
    float2 v = tex2.Load(int3(p, 0)).xy / c1.x;
    float e = fit(base, v, 2) + SHORT * length(v);
    if (e < best) { best = e; bv = v; }
  }
  {
    float2 v = tex3.Load(int3(0, 0, 0)).xy / c1.x;
    float e = fit(base, v, 2) + SHORT * length(v);
    if (e < best) { best = e; bv = v; }
  }
  int r = (int)c1.y;
  float2 c = bv; best = fit(base, c, SCANF) + SHORT * length(c);
  if (best < GOOD) r = 0;
  for (int y = -r; y <= r; y++) for (int x = -r; x <= r; x++) {
    if (x == 0 && y == 0) continue;
    float2 v = c + float2(x, y);
    float e = fit(base, v, SCANF) + SHORT * length(v);
    if (e < best) { best = e; bv = v; }
  }
  if (c1.w > 0 && best >= GOOD) {   // half pixels on the last level
    c = bv;
    for (int k = 0; k < 8; k++) {
      static const int2 o[8] = { int2(-1,-1), int2(0,-1), int2(1,-1), int2(-1,0), int2(1,0), int2(-1,1), int2(0,1), int2(1,1) };
      float2 v = c + float2(o[k]) * 0.5;
      float e = fit(base, v, 1) + SHORT * length(v);
      if (e < best) { best = e; bv = v; }
    }
  }
  if (SCANF > 1) best = fit(base, bv, 1);
  out0[id.xy] = float4(bv * c1.x, best, 0);
}

// vector median of 3x3: the step whose distance to the others is smallest
[numthreads(8, 8, 1)] void cs_smooth(uint3 id : SV_DispatchThreadID) {
  uint w, h; tex0.GetDimensions(w, h);
  float3 v[9]; int i, k;
  for (i = 0; i < 9; i++) v[i] = tex0.Load(int3(clamp(int2(id.xy) + int2(i % 3 - 1, i / 3 - 1), int2(0, 0), int2(w - 1, h - 1)), 0)).xyz;
  float best = 1e9; float3 r = v[4];
  for (i = 0; i < 9; i++) {
    float d = 0;
    for (k = 0; k < 9; k++) d += length(v[i].xy - v[k].xy);
    if (i == 4) d *= 0.8;
    if (d < best) { best = d; r = v[i]; }
  }
  out0[id.xy] = float4(r.xy, v[4].z, 0);
}

// the camera's step: of all the steps found on a small level (tex2), the one that fits the whole picture best (tex0/tex1)
groupshared float2 g_best[64];
[numthreads(64, 1, 1)] void cs_camera(uint gi : SV_GroupIndex) {
  uint bw, bh; tex2.GetDimensions(bw, bh);
  float best = 1e9, which = 0;
  for (uint i = gi; i < bw * bh; i += 64) {
    float2 v = tex2.Load(int3(i % bw, i / bw, 0)).xy / c1.x;
    float e = 0, n = 0;
    for (float y = 1; y < c0.y; y += CAMS) for (float x = 1; x < c0.x; x += CAMS) {
      float2 a = float2(x, y) - v * 0.5, b = float2(x, y) + v * 0.5;
      if (any(a < 0) || any(b < 0) || any(a > c0.xy) || any(b > c0.xy)) continue;
      e += min(abs(tex0.SampleLevel(lin, a * c0.zw, 0).r - tex1.SampleLevel(lin, b * c0.zw, 0).r), 0.08); n += 1;
    }
    e = n > 0 ? e / n + 0.02 * (1 - n * (CAMS * CAMS) / (c0.x * c0.y)) : 1e8;
    if (e < best) { best = e; which = i; }
  }
  g_best[gi] = float2(best, which);
  float left = 0;   // how badly the steps found fit on average: high when the two pictures are of different scenes
  if (gi == 0) for (uint q = 0; q < bw * bh; q++) left += tex2.Load(int3(q % bw, q / bw, 0)).z;
  GroupMemoryBarrierWithGroupSync();
  if (gi == 0) {
    float2 r = g_best[0];
    for (int k = 1; k < 64; k++) if (g_best[k].x < r.x) r = g_best[k];
    uint w = (uint)r.y;
    out0[uint2(0, 0)] = float4(tex2.Load(int3(w % bw, w / bw, 0)).xy, r.x, left / (bw * bh));
  }
}

// What stays in place on the screen while the scenery moves (text, maps, bars): fine detail that is the same in both
// pictures at the same place, seen a few times in a row. tex0/tex1 half size brightness, tex2 the mask so far, tex4 steps.
[numthreads(8, 8, 1)] void cs_hud(uint3 id : SV_DispatchThreadID) {
  if (id.x >= (uint)c0.x || id.y >= (uint)c0.y) return;
  float2 p = float2(id.xy) + 0.5;
  float ma = 0, mb = 0;
  for (int y = -1; y <= 1; y++) for (int x = -1; x <= 1; x++) {
    ma += tex0.SampleLevel(lin, (p + float2(x, y) * 2) * c0.zw, 0).r; mb += tex1.SampleLevel(lin, (p + float2(x, y) * 2) * c0.zw, 0).r;
  }
  float ha = tex0.Load(int3(id.xy, 0)).r - ma / 9, hb = tex1.Load(int3(id.xy, 0)).r - mb / 9;
  float big = max(abs(ha), abs(hb)), old = tex2.Load(int3(id.xy, 0)).r;
  float cam = length(tex3.Load(int3(0, 0, 0)).xy);
  float r = old;
  if (cam > 4) {   // nothing to learn while the picture stands still
    if (big > HBIG) r = abs(ha - hb) < big * HTOL ? old + HUP : old * HDOWN;
    else r = old * HREST;
  }
  out0[id.xy] = saturate(r);
}
// the mask made wider (13x13), so that the space between letters belongs to it
[numthreads(8, 8, 1)] void cs_widen(uint3 id : SV_DispatchThreadID) {
  if (id.x >= (uint)c0.x || id.y >= (uint)c0.y) return;
  float n = 0;
  for (int y = -3; y <= 3; y++) for (int x = -3; x <= 3; x++) {
    float h = tex0.SampleLevel(lin, (float2(id.xy) + 0.5 + float2(x, y) * 1.0) * c0.zw, 0).r;
    n += h > 0.75 ? 1 : 0;
  }
  out0[id.xy] = saturate(n / HUDN);
}

// c0.xy source size. tex0 older, tex1 newer, tex2 steps (one per CELL x CELL source pixels), tex3 camera, tex4 mask
#define CELL 8.0
[numthreads(8, 8, 1)] void cs_mid(uint3 id : SV_DispatchThreadID) {
  if (id.x >= (uint)c0.x || id.y >= (uint)c0.y) return;
  uint bw, bh; tex2.GetDimensions(bw, bh);
  int2 btop = int2(bw - 1, bh - 1);
  float2 p = float2(id.xy) + 0.5;
  float t = c1.z;
  if (tex3.Load(int3(0, 0, 0)).w > CUT) { out0[id.xy] = tex1.Load(int3(id.xy, 0)); return; }
  int2 b0 = int2(floor(p / CELL));
  float hud = tex4.SampleLevel(lin, p * c0.zw, 0).r;
  float bestE = 1e9; float3 A = 0, B = 0;
  float2 seen[11]; int seen_n = 0;
  static const int order[11] = { 4, 9, 10, 1, 3, 5, 7, 0, 2, 6, 8 };
  for (int turn = 0; turn < 11; turn++) {
    int n = order[turn];
    float2 v = n == 10 ? tex3.Load(int3(0, 0, 0)).xy : 0;
    if (n < 9) v = tex2.Load(int3(clamp(b0 + int2(n % 3 - 1, n / 3 - 1), int2(0, 0), btop), 0)).xy;
    bool old = false;
    for (int q = 0; q < seen_n; q++) { float2 d = v - seen[q]; old = old || dot(d, d) < SAME * SAME; }
    if (old) continue;
    seen[seen_n++] = v;
    float2 pa = p - v * t, pb = p + v * (1 - t);
    float e = 0, light = 0; float3 a0 = 0, b1 = 0;
    bool ina = all(pa > 0) && all(pa < c0.xy), inb = all(pb > 0) && all(pb < c0.xy);
    [unroll] for (int k = 0; k < 5; k++) {
      static const float2 o[5] = { float2(0, 0), float2(-WIDE, -WIDE), float2(WIDE, -WIDE), float2(-WIDE, WIDE), float2(WIDE, WIDE) };
      float3 a = tex0.SampleLevel(lin, (pa + o[k]) * c0.zw, 0).rgb;
      float3 b = tex1.SampleLevel(lin, (pb + o[k]) * c0.zw, 0).rgb;
      float3 da3 = GAM ? abs(sqrt(a) - sqrt(b)) : abs(a - b);
      e += dot(da3, float3(1, 1, 1)) * (k == 0 ? 2.0 : 1.0) / (NORM > 0 ? NORM + dot(a + b, float3(0.33, 0.33, 0.33)) : 1.0);
      light += dot(a + b, float3(0.16, 0.16, 0.16));
      if (k == 0) { a0 = a; b1 = b; }
    }
    if (n != 9 && dot(v, v) > 4) {   // something that stays in place covers it there
      if (tex4.SampleLevel(lin, pa * c0.zw, 0).r > HUDT) ina = false;
      if (tex4.SampleLevel(lin, pb * c0.zw, 0).r > HUDT) inb = false;
    }
    if (ina && inb && e > OCCL) {   // covered on one side by something that moves another way?
      float da = length(tex2.Load(int3(clamp(int2(pa / CELL), int2(0, 0), btop), 0)).xy - v);
      float db = length(tex2.Load(int3(clamp(int2(pb / CELL), int2(0, 0), btop), 0)).xy - v);
      if (da > SAMEV && db < SAMEV) ina = false;
      else if (db > SAMEV && da < SAMEV) inb = false;
    }
    if (!ina || !inb) { e = min(e, EDGE); if (ina) b1 = a0; else if (inb) a0 = b1; else e = 9; }
    if (n < 9 && n != 4) e += VOTE * length(p / CELL - (b0 + int2(n % 3 - 1, n / 3 - 1)) - 0.5);
    e += DARK * saturate(1 - light / 5 / 0.15);
    if (n == 9) e *= STILL;
    if (n == 10) e *= GLOB;
    if (e < bestE) { bestE = e; A = a0; B = b1; }
  }
  float3 r = lerp(A, B, t);
  if (FALL1 < 90) {   // nothing fits here: a soft picture along the steps around instead of puzzle pieces
    float2 vs = tex2.SampleLevel(lin, p * c0.zw, 0).xy;
    float2 sa = p - vs * t, sb = p + vs * (1 - t);
    // a side outside the picture or under something that stays in place says nothing
    float wa = all(sa > 0) && all(sa < c0.xy) ? (1 - t) * saturate(1 - tex4.SampleLevel(lin, sa * c0.zw, 0).r / HUDT) : 0;
    float wb = all(sb > 0) && all(sb < c0.xy) ? t * saturate(1 - tex4.SampleLevel(lin, sb * c0.zw, 0).r / HUDT) : 0;
    float3 soft = (tex0.SampleLevel(lin, sa * c0.zw, 0).rgb * wa + tex1.SampleLevel(lin, sb * c0.zw, 0).rgb * wb +
                   lerp(tex0.Load(int3(id.xy, 0)).rgb, tex1.Load(int3(id.xy, 0)).rgb, t) * 0.02) / (wa + wb + 0.02);
    r = lerp(r, soft, saturate((bestE - FALL0) / (FALL1 - FALL0)));
  }
  // where the steps around fit badly nothing is known about the motion: the newer picture as it is, no puzzle
  float bad = 0;
  for (int m = 0; m < 9; m++) bad += tex2.Load(int3(clamp(b0 + int2(m % 3 - 1, m / 3 - 1) * 2, int2(0, 0), btop), 0)).z / 9;
  float3 now = tex1.Load(int3(id.xy, 0)).rgb;
  r = lerp(r, now, saturate((bad - BAD0) / (BAD1 - BAD0)));
  if (hud > 0) r = lerp(r, lerp(tex0.Load(int3(id.xy, 0)).rgb, tex1.Load(int3(id.xy, 0)).rgb, t), saturate(hud * 1.5));
  out0[id.xy] = float4(r, 1);
}
