#include <cstdlib>
#include <algorithm>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <unordered_set>
#include <vector>

#include <SDL.h>
#include <SDL_image.h>
#include <SDL_mixer.h>
#include <SDL_ttf.h>

#ifdef __SWITCH__
#include <switch.h>
#endif

#include "AssetManager.hpp"
#include "AudioPlayer.hpp"
#include "Config.hpp"
#include "Engine.hpp"
#include "Gallery.hpp"
#include "GameSelector.hpp"
#include "InputHandler.hpp"
#include "LuaHost.hpp"
#include "LuaLoader.hpp"
#include "Renderer.hpp"
#include "SaveManager.hpp"
#include "Settings.hpp"

namespace {

// Boot trace: written before anything else so a crash in init is still visible.
#ifdef __SWITCH__
void tlog_reset() {
    std::ofstream log("sdmc:/artemis_boot.log", std::ios::trunc);
}

void tlog(const std::string& message) {
    std::ofstream log("sdmc:/artemis_boot.log", std::ios::app);
    if (log) {
        log << message << "\n";
        log.flush();
    }
}
#else
void tlog_reset() {}
void tlog(const std::string&) {}
#endif

#ifdef __SWITCH__
void on_terminate() {
    tlog("!! std::terminate");
    std::abort();
}
#else
void on_terminate() {}
#endif

struct Options {
    std::filesystem::path root;
    std::filesystem::path config;
    std::filesystem::path games_dir;
    std::filesystem::path save_dir;
    std::string screenshot;
    std::string ui_screenshot;
    std::string ui_screen;
    int width = 0;
    int height = 0;
    int steps = 0;
    bool root_set = false;
    bool config_set = false;
    bool games_dir_set = false;
    bool save_dir_set = false;
    bool no_title = false;
};

Options parse_options(int argc, char** argv) {
    Options options;
#ifdef __SWITCH__
    options.root = "romfs:/";
    options.config = "romfs:/runner_config.json";
    options.games_dir = "sdmc:/switch/artemis_runner/games";
    options.save_dir = "sdmc:/switch/artemis_runner/saves";
#else
    options.root = "build_temp/pc_unpacked";
    options.config = "runner_config.json";
    options.games_dir = "games";
    options.save_dir = "saves";
#endif
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--root" && i + 1 < argc) {
            options.root = argv[++i];
            options.root_set = true;
        } else if (arg == "--config" && i + 1 < argc) {
            options.config = argv[++i];
            options.config_set = true;
        } else if (arg == "--games-dir" && i + 1 < argc) {
            options.games_dir = argv[++i];
            options.games_dir_set = true;
        } else if (arg == "--save-dir" && i + 1 < argc) {
            options.save_dir = argv[++i];
            options.save_dir_set = true;
        } else if (arg == "--no-title") {
            options.no_title = true;
        } else if (arg == "--width" && i + 1 < argc) {
            options.width = std::atoi(argv[++i]);
        } else if (arg == "--height" && i + 1 < argc) {
            options.height = std::atoi(argv[++i]);
        } else if (arg == "--screenshot" && i + 1 < argc) {
            options.screenshot = argv[++i];
        } else if (arg == "--ui-screenshot" && i + 1 < argc) {
            options.ui_screenshot = argv[++i];
        } else if (arg == "--ui-screen" && i + 1 < argc) {
            options.ui_screen = argv[++i];
        } else if (arg == "--steps" && i + 1 < argc) {
            options.steps = std::atoi(argv[++i]);
        }
    }
    if (options.root_set && !options.config_set) {
        const auto candidate = options.root / "runner_config.json";
        std::error_code ec;
        if (std::filesystem::is_regular_file(candidate, ec)) options.config = candidate;
    }
    if (options.config_set && !options.root_set) {
        options.root = options.config.parent_path();
    }
    return options;
}

SDL_Window* create_window(const artc::Config& config, int width, int height,
                          const std::string& title) {
    SDL_Window* window = SDL_CreateWindow(
        title.c_str(),
        SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
        width, height,
        SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
    if (!window) throw std::runtime_error(std::string("SDL_CreateWindow: ") + SDL_GetError());
    return window;
}

int run_selector(SDL_Window* window, const std::vector<artc::GameEntry>& games,
                 const artc::Config& first_config) {
    artc::GameSelector selector(
        window,
        first_config.default_font().empty()
            ? std::filesystem::path()
            : games.front().root / first_config.default_font(),
        first_config.logical_width(), first_config.logical_height());
    artc::InputHandler input;
    int cursor = 0;
    bool selected = false;
    while (!selected) {
        input.poll();
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            for (artc::Action action : input.handle_event(event)) {
                if (action == artc::Action::Quit) return -1;
                if (action == artc::Action::SelectUp) {
                    cursor = (cursor + static_cast<int>(games.size()) - 1) %
                             static_cast<int>(games.size());
                } else if (action == artc::Action::SelectDown) {
                    cursor = (cursor + 1) % static_cast<int>(games.size());
                } else if (action == artc::Action::Next ||
                           action == artc::Action::Confirm) {
                    selected = true;
                }
            }
        }
        selector.draw(games, cursor);
        selector.present();
        SDL_Delay(16);
    }
    return cursor;
}

}  // namespace

