// SPDX-License-Identifier: GPL-3.0-or-later
// PS5 host pieces for Guardian Heroes: DualSense pad driver, log file sink, crash reporter.
// Ported from the AC6Recomp PS5 title (derived from holdmysocks/mcla-recomp) to ReXGlue v0.10.0's
// device-based InputDriver interface.
#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include <rex/input/flags.h>
#include <rex/input/input.h>
#include <rex/input/input_driver.h>
#include <rex/logging.h>
#include <rex/runtime.h>

extern "C" {
extern volatile int gh_pad_latch;  // 1 from the start of the movie until every button is released afterwards
extern volatile int gh_menu_open;  // 1 while the options overlay is open: the game gets a neutral pad
extern volatile int gh_intro_playing;  // 1 while the Saturn movie is on screen (defined in gh_ps5_host.cpp)
int sceUserServiceInitialize(const void* params);
int sceUserServiceGetInitialUser(int* user_id);
int sceUserServiceGetLoginUserIdList(void* list);
int scePadInit(void);
int scePadOpen(int user_id, int type, int index, const void* param);
int scePadGetHandle(int user_id, int type, int index);
int scePadReadState(int handle, void* data);
int scePadSetVibration(int handle, const void* param);
}

// ReXGlue's X_* result macros cast through these namespace-scoped typedefs.
using rex::X_RESULT;
using rex::X_STATUS;

namespace rex::ui { class ImGuiDrawer; }
namespace gh_ps5 {

// Saturn opening movie (gh_ps5_intro.cpp): plays /data/gh/intro.cpk over the game when it exists.
void StartIntro(rex::ui::ImGuiDrawer* drawer);

// Descriptor the title log (and crash report) is written to. 1 until the log file is open.
inline int g_log_fd = 1;

class PadDriver final : public rex::input::InputDriver {
 public:
  PadDriver() : InputDriver(nullptr, 0) {}

  rex::X_STATUS Setup() override {
    const int user_service = sceUserServiceInitialize(nullptr);
    const int pad_init = scePadInit();
    int user_id = -1;
    const int user_result = sceUserServiceGetInitialUser(&user_id);
    initial_user_ = user_id;
    handles_[0] = scePadOpen(user_id, 0, 0, nullptr);
    if (handles_[0] < 0) handles_[0] = scePadGetHandle(user_id, 0, 0);
    users_[0] = user_id;
    REXLOG_INFO("PS5 pad: user_service={:08X} pad_init={:08X} user={:08X} handle={:08X}",
                static_cast<uint32_t>(user_service), static_cast<uint32_t>(pad_init),
                static_cast<uint32_t>(user_result), static_cast<uint32_t>(handles_[0]));
    return handles_[0] >= 0 ? X_STATUS_SUCCESS : X_STATUS_UNSUCCESSFUL;
  }

  // One pad per logged-in PS5 user (up to four). Extra controllers appear once they are assigned to a user.
  void RescanUsers() {
    int list[4] = {-1, -1, -1, -1};
    const int lr = sceUserServiceGetLoginUserIdList(list);
    if (lr != 0) return;
    for (int i = 0; i < 4; ++i) {
      const int user = list[i];
      if (user < 0 || user == initial_user_) continue;
      bool known = false;
      for (int k = 1; k < 4; ++k) known |= (users_[k] == user);
      if (known) continue;
      for (int k = 1; k < 4; ++k) {
        if (users_[k] >= 0) continue;
        int h = scePadOpen(user, 0, 0, nullptr);
        if (h < 0) h = scePadGetHandle(user, 0, 0);
        if (h >= 0) { users_[k] = user; handles_[k] = h; REXLOG_INFO("PS5 pad: extra pad slot={} user={:08X}", k, static_cast<uint32_t>(user)); }
        break;
      }
    }
  }

  void EnumerateDevices(std::vector<rex::input::DeviceInfo>& out) override {
    if ((++scan_tick_ % 120) == 1) RescanUsers();
    for (int i = 0; i < 4; ++i) {
      if (handles_[i] < 0) continue;
      rex::input::DeviceInfo info;
      info.id = static_cast<rex::input::DeviceId>(static_cast<int>(kDevice) + i);
      info.name = "DualSense";
      info.guid = std::string("ps5-pad-") + char('0' + i);
      out.push_back(info);
    }
  }

