#pragma once

#include <array>
#include <filesystem>

namespace artc {

struct UserSettings {
    float text_speed = 1.0f;
    float auto_speed = 1.0f;
    float master_volume = 1.0f;
    float bgm_volume = 1.0f;
    float se_volume = 1.0f;
    float voice_volume = 1.0f;
    float sysse_volume = 1.0f;
    float bgv_volume = 1.0f;
    float bgm_voice_volume = 0.5f;
    float window_alpha = 1.0f;
    bool fullscreen = false;
    bool effect = true;
    bool tablet_ui = false;
    int finish_mode = 2;       // 0=inside, 1=outside, 2=ask
    int sys_voice_char = 0;    // 0..3
    bool sys_voice_on = true;
    bool text_color = true;
    bool skip_unread = false;
    bool ctrl_skip = true;
    bool skip_continue = false;
    bool auto_continue = false;
    bool bgm_voice_fade = true;
    bool voice_skip = false;
    bool auto_stop = false;
    std::array<float, 10> char_voice_volume = {
        1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f};
    std::array<bool, 10> char_voice_on = {
        true, true, true, true, true, true, true, true, true, true};
};

UserSettings load_settings(const std::filesystem::path& path);
bool save_settings(const std::filesystem::path& path, const UserSettings& settings);

}  // namespace artc
