// SPDX-License-Identifier: GPL-3.0-or-later
// Saturn opening movie for the PS5 build (stage 1: plays at start-up over the game).
// /data/gh/intro.cpk is OPEN.CPK from the user's own Saturn disc: Sega FILM, Cinepak video, 22050 Hz stereo PCM.
#ifdef GH_PS5

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <thread>
#include <unistd.h>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <algorithm>
#include <cmath>

#include <imgui.h>
#include <rex/system/kernel_state.h>
#include <rex/ui/imgui_dialog.h>
#include <rex/ui/imgui_drawer.h>
#include <rex/ui/immediate_drawer.h>

#include "gh_ps5_cinepak.h"
#include "gh_ps5_host.h"

extern "C" {
int sceAudioOutInit(void);
int sceAudioOutOpen(int user_id, int type, int index, uint32_t length, uint32_t frequency, uint32_t format);
int sceAudioOutOutput(int handle, const void* data);
int sceAudioOutClose(int handle);
}

extern "C" volatile int gh_mute_game_audio;
extern "C" volatile int gh_title_seen;
extern "C" volatile int gh_intro_pending;
extern "C" volatile int gh_intro_playing;
extern "C" volatile int gh_pad_latch;
extern "C" volatile int gh_menu_open;
extern "C" volatile int rex_composite_strength_pct;  // SDK presenter: composite-video look, percent
extern "C" long gh_boot_ms();

namespace gh_ps5 {
namespace {

void Log(const char* label, long long v) {
  char b[96];
  const int n = snprintf(b, sizeof(b), " %s%lld\n", label, v);
  if (n > 0) (void)!write(g_log_fd, b, size_t(n));
}

constexpr const char* kPath = "/data/gh/intro.cpk";
constexpr uint32_t kGrain = 256;
constexpr uint32_t kOutRate = 48000;

class IntroDialog final : public rex::ui::ImGuiDialog {
 public:
  explicit IntroDialog(rex::ui::ImGuiDrawer* drawer) : ImGuiDialog(drawer), drawer_(drawer) {
    FILE* f = fopen(kPath, "rb");
    if (!f) { Log("intro_missing=", 1); failed_ = true; return; }
    fseek(f, 0, SEEK_END);
    const long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    film_.data.resize(size_t(n));
    const size_t got = fread(film_.data.data(), 1, size_t(n), f);
    fclose(f);
    if (got != size_t(n) || !film_.Parse()) { Log("intro_parse_failed=", 1); failed_ = true; return; }
    // Collect the audio into one buffer (16-bit big endian stereo).
    for (const auto& s : film_.samples) {
      if (!s.audio) continue;
      const uint8_t* p = &film_.data[s.offset];
      // Sega FILM 16-bit stereo is planar per chunk: the left block, then the right block.
      const uint32_t half = (s.length / 4) * 2;  // bytes per channel
      for (uint32_t i = 0; i + 1 < half; i += 2) {
        pcm_.push_back(int16_t(uint16_t(p[i] << 8 | p[i + 1])));
        pcm_.push_back(int16_t(uint16_t(p[half + i] << 8 | p[half + i + 1])));
      }
    }
    dec_.Init(int(film_.width), int(film_.height));
    for (size_t i = 0; i < film_.samples.size(); ++i)
      if (!film_.samples[i].audio) video_index_.push_back(i);
    rgba_.assign(size_t(film_.width) * film_.height * 4, 255);
    gh_intro_pending = 1;  // the GPU thread holds the title screen back until the movie is done
    Log("intro_loaded=", n);
    Log("intro_frames=", static_cast<long long>(video_index_.size()));
  }

  ~IntroDialog() override {
    gh_intro_pending = 0;
    gh_pad_latch = 1;  // keep the pad hidden from the game until every button is released
    gh_intro_playing = 0;
    gh_mute_game_audio = 0;
    stop_ = true;
    if (audio_.joinable()) audio_.join();
  }