  rex::X_RESULT GetDeviceCapabilities(rex::input::DeviceId id, uint32_t flags,
                                      rex::input::X_INPUT_CAPABILITIES* out_caps) override {
    (void)flags;
    const int slot = SlotOf(id);
    if (slot < 0) return X_ERROR_DEVICE_NOT_CONNECTED;
    if (out_caps) {
      std::memset(out_caps, 0, sizeof(*out_caps));
      out_caps->type = 1;
      out_caps->sub_type = 1;
      out_caps->gamepad.buttons = 0xFFFF;
      out_caps->gamepad.left_trigger = 0xFF;
      out_caps->gamepad.right_trigger = 0xFF;
      out_caps->gamepad.thumb_lx = static_cast<int16_t>(0x7FFF);
      out_caps->gamepad.thumb_ly = static_cast<int16_t>(0x7FFF);
      out_caps->gamepad.thumb_rx = static_cast<int16_t>(0x7FFF);
      out_caps->gamepad.thumb_ry = static_cast<int16_t>(0x7FFF);
      out_caps->vibration.left_motor_speed = 0xFFFF;
      out_caps->vibration.right_motor_speed = 0xFFFF;
    }
    return X_ERROR_SUCCESS;
  }

  rex::X_RESULT GetDeviceState(rex::input::DeviceId id,
                               rex::input::X_INPUT_STATE* out_state) override {
    const int slot = SlotOf(id);
    if (slot < 0) return X_ERROR_DEVICE_NOT_CONNECTED;
    alignas(16) uint8_t data[512] = {};
    const int result = scePadReadState(handles_[slot], data);
    if (result != 0) {
      if (out_state) {
        std::memset(out_state, 0, sizeof(*out_state));
        out_state->packet_number = packets_[slot];
      }
      return X_ERROR_SUCCESS;
    }

    uint32_t native_buttons = 0;
    std::memcpy(&native_buttons, data, sizeof(native_buttons));
    // While the Saturn movie plays the game must not see the pad; afterwards keep hiding it until everything is released
    // so the press that skipped the movie does not also press a button on the title screen.
    {
      down_[slot] = ((native_buttons & 0x7FFFFFFFu) != 0 || data[8] > 30 || data[9] > 30);
      if (gh_intro_playing || gh_menu_open) gh_pad_latch = 1;
      else if (gh_pad_latch) {
        bool any_down = false;
        for (int i = 0; i < 4; ++i) {  // read every pad afresh: the other slots may not have been polled since the press
          if (handles_[i] < 0) continue;
          alignas(16) uint8_t d2[512] = {};
          if (scePadReadState(handles_[i], d2) != 0) continue;
          uint32_t nb = 0;
          std::memcpy(&nb, d2, sizeof(nb));
          any_down |= ((nb & 0x7FFFFFFFu) != 0 || d2[8] > 30 || d2[9] > 30);
        }
        if (!any_down) { gh_pad_latch = 0; }
      }
      const bool latch = gh_pad_latch != 0;
      if (latch) {
        if (out_state) {
          std::memset(out_state, 0, sizeof(*out_state));
          out_state->packet_number = ++packets_[slot];
        }
        return X_ERROR_SUCCESS;
      }
    }
    uint16_t buttons = 0;
    const auto map = [&](uint32_t native_bit, uint16_t xinput_bit) {
      if (native_buttons & native_bit) buttons |= xinput_bit;
    };
    map(0x00000010, rex::input::X_INPUT_GAMEPAD_DPAD_UP);
    map(0x00000040, rex::input::X_INPUT_GAMEPAD_DPAD_DOWN);
    map(0x00000080, rex::input::X_INPUT_GAMEPAD_DPAD_LEFT);
    map(0x00000020, rex::input::X_INPUT_GAMEPAD_DPAD_RIGHT);
    map(0x00000008, rex::input::X_INPUT_GAMEPAD_START);
    map(0x00100000, rex::input::X_INPUT_GAMEPAD_BACK);  // touchpad click
    map(0x00000002, rex::input::X_INPUT_GAMEPAD_LEFT_THUMB);
    map(0x00000004, rex::input::X_INPUT_GAMEPAD_RIGHT_THUMB);
    map(0x00000400, rex::input::X_INPUT_GAMEPAD_LEFT_SHOULDER);
    map(0x00000800, rex::input::X_INPUT_GAMEPAD_RIGHT_SHOULDER);
    // Cutscene skip: L1, R1, L2 and R2 also count as BACK (the touchpad still does).
    if ((native_buttons & 0x00000F00) || data[8] > 60 || data[9] > 60) buttons |= rex::input::X_INPUT_GAMEPAD_BACK;
    map(0x00004000, rex::input::X_INPUT_GAMEPAD_A);  // Cross
    map(0x00002000, rex::input::X_INPUT_GAMEPAD_B);  // Circle
    map(0x00008000, rex::input::X_INPUT_GAMEPAD_X);  // Square
    map(0x00001000, rex::input::X_INPUT_GAMEPAD_Y);  // Triangle

    const auto axis = [](uint8_t value, bool invert) {
      int scaled = (static_cast<int>(value) - 128) * 258;
      if (scaled > -2580 && scaled < 2580) scaled = 0;
      if (invert) scaled = -scaled;
      return static_cast<int16_t>(std::clamp(scaled, -32768, 32767));
    };

    if (out_state) {
      std::memset(out_state, 0, sizeof(*out_state));
      out_state->packet_number = ++packets_[slot];
      out_state->gamepad.buttons = buttons;
      out_state->gamepad.left_trigger = data[8];
      out_state->gamepad.right_trigger = data[9];
      out_state->gamepad.thumb_lx = axis(data[4], false);
      out_state->gamepad.thumb_ly = axis(data[5], true);
      out_state->gamepad.thumb_rx = axis(data[6], false);
      out_state->gamepad.thumb_ry = axis(data[7], true);
    }
    return X_ERROR_SUCCESS;
  }

