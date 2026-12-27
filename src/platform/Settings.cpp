#include "Settings.hpp"

#include <fstream>
#include <nlohmann/json.hpp>

namespace artc {

UserSettings load_settings(const std::filesystem::path& path) {
    UserSettings settings;
    std::ifstream input(path, std::ios::binary);
    if (!input) return settings;
    try {
        nlohmann::json value;
        input >> value;
        if (!value.is_object()) return settings;
        settings.text_speed = value.value("text_speed", settings.text_speed);
        settings.auto_speed = value.value("auto_speed", settings.auto_speed);
        settings.master_volume = value.value("master_volume", settings.master_volume);
        settings.bgm_volume = value.value("bgm_volume", settings.bgm_volume);
        settings.se_volume = value.value("se_volume", settings.se_volume);
        settings.voice_volume = value.value("voice_volume", settings.voice_volume);
        settings.sysse_volume = value.value("sysse_volume", settings.sysse_volume);
        settings.bgv_volume = value.value("bgv_volume", settings.bgv_volume);
        settings.bgm_voice_volume = value.value("bgm_voice_volume", settings.bgm_voice_volume);
        settings.window_alpha = value.value("window_alpha", settings.window_alpha);
        settings.fullscreen = value.value("fullscreen", settings.fullscreen);
        settings.effect = value.value("effect", settings.effect);
        settings.tablet_ui = value.value("tablet_ui", settings.tablet_ui);
        settings.finish_mode = value.value("finish_mode", settings.finish_mode);
        settings.sys_voice_char = value.value("sys_voice_char", settings.sys_voice_char);
        settings.sys_voice_on = value.value("sys_voice_on", settings.sys_voice_on);
        settings.text_color = value.value("text_color", settings.text_color);
        settings.skip_unread = value.value("skip_unread", settings.skip_unread);
        settings.ctrl_skip = value.value("ctrl_skip", settings.ctrl_skip);
        settings.skip_continue = value.value("skip_continue", settings.skip_continue);
        settings.auto_continue = value.value("auto_continue", settings.auto_continue);
        settings.bgm_voice_fade = value.value("bgm_voice_fade", settings.bgm_voice_fade);
        settings.voice_skip = value.value("voice_skip", settings.voice_skip);
        settings.auto_stop = value.value("auto_stop", settings.auto_stop);
        if (value.contains("char_voice_volume") && value["char_voice_volume"].is_array()) {
            for (std::size_t i = 0; i < settings.char_voice_volume.size() && i < value["char_voice_volume"].size(); ++i) {
                if (value["char_voice_volume"][i].is_number()) {
                    settings.char_voice_volume[i] = value["char_voice_volume"][i].get<float>();
                }
            }
        }
        if (value.contains("char_voice_on") && value["char_voice_on"].is_array()) {
            for (std::size_t i = 0; i < settings.char_voice_on.size() && i < value["char_voice_on"].size(); ++i) {
                if (value["char_voice_on"][i].is_boolean()) {
                    settings.char_voice_on[i] = value["char_voice_on"][i].get<bool>();
                }
            }
        }
    } catch (...) {
    }
    return settings;
}

bool save_settings(const std::filesystem::path& path, const UserSettings& settings) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    nlohmann::json value = {
        {"text_speed", settings.text_speed},
        {"auto_speed", settings.auto_speed},
        {"master_volume", settings.master_volume},
        {"bgm_volume", settings.bgm_volume},
        {"se_volume", settings.se_volume},
        {"voice_volume", settings.voice_volume},
        {"sysse_volume", settings.sysse_volume},
        {"bgv_volume", settings.bgv_volume},
        {"bgm_voice_volume", settings.bgm_voice_volume},
        {"window_alpha", settings.window_alpha},
        {"fullscreen", settings.fullscreen},
        {"effect", settings.effect},
        {"tablet_ui", settings.tablet_ui},
        {"finish_mode", settings.finish_mode},
        {"sys_voice_char", settings.sys_voice_char},
        {"sys_voice_on", settings.sys_voice_on},
        {"text_color", settings.text_color},
        {"skip_unread", settings.skip_unread},
        {"ctrl_skip", settings.ctrl_skip},
        {"skip_continue", settings.skip_continue},
        {"auto_continue", settings.auto_continue},
        {"bgm_voice_fade", settings.bgm_voice_fade},
        {"voice_skip", settings.voice_skip},
        {"auto_stop", settings.auto_stop},
        {"char_voice_volume", settings.char_voice_volume},
        {"char_voice_on", settings.char_voice_on},
    };
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) return false;
    output << value.dump(2) << "\n";
    return output.good();
}

}  // namespace artc