 protected:
  void OnDraw(ImGuiIO& io) override {
    if (failed_) { gh_intro_pending = 0; Close(); return; }
    if (!started_) {
      if (!gh_title_seen) return;  // wait for the Treasure logo to finish and the title to appear
      started_ = true;
      Log("intro_started=", 1);
      gh_intro_playing = 1;
      gh_pad_latch = 1;
      gh_mute_game_audio = 1;
      t0_ = std::chrono::steady_clock::now();
      audio_ = std::thread([this] { AudioLoop(); });
    }
    const double wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0_).count();
    const double clock = audio_running_ ? double(audio_frames_.load()) / kOutRate : wall;
    const double frame_time = double(film_.frame_dur) / double(film_.timebase);
    const size_t target = size_t(clock / frame_time);
    if (target >= video_index_.size() || (wall > 1.0 && SkipPressed())) {
      Log("intro_done_at_frame=", static_cast<long long>(target));
      Close();
      return;
    }
    // Decode up to the frame that should be on screen.
    bool changed = false;
    while (decoded_ <= target && decoded_ < video_index_.size()) {
      const auto& s = film_.samples[video_index_[decoded_]];
      dec_.Decode(&film_.data[s.offset], s.length);
      ++decoded_;
      changed = true;
    }
    if (changed || !tex_) {
      const uint8_t* rgb = dec_.rgb();
      for (size_t i = 0, n = size_t(film_.width) * film_.height; i < n; ++i) {
        rgba_[i * 4] = rgb[i * 3]; rgba_[i * 4 + 1] = rgb[i * 3 + 1]; rgba_[i * 4 + 2] = rgb[i * 3 + 2];
      }
      auto* imm = drawer_->immediate_drawer();
      if (imm) {
        auto fresh = imm->CreateTexture(film_.width, film_.height, rex::ui::ImmediateTextureFilter::kLinear, false, rgba_.data());
        ring_[ring_pos_++ % kRing] = std::move(fresh);  // older textures stay alive a few frames for the GPU
        tex_ = ring_[(ring_pos_ - 1) % kRing].get();
      }
    }
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    const float W = io.DisplaySize.x, H = io.DisplaySize.y;
    dl->AddRectFilled(ImVec2(0, 0), ImVec2(W, H), IM_COL32(0, 0, 0, 255));
    if (tex_) {
      const float aspect = float(film_.width) / float(film_.height);
      float h = H, w = h * aspect;
      if (w > W) { w = W; h = w / aspect; }
      const float x0 = (W - w) * 0.5f, y0 = (H - h) * 0.5f;
      dl->AddImage(ImTextureRef(reinterpret_cast<ImTextureID>(tex_)), ImVec2(x0, y0), ImVec2(x0 + w, y0 + h));
    }
  }

 private:
  bool SkipPressed() {
    // Cross, Circle, Options or touchpad press skips (after the first second).
    static int handle = -2;
    if (handle == -2) {
      int user = -1;
      sceUserServiceGetInitialUser(&user);
      handle = scePadGetHandle(user, 0, 0);
    }
    if (handle < 0) return false;
    alignas(16) uint8_t data[512] = {};
    if (scePadReadState(handle, data) != 0) return false;
    uint32_t b = 0;
    memcpy(&b, data, 4);
    return (b & (0x4000 | 0x2000 | 0x0008 | 0x100000)) != 0;
  }

