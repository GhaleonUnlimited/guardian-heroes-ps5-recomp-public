// SPDX-License-Identifier: GPL-3.0-or-later
// PS5 host pieces for Guardian Heroes (see gh_ps5_host.h). Built only for the PS5 title (GH_PS5).
#ifdef GH_PS5

#include "gh_ps5_host.h"

#include <fcntl.h>
#include <signal.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <sys/stat.h>
#include <ucontext.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include "gh_ps5_glyphs.h"
#include <mutex>
#include <thread>
#include <chrono>
#include <time.h>

#include <spdlog/details/null_mutex.h>
#include <spdlog/sinks/base_sink.h>

#include <rex/input/input_system.h>
#include <rex/input/nop/nop_input_driver.h>
#include <rex/input/device_assignment.h>
#include <rex/logging.h>
#include <rex/runtime.h>
#include <rex/system/kernel_state.h>

extern "C" int sceSystemServiceHideSplashScreen(void);

namespace gh_ps5 {
namespace {

void RawWrite(const char* text) { (void)!write(g_log_fd, text, std::strlen(text)); }

void RawHex(const char* label, uint64_t value) {
  char out[64];
  size_t n = 0;
  for (const char* c = label; *c && n < 40; ++c) out[n++] = *c;
  out[n++] = '0';
  out[n++] = 'x';
  bool started = false;
  for (int shift = 60; shift >= 0; shift -= 4) {
    const unsigned digit = static_cast<unsigned>((value >> shift) & 0xF);
    if (digit || started || shift == 0) {
      started = true;
      out[n++] = "0123456789ABCDEF"[digit];
    }
  }
  out[n++] = '\n';
  (void)!write(g_log_fd, out, n);
}

int CodeAnchor() { return 0; }

void CrashHandler(int signal_number, siginfo_t* info, void* context) {
  RawWrite("GH CRASH\n");
  RawHex(" signal=", static_cast<uint64_t>(signal_number));
  RawHex(" address=", reinterpret_cast<uint64_t>(info ? info->si_addr : nullptr));
  auto* machine = reinterpret_cast<mcontext_t*>(static_cast<uint8_t*>(context) + 0x40);
  RawHex(" rip=", static_cast<uint64_t>(machine->mc_rip));
  RawHex(" rsp=", static_cast<uint64_t>(machine->mc_rsp));
  // Recompiled guest code keeps the guest memory base in rbx and the PPC context in r14: dump
  // the first 32 register slots (order: r3 r0 r1 r2 r4..r31) plus lr, so a bad guest pointer
  // can be identified offline.
  RawHex(" guest_base=", static_cast<uint64_t>(machine->mc_rbx));
  const uint64_t ctx_address = static_cast<uint64_t>(machine->mc_r14);
  RawHex(" ctx=", ctx_address);
  if (ctx_address > 0x100000 && (ctx_address & 0x3F) == 0) {
    const auto* ctx = reinterpret_cast<const uint64_t*>(ctx_address);
    for (int i = 0; i < 33; ++i) RawHex(" ctxreg=", ctx[i]);
  }
  const uint64_t anchor = reinterpret_cast<uint64_t>(&CodeAnchor);
  RawHex(" image_anchor=", anchor);
  const uint64_t low = anchor > 0x20000000 ? anchor - 0x20000000 : 0x1000;
  const auto* stack = reinterpret_cast<const uint64_t*>(machine->mc_rsp);
  int emitted = 0;
  for (int i = 0; i < 1024 && emitted < 16; ++i) {
    if (stack[i] > low && stack[i] < anchor + 0x20000000) {
      RawHex(" stack_code=", stack[i]);
      ++emitted;
    }
  }
  _exit(100 + signal_number);
}

// First thing at startup: open the log file and install the crash reporter, so even an early
// failure leaves a trace. The file is replaced at every start (fetch it over FTP).
__attribute__((constructor(101))) void InstallEarlyDiagnostics() {
  mkdir("/data/gh", 0755);
  const int file = open("/data/gh/gh-play.log", O_WRONLY | O_CREAT | O_TRUNC, 0644);
  g_log_fd = file >= 0 ? file : open("/dev/null", O_WRONLY);
  if (FILE* stream = fdopen(g_log_fd, "w")) {
    setvbuf(stream, nullptr, _IONBF, 0);
    stdout = stream;
    stderr = stream;
  }
  RawWrite("GH early diagnostics: crash handler installed\n");
  struct sigaction action {};
  action.sa_sigaction = CrashHandler;
  action.sa_flags = SA_SIGINFO;
  sigemptyset(&action.sa_mask);
  for (int number : {SIGSEGV, SIGBUS, SIGILL, SIGABRT, SIGFPE, SIGSYS, SIGTRAP, SIGTERM}) {
    sigaction(number, &action, nullptr);
  }
}

// The game's heap reads guest address 0 and expects zeros (readable on a real Xbox 360). Make the
// first 64 KB of the guest address space readable/writable as soon as the memory system exists.
// PlayStation default button layout. The game keeps, per action, a button index (A=0 B=1 X=2 Y=3
// LB=4 RB=5 LT=6 RT=7) in screen order Quick, Strong, Magic, Commands, Block, Closer, Away, Row Shift.
// Xbox defaults {X,Y,B,RB,RT,LB,LT,A}; PS defaults: Cross=quick, Circle=strong, R1=magic, L1=commands,
// Square=block, L2=closer, R2=away, Triangle=row shift. Only exact copies of the Xbox defaults are
// rewritten, so a layout the player chose is never touched.
void ButtonDefaultsThread() {
  uint8_t* base = nullptr;
  for (int i = 0; i < 400000 && !base; ++i) {
    auto* ks = rex::system::kernel_state();
    if (ks && ks->memory()) base = ks->memory()->virtual_membase();
    else usleep(100);
  }
  if (!base) return;
  static const uint8_t kOld[8] = {2, 3, 1, 5, 7, 4, 6, 0};
  static const uint8_t kNew[8] = {0, 1, 5, 4, 2, 7, 6, 3};
  const uint32_t ranges[][2] = {{0x82000000, 0x83000000}, {0x40000000, 0x41000000}};
  int pipefd[2];
  if (pipe(pipefd) != 0) return;
  static uint8_t copy[0x1000 + 8];
  for (int pass = 0;; ++pass) {
    sleep(pass == 0 ? 20 : 4);
    int patched = 0;
    for (auto& r : ranges) {
      for (uint64_t page = r[0]; page < r[1]; page += 0x1000) {
        if (write(pipefd[1], base + page, 0x1000) != 0x1000) continue;
        if (read(pipefd[0], copy, 0x1000) != 0x1000) continue;
        for (int o = 0; o + 8 <= 0x1000; ++o) {
          if (copy[o] != kOld[0]) continue;
          if (o + 8 <= 0x1000 && memcmp(copy + o, kOld, 8) == 0) {
            memcpy(base + page + o, kNew, 8);
            ++patched;
            if (patched <= 4) RawHex(" btndef_patched=", page + o);
            continue;
          }
          // Remix: Quick X, Medium Y, Strong B, Backstep A, Magic R3, Commands RB, Block RT, Closer LB,
          // Away LT, Row Shift L3 (the two stick presses are read from the table).
          static const uint8_t kRmx[10] = {2, 3, 1, 0, 0xFF, 5, 7, 4, 6, 0xFF};
          if (o + 10 > 0x1000) continue;
          bool ok = true;
          for (int k = 0; k < 10 && ok; ++k) ok = kRmx[k] == 0xFF ? (copy[o + k] >= 8 && copy[o + k] <= 12) : copy[o + k] == kRmx[k];
          if (!ok || copy[o + 4] == copy[o + 9]) continue;
          // Cross quick, R3 medium, Circle strong, L3 backstep, R1 magic, L1 commands, Square block,
          // L2 closer, R2 away, Triangle row shift.
          const uint8_t r3 = copy[o + 4], l3 = copy[o + 9];
          const uint8_t nr[10] = {2, 0, 1, 4, r3, l3, 5, 7, 6, 3};
          memcpy(base + page + o, nr, 10);
          ++patched;
          if (patched <= 4) RawHex(" btndef_remix=", page + o);
          RawHex(" btndef_r3=", r3);
          RawHex(" btndef_l3=", l3);
        }
      }
    }
    if (patched) RawHex(" btndef_count=", static_cast<uint64_t>(patched));
  }
}

// Draws the PlayStation button icons into the UI font atlas in guest memory (see gh_ps5_glyphs.h). Checks
// often, because the game loads the atlas itself and may reload it; a box is only touched while it still
// holds the Xbox artwork.
void GlyphThread() {
  uint8_t* base = nullptr;
  for (int i = 0; i < 400000 && !base; ++i) {
    auto* ks = rex::system::kernel_state();
    if (ks && ks->memory()) base = ks->memory()->virtual_membase();
    else usleep(100);
  }
  if (!base) return;
  int pipefd[2];
  if (pipe(pipefd) != 0) return;
  uint8_t* atlas = base + 0xFD89E000ull + 0x1000;  // physical 0x1D89E000 in the 0xE0000000 heap
  int total = 0;
  for (int tick = 0;; ++tick) {
    usleep(tick < 3000 ? 20000 : 1000000);
    const int n = gh_ps5::glyphs::PatchAtlas(
        [&](uint64_t off, uint8_t* dst, size_t len) {
          return write(pipefd[1], atlas + off, len) == static_cast<ssize_t>(len) && read(pipefd[0], dst, len) == static_cast<ssize_t>(len);
        },
        [&](uint64_t off, const uint8_t* src, size_t len) { memcpy(atlas + off, src, len); });
    if (n) {
      total += n;
      RawHex(" glyphs_patched=", static_cast<uint64_t>(n));
      RawHex(" glyphs_total=", static_cast<uint64_t>(total));
    }
  }
}

// The cutscene prompt "Press <BACK> to Skip" is a UTF-16BE string in the game image. On the DualSense the
// skip button is the touchpad, so the text says so (same length: the string has room for 21 characters).
void SkipTextThread() {
  uint8_t* base = nullptr;
  for (int i = 0; i < 400000 && !base; ++i) {
    auto* ks = rex::system::kernel_state();
    if (ks && ks->memory()) base = ks->memory()->virtual_membase();
    else usleep(100);
  }
  if (!base) return;
  int pipefd[2];
  if (pipe(pipefd) != 0) return;
  auto wide = [](const char* s, uint8_t* out) { size_t n = 0; for (; s[n]; ++n) { out[n * 2] = 0; out[n * 2 + 1] = static_cast<uint8_t>(s[n]); } return n * 2; };
  uint8_t oldb[64], newb[64];
  const size_t olen = wide("Press <BACK> to Skip", oldb);
  const size_t nlen = wide("Press TRIG to Skip", newb);
  // Patch the known address as early as the image exists (before the game can cache the text).
  {
    uint8_t* known = base + 0x8205B678ull;
    uint8_t cur[64];
    for (int i = 0; i < 60000; ++i) {
      if (write(pipefd[1], known, olen) == static_cast<ssize_t>(olen) && read(pipefd[0], cur, olen) == static_cast<ssize_t>(olen) && memcmp(cur, oldb, olen) == 0) {
        mprotect(reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(known) & ~uintptr_t(0xFFF)), 0x2000, PROT_READ | PROT_WRITE);
        newb[nlen] = 0; newb[nlen + 1] = 0;
        memcpy(known, newb, nlen + 2);
        RawHex(" skiptext_early=", static_cast<uint64_t>(i));
        break;
      }
      usleep(500);
    }
  }
  static uint8_t page[0x1000];
  int logged = 0;
  for (int pass = 0;; ++pass) {
    sleep(pass < 20 ? 3 : 10);
    const uint64_t ranges[][2] = {{0x82000000, 0x83000000}, {0x40000000, 0x50000000}};
    for (auto& r : ranges) {
      for (uint64_t addr = r[0]; addr < r[1]; addr += 0x1000) {
        if (write(pipefd[1], base + addr, 0x1000) != 0x1000 || read(pipefd[0], page, 0x1000) != 0x1000) continue;
        for (size_t o = 0; o + olen <= 0x1000; o += 2) {
          if (page[o] != 0 || page[o + 1] != 'P' || memcmp(page + o, oldb, olen) != 0) continue;
          uint8_t* str = base + addr + o;
          mprotect(reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(str) & ~uintptr_t(0xFFF)), 0x2000, PROT_READ | PROT_WRITE);
          newb[nlen] = 0; newb[nlen + 1] = 0;
          memcpy(str, newb, nlen + 2);
          if (logged++ < 8) RawHex(" skiptext_patched=", addr + o);
        }
      }
    }
  }
}