int main(int argc, char** argv) {
    std::set_terminate(on_terminate);
    tlog_reset();
    tlog("=== main entry ===");
    bool romfs_mounted = false;
#ifdef __SWITCH__
#ifdef ARTC_NRO
    // The standalone NRO has no embedded RomFS; avoid touching the romfs
    // service at all (Ryujinx raises an unhandled exception for a missing one).
    romfs_mounted = false;
    tlog("ARTC_NRO build: skipping romfs");
#else
    tlog("romfsInit begin");
    romfs_mounted = R_SUCCEEDED(romfsInit());
    tlog(romfs_mounted ? "romfsInit ok" : "romfsInit FAILED");
    if (!romfs_mounted) {
        std::cerr << "[warn] romfsInit failed; starting in launcher mode\n";
    }
#endif
#endif
    const Options options = parse_options(argc, argv);
    tlog("options root=" + options.root.string() + " config=" + options.config.string());

    // Initialize SDL subsystem by subsystem so a failure names the culprit.
    struct { Uint32 flag; const char* name; } subsystems[] = {
        {SDL_INIT_VIDEO, "video"},
        {SDL_INIT_AUDIO, "audio"},
        {SDL_INIT_GAMECONTROLLER, "gamecontroller"},
        {SDL_INIT_EVENTS, "events"},
    };
    bool sdl_ok = true;
    for (const auto& sub : subsystems) {
        tlog(std::string("SDL_InitSubSystem begin: ") + sub.name);
        if (SDL_InitSubSystem(sub.flag) != 0) {
            tlog(std::string("SDL_InitSubSystem FAILED: ") + sub.name + ": " + SDL_GetError());
            sdl_ok = false;
            break;
        }
        tlog(std::string("SDL_InitSubSystem ok: ") + sub.name);
    }
    if (!sdl_ok) {
#ifdef __SWITCH__
        if (romfs_mounted) romfsExit();
#endif
        return 1;
    }
    tlog("SDL subsystem init done");

    IMG_Init(IMG_INIT_PNG | IMG_INIT_JPG);
    tlog("IMG_Init done");
    TTF_Init();
    tlog("TTF_Init done");

    // Titles whose scenario is a Lua program (system/first.iet [lua] + engine
    // tag API) cannot run on the .ast driven core; they use the LuaHost
    // runtime instead.
    if (artc::lua_host_applicable(options.root.string())) {
        tlog("LuaHost title detected");
        artc::lua_host_set_args(argc, argv);
        const int rc = artc::run_lua_host(options.root.string(), options.width, options.height);
        TTF_Quit();
        IMG_Quit();
        SDL_Quit();
#ifdef __SWITCH__
        if (romfs_mounted) romfsExit();
#endif
        return rc;
    }

    int exit_code = 0;
    SDL_Window* window = nullptr;
#ifdef __SWITCH__
    std::ofstream debug_log("sdmc:/artemis_debug.log", std::ios::trunc);
    if (debug_log) {
        debug_log << "boot root=" << options.root << " config=" << options.config << "\n";
        debug_log.flush();
    }
#endif
    try {
        bool direct = true;
        if (options.games_dir_set) {
            direct = false;
        } else if (!options.root_set && !options.config_set) {
#ifdef ARTC_NRO
            direct = false;
#elif defined(__SWITCH__)
            direct = false;
            if (romfs_mounted) {
                std::error_code ec;
                direct = std::filesystem::is_regular_file("romfs:/runner_config.json", ec);
                if (!direct) {
                    std::ifstream probe("romfs:/runner_config.json");
                    direct = probe.good();
                }
            }
#else
            direct = true;
#endif
        }

        std::vector<artc::GameEntry> games;
        artc::GameEntry selected;
        artc::Config config;
        if (direct) {
            std::string cfg_err;
            auto loaded_cfg = artc::Config::load_safe(options.config, &cfg_err);
            if (!loaded_cfg) {
                tlog("[error] " + cfg_err);
                std::cerr << "[error] " << cfg_err << "\n";
                TTF_Quit();
                IMG_Quit();
                SDL_Quit();
#ifdef __SWITCH__
                if (romfs_mounted) romfsExit();
#endif
                return 1;
            }
            config = std::move(*loaded_cfg);
            selected = artc::GameEntry{config.window_title(), options.root, options.config};
#ifdef __SWITCH__
            if (debug_log) {
                debug_log << "config loaded title=" << config.window_title() << "\n";
                debug_log.flush();
            }
#endif
        } else {
            games = artc::scan_games(options.games_dir);
            tlog("scan_games count=" + std::to_string(games.size()));
            if (games.empty()) {
                const std::string msg =
                    "no games found in " + options.games_dir.string() +
                    " (each game needs runner_config.json)";
                std::cerr << "[error] " << msg << "\n";
                tlog("[error] " + msg);
#ifdef __SWITCH__
                if (debug_log) {
                    debug_log << "[error] " << msg << "\n";
                    debug_log.flush();
                }
#endif
                TTF_Quit();
                IMG_Quit();
                SDL_Quit();
#ifdef __SWITCH__
                if (romfs_mounted) romfsExit();
#endif
                return 1;
            }
            std::string first_err;
            auto first_opt = artc::Config::load_safe(games.front().config, &first_err);
            if (!first_opt) {
                tlog("[error] " + first_err);
                TTF_Quit();
                IMG_Quit();
                SDL_Quit();
#ifdef __SWITCH__
                if (romfs_mounted) romfsExit();
#endif
                return 1;
            }
            const artc::Config first_config = std::move(*first_opt);
            const int width = options.width > 0 ? options.width : first_config.logical_width();
            const int height = options.height > 0 ? options.height : first_config.logical_height();
            window = create_window(first_config, width, height, "Artemis NX");
            int chosen = 0;
            if (options.screenshot.empty() && games.size() > 1) {
                chosen = run_selector(window, games, first_config);
                if (chosen < 0) {
                    SDL_DestroyWindow(window);
                    window = nullptr;
                    TTF_Quit();
                    IMG_Quit();
                    SDL_Quit();
#ifdef __SWITCH__
                    if (romfs_mounted) romfsExit();
#endif
                    return 0;
                }
            }
            selected = games[chosen];
            std::string sel_err;
            auto sel_opt = artc::Config::load_safe(selected.config, &sel_err);
            if (!sel_opt) {
                tlog("[error] " + sel_err);
                SDL_DestroyWindow(window);
                TTF_Quit();
                IMG_Quit();
                SDL_Quit();
#ifdef __SWITCH__
                if (romfs_mounted) romfsExit();
#endif
                return 1;
            }
            config = std::move(*sel_opt);
        }

        if (!window) {
            const int width = options.width > 0 ? options.width : config.logical_width();
            const int height = options.height > 0 ? options.height : config.logical_height();
            tlog("create_window begin");
            window = create_window(config, width, height, config.window_title());
            tlog("create_window ok");
        } else {
            SDL_SetWindowTitle(window, config.window_title().c_str());
            SDL_SetWindowSize(window, options.width > 0 ? options.width : config.logical_width(),
                              options.height > 0 ? options.height : config.logical_height());
        }

        tlog("AssetManager init begin: " + selected.root.string());
        artc::AssetManager assets(config, selected.root, [&](const std::string& message) {
            std::cerr << "[asset] " << message << "\n";
#ifdef __SWITCH__
            if (debug_log) debug_log << "[asset] " << message << "\n";
#endif
        });
        tlog("AssetManager init done");
#ifdef __SWITCH__
        if (debug_log) {
            debug_log << "assets indexed direction=" << direct << "\n";
            debug_log.flush();
        }
#endif
        artc::LuaLoader loader;
        artc::Engine engine(config, assets, loader);
        tlog("Renderer init begin");
        artc::Renderer renderer(window, config, assets);
        tlog("Renderer init done");
        artc::AudioPlayer audio(config, assets);
        tlog("AudioPlayer init done");
        artc::InputHandler input;
        // Isolate saves per game via config.save_id() unless user passed --save-dir,
        // while keeping backward compatibility if legacy saves already exist in the root.
        std::filesystem::path active_save_dir = options.save_dir;
        if (!options.save_dir_set && !config.save_id().empty()) {
            const auto isolated = options.save_dir / config.save_id();
            std::error_code ec;
            const bool has_isolated = std::filesystem::is_directory(isolated, ec);
            const bool has_legacy = std::filesystem::is_regular_file(options.save_dir / "slot_1.json", ec) ||
                                    std::filesystem::is_regular_file(options.save_dir / "settings.json", ec);
            if (has_isolated || !has_legacy) {
                active_save_dir = isolated;
            }
        }
        artc::SaveManager saves(active_save_dir);
        artc::UserSettings settings =
            artc::load_settings(active_save_dir / "settings.json");
        artc::Gallery gallery;
        gallery.scan(config, assets);
        gallery.load(active_save_dir / "gallery.json");
        std::vector<artc::GalleryItem> gallery_items;
        auto refresh_gallery = [&] {
            gallery_items = gallery.items();
            for (auto& item : gallery_items) item.unlocked = gallery.is_unlocked(item);
        };
        refresh_gallery();
        std::vector<std::string> bgm_tracks;
        for (int i = 1; i <= 10; ++i) {
            char name[64]{};
            std::snprintf(name, sizeof(name), "sound/ogg/bgm/bgm%02d_a.ogg", i);
            if (!assets.exists(name)) {
                std::snprintf(name, sizeof(name), "sound/ogg/bgm/bgm%02d.ogg", i);
            }
            if (assets.exists(name)) bgm_tracks.push_back(name);
        }
        audio.set_volumes(settings.bgm_volume * settings.master_volume,
                          settings.se_volume * settings.master_volume,
                          settings.voice_volume * settings.master_volume);
        audio.set_bgm_voice_duck(settings.bgm_voice_fade, settings.bgm_voice_volume);
        audio.set_char_voice(settings.char_voice_volume, settings.char_voice_on);
        renderer.set_user_preferences(settings.effect,
                                      static_cast<Uint8>(settings.window_alpha * 255.0f));
#ifndef __SWITCH__
        if (settings.fullscreen) SDL_SetWindowFullscreen(window, SDL_WINDOW_FULLSCREEN_DESKTOP);
#endif

        enum class Screen { Brand, Title, Game, Save, Load, Pause, Settings, Gallery, CGView, Backlog };
        Screen screen = (options.no_title || !options.screenshot.empty())
                            ? Screen::Game
                            : Screen::Brand;
        Screen menu_return = Screen::Game;
        int title_cursor = 0;
        int pending_title_action = -1;
        Uint32 pending_title_at = 0;
        int pause_cursor = 0;
        int slot_cursor = 0;
        int save_page = 1;
        int settings_cursor = 0;
        int settings_page = 1;
        int gallery_cursor = 0;
        int gallery_tab = 0;
        int bgm_cursor = 0;
        int backlog_cursor = 0;
        int backlog_scroll = 0;
        std::string cg_view_path;
        bool save_mode = false;
        std::string pending_thumbnail;
        std::vector<artc::SaveSlotInfo> slots;
        struct BacklogRecord {
            std::string speaker;
            std::string text;
            std::optional<artc::AudioCommand> voice;
            nlohmann::json state;
        };
        std::vector<BacklogRecord> backlog;
        std::vector<artc::BacklogItem> backlog_view;
        std::string last_event_asset;
        std::string last_bg_path;
        Uint32 bg_transition_start = 0;
        int bg_transition_dur = 0;
        bool gallery_dirty = false;
        bool auto_mode = false;
        bool skip_mode = false;
        Uint32 auto_deadline = 0;
        std::unordered_set<std::string> read_lines = saves.load_read_lines();
        bool read_lines_dirty = false;
        std::optional<artc::AudioCommand> last_voice_cmd;
        Uint32 brand_start = SDL_GetTicks();
        bool brand_voice_played = false;
        int brand_stage = -1;
        Screen previous_screen = screen;
        Uint32 screen_changed_ms = SDL_GetTicks();
        std::string last_revealed_text;
        std::size_t reveal_chars = 0;
        float reveal_accum = 0.0f;
        Uint32 reveal_tick = SDL_GetTicks();
        auto utf8_length = [](const std::string& text) {
            std::size_t count = 0;
            for (std::size_t i = 0; i < text.size();) {
                const unsigned char lead = static_cast<unsigned char>(text[i]);
                std::size_t length = 1;
                if ((lead >> 5) == 0x6) length = 2;
                else if ((lead >> 4) == 0xE) length = 3;
                else if ((lead >> 3) == 0x1E) length = 4;
                i += std::min(length, text.size() - i);
                ++count;
            }
            return count;
        };
        auto reset_text_reveal = [&] {
            last_revealed_text.clear();
            reveal_chars = 0;
            reveal_accum = 0.0f;
            reveal_tick = SDL_GetTicks();
            renderer.set_text_reveal(static_cast<std::size_t>(-1));
        };

        auto save_current_settings = [&] {
            settings.text_speed = std::max(0.2f, std::min(3.0f, settings.text_speed));
            settings.auto_speed = std::max(0.2f, std::min(3.0f, settings.auto_speed));
            settings.master_volume = std::max(0.0f, std::min(1.0f, settings.master_volume));
            settings.bgm_volume = std::max(0.0f, std::min(1.0f, settings.bgm_volume));
            settings.se_volume = std::max(0.0f, std::min(1.0f, settings.se_volume));
            settings.voice_volume = std::max(0.0f, std::min(1.0f, settings.voice_volume));
            settings.sysse_volume = std::max(0.0f, std::min(1.0f, settings.sysse_volume));
            settings.bgv_volume = std::max(0.0f, std::min(1.0f, settings.bgv_volume));
            settings.bgm_voice_volume = std::max(0.0f, std::min(1.0f, settings.bgm_voice_volume));
            settings.window_alpha = std::max(0.0f, std::min(1.0f, settings.window_alpha));
            artc::save_settings(active_save_dir / "settings.json", settings);
            audio.set_volumes(settings.bgm_volume * settings.master_volume,
                              settings.se_volume * settings.master_volume,
                              settings.voice_volume * settings.master_volume);
            audio.set_bgm_voice_duck(settings.bgm_voice_fade, settings.bgm_voice_volume);
            audio.set_char_voice(settings.char_voice_volume, settings.char_voice_on);
            renderer.set_user_preferences(settings.effect,
                                          static_cast<Uint8>(settings.window_alpha * 255.0f));
#ifdef __SWITCH__
            // Horizon always presents the application full-screen.  Toggling
            // SDL_WINDOW_FULLSCREEN_DESKTOP here makes Switch's scaled
            // surface jump/resize, so leave the native window untouched.
            settings.fullscreen = true;
#else
            SDL_SetWindowFullscreen(window, settings.fullscreen
                                                 ? SDL_WINDOW_FULLSCREEN_DESKTOP
                                                 : 0);
#endif
        };
        auto flush_read_lines = [&] {
            if (!read_lines_dirty) return;
            saves.save_read_lines(read_lines);
            read_lines_dirty = false;
        };
        auto remember_state = [&] {
            const auto& snap = engine.snapshot();
            if (snap.text.empty()) return;
            BacklogRecord rec;
            rec.speaker = snap.speaker;
            rec.text = snap.text;
            rec.voice = last_voice_cmd;
            rec.state = engine.export_state();
            backlog.push_back(std::move(rec));
            constexpr std::size_t kHistoryLimit = 128;
            if (backlog.size() > kHistoryLimit) backlog.erase(backlog.begin());
        };
        auto open_backlog = [&] {
            backlog_view.clear();
            backlog_view.reserve(backlog.size());
            for (const auto& rec : backlog) {
                backlog_view.push_back(artc::BacklogItem{
                    rec.speaker, rec.text, rec.voice.has_value()});
            }
            if (backlog_view.empty()) return;
            backlog_cursor = static_cast<int>(backlog_view.size()) - 1;
            backlog_scroll = std::max(0, backlog_cursor - 4);
            screen = Screen::Backlog;
        };
        auto auto_save = [&] {
            // Slot 0 is intentionally invisible in the load grid; it is the
            // rolling resume point used by CONTINUE and AUTOLOAD.
            saves.save(0, engine.export_state());
        };
        auto current_line_key = [&]() -> std::string {
            const auto& snap = engine.snapshot();
            return snap.script_name + ":" + std::to_string(snap.block_index) + ":" +
                   std::to_string(snap.command_index);
        };
        auto play_audio = [&] {
            auto cmds = engine.consume_audio();
            for (const auto& c : cmds) {
                if (c.kind == artc::AudioKind::Voice && !c.path.empty()) {
                    last_voice_cmd = c;
                }
            }
            audio.play(cmds);
        };
        auto advance_text = [&](bool force_step = false) {
            const std::string& text = engine.snapshot().text;
            const std::size_t total = utf8_length(text);
            if (!force_step && !text.empty() && reveal_chars < total) {
                reveal_chars = total;
                reveal_accum = static_cast<float>(total);
                renderer.set_text_reveal(reveal_chars);
                return;
            }
            if (!text.empty()) {
                if (read_lines.insert(current_line_key()).second) {
                    read_lines_dirty = true;
                }
            }
            if (settings.voice_skip) {
                audio.play({artc::AudioCommand{artc::AudioKind::VoiceStop}});
            }
            remember_state();
            engine.step(artc::Action::Next);
            play_audio();
            auto_save();
        };
        auto restore_history = [&] {
            open_backlog();
        };
        auto open_settings = [&](Screen back) {
            settings_cursor = 0;
            settings_page = 1;
            menu_return = back;
            screen = Screen::Settings;
        };
        auto open_gallery = [&](Screen back) {
            refresh_gallery();
            gallery_cursor = 0;
            gallery_tab = 0;
            bgm_cursor = 0;
            menu_return = back;
            screen = Screen::Gallery;
        };

        auto refresh_slots = [&] {
            const auto list = saves.list_page(save_page);
            slots.assign(list.begin(), list.end());
        };
        auto play_title_bgm = [&] {
            const artc::BgmEntry* entry = config.bgm("bgm01");
            if (!entry) return;
            artc::AudioCommand command;
            command.kind = artc::AudioKind::Bgm;
            const std::string bgm_dir = config.resolve_magic(":bgm/");
            command.path = bgm_dir + entry->intro;
            command.next_path = bgm_dir + entry->loop;
            command.loop = true;
            audio.play({command});
        };
        bool fade_is_white = false;
        auto start_new_game = [&] {
            tlog("start_new_game begin");
            audio.play({artc::AudioCommand{artc::AudioKind::BgmStop}});
            // Original-style white fade-out from title before heavy script load
            if (screen == Screen::Title) {
                for (int step = 1; step <= 12; ++step) {
                    renderer.draw_title(std::vector<std::string>(6), title_cursor,
                                        saves.latest_slot() >= 0);
                    renderer.set_fade(static_cast<float>(step) / 12.0f, true);
                    renderer.present();
                    SDL_Delay(22);
                }
            }
            engine.start();
            tlog("engine.start done script=" + engine.snapshot().script_name +
                 " bg=" + engine.snapshot().background);
            play_audio();
            backlog.clear();
            last_event_asset.clear();
            last_bg_path.clear();
            reset_text_reveal();
            auto_mode = false;
            skip_mode = false;
            auto_deadline = 0;
            last_voice_cmd.reset();
            screen = Screen::Game;
            previous_screen = Screen::Game;
            screen_changed_ms = SDL_GetTicks();
            fade_is_white = true;
            renderer.set_fade(1.0f, true);
            tlog("start_new_game done");
        };
        auto load_slot = [&](int slot) -> bool {
            auto state = saves.load(slot);
            if (!state) return false;
            std::string error;
            if (!engine.import_state(*state, &error)) {
                std::cerr << "[save] load failed: " << error << "\n";
                return false;
            }
            audio.play({artc::AudioCommand{artc::AudioKind::BgmStop}});
            play_audio();
            backlog.clear();
            last_event_asset = engine.snapshot().background;
            last_bg_path = engine.snapshot().background;
            reset_text_reveal();
            auto_mode = false;
            skip_mode = false;
            auto_deadline = 0;
            last_voice_cmd.reset();
            screen = Screen::Game;
            screen_changed_ms = SDL_GetTicks();
            renderer.set_fade(1.0f);
            return true;
        };
        auto capture_for_save = [&] {
            std::error_code ec;
            std::filesystem::create_directories(active_save_dir, ec);
            pending_thumbnail = (active_save_dir / ".pending.png").string();
            if (!renderer.save_thumbnail(engine.snapshot(), pending_thumbnail)) {
                pending_thumbnail.clear();
            }
        };
        auto open_save_menu = [&](Screen back) {
            flush_read_lines();
            capture_for_save();
            refresh_slots();
            save_mode = true;
            slot_cursor = 0;
            menu_return = back;
            screen = Screen::Save;
        };
        auto open_load_menu = [&](Screen back) {
            flush_read_lines();
            refresh_slots();
            save_mode = false;
            slot_cursor = 0;
            menu_return = back;
            screen = Screen::Load;
        };
        auto save_selected = [&] {
            if (slots.empty()) return;
            const int slot = slots[slot_cursor].slot;
            const auto state = engine.export_state();
            std::string thumbnail;
            if (!pending_thumbnail.empty()) {
                const auto target = saves.thumbnail_path(slot);
                // Switch libstdc++ std::filesystem::copy_file can leave 0-byte
                // files on FAT32 sdmc:; copy explicitly with binary streams.
                std::ifstream in(pending_thumbnail, std::ios::binary);
                std::ofstream out(target, std::ios::binary | std::ios::trunc);
                if (in && out) {
                    out << in.rdbuf();
                    out.flush();
                    if (out.good()) {
                        thumbnail = target.string();
                        renderer.textures().evict(target);
                    }
                }
            }
            if (saves.save(slot, state, thumbnail)) {
                refresh_slots();
                screen = Screen::Game;
            }
        };
        auto stop_game_audio = [&] {
            audio.play({artc::AudioCommand{artc::AudioKind::VoiceStop},
                        artc::AudioCommand{artc::AudioKind::BgmStop}});
        };
        auto pointer_logical = [&](int& x, int& y) {
            return renderer.window_to_logical(input.pointer_x(), input.pointer_y(), x, y);
        };
        const bool sheet_title = assets.exists(config.resolve_magic(":ui/") + "title/btn.png");
        auto title_button_box = [&](int index, int& bx, int& by, int& bw, int& bh) {
            static const int legacy_boxes[][4] = {
                {736, 329, 150, 48}, {736, 393, 207, 48}, {736, 456, 137, 49},
                {736, 520, 168, 48}, {736, 583, 177, 48}, {687, 647, 302, 94},
            };
            static const int sheet_boxes[][4] = {
                {108, 653, 112, 40}, {301, 653, 160, 40}, {541, 653, 128, 40},
                {716, 653, 128, 40}, {862, 653, 128, 40}, {1049, 653, 128, 40},
            };
            const auto& box = sheet_title ? sheet_boxes[index] : legacy_boxes[index];
            bx = box[0];
            by = box[1];
            bw = box[2];
            bh = box[3];
        };
        auto title_button_at = [&](int x, int y) {
            for (int i = 0; i < 6; ++i) {
                int bx = 0, by = 0, bw = 0, bh = 0;
                title_button_box(i, bx, by, bw, bh);
                if (x >= bx && y >= by && x < bx + bw && y < by + bh) {
                    return i;
                }
            }
            return -1;
        };
        int dock_cursor = -1;
        auto message_button_at = [&](int x, int y) {
            // Order (0..9): 0:voice, 1:auto, 2:skip, 3:qsave, 4:qload, 5:save, 6:load, 7:backlog, 8:config, 9:close
            static const int legacy_boxes[][4] = {
                {785, 742, 21, 19}, {745, 743, 13, 17}, {833, 743, 16, 17},
                {543, 743, 54, 17}, {622, 744, 56, 15}, {413, 743, 38, 17},
                {477, 744, 40, 15}, {920, 743, 15, 17}, {876, 742, 17, 19},
                {962, 743, 15, 17},
            };
            static const int sheet_boxes[][4] = {
                {533, 673, 96, 48},  {638, 673, 96, 48}, {745, 673, 64, 48},
                {819, 673, 64, 48},  {894, 673, 64, 48}, {962, 673, 62, 48},
                {1021, 673, 62, 48}, {1089, 673, 72, 48},{1177, 673, 72, 48},
                {1216, 539, 64, 64},
            };
            const auto& boxes = sheet_title ? sheet_boxes : legacy_boxes;
            for (int i = 0; i < 10; ++i) {
                if (x >= boxes[i][0] && y >= boxes[i][1] &&
                    x < boxes[i][0] + boxes[i][2] && y < boxes[i][1] + boxes[i][3]) {
                    return i;
                }
            }
            return -1;
        };
        auto activate_message_button = [&](int idx) {
            dock_cursor = -1;
            renderer.set_dock_cursor(-1);
            if (idx == 0) {
                if (last_voice_cmd) audio.play({*last_voice_cmd});
            } else if (idx == 1) {
                auto_mode = !auto_mode;
                if (auto_mode) skip_mode = false;
                auto_deadline = 0;
            } else if (idx == 2) {
                skip_mode = !skip_mode;
                if (skip_mode) auto_mode = false;
            } else if (idx == 3 || idx == 5) {
                skip_mode = false;
                auto_mode = false;
                open_save_menu(Screen::Game);
            } else if (idx == 4 || idx == 6) {
                skip_mode = false;
                auto_mode = false;
                open_load_menu(Screen::Game);
            } else if (idx == 7) {
                skip_mode = false;
                auto_mode = false;
                restore_history();
            } else if (idx == 8) {
                skip_mode = false;
                auto_mode = false;
                open_settings(Screen::Game);
            } else if (idx == 9) {
                skip_mode = false;
                auto_mode = false;
                engine.step(artc::Action::ToggleUi);
            }
        };
        bool running = true;
        auto title_activate = [&](int index) {
            tlog("title_activate index=" + std::to_string(index));
            if (index == 0) {
                start_new_game();
            } else if (index == 1) {
                const int latest = saves.latest_slot();
                if (latest < 0 || !load_slot(latest)) start_new_game();
            } else if (index == 2) {
                open_load_menu(Screen::Title);
            } else if (index == 3) {
                open_settings(Screen::Title);
            } else if (index == 4) {
                open_gallery(Screen::Title);
            } else {
                running = false;
            }
        };

        bool screenshot_done = false;
        if (!options.ui_screenshot.empty()) {
            if (options.ui_screen == "save") {
                refresh_slots();
                renderer.draw_save_menu(slots, 0, true);
            } else if (options.ui_screen == "load") {
                refresh_slots();
                renderer.draw_save_menu(slots, 0, false);
            } else if (options.ui_screen == "settings") {
                renderer.draw_settings(settings, 0, 1);
            } else if (options.ui_screen == "gallery") {
                renderer.draw_gallery(gallery_items, 0, 0, 0, bgm_tracks);
            } else {
                renderer.draw_title(std::vector<std::string>(6), 0);
            }
            if (!renderer.save_png(options.ui_screenshot)) {
                std::cerr << "[warn] UI screenshot save failed: " << options.ui_screenshot << "\n";
            }
            renderer.present();
            screenshot_done = true;
        }

        if (screen == Screen::Game && options.ui_screenshot.empty()) {
            engine.start();
            play_audio();
        }

        if (!options.screenshot.empty()) {
            for (int i = 0; i < options.steps; ++i) {
                engine.step(artc::Action::Next);
                play_audio();
            }
            renderer.draw(engine.snapshot());
            if (!renderer.save_png(options.screenshot)) {
                std::cerr << "[warn] screenshot save failed: " << options.screenshot << "\n";
            }
            renderer.present();
            screenshot_done = true;
        }

        const std::vector<std::string> title_items = {
            "Start", "Continue", "Load", "Settings", "CG Gallery", "Exit",
        };
        const std::vector<std::string> pause_items = {
            "Resume", "Save", "Load", "Settings", "CG Gallery", "Title", "Exit",
        };

        Uint32 last_skip = 0;
        while (running && !screenshot_done) {
            input.poll();
            SDL_Event event;
            while (SDL_PollEvent(&event)) {
                for (artc::Action action : input.handle_event(event)) {
                    if (action == artc::Action::Quit) {
                        running = false;
                        continue;
                    }
                    if (action == artc::Action::ToggleDebug) {
                        renderer.toggle_debug();
                        continue;
                    }

                    if (screen == Screen::Brand) {
                        const Uint32 elapsed = SDL_GetTicks() - brand_start;
                        const std::string ui = config.resolve_magic(":ui/");
                        const std::string cg = config.resolve_magic(":cg/");
                        if (elapsed < 1200) {
                            renderer.draw_brand("", true);
                            brand_stage = 0;
                        } else if (elapsed < 3500) {
                            if (!brand_voice_played) {
                                if (!config.brand_voice().empty() &&
                                    assets.exists(config.brand_voice())) {
                                    artc::AudioCommand voice;
                                    voice.kind = artc::AudioKind::Bgm;
                                    voice.path = config.brand_voice();
                                    voice.channel = 5;
                                    audio.play({voice});
                                }
                                brand_voice_played = true;
                            }
                            renderer.draw_brand(cg + "logo", true);
                            brand_stage = 1;
                        } else if (elapsed < 5000) {
                            renderer.draw_brand(ui + "logo02", true);
                            brand_stage = 2;
                        } else if (elapsed < 6500) {
                            renderer.draw_brand(ui + "logo01", true);
                            brand_stage = 3;
                        } else if (elapsed < 8500) {
                            renderer.draw_brand(ui + "sys_warning_bg", false);
                            brand_stage = 4;
                        } else {
                            screen = Screen::Title;
                            title_cursor = 0;
                            play_title_bgm();
                        }
                        if (screen == Screen::Brand) {
                            audio.update();
                            renderer.present();
                            SDL_Delay(16);
                        }
                        continue;
                    }

                    if (screen == Screen::Title) {
                        if (action == artc::Action::Menu) {
                            running = false;
                        } else if (action == artc::Action::Pointer) {
                            int x = 0;
                            int y = 0;
                            if (pointer_logical(x, y)) {
                                const int hit = title_button_at(x, y);
                                if (hit >= 0) {
                                    int bx = 0, by = 0, bw = 0, bh = 0;
                                    title_button_box(hit, bx, by, bw, bh);
                                    renderer.begin_press(bx, by, bw, bh);
                                    title_cursor = hit;
                                    pending_title_action = hit;
                                    pending_title_at = SDL_GetTicks() + 140;
                                }
                            }
                        } else if (action == artc::Action::Up ||
                                   action == artc::Action::SelectUp ||
                                   action == artc::Action::Left) {
                            title_cursor = (title_cursor + 5) % 6;
                        } else if (action == artc::Action::Down ||
                                   action == artc::Action::SelectDown ||
                                   action == artc::Action::Right) {
                            title_cursor = (title_cursor + 1) % 6;
                        } else if (action == artc::Action::Next ||
                                   action == artc::Action::Confirm) {
                            title_activate(title_cursor);
                        }
                        continue;
                    }

                    if (screen == Screen::Game) {
                        const bool in_select = engine.snapshot().select.active;
                        if (action == artc::Action::Menu) {
                            dock_cursor = -1;
                            renderer.set_dock_cursor(-1);
                            pause_cursor = 0;
                            screen = Screen::Pause;
                        } else if (action == artc::Action::QuickSave) {
                            dock_cursor = -1;
                            renderer.set_dock_cursor(-1);
                            open_save_menu(Screen::Game);
                        } else if (action == artc::Action::QuickLoad) {
                            dock_cursor = -1;
                            renderer.set_dock_cursor(-1);
                            open_load_menu(Screen::Game);
                        } else if (!in_select && dock_cursor >= 0 &&
                                   (action == artc::Action::ToggleUi ||
                                    action == artc::Action::Back ||
                                    action == artc::Action::SelectUp ||
                                    action == artc::Action::Up)) {
                            // Press B (or Up) while focused on dock buttons to cancel focus.
                            dock_cursor = -1;
                            renderer.set_dock_cursor(-1);
                        } else if (!in_select && engine.snapshot().textbox_visible &&
                                   (action == artc::Action::SelectDown ||
                                    action == artc::Action::Down ||
                                    action == artc::Action::Left ||
                                    action == artc::Action::Right)) {
                            if (dock_cursor < 0) {
                                dock_cursor = (action == artc::Action::Left) ? 8 : 0;
                            } else if (action == artc::Action::Left) {
                                dock_cursor = (dock_cursor + 8) % 9;
                            } else if (action == artc::Action::Right) {
                                dock_cursor = (dock_cursor + 1) % 9;
                            }
                            renderer.set_dock_cursor(dock_cursor);
                        } else if (!in_select && dock_cursor >= 0 &&
                                   (action == artc::Action::Confirm ||
                                    action == artc::Action::Next)) {
                            activate_message_button(dock_cursor);
                        } else if (action == artc::Action::Back) {
                            restore_history();
                        } else if (action == artc::Action::Pointer) {
                            int px = 0;
                            int py = 0;
                            const int hit = pointer_logical(px, py) ? message_button_at(px, py) : -1;
                            if (hit >= 0) {
                                activate_message_button(hit);
                            } else {
                                dock_cursor = -1;
                                renderer.set_dock_cursor(-1);
                                advance_text();
                            }
                        } else if (in_select) {
                            engine.step(action);
                            play_audio();
                        } else {
                            if (action == artc::Action::Next ||
                                action == artc::Action::Confirm) {
                                if (skip_mode || auto_mode) {
                                    skip_mode = false;
                                    auto_mode = false;
                                } else {
                                    advance_text();
                                }
                            } else if (action == artc::Action::Skip) {
                                if (settings.ctrl_skip) advance_text(true);
                            } else {
                                engine.step(action);
                                play_audio();
                            }
                        }
                        continue;
                    }

                    if (screen == Screen::Pause) {
                        if (action == artc::Action::Menu || action == artc::Action::Back ||
                            action == artc::Action::ToggleUi) {
                            screen = Screen::Game;
                        } else if (action == artc::Action::Up ||
                                   action == artc::Action::SelectUp) {
                            pause_cursor = (pause_cursor + 6) % 7;
                        } else if (action == artc::Action::Down ||
                                   action == artc::Action::SelectDown) {
                            pause_cursor = (pause_cursor + 1) % 7;
                        } else if (action == artc::Action::Next ||
                                   action == artc::Action::Confirm) {
                            if (pause_cursor == 0) {
                                screen = Screen::Game;
                            } else if (pause_cursor == 1) {
                                open_save_menu(Screen::Pause);
                            } else if (pause_cursor == 2) {
                                open_load_menu(Screen::Pause);
                            } else if (pause_cursor == 3) {
                                open_settings(Screen::Pause);
                            } else if (pause_cursor == 4) {
                                open_gallery(Screen::Pause);
                            } else if (pause_cursor == 5) {
                                stop_game_audio();
                                screen = Screen::Title;
                                title_cursor = 0;
                            } else {
                                running = false;
                            }
                        }
                        continue;
                    }

                    if (screen == Screen::Settings) {
                        const int max_pages = sheet_title ? 5 : 3;
                        const int item_count = sheet_title
                            ? (settings_page == 1 ? 6 : (settings_page == 2 ? 8 : (settings_page == 3 ? 10 : (settings_page == 4 ? 10 : 1))))
                            : (settings_page == 1 ? 8 : (settings_page == 2 ? 6 : 1));
                        if (action == artc::Action::Menu || action == artc::Action::Back ||
                            action == artc::Action::ToggleUi) {
                            save_current_settings();
                            screen = menu_return;
                        } else if (action == artc::Action::PageLeft) {
                            settings_page = (settings_page <= 1) ? max_pages : (settings_page - 1);
                            settings_cursor = 0;
                        } else if (action == artc::Action::PageRight) {
                            settings_page = (settings_page >= max_pages) ? 1 : (settings_page + 1);
                            settings_cursor = 0;
                        } else if (action == artc::Action::Pointer) {
                            int x = 0;
                            int y = 0;
                            if (pointer_logical(x, y)) {
                                if (x >= 213 && x < 420 && y >= 60 && y < 108) {
                                    settings_page = 1;
                                    settings_cursor = 0;
                                } else if (x >= 421 && x < 624 && y >= 60 && y < 108) {
                                    settings_page = 2;
                                    settings_cursor = 0;
                                } else if (x >= 625 && x < 815 && y >= 60 && y < 108) {
                                    settings_page = 3;
                                    settings_cursor = 0;
                                } else if (x >= 484 && x < 574 && y >= 726 && y < 760) {
                                    settings = artc::UserSettings{};
                                    save_current_settings();
                                } else if (x >= 886 && x < 965 && y >= 727 && y < 760) {
                                    save_current_settings();
                                    screen = menu_return;
                                } else if (x >= 733 && x < 833 && y >= 727 && y < 760) {
                                    save_current_settings();
                                    screen = Screen::Title;
                                } else if (settings_page == 1) {
                                    if (y >= 130 && y < 165) {
                                        settings.fullscreen = x >= 400;
                                        settings_cursor = 0;
                                    } else if (y >= 195 && y < 235) {
                                        settings.effect = x < 400;
                                        settings_cursor = 1;
                                    } else if (y >= 265 && y < 305) {
                                        settings.sysse_volume = std::clamp((x - 269) / 228.0f, 0.0f, 1.0f);
                                        settings_cursor = 2;
                                    } else if (y >= 360 && y < 400 && x < 700) {
                                        settings.text_speed = std::clamp((x - 196) / 228.0f, 0.0f, 1.0f) * 3.0f;
                                        settings_cursor = 3;
                                    } else if (y >= 435 && y < 475 && x < 700) {
                                        settings.auto_speed = std::clamp((x - 196) / 228.0f, 0.0f, 1.0f) * 3.0f;
                                        settings_cursor = 4;
                                    } else if (y >= 510 && y < 550) {
                                        settings.window_alpha = std::clamp((x - 196) / 228.0f, 0.0f, 1.0f);
                                        settings_cursor = 5;
                                    } else if (y >= 355 && y < 390 && x >= 700) {
                                        settings.text_color = x < 850;
                                        settings_cursor = 6;
                                    } else if (y >= 430 && y < 465 && x >= 700) {
                                        settings.skip_unread = x < 850;
                                        settings_cursor = 7;
                                    }
                                } else if (settings_page == 2) {
                                    const int row = (y - 190) / 72;
                                    if (y >= 190 && y < 630 && x >= 196 && x < 424) {
                                        const float value = std::clamp((x - 196) / 228.0f, 0.0f, 1.0f);
                                        settings_cursor = std::clamp(row, 0, 4);
                                        if (row == 0) settings.master_volume = value;
                                        else if (row == 1) settings.bgm_volume = value;
                                        else if (row == 2) settings.se_volume = value;
                                        else if (row == 3) settings.voice_volume = value;
                                        else if (row == 4) settings.sysse_volume = value;
                                    }
                                }
                                save_current_settings();
                            }
                        } else if (action == artc::Action::Up ||
                                   action == artc::Action::SelectUp) {
                            settings_cursor = (settings_cursor + item_count - 1) % item_count;
                        } else if (action == artc::Action::Down ||
                                   action == artc::Action::SelectDown) {
                            settings_cursor = (settings_cursor + 1) % item_count;
                        } else if (action == artc::Action::Left ||
                                   action == artc::Action::Right ||
                                   action == artc::Action::Confirm ||
                                   action == artc::Action::Next) {
                            const float direction =
                                action == artc::Action::Left ? -1.0f : 1.0f;
                            const bool activate = action == artc::Action::Confirm ||
                                                  action == artc::Action::Next;
                            if (sheet_title) {
                                if (settings_page == 1) {
                                    if (settings_cursor == 0) settings.fullscreen = !settings.fullscreen;
                                    else if (settings_cursor == 1) settings.effect = !settings.effect;
                                    else if (settings_cursor == 2) settings.tablet_ui = !settings.tablet_ui;
                                    else if (settings_cursor == 3) {
                                        settings.finish_mode = (settings.finish_mode + (direction < 0 ? 2 : 1)) % 3;
                                    } else if (settings_cursor == 4) {
                                        settings.sys_voice_char = (settings.sys_voice_char + (direction < 0 ? 3 : 1)) % 4;
                                    } else if (settings_cursor == 5) {
                                        if (activate) settings.sys_voice_on = !settings.sys_voice_on;
                                        else settings.sysse_volume += direction * 0.05f;
                                    }
                                } else if (settings_page == 2) {
                                    if (settings_cursor == 0) settings.text_speed += direction * 0.2f;
                                    else if (settings_cursor == 1) settings.auto_speed += direction * 0.2f;
                                    else if (settings_cursor == 2) settings.window_alpha += direction * 0.05f;
                                    else if (settings_cursor == 3) settings.text_color = !settings.text_color;
                                    else if (settings_cursor == 4) settings.skip_unread = !settings.skip_unread;
                                    else if (settings_cursor == 5) settings.ctrl_skip = !settings.ctrl_skip;
                                    else if (settings_cursor == 6) settings.skip_continue = !settings.skip_continue;
                                    else if (settings_cursor == 7) settings.auto_continue = !settings.auto_continue;
                                } else if (settings_page == 3) {
                                    if (settings_cursor == 0) settings.master_volume += direction * 0.05f;
                                    else if (settings_cursor == 1) settings.bgm_volume += direction * 0.05f;
                                    else if (settings_cursor == 2) settings.se_volume += direction * 0.05f;
                                    else if (settings_cursor == 3) settings.voice_volume += direction * 0.05f;
                                    else if (settings_cursor == 4) settings.sysse_volume += direction * 0.05f;
                                    else if (settings_cursor == 5) settings.bgv_volume += direction * 0.05f;
                                    else if (settings_cursor == 6) settings.bgm_voice_volume += direction * 0.05f;
                                    else if (settings_cursor == 7) settings.bgm_voice_fade = !settings.bgm_voice_fade;
                                    else if (settings_cursor == 8) settings.voice_skip = !settings.voice_skip;
                                    else if (settings_cursor == 9) settings.auto_stop = !settings.auto_stop;
                                } else if (settings_page == 4) {
                                    const int ci = std::clamp(settings_cursor, 0, 9);
                                    if (activate) settings.char_voice_on[ci] = !settings.char_voice_on[ci];
                                    else settings.char_voice_volume[ci] = std::clamp(settings.char_voice_volume[ci] + direction * 0.05f, 0.0f, 1.0f);
                                }
                                settings.text_speed = std::clamp(settings.text_speed, 0.2f, 3.0f);
                                settings.auto_speed = std::clamp(settings.auto_speed, 0.2f, 3.0f);
                                settings.window_alpha = std::clamp(settings.window_alpha, 0.0f, 1.0f);
                                settings.master_volume = std::clamp(settings.master_volume, 0.0f, 1.0f);
                                settings.bgm_volume = std::clamp(settings.bgm_volume, 0.0f, 1.0f);
                                settings.se_volume = std::clamp(settings.se_volume, 0.0f, 1.0f);
                                settings.voice_volume = std::clamp(settings.voice_volume, 0.0f, 1.0f);
                                settings.sysse_volume = std::clamp(settings.sysse_volume, 0.0f, 1.0f);
                                settings.bgv_volume = std::clamp(settings.bgv_volume, 0.0f, 1.0f);
                                settings.bgm_voice_volume = std::clamp(settings.bgm_voice_volume, 0.0f, 1.0f);
                                save_current_settings();
                            } else if (settings_page == 1) {
                                if (settings_cursor == 0) {
                                    if (activate || action == artc::Action::Left ||
                                        action == artc::Action::Right) settings.fullscreen = !settings.fullscreen;
                                } else if (settings_cursor == 1) {
                                    if (activate || action == artc::Action::Left ||
                                        action == artc::Action::Right) settings.effect = !settings.effect;
                                } else if (settings_cursor == 2) {
                                    settings.sysse_volume += direction * 0.05f;
                                } else if (settings_cursor == 3) {
                                    settings.text_speed += direction * 0.1f;
                                } else if (settings_cursor == 4) {
                                    settings.auto_speed += direction * 0.1f;
                                } else if (settings_cursor == 5) {
                                    settings.window_alpha += direction * 0.05f;
                                } else if (settings_cursor == 6) {
                                    if (activate || action == artc::Action::Left ||
                                        action == artc::Action::Right) settings.text_color = !settings.text_color;
                                } else if (settings_cursor == 7) {
                                    if (activate || action == artc::Action::Left ||
                                        action == artc::Action::Right) settings.skip_unread = !settings.skip_unread;
                                }
                            } else if (settings_page == 2) {
                                if (settings_cursor == 0) settings.master_volume += direction * 0.05f;
                                else if (settings_cursor == 1) settings.bgm_volume += direction * 0.05f;
                                else if (settings_cursor == 2) settings.se_volume += direction * 0.05f;
                                else if (settings_cursor == 3) settings.voice_volume += direction * 0.05f;
                                else if (settings_cursor == 4) settings.sysse_volume += direction * 0.05f;
                                else if (settings_cursor == 5) settings.bgm_voice_fade = !settings.bgm_voice_fade;
                            }
                            save_current_settings();
                        }
                        continue;
                    }

                    if (screen == Screen::Gallery) {
                        if (action == artc::Action::Menu || action == artc::Action::Back ||
                            action == artc::Action::ToggleUi) {
                            screen = menu_return;
                        } else if (action == artc::Action::PageLeft) {
                            gallery_tab = (gallery_tab + 2) % 3;
                            gallery_cursor = 0;
                        } else if (action == artc::Action::PageRight) {
                            gallery_tab = (gallery_tab + 1) % 3;
                            gallery_cursor = 0;
                        } else if (action == artc::Action::Pointer) {
                            int x = 0;
                            int y = 0;
                            if (pointer_logical(x, y)) {
                                if (x >= 751 && x < 860 && y >= 71 && y < 104) {
                                    screen = menu_return;
                                } else if (y >= 62 && y < 110 && x >= 129 && x < 329) {
                                    gallery_tab = 0;
                                } else if (y >= 62 && y < 110 && x >= 330 && x < 531) {
                                    gallery_tab = 1;
                                } else if (y >= 62 && y < 110 && x >= 532 && x < 707) {
                                    gallery_tab = 2;
                                } else if (gallery_tab == 2) {
                                    const int row = (y - 160) / 55;
                                    if (y >= 160 && row >= 0 && row < 9 &&
                                        row < static_cast<int>(bgm_tracks.size())) {
                                        bgm_cursor = row;
                                        audio.play_background(bgm_tracks[bgm_cursor]);
                                    }
                                } else {
                                    const int columns = gallery_tab == 0 ? 4 : 2;
                                    const int cell_w = gallery_tab == 0 ? 245 : 490;
                                    const int cell_h = gallery_tab == 0 ? 127 : 126;
                                    const int rows = gallery_tab == 0 ? 5 : 4;
                                    const int thumb_w = gallery_tab == 0 ? 230 : 475;
                                    const int thumb_h = gallery_tab == 0 ? 119 : 149;
                                    for (int i = 0; i < static_cast<int>(gallery_items.size()) &&
                                                    i < columns * rows; ++i) {
                                        const int cx = 30 + (i % columns) * cell_w;
                                        const int cy = 123 + (i / columns) * cell_h;
                                        if (x >= cx && y >= cy && x < cx + thumb_w &&
                                            y < cy + thumb_h) {
                                            gallery_cursor = i;
                                            if (gallery_items[i].unlocked) {
                                                cg_view_path = gallery_items[i].full;
                                                screen = Screen::CGView;
                                            }
                                            break;
                                        }
                                    }
                                }
                            }
                        } else if (gallery_tab == 2) {
                            if ((action == artc::Action::Up ||
                                 action == artc::Action::SelectUp) && !bgm_tracks.empty()) {
                                bgm_cursor = (bgm_cursor + static_cast<int>(bgm_tracks.size()) - 1) %
                                             static_cast<int>(bgm_tracks.size());
                            } else if ((action == artc::Action::Down ||
                                        action == artc::Action::SelectDown) && !bgm_tracks.empty()) {
                                bgm_cursor = (bgm_cursor + 1) %
                                             static_cast<int>(bgm_tracks.size());
                            } else if ((action == artc::Action::Next ||
                                        action == artc::Action::Confirm) && !bgm_tracks.empty()) {
                                audio.play_background(bgm_tracks[bgm_cursor]);
                            }
                        } else {
                            const int cells = gallery_tab == 0 ? 4 : 2;
                            const int max_items = gallery_tab == 0 ? 20 : 8;
                            const int count = std::min(static_cast<int>(gallery_items.size()), max_items);
                            if (!gallery_items.empty()) {
                                if (action == artc::Action::Up || action == artc::Action::SelectUp) {
                                    gallery_cursor = (gallery_cursor - cells + count) % count;
                                } else if (action == artc::Action::Down ||
                                           action == artc::Action::SelectDown) {
                                    gallery_cursor = (gallery_cursor + cells) % count;
                                } else if (action == artc::Action::Left) {
                                    gallery_cursor = (gallery_cursor - 1 + count) % count;
                                } else if (action == artc::Action::Right) {
                                    gallery_cursor = (gallery_cursor + 1) % count;
                                } else if (action == artc::Action::Next ||
                                           action == artc::Action::Confirm) {
                                    if (gallery_items[gallery_cursor].unlocked) {
                                        cg_view_path = gallery_items[gallery_cursor].full;
                                        screen = Screen::CGView;
                                    }
                                }
                            }
                        }
                        continue;
                    }

                    if (screen == Screen::CGView) {
                        if (action == artc::Action::Menu || action == artc::Action::Back ||
                            action == artc::Action::ToggleUi ||
                            action == artc::Action::Next || action == artc::Action::Confirm) {
                            screen = Screen::Gallery;
                        }
                        continue;
                    }

                    if (screen == Screen::Backlog) {
                        const int total = static_cast<int>(backlog.size());
                        if (action == artc::Action::Menu || action == artc::Action::Back) {
                            screen = Screen::Game;
                        } else if ((action == artc::Action::Up || action == artc::Action::SelectUp) && total > 0) {
                            if (backlog_cursor > 0) --backlog_cursor;
                            if (backlog_cursor < backlog_scroll) backlog_scroll = backlog_cursor;
                        } else if ((action == artc::Action::Down || action == artc::Action::SelectDown) && total > 0) {
                            if (backlog_cursor + 1 < total) ++backlog_cursor;
                            if (backlog_cursor >= backlog_scroll + 5) backlog_scroll = backlog_cursor - 4;
                        } else if (action == artc::Action::PageLeft && total > 0) {
                            backlog_cursor = std::max(0, backlog_cursor - 5);
                            backlog_scroll = std::max(0, backlog_cursor - 4);
                        } else if (action == artc::Action::PageRight && total > 0) {
                            backlog_cursor = std::min(total - 1, backlog_cursor + 5);
                            if (backlog_cursor >= backlog_scroll + 5) backlog_scroll = backlog_cursor - 4;
                        } else if ((action == artc::Action::Next || action == artc::Action::Confirm) &&
                                   backlog_cursor >= 0 && backlog_cursor < total) {
                            if (backlog[backlog_cursor].voice) {
                                audio.play({*backlog[backlog_cursor].voice});
                            }
                        } else if (action == artc::Action::ToggleUi &&
                                   backlog_cursor >= 0 && backlog_cursor < total) {
                            std::string err;
                            if (engine.import_state(backlog[backlog_cursor].state, &err)) {
                                play_audio();
                                reset_text_reveal();
                                screen = Screen::Game;
                            }
                        }
                        continue;
                    }

                    if (screen == Screen::Save || screen == Screen::Load) {
                        if (action == artc::Action::Menu || action == artc::Action::Back ||
                            action == artc::Action::ToggleUi) {
                            screen = menu_return;
                        } else if (action == artc::Action::PageLeft) {
                            save_page = (save_page <= 1) ? artc::SaveManager::kPageCount : (save_page - 1);
                            refresh_slots();
                        } else if (action == artc::Action::PageRight) {
                            save_page = (save_page >= artc::SaveManager::kPageCount) ? 1 : (save_page + 1);
                            refresh_slots();
                        } else if (action == artc::Action::Pointer) {
                            int x = 0;
                            int y = 0;
                            if (pointer_logical(x, y)) {
                                bool handled = false;
                                for (int i = 0; i < 12 && i < static_cast<int>(slots.size()); ++i) {
                                    const int cx = 36 + (i % 3) * 319;
                                    const int cy = 145 + (i / 3) * 136;
                                    if (x >= cx && y >= cy && x < cx + 316 && y < cy + 132) {
                                        slot_cursor = i;
                                        handled = true;
                                        break;
                                    }
                                }
                                if (!handled && x >= 886 && x < 965 && y >= 727 && y < 760) {
                                    screen = menu_return;
                                } else if (!handled && save_mode &&
                                           x >= 516 && x < 572 && y >= 726 && y < 760) {
                                    save_selected();
                                }
                            }
                        } else if (action == artc::Action::Up ||
                                   action == artc::Action::SelectUp) {
                            slot_cursor = (slot_cursor + artc::SaveManager::kSlotsPerPage - 1) %
                                          artc::SaveManager::kSlotsPerPage;
                        } else if (action == artc::Action::Down ||
                                   action == artc::Action::SelectDown) {
                            slot_cursor = (slot_cursor + 1) % artc::SaveManager::kSlotsPerPage;
                        } else if (action == artc::Action::Left) {
                            slot_cursor = (slot_cursor + artc::SaveManager::kSlotsPerPage - 4) %
                                          artc::SaveManager::kSlotsPerPage;
                        } else if (action == artc::Action::Right) {
                            slot_cursor = (slot_cursor + 4) % artc::SaveManager::kSlotsPerPage;
                        } else if (action == artc::Action::QuickSave ||
                                   action == artc::Action::Cancel) {
                            if (!slots.empty() && slots[slot_cursor].exists) {
                                const int target_slot = slots[slot_cursor].slot;
                                renderer.textures().evict(saves.thumbnail_path(target_slot));
                                saves.erase(target_slot);
                                refresh_slots();
                            }
                        } else if (action == artc::Action::Next ||
                                   action == artc::Action::Confirm) {
                            if (save_mode) {
                                save_selected();
                            } else if (!slots.empty()) {
                                load_slot(slots[slot_cursor].slot);
                            }
                        }
                        continue;
                    }
                }
            }
            if (!running) break;

            if (pending_title_action >= 0 && SDL_GetTicks() >= pending_title_at) {
                const int action = pending_title_action;
                pending_title_action = -1;
                title_activate(action);
            }

            if (screen != previous_screen) {
                previous_screen = screen;
                screen_changed_ms = SDL_GetTicks();
                fade_is_white = false;
            }
            {
                const float age = static_cast<float>(SDL_GetTicks() - screen_changed_ms);
                renderer.set_fade(std::max(0.0f, 1.0f - age / 700.0f), fade_is_white);
            }

            if (screen == Screen::Brand) {
                const Uint32 elapsed = SDL_GetTicks() - brand_start;
                const std::string ui = config.resolve_magic(":ui/");
                const std::string cg = config.resolve_magic(":cg/");
                if (elapsed < 1200) {
                    renderer.draw_brand("", true);
                    brand_stage = 0;
                } else if (elapsed < 3500) {
                    if (!brand_voice_played) {
                        if (!config.brand_voice().empty() &&
                            assets.exists(config.brand_voice())) {
                            artc::AudioCommand voice;
                            voice.kind = artc::AudioKind::Bgm;
                            voice.path = config.brand_voice();
                            voice.channel = 5;
                            audio.play({voice});
                        }
                        brand_voice_played = true;
                    }
                    renderer.draw_brand(cg + "logo", true);
                    brand_stage = 1;
                } else if (elapsed < 5000) {
                    renderer.draw_brand(ui + "logo02", true);
                    brand_stage = 2;
                } else if (elapsed < 6500) {
                    renderer.draw_brand(ui + "logo01", true);
                    brand_stage = 3;
                } else if (elapsed < 8500) {
                    renderer.draw_brand(ui + "sys_warning_bg", false);
                    brand_stage = 4;
                } else {
                    screen = Screen::Title;
                    title_cursor = 0;
                    play_title_bgm();
                }
                audio.update();
                if (screen == Screen::Brand) renderer.present();
                SDL_Delay(16);
            } else if (screen == Screen::Game) {
                const bool in_select = engine.snapshot().select.active;
                if (in_select) {
                    if (!settings.skip_continue) skip_mode = false;
                    if (!settings.auto_continue) auto_mode = false;
                }
                const bool line_is_read = read_lines.count(current_line_key()) > 0;
                renderer.set_mode_flags(auto_mode, skip_mode);
                renderer.set_line_read_tint(settings.text_color && line_is_read);

                const bool held_skip = settings.ctrl_skip && input.skip_held();
                if (!in_select && (skip_mode || held_skip)) {
                    if (!settings.skip_unread && !line_is_read && !held_skip) {
                        skip_mode = false;
                    } else if (settings.skip_unread || line_is_read) {
                        const Uint32 now = SDL_GetTicks();
                        if (now - last_skip >= 55) {
                            advance_text(true);
                            last_skip = now;
                        }
                    }
                }
                const std::string& event_asset = engine.snapshot().background;
                if (event_asset != last_bg_path) {
                    if (!last_bg_path.empty() && settings.effect &&
                        engine.snapshot().transition_ms > 0) {
                        bg_transition_start = SDL_GetTicks();
                        bg_transition_dur = std::clamp(engine.snapshot().transition_ms, 120, 450);
                    }
                    last_bg_path = event_asset;
                }
                if (bg_transition_dur > 0) {
                    const Uint32 t_age = SDL_GetTicks() - bg_transition_start;
                    if (t_age < static_cast<Uint32>(bg_transition_dur)) {
                        const float f = 1.0f - static_cast<float>(t_age) / static_cast<float>(bg_transition_dur);
                        renderer.set_fade(f * 0.65f, false);
                    } else {
                        bg_transition_dur = 0;
                    }
                }
                if (event_asset != last_event_asset &&
                    event_asset.find("/ev/") != std::string::npos) {
                    last_event_asset = event_asset;
                    gallery.unlock_for_asset(event_asset);
                    refresh_gallery();
                    gallery.save(active_save_dir / "gallery.json");
                }
                const std::string& text = engine.snapshot().text;
                if (text != last_revealed_text) {
                    last_revealed_text = text;
                    reveal_chars = 0;
                    reveal_accum = 0.0f;
                    reveal_tick = SDL_GetTicks();
                }
                const std::size_t total_chars = utf8_length(text);
                if (reveal_chars < total_chars) {
                    const Uint32 now = SDL_GetTicks();
                    const Uint32 elapsed = now - reveal_tick;
                    reveal_tick = now;
                    if (settings.text_speed >= 2.95f) {
                        reveal_chars = total_chars;
                        reveal_accum = static_cast<float>(total_chars);
                    } else if (elapsed > 0) {
                        const float chars_per_sec = 8.0f + settings.text_speed * 28.0f;
                        reveal_accum += (static_cast<float>(elapsed) / 1000.0f) * chars_per_sec;
                        reveal_chars = std::min(total_chars, static_cast<std::size_t>(reveal_accum));
                    }
                }
                renderer.set_text_reveal(reveal_chars);
                if (!in_select && auto_mode && !text.empty() && reveal_chars >= total_chars) {
                    if (settings.auto_stop && audio.voice_playing()) {
                        auto_deadline = 0;
                    } else {
                        const Uint32 now = SDL_GetTicks();
                        if (auto_deadline == 0) {
                            const float wait_ms = 2400.0f / std::max(0.25f, settings.auto_speed);
                            auto_deadline = now + static_cast<Uint32>(wait_ms);
                        } else if (now >= auto_deadline) {
                            advance_text(true);
                            auto_deadline = 0;
                        }
                    }
                } else {
                    auto_deadline = 0;
                }
                audio.update();
                renderer.draw(engine.snapshot());
                renderer.present();
                SDL_Delay(engine.finished() ? 16 : 8);
            } else if (screen == Screen::Title) {
                audio.update();
                renderer.draw_title(title_items, title_cursor, saves.latest_slot() != 0);
                renderer.present();
                SDL_Delay(16);
            } else if (screen == Screen::Pause) {
                audio.update();
                renderer.draw_pause_menu(pause_items, pause_cursor);
                renderer.present();
                SDL_Delay(16);
            } else if (screen == Screen::Settings) {
                audio.update();
                renderer.draw_settings(settings, settings_cursor, settings_page);
                renderer.present();
                SDL_Delay(16);
            } else if (screen == Screen::Gallery) {
                audio.update();
                renderer.draw_gallery(gallery_items, gallery_cursor, gallery_tab, bgm_cursor, bgm_tracks);
                renderer.present();
                SDL_Delay(16);
            } else if (screen == Screen::CGView) {
                audio.update();
                renderer.draw_cg_view(cg_view_path);
                renderer.present();
                SDL_Delay(16);
            } else if (screen == Screen::Backlog) {
                audio.update();
                renderer.draw_backlog(backlog_view, backlog_scroll, backlog_cursor);
                renderer.present();
                SDL_Delay(16);
            } else {
                audio.update();
                renderer.draw_save_menu(slots, slot_cursor, save_mode,
                                        save_page, artc::SaveManager::kPageCount);
                renderer.present();
                SDL_Delay(16);
            }
        }
        flush_read_lines();
        audio.shutdown();
    } catch (const std::exception& e) {
        std::cerr << "[fatal] " << e.what() << "\n";
        tlog(std::string("[fatal] ") + e.what());
#ifdef __SWITCH__
        if (debug_log) {
            debug_log << "[fatal] " << e.what() << "\n";
            debug_log.flush();
        }
#endif
        exit_code = 2;
    }
    if (window) SDL_DestroyWindow(window);

    TTF_Quit();
    IMG_Quit();
    SDL_Quit();
#ifdef __SWITCH__
    if (romfs_mounted) romfsExit();
#endif
    return exit_code;
}
