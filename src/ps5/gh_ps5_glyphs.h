// PlayStation button icons. The game draws its Xbox icons from a 2048x2225 ARGB4444 font atlas that it
// loads into guest memory. This draws PlayStation icons over the Xbox ones in place (same boxes), only
// where the box still holds the original Xbox artwork.
#pragma once
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace gh_ps5 {
namespace glyphs {

struct Box { int x, y, w, h; uint64_t hash; char kind; };  // kind: 'c' cross, 'o' circle, 's' square, 't' triangle, 1-4 L1 R1 L2 R2

constexpr int kAtlasW = 2048;
// Boxes of the Xbox icons (found by dumping the atlas) and the hash of their original bytes.
constexpr Box kBoxes[] = {
    {126, 50, 22, 22, 0xcb0d5fc792549830ull, 'c'},  // A  -> Cross
    {151, 50, 22, 22, 0xe82859e3f3d12785ull, 'o'},  // B  -> Circle
    {176, 50, 22, 22, 0x7c756ccbefad0709ull, 's'},  // X  -> Square
    {201, 50, 22, 22, 0x9b164a0d8a976592ull, 't'},  // Y  -> Triangle
    {228, 51, 19, 21, 0xf0184b4fc153e2bfull, '3'},  // LT -> L2
    {252, 51, 19, 21, 0x6bbe29cfbf685af3ull, '4'},  // RT -> R2
    {276, 54, 22, 14, 0xb78f92143b9d415bull, '1'},  // LB -> L1
    {301, 54, 22, 14, 0xb22145824a08c28dull, '2'},  // RB -> R1
    {327, 50, 20, 21, 0x268bcd579c6648a1ull, 'p'},  // START -> OPTIONS (three lines)
    {352, 50, 21, 21, 0x3d7432e094dd69d9ull, 'k'},  // BACK -> touchpad
};

inline uint64_t Fnv(const uint8_t* p, size_t n, uint64_t h = 0xcbf29ce484222325ull) {
  for (size_t i = 0; i < n; ++i) { h ^= p[i]; h *= 0x100000001b3ull; }
  return h;
}

struct Rgb { float r, g, b; };

inline float DistSeg(float px, float py, float ax, float ay, float bx, float by) {
  const float dx = bx - ax, dy = by - ay;
  float t = ((px - ax) * dx + (py - ay) * dy) / (dx * dx + dy * dy);
  t = t < 0 ? 0 : (t > 1 ? 1 : t);
  const float cx = ax + t * dx - px, cy = ay + t * dy - py;
  return std::sqrt(cx * cx + cy * cy);
}

inline bool InTri(float px, float py) {
  const float v[3][2] = {{0, -6.0f}, {5.6f, 4.2f}, {-5.6f, 4.2f}};
  bool neg = false, pos = false;
  for (int i = 0; i < 3; ++i) {
    const int j = (i + 1) % 3;
    const float d = (v[j][0] - v[i][0]) * (py - v[i][1]) - (v[j][1] - v[i][1]) * (px - v[i][0]);
    neg |= d < 0;
    pos |= d > 0;
  }
  return !(neg && pos);
}

// One face-button icon: a dark disc with a light rim and a coloured symbol. Returns ARGB4444 texels.
inline void RenderFace(char kind, int w, int h, uint16_t* out) {
  const float cx = w * 0.5f, cy = h * 0.5f, rad = w * 0.5f - 0.3f;
  Rgb sym{};
  switch (kind) {
    case 'c': sym = {0.45f, 0.65f, 1.0f}; break;
    case 'o': sym = {1.0f, 0.38f, 0.38f}; break;
    case 's': sym = {0.95f, 0.58f, 0.85f}; break;
    default: sym = {0.35f, 0.9f, 0.6f}; break;
  }
  constexpr int S = 4;
  for (int y = 0; y < h; ++y) {
    for (int x = 0; x < w; ++x) {
      float a = 0, r = 0, g = 0, b = 0;
      for (int sy = 0; sy < S; ++sy) {
        for (int sx = 0; sx < S; ++sx) {
          const float px = x + (sx + 0.5f) / S - cx, py = y + (sy + 0.5f) / S - cy;
          const float d = std::sqrt(px * px + py * py);
          if (d > rad) continue;
          Rgb c;
          if (d > rad - 1.3f) c = {0.72f, 0.72f, 0.76f};  // rim
          else { const float t = (py / rad + 1) * 0.5f; const float v = 0.30f - 0.16f * t; c = {v, v, v + 0.03f}; }
          bool on = false;
          switch (kind) {
            case 'c': on = (std::fabs(px - py) < 1.15f || std::fabs(px + py) < 1.15f) && std::fabs(px) < 5.3f && std::fabs(py) < 5.3f; break;
            case 'o': on = std::fabs(d - 5.0f) < 1.05f; break;
            case 's': on = std::fmax(std::fabs(px), std::fabs(py)) < 5.0f && std::fmax(std::fabs(px), std::fabs(py)) > 3.0f; break;
            default: {
              if (InTri(px, py)) {
                const float v[3][2] = {{0, -6.0f}, {5.6f, 4.2f}, {-5.6f, 4.2f}};
                float m = 99;
                for (int i = 0; i < 3; ++i) m = std::fmin(m, DistSeg(px, py, v[i][0], v[i][1], v[(i + 1) % 3][0], v[(i + 1) % 3][1]));
                on = m < 1.9f;
              }
            }
          }
          if (on) c = sym;
          a += 1; r += c.r; g += c.g; b += c.b;
        }
      }
      const float n = S * S;
      uint16_t px = 0;
      if (a > 0) {
        const int A = int(a / n * 15 + 0.5f), R = int(r / a * 15 + 0.5f), G = int(g / a * 15 + 0.5f), B = int(b / a * 15 + 0.5f);
        px = uint16_t(A << 12 | R << 8 | G << 4 | B);
      }
      out[y * w + x] = px;
    }
  }
}

// 5x7 glyphs for "L", "R", "1", "2".
inline const uint8_t* Font(char c) {
  static const uint8_t L[7] = {16, 16, 16, 16, 16, 16, 31}, R[7] = {30, 17, 17, 30, 20, 18, 17},
                       N1[7] = {4, 12, 4, 4, 4, 4, 14}, N2[7] = {14, 17, 1, 2, 4, 8, 31};
  return c == 'L' ? L : c == 'R' ? R : c == '1' ? N1 : N2;
}

// Shoulder / trigger icon: light rounded plate with dark text "L1" "R1" "L2" "R2". kind '1'..'4' = L1 R1 L2 R2.
inline void RenderShoulder(char kind, int w, int h, uint16_t* out) {
  const char t0 = (kind == '1' || kind == '3') ? 'L' : 'R';
  const char t1 = (kind == '1' || kind == '2') ? '1' : '2';
  const float scale = h > 16 ? 1.35f : 1.25f;
  const float tw = (5 + 1 + 5) * scale, th = 7 * scale;
  const float ox = (w - tw) * 0.5f, oy = (h - th) * 0.5f;
  const float rr = 4.0f;
  constexpr int S = 4;
  for (int y = 0; y < h; ++y) {
    for (int x = 0; x < w; ++x) {
      float a = 0, v = 0;
      for (int sy = 0; sy < S; ++sy) {
        for (int sx = 0; sx < S; ++sx) {
          const float px = x + (sx + 0.5f) / S, py = y + (sy + 0.5f) / S;
          // rounded rectangle
          const float qx = std::fmax(std::fabs(px - w * 0.5f) - (w * 0.5f - rr), 0.f), qy = std::fmax(std::fabs(py - h * 0.5f) - (h * 0.5f - rr), 0.f);
          const float d = std::sqrt(qx * qx + qy * qy);
          if (d > rr) continue;
          float c = d > rr - 1.2f ? 0.45f : 0.86f - 0.18f * (py / h);
          const float fx = (px - ox) / scale, fy = (py - oy) / scale;
          if (fy >= 0 && fy < 7) {
            int col = -1; char ch = 0;
            if (fx >= 0 && fx < 5) { col = int(fx); ch = t0; }
            else if (fx >= 6 && fx < 11) { col = int(fx) - 6; ch = t1; }
            if (col >= 0 && (Font(ch)[int(fy)] >> (4 - col) & 1)) c = 0.12f;
          }
          a += 1; v += c;
        }
      }
      uint16_t px = 0;
      if (a > 0) {
        const int A = int(a / (S * S) * 15 + 0.5f), V = int(v / a * 15 + 0.5f);
        px = uint16_t(A << 12 | V << 8 | V << 4 | V);
      }
      out[y * w + x] = px;
    }
  }
}

// OPTIONS ('p': three bars) and touchpad ('k': wide pad with a centre divider) icons.
inline void RenderPlate(char kind, int w, int h, uint16_t* out) {
  const float pw = kind == 'k' ? w - 1.0f : w * 0.75f, ph = kind == 'k' ? h * 0.62f : h * 0.62f;
  const float cx = w * 0.5f, cy = h * 0.5f, rr = 3.5f;
  constexpr int S = 4;
  for (int y = 0; y < h; ++y) {
    for (int x = 0; x < w; ++x) {
      float a = 0, v = 0;
      for (int sy = 0; sy < S; ++sy) {
        for (int sx = 0; sx < S; ++sx) {
          const float px = x + (sx + 0.5f) / S - cx, py = y + (sy + 0.5f) / S - cy;
          const float qx = std::fmax(std::fabs(px) - (pw * 0.5f - rr), 0.f), qy = std::fmax(std::fabs(py) - (ph * 0.5f - rr), 0.f);
          const float d = std::sqrt(qx * qx + qy * qy);
          if (d > rr) continue;
          float c = d > rr - 1.2f ? 0.75f : 0.22f;
          if (kind == 'k') { if (std::fabs(px) < 0.6f) c = 0.6f; }
          else {
            const float ay = std::fabs(py);
            if (std::fabs(px) < pw * 0.5f - 3.0f && (std::fabs(ay - 2.6f) < 0.8f || ay < 0.8f)) c = 0.9f;
          }
          a += 1; v += c;
        }
      }
      uint16_t px = 0;
      if (a > 0) {
        const int A = int(a / (S * S) * 15 + 0.5f), V = int(v / a * 15 + 0.5f);
        px = uint16_t(A << 12 | V << 8 | V << 4 | V);
      }
      out[y * w + x] = px;
    }
  }
}

// Replaces every Xbox icon box found unchanged in the atlas. `read` copies guest bytes safely; `write` stores them.
// Returns the number of boxes replaced.
template <typename ReadFn, typename WriteFn>
int PatchAtlas(ReadFn read, WriteFn write) {
  int done = 0;
  std::vector<uint8_t> raw;
  std::vector<uint16_t> px;
  for (const Box& b : kBoxes) {
    raw.resize(size_t(b.w) * b.h * 2);
    bool ok = true;
    for (int r = 0; r < b.h && ok; ++r) ok = read((uint64_t(b.y + r) * kAtlasW + b.x) * 2, raw.data() + size_t(r) * b.w * 2, b.w * 2);
    if (!ok || Fnv(raw.data(), raw.size()) != b.hash) continue;
    px.assign(size_t(b.w) * b.h, 0);
    if (b.kind == 'c' || b.kind == 'o' || b.kind == 's' || b.kind == 't') RenderFace(b.kind, b.w, b.h, px.data());
    else if (b.kind == 'p' || b.kind == 'k') RenderPlate(b.kind, b.w, b.h, px.data());
    else RenderShoulder(b.kind, b.w, b.h, px.data());
    for (int r = 0; r < b.h; ++r) {
      uint8_t line[64];
      for (int x = 0; x < b.w; ++x) { line[x * 2] = uint8_t(px[r * b.w + x] >> 8); line[x * 2 + 1] = uint8_t(px[r * b.w + x]); }
      write((uint64_t(b.y + r) * kAtlasW + b.x) * 2, line, b.w * 2);
    }
    ++done;
  }
  return done;
}

}  // namespace glyphs
}  // namespace gh_ps5