void ZeroPageThread() {
  uint8_t* base = nullptr;
  for (int i = 0; i < 200000 && !base; ++i) {
    auto* ks = rex::system::kernel_state();
    if (ks && ks->memory()) base = ks->memory()->virtual_membase();
    else usleep(100);
  }
  if (!base) return;
  const int rc = mprotect(base, 0x10000, PROT_READ | PROT_WRITE);
  RawHex(" zero_page_mprotect_rc=", static_cast<uint64_t>(rc));
}

class FdSink final : public spdlog::sinks::base_sink<std::mutex> {
 protected:
  void sink_it_(const spdlog::details::log_msg& message) override {
    spdlog::memory_buf_t formatted;
    formatter_->format(message, formatted);
    (void)!write(g_log_fd, formatted.data(), formatted.size());
  }
  void flush_() override {}
};

}  // namespace

}  // namespace gh_ps5

extern "C" void gh_unhandled_fault_report(int signal_number, siginfo_t* info, void* context) {
  gh_ps5::CrashHandler(signal_number, info, context);
}

extern "C" int sceSystemServiceHideSplashScreen(void);

namespace gh_ps5 {

void AddLogSink() { rex::AddSink(std::make_shared<FdSink>()); }

void ConfigureRuntime(rex::RuntimeConfig& config) {
  // Without this the console keeps the title splash screen up even though the game is running.
  const int splash_result = sceSystemServiceHideSplashScreen();
  RawHex(" splash_hide_rc=", static_cast<uint64_t>(static_cast<uint32_t>(splash_result)));
  std::thread(ZeroPageThread).detach();
  std::thread(ButtonDefaultsThread).detach();
  std::thread(GlyphThread).detach();
  std::thread(SkipTextThread).detach();
  config.input_factory = [](bool) -> std::unique_ptr<rex::system::IInputSystem> {
    auto input = std::make_unique<rex::input::InputSystem>(nullptr);
    input->SetDeviceAssignment(std::make_unique<rex::input::SlotAssignment>());
    // InputSystem::Setup() does not call Setup() on injected drivers: open the DualSense here,
    // otherwise every guest input query reports "not connected".
    auto pad = std::make_unique<PadDriver>();
    if (pad->Setup() == rex::X_STATUS(0)) {
      input->AddDriver(std::move(pad));
    } else {
      REXLOG_WARN("PS5 pad unavailable; installing an idle connected fallback");
      input->AddDriver(std::make_unique<rex::input::nop::NopInputDriver>(nullptr, 0));
    }
    return input;
  };
}

}  // namespace gh_ps5

