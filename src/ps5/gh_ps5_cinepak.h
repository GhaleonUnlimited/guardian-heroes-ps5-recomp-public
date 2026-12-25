// Sega FILM (.cpk) demuxer and Cinepak video decoder, used to play the Saturn opening movie on the PS5.
// No platform dependencies: the same header is tested on a PC against ffmpeg's output.
#pragma once
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace gh_ps5 {
namespace cpk {

inline uint32_t Rb32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
inline uint32_t Rb16(const uint8_t* p) { return uint32_t(p[0]) << 8 | p[1]; }
inline uint8_t Clip(int v) { return v < 0 ? 0 : (v > 255 ? 255 : uint8_t(v)); }

struct Sample { uint32_t offset, length; bool audio; };

// Demuxer over a whole file held in memory.
struct Film {
  std::vector<uint8_t> data;
  std::vector<Sample> samples;
  uint32_t header_len = 0, width = 0, height = 0, rate = 0, channels = 0, bits = 0;
  uint32_t timebase = 600, frame_dur = 50;
  size_t video_count = 0;

  bool Parse() {
    if (data.size() < 0x40 || memcmp(data.data(), "FILM", 4) != 0) return false;
    header_len = Rb32(&data[4]);
    size_t p = 16;
    if (memcmp(&data[p], "FDSC", 4) != 0) return false;
    const uint32_t fdsc = Rb32(&data[p + 4]);
    height = Rb32(&data[p + 12]);
    width = Rb32(&data[p + 16]);
    channels = data[p + 21];
    bits = data[p + 22];
    rate = Rb16(&data[p + 24]);
    p += fdsc;
    if (memcmp(&data[p], "STAB", 4) != 0) return false;
    timebase = Rb32(&data[p + 8]);
    const uint32_t n = Rb32(&data[p + 12]);
    if (p + 16 + size_t(n) * 16 > data.size()) return false;
    samples.clear();
    for (uint32_t i = 0; i < n; ++i) {
      const uint8_t* e = &data[p + 16 + size_t(i) * 16];
      Sample s{Rb32(e) + header_len, Rb32(e + 4), Rb32(e + 8) == 0xFFFFFFFFu};
      if (size_t(s.offset) + s.length > data.size()) return false;
      if (!s.audio) { ++video_count; frame_dur = Rb32(e + 12); }
      samples.push_back(s);
    }
    return true;
  }
};

struct Entry { uint8_t rgb[4][3]; };  // four pixels of a 2x2 block

struct Strip {
  Entry v1[256], v4[256];
};

class Decoder {
 public:
  void Init(int w, int h) {
    w_ = w; h_ = h;
    frame_.assign(size_t(w) * h * 3, 0);
    memset(strips_, 0, sizeof(strips_));
  }
  const uint8_t* rgb() const { return frame_.data(); }  // w*h*3

  // One Sega FILM video sample (frame header has 2 extra bytes).
  bool Decode(const uint8_t* d, size_t n) {
    if (n < 12) return false;
    const uint8_t flags = d[0];
    const int strips = int(Rb16(d + 8));
    if (strips > kMaxStrips) return false;
    const uint8_t* p = d + 12;
    const uint8_t* end = d + n;
    int y0 = 0;
    for (int i = 0; i < strips; ++i) {
      if (p + 12 > end) return false;
      const uint32_t id = Rb16(p), size = Rb16(p + 2);
      if ((id != 0x1000 && id != 0x1100) || size < 12 || p + size > end) return false;
      const int sh = int(Rb16(p + 8)) - int(Rb16(p + 4));
      if (i > 0 && !(flags & 1)) memcpy(&strips_[i], &strips_[i - 1], sizeof(Strip));
      if (!Strip_(strips_[i], p + 12, p + size, y0, y0 + (sh > 0 ? sh : h_))) return false;
      y0 += sh > 0 ? sh : h_;
      p += size;
    }
    return true;
  }

 private:
  static constexpr int kMaxStrips = 32;

  static void SetEntry(Entry& e, const uint8_t* s, bool grey) {
    for (int k = 0; k < 4; ++k) {
      const int y = s[k];
      if (grey) { e.rgb[k][0] = e.rgb[k][1] = e.rgb[k][2] = uint8_t(y); continue; }
      const int u = int8_t(s[4]), v = int8_t(s[5]);
      e.rgb[k][0] = Clip(y + v * 2);
      e.rgb[k][1] = Clip(y - (u >> 1) - v);
      e.rgb[k][2] = Clip(y + u * 2);
    }
  }

  static void Codebook(Entry* cb, uint32_t id, const uint8_t* d, const uint8_t* end) {
    const bool grey = id & 4, update = id & 1;
    const int es = grey ? 4 : 6;
    if (!update) {
      for (int i = 0; i < 256 && d + es <= end; ++i, d += es) SetEntry(cb[i], d, grey);
      return;
    }
    int i = 0;
    while (i < 256 && d + 4 <= end) {
      const uint32_t flag = Rb32(d);
      d += 4;
      for (uint32_t mask = 0x80000000u; mask && i < 256; mask >>= 1, ++i) {
        if (!(flag & mask)) continue;
        if (d + es > end) return;
        SetEntry(cb[i], d, grey);
        d += es;
      }
    }
  }

  void Put(int x, int y, const Entry& e, int px, int py) {  // pixel (px,py) of the 2x2 entry at x,y
    uint8_t* o = &frame_[(size_t(y + py) * w_ + x + px) * 3];
    memcpy(o, e.rgb[py * 2 + px], 3);
  }
  void PutV1(int x, int y, const Entry& e) {  // 2x2 entry stretched to 4x4
    for (int by = 0; by < 4; ++by)
      for (int bx = 0; bx < 4; ++bx) memcpy(&frame_[(size_t(y + by) * w_ + x + bx) * 3], e.rgb[(by >> 1) * 2 + (bx >> 1)], 3);
  }
  void PutV4(int x, int y, const Entry* a, const Entry* b, const Entry* c, const Entry* d) {
    for (int py = 0; py < 2; ++py)
      for (int px = 0; px < 2; ++px) {
        Put(x, y, *a, px, py); Put(x + 2, y, *b, px, py); Put(x, y + 2, *c, px, py); Put(x + 2, y + 2, *d, px, py);
      }
  }

  bool Strip_(Strip& s, const uint8_t* d, const uint8_t* end, int y1, int y2) {
    if (y2 > h_) y2 = h_;
    while (d + 4 <= end) {
      const uint32_t id = d[0];
      uint32_t size = Rb16(d + 2);
      if (size < 4 || d + size > end) return false;
      const uint8_t* c = d + 4;
      const uint8_t* ce = d + size;
      d += size;
      switch (id) {
        case 0x20: case 0x21: case 0x24: case 0x25: Codebook(s.v4, id, c, ce); break;
        case 0x22: case 0x23: case 0x26: case 0x27: Codebook(s.v1, id, c, ce); break;
        case 0x30: case 0x31: case 0x32: Vectors(s, id, c, ce, y1, y2); break;
        default: break;
      }
    }
    return true;
  }

  void Vectors(Strip& s, uint32_t id, const uint8_t* c, const uint8_t* ce, int y1, int y2) {
    uint32_t flag = 0, mask = 0;
    auto bit = [&]() -> bool {
      if (!(mask >>= 1)) {
        if (c + 4 > ce) return false;
        flag = Rb32(c); c += 4; mask = 0x80000000u;
      }
      return flag & mask;
    };
    for (int y = y1; y + 4 <= y2; y += 4) {
      for (int x = 0; x + 4 <= w_; x += 4) {
        if (id == 0x31 && !bit()) continue;               // inter: block unchanged
        const bool v4 = id == 0x32 ? false : bit();        // 0x32: V1 only
        if (v4) {
          if (c + 4 > ce) return;
          PutV4(x, y, &s.v4[c[0]], &s.v4[c[1]], &s.v4[c[2]], &s.v4[c[3]]);
          c += 4;
        } else {
          if (c + 1 > ce) return;
          PutV1(x, y, s.v1[*c++]);
        }
      }
    }
  }

  int w_ = 0, h_ = 0;
  std::vector<uint8_t> frame_;
  Strip strips_[kMaxStrips];
};

}  // namespace cpk
}  // namespace gh_ps5