  rex::X_RESULT SetDeviceVibration(rex::input::DeviceId id,
                                   rex::input::X_INPUT_VIBRATION* vibration) override {
    const int slot = SlotOf(id);
    if (slot < 0) return X_ERROR_DEVICE_NOT_CONNECTED;
    if (vibration) {
      const uint8_t values[2] = {static_cast<uint8_t>(vibration->left_motor_speed >> 8),
                                 static_cast<uint8_t>(vibration->right_motor_speed >> 8)};
      scePadSetVibration(handles_[slot], values);
    }
    return X_ERROR_SUCCESS;
  }

  rex::X_RESULT GetDeviceKeystroke(rex::input::DeviceId id, uint32_t flags,
                                   rex::input::X_INPUT_KEYSTROKE* out_keystroke) override {
    (void)flags;
    (void)out_keystroke;
    return SlotOf(id) >= 0 ? X_ERROR_EMPTY : X_ERROR_DEVICE_NOT_CONNECTED;
  }

 private:
  static constexpr rex::input::DeviceId kDevice = static_cast<rex::input::DeviceId>(0x50533550);
  int SlotOf(rex::input::DeviceId id) const {
    const int i = static_cast<int>(id) - static_cast<int>(kDevice);
    return (i >= 0 && i < 4 && handles_[i] >= 0) ? i : -1;
  }
  int handles_[4] = {-1, -1, -1, -1};
  int users_[4] = {-1, -1, -1, -1};
  int initial_user_ = -1;
  uint32_t scan_tick_ = 0;
  uint32_t packets_[4] = {0, 0, 0, 0};
  bool down_[4] = {false, false, false, false};
};

// Installs the early log file and crash reporter (constructor(101) in gh_ps5_host.cpp) and exposes
// the pieces the app attaches to the runtime.
void AddLogSink();
void ConfigureRuntime(rex::RuntimeConfig& config);

}  // namespace gh_ps5