  void AudioLoop() {
    sceUserServiceInitialize(nullptr);
    sceAudioOutInit();
    int user = -1;
    sceUserServiceGetInitialUser(&user);
    int handle = sceAudioOutOpen(255, 0, 0, kGrain, kOutRate, 4);
    if (handle < 0) handle = sceAudioOutOpen(user, 0, 0, kGrain, kOutRate, 4);
    if (handle < 0) handle = sceAudioOutOpen(255, 1, 0, kGrain, kOutRate, 4);  // BGM port if MAIN is taken by the game
    Log("intro_audio_handle=", handle);
    if (handle < 0) return;
    audio_running_ = true;
    const double ratio = double(film_.rate) / double(kOutRate);
    const size_t frames_in = pcm_.size() / 2;
    std::vector<float> out(kGrain * 2);
    uint64_t pos = 0;
    while (!stop_) {
      for (uint32_t i = 0; i < kGrain; ++i) {
        const double sp = double(pos + i) * ratio;
        const size_t s0 = size_t(sp);
        const float fr = float(sp - double(s0));
        for (int c = 0; c < 2; ++c) {
          float a = 0, b = 0;
          if (s0 < frames_in) a = pcm_[s0 * 2 + c] / 32768.0f;
          if (s0 + 1 < frames_in) b = pcm_[(s0 + 1) * 2 + c] / 32768.0f;
          out[i * 2 + c] = (a + (b - a) * fr) * 0.8f;
        }
      }
      sceAudioOutOutput(handle, out.data());
      pos += kGrain;
      audio_frames_ = pos;
      if (double(pos) * ratio >= double(frames_in)) break;
    }
    audio_running_ = false;
    sceAudioOutClose(handle);
  }

  static constexpr int kRing = 8;
  rex::ui::ImGuiDrawer* drawer_;
  cpk::Film film_;
  cpk::Decoder dec_;
  std::vector<int16_t> pcm_;
  std::vector<size_t> video_index_;
  std::vector<uint8_t> rgba_;
  std::unique_ptr<rex::ui::ImmediateTexture> ring_[kRing];
  size_t ring_pos_ = 0;
  rex::ui::ImmediateTexture* tex_ = nullptr;
  size_t decoded_ = 0;
  bool failed_ = false, started_ = false;
  std::chrono::steady_clock::time_point t0_;
  std::thread audio_;
  std::atomic<bool> stop_{false}, audio_running_{false};
  std::atomic<uint64_t> audio_frames_{0};
};


// ---- Options overlay: Options + touchpad together opens a small menu (scanlines per graphics mode). -------------
constexpr const char* kOptionsPath = "/data/gh/options.txt";

struct Options {
  bool scan_original = false;
  bool scan_remix = false;
  bool crt = false;
  bool composite = false;
  void Load() {
    FILE* f = fopen(kOptionsPath, "rb");
    if (!f) return;
    char line[96];
    while (fgets(line, sizeof(line), f)) {
      int v = 0;
      if (sscanf(line, "scan_original=%d", &v) == 1) scan_original = v != 0;
      else if (sscanf(line, "scan_remix=%d", &v) == 1) scan_remix = v != 0;
      else if (sscanf(line, "crt=%d", &v) == 1) crt = v != 0;
      else if (sscanf(line, "composite=%d", &v) == 1) composite = v != 0;
    }
    fclose(f);
  }
  void Save() const {
    mkdir("/data/gh", 0755);
    FILE* f = fopen(kOptionsPath, "wb");
    if (!f) return;
    fprintf(f, "scan_original=%d\nscan_remix=%d\ncrt=%d\ncomposite=%d\n", scan_original ? 1 : 0, scan_remix ? 1 : 0, crt ? 1 : 0, composite ? 1 : 0);
    fclose(f);
  }
};

// The game's graphics mode (Original or Remix) is not known to this overlay yet, so either scanline box turns them on in both.

// The game's top-level mode (u16 at 0x829B2184, big endian): 3 is the menu.
int GameMode() {
  auto* ks = rex::system::kernel_state();
  if (!ks || !ks->memory()) return -1;
  const uint8_t* p = ks->memory()->virtual_membase() + 0x829B2184u;
  return (int(p[0]) << 8) | int(p[1]);
}

class OptionsDialog final : public rex::ui::ImGuiDialog {
 public:
  explicit OptionsDialog(rex::ui::ImGuiDrawer* drawer) : ImGuiDialog(drawer) { opt_.Load(); }

