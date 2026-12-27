#include "Config.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <stdexcept>

namespace artc {

namespace {

std::string sanitize_save_id(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    for (unsigned char ch : raw) {
        if (std::isalnum(ch)) {
            out.push_back(static_cast<char>(std::tolower(ch)));
        } else if ((ch == '_' || ch == '-' || ch == ' ') && !out.empty() && out.back() != '_') {
            out.push_back('_');
        }
    }
    while (!out.empty() && out.back() == '_') out.pop_back();
    if (out.size() >= 3) return out.substr(0, 48);
    // Non-ASCII title (e.g. Japanese/Chinese): derive deterministic ASCII ID via FNV-1a
    std::uint32_t hash = 2166136261u;
    for (unsigned char ch : raw) {
        hash ^= ch;
        hash *= 16777619u;
    }
    char buf[24]{};
    std::snprintf(buf, sizeof(buf), "game_%08x", hash);
    return buf;
}

}  // namespace

std::optional<Config> Config::load_safe(const std::filesystem::path& path,
                                        std::string* error) {
    auto fail = [&](const std::string& msg) -> std::optional<Config> {
        if (error) *error = msg;
        return std::nullopt;
    };
    std::ifstream in(path, std::ios::binary);
    if (!in) return fail("cannot open runner config: " + path.string());
    nlohmann::json j = nlohmann::json::parse(in, nullptr, false);
    if (j.is_discarded() || !j.is_object()) {
        return fail("invalid runner config JSON: " + path.string());
    }
    auto get_str = [&](const char* key, std::string& out) -> bool {
        if (!j.contains(key) || !j.at(key).is_string()) return false;
        out = j.at(key).get<std::string>();
        return true;
    };
    auto get_int = [&](const char* key, int& out) -> bool {
        if (!j.contains(key) || !j.at(key).is_number_integer()) return false;
        out = j.at(key).get<int>();
        return true;
    };

    Config c;
    c.source_path_ = path;
    if (!get_str("window_title", c.window_title_)) return fail("missing window_title");
    if (!get_int("logical_width", c.logical_width_)) return fail("missing logical_width");
    if (!get_int("logical_height", c.logical_height_)) return fail("missing logical_height");
    if (!get_str("entry_script", c.entry_script_)) return fail("missing entry_script");
    if (!get_str("default_font", c.default_font_)) return fail("missing default_font");

    if (j.contains("save_id") && j["save_id"].is_string() && !j["save_id"].get<std::string>().empty()) {
        c.save_id_ = sanitize_save_id(j["save_id"].get<std::string>());
    } else {
        c.save_id_ = sanitize_save_id(c.window_title_);
    }
    if (j.contains("brand_voice") && j["brand_voice"].is_string()) {
        c.brand_voice_ = j["brand_voice"].get<std::string>();
    }
    if (j.contains("voice_prefixes") && j["voice_prefixes"].is_array()) {
        for (const auto& v : j["voice_prefixes"]) {
            if (v.is_string()) c.voice_prefixes_.push_back(v.get<std::string>());
        }
    }
    if (j.contains("map_routes") && j["map_routes"].is_array()) {
        for (const auto& item : j["map_routes"]) {
            if (!item.is_object()) continue;
            MapRouteDef route;
            route.var = item.value("var", "");
            route.label = item.value("label", "");
            if (item.contains("places") && item["places"].is_array()) {
                for (const auto& p : item["places"]) {
                    if (p.is_number_integer()) route.places.push_back(p.get<int>());
                }
            }
            if (item.contains("scripts") && item["scripts"].is_array()) {
                for (const auto& s : item["scripts"]) {
                    if (s.is_string()) route.scripts.push_back(s.get<std::string>());
                }
            }
            if (!route.var.empty() && !route.scripts.empty()) {
                c.map_routes_.push_back(std::move(route));
            }
        }
    }

    if (j.contains("script_base") && j["script_base"].is_string()) {
        c.script_base_ = j["script_base"].get<std::string>();
    }

    if (j.contains("path_mappings") && j["path_mappings"].is_object()) {
        for (auto it = j["path_mappings"].begin(); it != j["path_mappings"].end(); ++it) {
            if (it.value().is_string()) {
                c.path_mappings_[it.key()] = it.value().get<std::string>();
            }
        }
    }

    if (j.contains("ui") && j["ui"].is_object() && j["ui"].contains("textbox") &&
        j["ui"]["textbox"].is_string()) {
        c.ui_textbox_ = j["ui"]["textbox"].get<std::string>();
    }

    if (j.contains("font_layout") && j["font_layout"].is_object()) {
        c.font_layout_ = j["font_layout"];
    }

    if (j.contains("extensions") && j["extensions"].is_object()) {
        const auto& e = j["extensions"];
        if (e.contains("image") && e["image"].is_string()) {
            c.image_ext_ = e["image"].get<std::string>();
        }
    }

    if (j.contains("color_tones") && j["color_tones"].is_object()) {
        for (auto it = j["color_tones"].begin(); it != j["color_tones"].end(); ++it) {
            if (it.value().is_string()) {
                c.color_tones_[it.key()] = it.value().get<std::string>();
            }
        }
    }

    if (j.contains("audio") && j["audio"].is_object()) {
        const auto& a = j["audio"];
        if (a.contains("sound_ext") && a["sound_ext"].is_string()) {
            c.audio_.sound_ext = a["sound_ext"].get<std::string>();
        }
        if (a.contains("voice_channels") && a["voice_channels"].is_array()) {
            c.audio_.voice_channels.clear();
            for (const auto& value : a["voice_channels"]) {
                if (value.is_number_integer()) c.audio_.voice_channels.push_back(value.get<int>());
            }
        }
        if (a.contains("se_channels") && a["se_channels"].is_array()) {
            c.audio_.se_channels.clear();
            for (const auto& value : a["se_channels"]) {
                if (value.is_number_integer()) c.audio_.se_channels.push_back(value.get<int>());
            }
        }
        if (a.contains("bgm_intro_suffix") && a["bgm_intro_suffix"].is_string()) {
            c.audio_.bgm_intro_suffix = a["bgm_intro_suffix"].get<std::string>();
        }
        if (a.contains("bgm_loop_suffix") && a["bgm_loop_suffix"].is_string()) {
            c.audio_.bgm_loop_suffix = a["bgm_loop_suffix"].get<std::string>();
        }
    }

    if (j.contains("extra_bgm") && j["extra_bgm"].is_object()) {
        for (auto it = j["extra_bgm"].begin(); it != j["extra_bgm"].end(); ++it) {
            if (!it.value().is_object()) continue;
            BgmEntry entry;
            entry.name = it.key();
            if (it.value().contains("intro") && it.value()["intro"].is_string()) {
                entry.intro = it.value()["intro"].get<std::string>();
            }
            if (it.value().contains("loop") && it.value()["loop"].is_string()) {
                entry.loop = it.value()["loop"].get<std::string>();
            }
            if (it.value().contains("intro_exists") && it.value()["intro_exists"].is_boolean()) {
                entry.intro_exists = it.value()["intro_exists"].get<bool>();
            }
            c.extra_bgm_[it.key()] = std::move(entry);
        }
    }

    if (j.contains("fgpos_table") && j["fgpos_table"].is_object()) {
        for (auto head = j["fgpos_table"].begin(); head != j["fgpos_table"].end(); ++head) {
            if (!head.value().is_object()) continue;
            auto& by_key = c.fgpos_[head.key()];
            for (auto item = head.value().begin(); item != head.value().end(); ++item) {
                if (!item.value().is_array() || item.value().size() < 2) continue;
                if (!item.value()[0].is_number_integer() || !item.value()[1].is_number_integer()) {
                    continue;
                }
                by_key[item.key()] = FgPosition{
                    item.value()[0].get<int>(),
                    item.value()[1].get<int>(),
                };
            }
        }
    }

    if (j.contains("fg_size_scales") && j["fg_size_scales"].is_object()) {
        for (auto it = j["fg_size_scales"].begin(); it != j["fg_size_scales"].end(); ++it) {
            if (it.value().is_number()) {
                c.fg_size_scales_[it.key()] = it.value().get<double>();
            }
        }
    }

    if (j.contains("scripts") && j["scripts"].is_array()) {
        for (const auto& value : j["scripts"]) {
            if (value.is_string()) c.scripts_.push_back(value.get<std::string>());
        }
    }

    if (c.entry_script_.empty() || c.script_base_.empty()) {
        return fail("runner config has empty entry_script/script_base");
    }
    return c;
}

Config Config::load(const std::filesystem::path& path) {
    std::string error;
    auto loaded = load_safe(path, &error);
    if (!loaded) throw std::runtime_error(error);
    return std::move(*loaded);
}

std::optional<FgPosition> Config::fg_position(const std::string& head,
                                              const std::string& key) const {
    auto h = fgpos_.find(head);
    if (h == fgpos_.end()) return std::nullopt;
    auto k = h->second.find(key);
    if (k == h->second.end()) return std::nullopt;
    return k->second;
}

double Config::fg_scale(const std::string& size_key) const {
    auto it = fg_size_scales_.find(size_key);
    return it == fg_size_scales_.end() ? 1.0 : it->second;
}

const BgmEntry* Config::bgm(const std::string& logical_name) const {
    auto it = extra_bgm_.find(logical_name);
    return it == extra_bgm_.end() ? nullptr : &it->second;
}

std::string Config::join(const std::string& base, const std::string& relative) const {
    if (base.empty()) return relative;
    if (relative.empty()) return base;
    std::string out = base;
    if (out.back() != '/' && out.back() != '\\') out.push_back('/');
    std::size_t pos = 0;
    while (pos < relative.size() && (relative[pos] == '/' || relative[pos] == '\\')) ++pos;
    out += relative.substr(pos);
    return out;
}

std::string Config::resolve_magic(const std::string& value) const {
    if (value.empty() || value.front() != ':') return value;
    std::string best;
    std::string result;
    for (const auto& [prefix, base] : path_mappings_) {
        if (prefix.empty() || prefix.front() != ':') continue;
        if (value.compare(0, prefix.size(), prefix) == 0 && prefix.size() > best.size()) {
            best = prefix;
            result = join(base, value.substr(prefix.size()));
        }
    }
    return best.empty() ? value : result;
}

std::string Config::script_path(const std::string& name) const {
    std::string value = name;
    if (value.size() >= 4 && value.substr(value.size() - 4) == ".ast") {
        value = value.substr(0, value.size() - 4);
    }
    return join(script_base_, value + ".ast");
}

}  // namespace artc