#endif  // GH_PS5

// ---- Title texture patch: swaps the Xbox A disc in "PRESS A BUTTON" for a Cross icon as the GPU copy is made.
// The two .inc files are generated from the user's own game files (tools/ps5/gen-patches.sh) and are not in the repo.
// Without them the icon swap is off and the title screen is never recognised (so the Saturn movie does not start).
#if __has_include("gh_ps5_title_patch.inc") && __has_include("gh_ps5_trig_patch.inc")
#include "gh_ps5_title_patch.inc"
#include "gh_ps5_trig_patch.inc"
#else
struct TitleTex { const uint8_t* sig; uint32_t sig_off; const uint32_t (*patch)[2]; uint32_t count; };
static const uint8_t kStubSig[32] = {0xDE, 0xAD, 0xBE, 0xEF, 0x13, 0x37, 0xC0, 0xDE, 0xDE, 0xAD, 0xBE, 0xEF, 0x13, 0x37, 0xC0, 0xDE,
                                     0xDE, 0xAD, 0xBE, 0xEF, 0x13, 0x37, 0xC0, 0xDE, 0xDE, 0xAD, 0xBE, 0xEF, 0x13, 0x37, 0xC0, 0xDE};
static const uint32_t kStubPatch[][2] = {{0, 0}};
static const TitleTex kTitleTex[5] = {{kStubSig, 0, kStubPatch, 0}, {kStubSig, 0, kStubPatch, 0}, {kStubSig, 0, kStubPatch, 0},
                                      {kStubSig, 0, kStubPatch, 0}, {kStubSig, 0, kStubPatch, 0}};