 protected:
  void OnDraw(ImGuiIO& io) override {
    const uint32_t b = ReadButtons();
    const bool chord = (b & 0x8) && (b & 0x100000);
    const uint32_t edge = b & ~prev_;
    const bool chord_edge = chord && !prev_chord_;
    prev_ = b;
    prev_chord_ = chord;
    if (chord_edge && !gh_intro_playing) {
      open_ = !open_;
      gh_menu_open = open_ ? 1 : 0;
      sel_ = 0;
      if (!open_) opt_.Save();
    } else if (open_) {
      if (edge & 0x10) sel_ = (sel_ + 4) % 5;           // up
      if (edge & 0x40) sel_ = (sel_ + 1) % 5;           // down
      if (edge & 0x4000) {                               // cross
        if (sel_ == 0) opt_.scan_original = !opt_.scan_original;
        else if (sel_ == 1) opt_.scan_remix = !opt_.scan_remix;
        else if (sel_ == 2) opt_.crt = !opt_.crt;
        else if (sel_ == 3) opt_.composite = !opt_.composite;
        else { open_ = false; gh_menu_open = 0; opt_.Save(); }
      }
      if (edge & 0x2000) { open_ = false; gh_menu_open = 0; opt_.Save(); }  // circle
    }
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    const float W = io.DisplaySize.x, H = io.DisplaySize.y;
    rex_composite_strength_pct = (opt_.composite && !gh_intro_playing) ? 70 : 0;
    const bool scan = opt_.scan_original || opt_.scan_remix;
    if (scan && !gh_intro_playing) {
      const float period = std::max(2.0f, std::floor(H / 360.0f + 0.5f));
      const float thick = std::max(1.0f, std::floor(period * 0.5f + 0.5f));
      const ImU32 col = IM_COL32(0, 0, 0, 185);
      for (float y = 0; y < H; y += period) dl->AddRectFilled(ImVec2(0, y + period - thick), ImVec2(W, y + period), col);
    }
    if (opt_.crt && !gh_intro_playing) {
      // Phosphor mask: faint red, green and blue vertical stripes.
      const float q = std::max(1.0f, std::floor(W / 1280.0f + 0.5f));
      const int a = 26;
      const ImU32 cols[3] = {IM_COL32(255, 0, 0, a), IM_COL32(0, 255, 0, a), IM_COL32(0, 0, 255, a)};
      int k = 0;
      for (float x = 0; x < W; x += q, ++k) dl->AddRectFilled(ImVec2(x, 0), ImVec2(x + q, H), cols[k % 3]);
      // Vignette: the picture darkens towards the edges.
      const float vx = W * 0.14f, vy = H * 0.14f;
      const ImU32 d = IM_COL32(0, 0, 0, 150), c0 = IM_COL32(0, 0, 0, 0);
      dl->AddRectFilledMultiColor(ImVec2(0, 0), ImVec2(vx, H), d, c0, c0, d);
      dl->AddRectFilledMultiColor(ImVec2(W - vx, 0), ImVec2(W, H), c0, d, d, c0);
      dl->AddRectFilledMultiColor(ImVec2(0, 0), ImVec2(W, vy), d, d, c0, c0);
      dl->AddRectFilledMultiColor(ImVec2(0, H - vy), ImVec2(W, H), c0, c0, d, d);
      // Rounded screen corners.
      const float r = H * 0.04f;
      const ImU32 blk = IM_COL32(0, 0, 0, 255);
      const float pi = 3.14159265f;
      const ImVec2 corner[4] = {ImVec2(0, 0), ImVec2(W, 0), ImVec2(W, H), ImVec2(0, H)};
      const ImVec2 centre[4] = {ImVec2(r, r), ImVec2(W - r, r), ImVec2(W - r, H - r), ImVec2(r, H - r)};
      const float a0[4] = {pi, 1.5f * pi, 0.0f, 0.5f * pi};
      for (int c = 0; c < 4; ++c) {
        dl->PathLineTo(corner[c]);
        dl->PathArcTo(centre[c], r, a0[c], a0[c] + 0.5f * pi, 10);
        dl->PathFillConvex(blk);
      }
    }
    if (!open_ && !gh_intro_playing && GameMode() == 3) {
      // Hint while the game's menu is up.
      const float hs = std::max(1.0f, H / 540.0f);
      ImFont* hf = ImGui::GetFont();
      const float hfs = 14.0f * hs;
      const char* msg = "Display options (scanlines, CRT): hold Options + touchpad";
      const ImVec2 ts = hf->CalcTextSizeA(hfs, 10000.0f, 0.0f, msg);
      const ImVec2 q0((W - ts.x) * 0.5f - 10.0f * hs, H - ts.y - 24.0f * hs), q1((W + ts.x) * 0.5f + 10.0f * hs, H - 12.0f * hs);
      dl->AddRectFilled(q0, q1, IM_COL32(0, 0, 0, 170), 6.0f * hs);
      dl->AddText(hf, hfs, ImVec2(q0.x + 10.0f * hs, q0.y + 6.0f * hs), IM_COL32(255, 255, 255, 235), msg);
    }
    if (!open_) return;
    const float s = std::max(1.0f, H / 540.0f);
    const float pw = 520.0f * s, ph = 270.0f * s;
    const ImVec2 p0((W - pw) * 0.5f, (H - ph) * 0.5f), p1(p0.x + pw, p0.y + ph);
    dl->AddRectFilled(p0, p1, IM_COL32(10, 10, 30, 235), 8.0f * s);
    dl->AddRect(p0, p1, IM_COL32(200, 200, 255, 255), 8.0f * s, 0, 2.0f);
    ImFont* font = ImGui::GetFont();
    const float fs = 20.0f * s;
    auto text = [&](float x, float y, ImU32 c, const char* t) { dl->AddText(font, fs, ImVec2(p0.x + x * s, p0.y + y * s), c, t); };
    text(20, 12, IM_COL32(255, 220, 120, 255), "Display options");
    char l0[80], l1[80], l2[80], l3[80];
    snprintf(l0, sizeof(l0), "[%c] Scanlines in Original mode", opt_.scan_original ? 'X' : ' ');
    snprintf(l1, sizeof(l1), "[%c] Scanlines in Remix mode", opt_.scan_remix ? 'X' : ' ');
    snprintf(l2, sizeof(l2), "[%c] CRT look (mask, vignette, corners)", opt_.crt ? 'X' : ' ');
    snprintf(l3, sizeof(l3), "[%c] Composite video (soft, fuzzy)", opt_.composite ? 'X' : ' ');
    const ImU32 on = IM_COL32(255, 255, 255, 255), off = IM_COL32(150, 150, 170, 255);
    text(30, 48, sel_ == 0 ? on : off, l0);
    text(30, 78, sel_ == 1 ? on : off, l1);
    text(30, 108, sel_ == 2 ? on : off, l2);
    text(30, 138, sel_ == 3 ? on : off, l3);
    text(30, 168, sel_ == 4 ? on : off, "Close");
    dl->AddText(font, fs, ImVec2(p0.x + 10 * s, p0.y + 48 * s + sel_ * 30 * s), IM_COL32(255, 220, 120, 255), ">");
    text(20, 222, IM_COL32(170, 170, 200, 255), "D-pad: move   Cross: toggle   Circle: close");
  }

 private:
  uint32_t ReadButtons() {
    static int handle = -1;
    if (handle < 0) {  // the game opens the pad after this overlay is created: keep trying until it exists
      int user = -1;
      sceUserServiceGetInitialUser(&user);
      handle = scePadGetHandle(user, 0, 0);
    }
    if (handle < 0) return 0;
    alignas(16) uint8_t data[512] = {};
    if (scePadReadState(handle, data) != 0) return 0;
    uint32_t b = 0;
    memcpy(&b, data, 4);
    return b & 0x7FFFFFFFu;
  }

  Options opt_;
  bool open_ = false, prev_chord_ = false;
  uint32_t prev_ = 0;
  int sel_ = 0;
};

}  // namespace

void StartIntro(rex::ui::ImGuiDrawer* drawer) {
  new IntroDialog(drawer);  // deletes itself when it closes
  new OptionsDialog(drawer);
}

}  // namespace gh_ps5

#endif  // GH_PS5