static const TitleTex kTrigTex = {kStubSig, 0, kStubPatch, 0};
#endif
extern "C" volatile int gh_mute_game_audio = 0;  // read by the SDK audio driver
extern "C" volatile int gh_pad_latch = 0;
extern "C" volatile int gh_menu_open = 0;
extern "C" volatile int gh_intro_playing = 0;
extern "C" volatile int gh_intro_pending = 0;    // 1 while the Saturn movie is loaded and has not finished
extern "C" volatile int gh_title_seen = 0;       // set when the title screen's textures first reach the GPU
static std::chrono::steady_clock::time_point gh_boot_t0;
static bool gh_boot_t0_set = false;
static void gh_boot_t0_init() { if (!gh_boot_t0_set) { gh_boot_t0 = std::chrono::steady_clock::now(); gh_boot_t0_set = true; } }
// Milliseconds since the first GPU upload (-1 before it). The title screen's textures arrive about 5.3 s after that.
extern "C" long gh_boot_ms() {
  if (!gh_boot_t0_set) return -1;
  return static_cast<long>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - gh_boot_t0).count());
}
extern "C" void gh_patch_upload(uint32_t phys, uint8_t* data, size_t len) {
  gh_boot_t0_init();
  static uint32_t found[8];  // physical start address of each title texture once seen (0 = not yet)
  static const TitleTex* const all[] = {&kTitleTex[0], &kTitleTex[1], &kTitleTex[2], &kTitleTex[3], &kTitleTex[4], &kTrigTex};
  for (size_t t = 0; t < sizeof(all) / sizeof(all[0]); ++t) {
    const TitleTex& tex = *all[t];
    for (size_t p = 0; p + 32 <= len; p += 0x1000) {
      if ((p & 0xFFF) == 0 && memcmp(data + p, tex.sig, 32) == 0 && phys + p >= tex.sig_off) found[t] = static_cast<uint32_t>(phys + p - tex.sig_off);
    }
    if (!found[t]) continue;
    if (t == 0) { if (!gh_title_seen) { gh_title_seen = 1; if (gh_intro_pending) gh_mute_game_audio = 1; } }
    int n = 0;
    for (uint32_t k = 0; k < tex.count; ++k) {
      const uint64_t addr = uint64_t(found[t]) + tex.patch[k][0];
      if (addr < phys || addr >= uint64_t(phys) + len) continue;
      uint8_t& b = data[addr - phys];
      if (b == static_cast<uint8_t>(tex.patch[k][1] >> 8)) { b = static_cast<uint8_t>(tex.patch[k][1]); ++n; }
    }
    if (n) { gh_ps5::RawHex(" titlepatch_tex=", t); gh_ps5::RawHex(" titlepatch_bytes=", static_cast<uint64_t>(n)); }
  }
}


// Runs right before the game's first guest instruction: the image is loaded and nothing has read it yet.
extern "C" void gh_patch_image(uint8_t* membase) {
  uint8_t* str = membase + 0x8205B678ull;
  static const char kOld[] = "Press <BACK> to Skip";
  static const char kNew[] = "Press TRIG to Skip";
  bool match = true;
  for (size_t i = 0; kOld[i] && match; ++i) match = str[i * 2] == 0 && str[i * 2 + 1] == static_cast<uint8_t>(kOld[i]);
  if (!match) { gh_ps5::RawHex(" imagepatch_skip_nomatch=", 1); return; }
  mprotect(reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(str) & ~uintptr_t(0xFFF)), 0x2000, PROT_READ | PROT_WRITE);
  size_t n = 0;
  for (; kNew[n]; ++n) { str[n * 2] = 0; str[n * 2 + 1] = static_cast<uint8_t>(kNew[n]); }
  str[n * 2] = 0; str[n * 2 + 1] = 0;
  gh_ps5::RawHex(" imagepatch_skip_done=", 1);
}
