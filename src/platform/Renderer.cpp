#include "Renderer.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <stdexcept>

#include <SDL_image.h>

namespace artc {

namespace {

int font_int(const nlohmann::json& layout, const char* key, int fallback) {
    if (layout.is_object() && layout.contains(key) && layout[key].is_number_integer()) {
        return layout[key].get<int>();
    }
    return fallback;
}

SDL_Color font_color(const nlohmann::json& layout, const char* key, SDL_Color fallback) {
    if (!layout.is_object() || !layout.contains(key) || !layout[key].is_string()) {
        return fallback;
    }
    const std::string value = layout[key].get<std::string>();
    char* end = nullptr;
    const unsigned long parsed = std::strtoul(value.c_str(), &end, 0);
    if (!end || end == value.c_str()) return fallback;
    return SDL_Color{
        static_cast<Uint8>((parsed >> 16) & 0xFF),
        static_cast<Uint8>((parsed >> 8) & 0xFF),
        static_cast<Uint8>(parsed & 0xFF),
        255,
    };
}

std::size_t utf8_char_len(unsigned char lead) {
    if (lead < 0x80) return 1;
    if ((lead >> 5) == 0x6) return 2;
    if ((lead >> 4) == 0xE) return 3;
    if ((lead >> 3) == 0x1E) return 4;
    return 1;
}

std::string utf8_prefix(const std::string& text, std::size_t count) {
    std::size_t offset = 0;
    std::size_t seen = 0;
    while (offset < text.size() && seen < count) {
        offset += utf8_char_len(static_cast<unsigned char>(text[offset]));
        ++seen;
    }
    return text.substr(0, std::min(offset, text.size()));
}

}  // namespace

TextureCache::TextureCache(SDL_Renderer* renderer, std::size_t capacity)
    : renderer_(renderer), capacity_(capacity == 0 ? 1 : capacity) {}

TextureCache::~TextureCache() {
    clear();
}

SDL_Texture* TextureCache::get(const std::filesystem::path& path) {
    const std::string key = path.string();
    auto found = entries_.find(key);
    if (found != entries_.end()) {
        lru_.splice(lru_.begin(), lru_, found->second.lru);
        ++hits_;
        return found->second.texture;
    }
    ++misses_;
    SDL_Texture* texture = IMG_LoadTexture(renderer_, key.c_str());
    if (!texture) {
        std::fprintf(stderr, "[texture] load failed: %s: %s\n", key.c_str(), IMG_GetError());
        return nullptr;
    }
    SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_BLEND);
    if (entries_.size() >= capacity_) {
        const std::string victim = lru_.back();
        lru_.pop_back();
        auto it = entries_.find(victim);
        if (it != entries_.end()) {
            SDL_DestroyTexture(it->second.texture);
            entries_.erase(it);
        }
    }
    lru_.push_front(key);
    entries_[key] = Entry{texture, lru_.begin()};
    return texture;
}

void TextureCache::evict(const std::filesystem::path& path) {
    const std::string key = path.string();
    auto it = entries_.find(key);
    if (it == entries_.end()) return;
    lru_.erase(it->second.lru);
    if (it->second.texture) SDL_DestroyTexture(it->second.texture);
    entries_.erase(it);
}

void TextureCache::clear() {
    for (auto& [key, entry] : entries_) {
        (void)key;
        if (entry.texture) SDL_DestroyTexture(entry.texture);
    }
    entries_.clear();
    lru_.clear();
}

Renderer::Renderer(SDL_Window* window, const Config& config, const AssetManager& assets)
    : config_(config), assets_(assets), window_(window), textures_(nullptr) {
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "1");
    renderer_ = SDL_CreateRenderer(window_, -1, SDL_RENDERER_ACCELERATED);
    if (!renderer_) {
        renderer_ = SDL_CreateRenderer(window_, -1, SDL_RENDERER_SOFTWARE);
    }
    if (!renderer_) {
        throw std::runtime_error(std::string("cannot create SDL renderer: ") + SDL_GetError());
    }
    // Rebind the cache to the renderer created above.
    textures_ = std::make_unique<TextureCache>(renderer_, 64);
    SDL_RenderSetLogicalSize(renderer_, config_.logical_width(), config_.logical_height());
    load_layout();

    const std::string font_path = (assets_.root() / config_.default_font()).string();
    body_font_ = TTF_OpenFont(font_path.c_str(), body_size_);
    name_font_ = TTF_OpenFont(font_path.c_str(), name_size_);
    select_font_ = TTF_OpenFont(font_path.c_str(), 42);
    menu_font_ = TTF_OpenFont(font_path.c_str(), 28);
    osd_font_ = TTF_OpenFont(font_path.c_str(), 17);
    if (!body_font_ || !name_font_ || !select_font_ || !menu_font_ || !osd_font_) {
        throw std::runtime_error(std::string("cannot open font: ") + TTF_GetError());
    }
    TTF_SetFontHinting(osd_font_, TTF_HINTING_LIGHT);
    TTF_SetFontHinting(select_font_, TTF_HINTING_LIGHT);
}

Renderer::~Renderer() {
    clear_text_cache();
    textures_->clear();
    if (body_font_) TTF_CloseFont(body_font_);
    if (name_font_) TTF_CloseFont(name_font_);
    if (select_font_) TTF_CloseFont(select_font_);
    if (menu_font_) TTF_CloseFont(menu_font_);
    if (osd_font_) TTF_CloseFont(osd_font_);
    if (renderer_) SDL_DestroyRenderer(renderer_);
}

void Renderer::clear_text_cache() {
    for (auto& [key, entry] : text_cache_) {
        (void)key;
        if (entry.texture) SDL_DestroyTexture(entry.texture);
    }
    text_cache_.clear();
    text_lru_.clear();
    wrap_cache_.clear();
}

SDL_Texture* Renderer::text_texture(TTF_Font* font, const std::string& text,
                                    SDL_Color color, SDL_Color outline,
                                    int* width, int* height) {
    if (text.empty() || !font) return nullptr;
    const std::string key = std::to_string(reinterpret_cast<std::uintptr_t>(font)) + "|" +
                            std::to_string(color.r) + "," + std::to_string(color.g) + "," +
                            std::to_string(color.b) + "|" + std::to_string(outline.r) + "," +
                            std::to_string(outline.g) + "," + std::to_string(outline.b) + "," +
                            std::to_string(outline.a) + "|" +
                            text;
    auto found = text_cache_.find(key);
    if (found != text_cache_.end()) {
        text_lru_.splice(text_lru_.begin(), text_lru_, found->second.lru);
        if (width) *width = found->second.width;
        if (height) *height = found->second.height;
        return found->second.texture;
    }

    SDL_Surface* fill_surface = TTF_RenderUTF8_Blended(font, text.c_str(), color);
    if (!fill_surface) return nullptr;
    SDL_Texture* texture = nullptr;
    int tex_w = fill_surface->w;
    int tex_h = fill_surface->h;
    if (outline.a == 0) {
        texture = SDL_CreateTextureFromSurface(renderer_, fill_surface);
        SDL_FreeSurface(fill_surface);
    } else {
        SDL_Surface* outline_surface = TTF_RenderUTF8_Blended(font, text.c_str(), outline);
        const int pad = 1;
        SDL_Surface* composed = SDL_CreateRGBSurfaceWithFormat(
            0, fill_surface->w + pad * 2, fill_surface->h + pad * 2, 32,
            SDL_PIXELFORMAT_ARGB8888);
        if (!composed) {
            SDL_FreeSurface(fill_surface);
            if (outline_surface) SDL_FreeSurface(outline_surface);
            return nullptr;
        }
        SDL_SetSurfaceBlendMode(composed, SDL_BLENDMODE_NONE);
        SDL_FillRect(composed, nullptr, SDL_MapRGBA(composed->format, 0, 0, 0, 0));
        SDL_SetSurfaceBlendMode(composed, SDL_BLENDMODE_BLEND);
        if (outline_surface) {
            SDL_SetSurfaceBlendMode(outline_surface, SDL_BLENDMODE_BLEND);
            const int offsets[][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1},
                                      {-1, -1}, {1, 1}, {-1, 1}, {1, -1}};
            for (const auto& offset : offsets) {
                SDL_Rect dst{pad + offset[0], pad + offset[1], outline_surface->w,
                             outline_surface->h};
                SDL_BlitSurface(outline_surface, nullptr, composed, &dst);
            }
            SDL_FreeSurface(outline_surface);
        }
        {
            SDL_SetSurfaceBlendMode(fill_surface, SDL_BLENDMODE_BLEND);
            SDL_Rect dst{pad, pad, fill_surface->w, fill_surface->h};
            SDL_BlitSurface(fill_surface, nullptr, composed, &dst);
        }
        SDL_FreeSurface(fill_surface);
        texture = SDL_CreateTextureFromSurface(renderer_, composed);
        tex_w = composed->w;
        tex_h = composed->h;
        SDL_FreeSurface(composed);
    }
    if (!texture) return nullptr;
    SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_BLEND);

    if (text_cache_.size() >= 160 && !text_lru_.empty()) {
        const std::string victim = text_lru_.back();
        text_lru_.pop_back();
        auto it = text_cache_.find(victim);
        if (it != text_cache_.end()) {
            if (it->second.texture) SDL_DestroyTexture(it->second.texture);
            text_cache_.erase(it);
        }
    }
    text_lru_.push_front(key);
    text_cache_[key] = TextEntry{texture, tex_w, tex_h, text_lru_.begin()};
    if (width) *width = tex_w;
    if (height) *height = tex_h;
    return texture;
}

void Renderer::draw_outlined(TTF_Font* font, const std::string& text, SDL_Color color,
                             SDL_Color outline, int x, int y) {
    int width = 0;
    int height = 0;
    SDL_Texture* texture = text_texture(font, text, color, outline, &width, &height);
    if (!texture) return;
    const int shift = outline.a == 0 ? 0 : 1;
    SDL_Rect dst{x - shift, y - shift, width, height};
    SDL_RenderCopy(renderer_, texture, nullptr, &dst);
}

std::vector<std::string> Renderer::wrap_text_cached(TTF_Font* font, const std::string& text,
                                                    int width) {
    const std::string key = std::to_string(reinterpret_cast<std::uintptr_t>(font)) + "|" +
                            std::to_string(width) + "|" + text;
    auto found = wrap_cache_.find(key);
    if (found != wrap_cache_.end()) return found->second;
    std::vector<std::string> lines = wrap_text(font, text, width);
    if (wrap_cache_.size() > 64) wrap_cache_.clear();
    wrap_cache_[key] = lines;
    return lines;
}

void Renderer::load_layout() {
    const auto& layout = config_.font_layout();
    if (layout.contains("adv01") && layout["adv01"].is_object()) {
        const auto& adv = layout["adv01"];
        body_size_ = font_int(adv, "size", body_size_);
        body_size_ = (body_size_ >= 40) ? static_cast<int>(body_size_ * 0.70)
                                        : std::max(26, body_size_ - 5);
        body_left_ = font_int(adv, "left", body_left_);
        body_top_ = font_int(adv, "top", body_top_);
        body_width_ = font_int(adv, "width", body_width_);
        body_color_ = font_color(adv, "color", body_color_);
        body_outline_ = font_color(adv, "outlinecolor", body_outline_);
    }
    if (layout.contains("name01") && layout["name01"].is_object()) {
        const auto& name = layout["name01"];
        name_size_ = font_int(name, "size", name_size_);
        name_size_ = (name_size_ >= 32) ? static_cast<int>(name_size_ * 0.75)
                                        : std::max(24, name_size_ - 3);
        name_left_ = font_int(name, "left", name_left_);
        name_top_ = font_int(name, "top", name_top_);
        name_color_ = font_color(name, "color", name_color_);
        name_outline_ = font_color(name, "outlinecolor", name_outline_);
    }
}

void Renderer::draw(const GameSnapshot& snapshot) {
    SDL_SetRenderDrawColor(renderer_, 0, 0, 0, 255);
    SDL_RenderClear(renderer_);
    if (snapshot.select.active && snapshot.select.is_map) {
        draw_select(snapshot);
        if (debug_) draw_osd(snapshot);
        return;
    }
    draw_background(snapshot);
    draw_characters(snapshot);
    draw_filters(snapshot);
    if (snapshot.textbox_visible) draw_textbox(snapshot);
    if (snapshot.textbox_visible) draw_message_buttons();
    if (snapshot.select.active) draw_select(snapshot);
    if (debug_) draw_osd(snapshot);
}

void Renderer::present() {
    if (press_w_ > 0 && press_h_ > 0) {
        const Uint32 age = SDL_GetTicks() - press_started_ms_;
        if (age < 160) {
            SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
            const Uint8 alpha = static_cast<Uint8>((1.0f - age / 160.0f) * 110.0f);
            SDL_SetRenderDrawColor(renderer_, 255, 255, 255, alpha);
            SDL_Rect press{press_x_, press_y_, press_w_, press_h_};
            SDL_RenderFillRect(renderer_, &press);
            SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_NONE);
        }
    }
    if (fade_alpha_ > 0.001f) {
        SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
        const Uint8 alpha = static_cast<Uint8>(std::clamp(fade_alpha_, 0.0f, 1.0f) * 255.0f);
        if (fade_white_) {
            SDL_SetRenderDrawColor(renderer_, 255, 255, 255, alpha);
        } else {
            SDL_SetRenderDrawColor(renderer_, 0, 0, 0, alpha);
        }
        SDL_Rect full{0, 0, config_.logical_width(), config_.logical_height()};
        SDL_RenderFillRect(renderer_, &full);
        SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_NONE);
    }
    SDL_RenderPresent(renderer_);
}

bool Renderer::window_to_logical(int window_x, int window_y,
                                 int& logical_x, int& logical_y) const {
    int window_width = 0;
    int window_height = 0;
    SDL_GetWindowSize(window_, &window_width, &window_height);
    const int logical_width = config_.logical_width();
    const int logical_height = config_.logical_height();
    if (window_width <= 0 || window_height <= 0) return false;
    const double scale = std::min(static_cast<double>(window_width) / logical_width,
                                  static_cast<double>(window_height) / logical_height);
    const double view_width = logical_width * scale;
    const double view_height = logical_height * scale;
    const double offset_x = (window_width - view_width) * 0.5;
    const double offset_y = (window_height - view_height) * 0.5;
    if (window_x < offset_x || window_y < offset_y ||
        window_x >= offset_x + view_width || window_y >= offset_y + view_height) {
        return false;
    }
    logical_x = static_cast<int>((window_x - offset_x) / scale);
    logical_y = static_cast<int>((window_y - offset_y) / scale);
    return true;
}

bool Renderer::save_png(const std::string& path) {
    const int width = config_.logical_width();
    const int height = config_.logical_height();
    SDL_Surface* surface = SDL_CreateRGBSurfaceWithFormat(
        0, width, height, 32, SDL_PIXELFORMAT_ARGB8888);
    if (!surface) return false;
    const int result = SDL_RenderReadPixels(renderer_, nullptr, SDL_PIXELFORMAT_ARGB8888,
                                            surface->pixels, surface->pitch);
    if (result != 0) {
        SDL_FreeSurface(surface);
        return false;
    }
    const bool ok = IMG_SavePNG(surface, path.c_str()) == 0;
    SDL_FreeSurface(surface);
    return ok;
}

bool Renderer::save_thumbnail(const GameSnapshot& snapshot, const std::string& path) {
    // Render the scene into an offscreen 1280x720 target, scale down to a
    // crisp 332x186 (2x slot size) target, and read pixels from it.  This avoids
    // docked-mode (1920x1080) backbuffer readback cropping on Switch.
    const int lw = config_.logical_width();
    const int lh = config_.logical_height();
    SDL_Texture* scene_tex = SDL_CreateTexture(
        renderer_, SDL_PIXELFORMAT_RGBA8888, SDL_TEXTUREACCESS_TARGET, lw, lh);
    if (!scene_tex) return save_png(path);

    const int tw = 332;
    const int th = 186;
    SDL_Texture* thumb_tex = SDL_CreateTexture(
        renderer_, SDL_PIXELFORMAT_RGBA8888, SDL_TEXTUREACCESS_TARGET, tw, th);
    if (!thumb_tex) {
        SDL_DestroyTexture(scene_tex);
        return save_png(path);
    }

    SDL_Texture* prev_target = SDL_GetRenderTarget(renderer_);
    SDL_RenderSetLogicalSize(renderer_, 0, 0);

    SDL_SetRenderTarget(renderer_, scene_tex);
    draw(snapshot);

    SDL_SetRenderTarget(renderer_, thumb_tex);
    SDL_SetRenderDrawColor(renderer_, 0, 0, 0, 255);
    SDL_RenderClear(renderer_);
    SDL_RenderCopy(renderer_, scene_tex, nullptr, nullptr);

    SDL_Surface* surface = SDL_CreateRGBSurfaceWithFormat(
        0, tw, th, 32, SDL_PIXELFORMAT_ARGB8888);
    bool ok = false;
    if (surface) {
        if (SDL_RenderReadPixels(renderer_, nullptr, SDL_PIXELFORMAT_ARGB8888,
                                 surface->pixels, surface->pitch) == 0) {
            ok = (IMG_SavePNG(surface, path.c_str()) == 0);
        }
        SDL_FreeSurface(surface);
    }

    SDL_SetRenderTarget(renderer_, prev_target);
    SDL_RenderSetLogicalSize(renderer_, lw, lh);
    SDL_DestroyTexture(thumb_tex);
    SDL_DestroyTexture(scene_tex);
    return ok;
}

void Renderer::draw_sprite(const std::string& relative, int x, int y, int w, int h,
                           int source_y, int source_x) {
    if (relative.empty()) return;
    std::string path = relative;
    if (path.size() < 4 || path.substr(path.size() - 4) != ".png") path += ".png";
    if (SDL_Texture* texture = textures_->get(path_of(assets_, path))) {
        SDL_Rect src{source_x, source_y, w, h};
        SDL_Rect dst{x, y, w, h};
        SDL_RenderCopy(renderer_, texture, &src, &dst);
    }
}

void Renderer::draw_title(const std::vector<std::string>& items, int cursor,
                          bool continue_enabled) {
    SDL_SetRenderDrawColor(renderer_, 0, 0, 0, 255);
    SDL_RenderClear(renderer_);
    const std::string base = config_.resolve_magic(":ui/");
    const int lw = config_.logical_width();
    const int lh = config_.logical_height();
    draw_sprite(base + "title/bg", 0, 0, lw, lh);

    // Combined sprite-sheet title layout (e.g. Raspberry Cube 1280x720)
    if (assets_.exists(base + "title/btn.png")) {
        draw_sprite(base + "title/char", 0, -16, lw, lh);
        draw_sprite(base + "title/logo", 300, 459, 680, 118, 0, 0);
        draw_sprite(base + "title/btn", 0, 621, 1280, 100, 0, 0);
        struct SheetButton {
            int x;
            int y;
            int w;
            int h;
            int sx;
        };
        static const SheetButton sheet_buttons[] = {
            {108, 653, 112, 40, 0},    // start
            {301, 653, 160, 40, 112},  // continue (bt_load2)
            {541, 653, 128, 40, 272},  // load
            {716, 653, 128, 40, 400},  // config
            {862, 653, 128, 40, 528},  // extra
            {1049, 653, 128, 40, 656}, // exit
        };
        for (int i = 0; i < 6 && i < static_cast<int>(items.size()); ++i) {
            int sy = (i == cursor) ? 140 : 100;
            if (i == 1 && !continue_enabled) sy = 220;
            draw_sprite(base + "title/btn", sheet_buttons[i].x, sheet_buttons[i].y,
                        sheet_buttons[i].w, sheet_buttons[i].h, sy, sheet_buttons[i].sx);
        }
        return;
    }

    struct Button {
        const char* asset;
        int x;
        int y;
        int w;
        int h;
    };
    static const Button buttons[] = {
        {"title/bt_start", 736, 329, 150, 48},
        {"title/bt_continue", 736, 393, 207, 48},
        {"title/bt_load", 736, 456, 137, 49},
        {"title/bt_config", 736, 520, 168, 48},
        {"title/bt_extra", 736, 583, 177, 48},
        {"title/bt_exit", 687, 647, 302, 94},
    };
    for (int i = 0; i < 6 && i < static_cast<int>(items.size()); ++i) {
        int source_y = i == cursor ? (i == 5 ? 94 : 48) : 0;
        if (i == 1 && !continue_enabled) source_y = 96;
        draw_sprite(base + buttons[i].asset, buttons[i].x, buttons[i].y,
                    buttons[i].w, buttons[i].h, source_y);
    }
}

void Renderer::draw_pause_menu(const std::vector<std::string>& items, int cursor) {
    SDL_SetRenderDrawColor(renderer_, 10, 10, 16, 255);
    SDL_RenderClear(renderer_);
    const std::string base = config_.resolve_magic(":ui/");
    const int lw = config_.logical_width();
    const int lh = config_.logical_height();
    draw_sprite(base + "title/bg", 0, 0, lw, lh);
    SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(renderer_, 0, 0, 0, 170);
    SDL_Rect shade{0, 0, lw, lh};
    SDL_RenderFillRect(renderer_, &shade);
    SDL_SetRenderDrawColor(renderer_, 30, 32, 45, 235);
    SDL_Rect panel{250, 120, 524, 450};
    SDL_RenderFillRect(renderer_, &panel);
    draw_outlined(select_font_, "PAUSE", SDL_Color{255, 255, 255, 255},
                  SDL_Color{35, 20, 30, 255}, 430, 145);
    for (std::size_t i = 0; i < items.size(); ++i) {
        const int y = 235 + static_cast<int>(i) * 52;
        if (static_cast<int>(i) == cursor) {
            SDL_SetRenderDrawColor(renderer_, 178, 72, 112, 190);
            SDL_Rect highlight{330, y - 7, 364, 44};
            SDL_RenderFillRect(renderer_, &highlight);
        }
        draw_outlined(menu_font_, items[i], SDL_Color{255, 255, 255, 255},
                      SDL_Color{25, 20, 30, 255}, 360, y);
    }
    SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_NONE);
}

void Renderer::draw_save_menu(const std::vector<SaveSlotInfo>& slots, int cursor,
                              bool save_mode, int page, int total_pages) {
    SDL_SetRenderDrawColor(renderer_, 0, 0, 0, 255);
    SDL_RenderClear(renderer_);
    const std::string base = config_.resolve_magic(":ui/");
    const int lw = config_.logical_width();
    const int lh = config_.logical_height();
    const bool has_hd_sheet = assets_.exists(base + "save/btnsv.png") && assets_.exists(base + "save/sys.png");

    if (has_hd_sheet) {
        draw_sprite(base + (save_mode ? "save/bg_save" : "save/bg_load"), 0, 0, lw, lh);
        const std::string slot_sheet = base + (save_mode ? "save/btnsv" : "save/btnld");
        const SDL_Color brown{120, 96, 68, 255};
        const SDL_Color pink{185, 86, 112, 255};
        const SDL_Color no_ol{0, 0, 0, 0};
        // Top page indicator "001 / 010" centered between arrows (x=746..1123)
        char page_buf[32]{};
        std::snprintf(page_buf, sizeof(page_buf), "%03d / %03d",
                      std::max(1, page), std::max(1, total_pages));
        draw_outlined(select_font_, page_buf, brown, no_ol, 855, 22);

        static const int xs[] = {31, 439, 847};
        static const int ys[] = {82, 221, 360, 499};
        for (int i = 0; i < 12 && i < static_cast<int>(slots.size()); ++i) {
            const int col = i / 4;
            const int row = i % 4;
            const int x = xs[col];
            const int y = ys[row];
            draw_sprite(slot_sheet, x, y, 400, 136, i == cursor ? 136 : 0, 0);
            const auto& slot = slots[i];
            SDL_Rect thumb{x + 14, y + 11, 166, 93};
            if (slot.exists && !slot.thumbnail.empty()) {
                if (SDL_Texture* preview = textures_->get(slot.thumbnail)) {
                    SDL_RenderCopy(renderer_, preview, nullptr, &thumb);
                }
            }
            char num_buf[24]{};
            std::snprintf(num_buf, sizeof(num_buf), "No.%03d-%02d",
                          std::max(1, page), i + 1);
            draw_outlined(osd_font_, num_buf, brown, no_ol, x + 186, y + 8);
            if (slot.exists) {
                if (!slot.saved_at.empty()) {
                    draw_outlined(osd_font_, slot.saved_at, brown, no_ol, x + 266, y + 8);
                }
                const std::string title = slot.title.empty() ? slot.script : slot.title;
                if (!title.empty()) {
                    const auto tlines = wrap_text_cached(osd_font_, title, 200);
                    if (!tlines.empty()) {
                        draw_outlined(osd_font_, tlines.front(), pink, no_ol, x + 186, y + 32);
                    }
                }
                std::string snippet;
                if (!slot.speaker.empty() && !slot.text.empty()) {
                    snippet = "\xE3\x80\x90" + slot.speaker + "\xE3\x80\x91" + slot.text;
                } else {
                    snippet = slot.text;
                }
                if (!snippet.empty()) {
                    const auto slines = wrap_text_cached(osd_font_, snippet, 200);
                    for (std::size_t li = 0; li < slines.size() && li < 2; ++li) {
                        draw_outlined(osd_font_, slines[li], brown, no_ol,
                                      x + 186, y + 54 + static_cast<int>(li) * 21);
                    }
                }
                draw_sprite(slot_sheet, x + 18, y + 105, 104, 30, 272, 0);
                draw_sprite(slot_sheet, x + 157, y + 105, 96, 30, 272, 104);
                draw_sprite(slot_sheet, x + 288, y + 105, 96, 30, 272, 200);
            }
        }
        draw_sprite(base + "save/sys", 537, 663, 104, 36, save_mode ? 36 : 0, 0);
        draw_sprite(base + "save/sys", 672, 663, 104, 36, save_mode ? 0 : 36, 104);
        draw_sprite(base + "save/sys", 804, 663, 152, 36, 0, 208);
        draw_sprite(base + "save/sys", 968, 663, 144, 36, 0, 360);
        draw_sprite(base + "save/sys", 1130, 663, 120, 36, 0, 504);
        draw_sprite(base + "save/sys", 648, 28, 36, 36, 0, 624);
        draw_sprite(base + "save/sys", 710, 28, 36, 36, 0, 660);
        draw_sprite(base + "save/sys", 1123, 28, 36, 36, 0, 696);
        draw_sprite(base + "save/sys", 1185, 28, 36, 36, 0, 732);
        return;
    }

    draw_sprite(base + (save_mode ? "save/bg_save" : "save/bg_load"), 0, 0, 1024, 768);
    static const int xs[] = {36, 355, 674};
    static const int ys[] = {145, 281, 417, 551};
    SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
    for (int i = 0; i < 12 && i < static_cast<int>(slots.size()); ++i) {
        const int x = xs[i % 3];
        const int y = ys[i / 3];
        draw_sprite(base + "save/bt_slot", x, y, 316, 132, i == cursor ? 132 : 0);
        const auto& slot = slots[i];
        SDL_Rect thumb{x + 8, y + 8, 160, 90};
        if (slot.exists && !slot.thumbnail.empty()) {
            if (SDL_Texture* preview = textures_->get(slot.thumbnail)) {
                SDL_RenderCopy(renderer_, preview, nullptr, &thumb);
            }
        }
        const std::string number = "SLOT " + std::to_string(slot.slot);
        draw_outlined(menu_font_, number, SDL_Color{110, 70, 55, 255},
                      SDL_Color{255, 245, 235, 255}, x + 176, y + 12);
        const std::string title = slot.exists
                                      ? (slot.title.empty() ? slot.script : slot.title)
                                      : "EMPTY";
        draw_outlined(menu_font_, title, SDL_Color{90, 60, 50, 255},
                      SDL_Color{255, 245, 235, 255}, x + 176, y + 46);
        draw_outlined(osd_font_, slot.saved_at, SDL_Color{125, 100, 90, 255},
                      SDL_Color{255, 245, 235, 255}, x + 176, y + 82);
    }
    draw_sprite(base + "save/bt_pagetop", 631, 94, 27, 30);
    draw_sprite(base + "save/bt_pageprev", 673, 94, 20, 30);
    draw_sprite(base + "save/bt_pagenext", 922, 94, 20, 30);
    draw_sprite(base + "save/bt_pageend", 957, 94, 27, 30);
    draw_sprite(base + "save/bt_save", 516, 726, 56, 34, save_mode ? 34 : 0);
    draw_sprite(base + "save/bt_load", 625, 727, 56, 33, save_mode ? 0 : 33);
    draw_sprite(base + "save/bt_qload", 733, 727, 100, 33);
    draw_sprite(base + "save/bt_return", 886, 727, 79, 33);
    SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_NONE);
}

void Renderer::draw_backlog(const std::vector<BacklogItem>& items, int scroll, int cursor) {
    SDL_SetRenderDrawColor(renderer_, 20, 18, 26, 255);
    SDL_RenderClear(renderer_);
    const std::string base = config_.resolve_magic(":ui/");
    const int lw = config_.logical_width();
    const int lh = config_.logical_height();
    const bool has_bg = assets_.exists(base + "blog/bg.png");
    if (has_bg) {
        draw_sprite(base + "blog/bg", 0, 0, lw, lh);
    } else {
        SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
        SDL_SetRenderDrawColor(renderer_, 28, 24, 36, 245);
        SDL_Rect full{0, 0, lw, lh};
        SDL_RenderFillRect(renderer_, &full);
        SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_NONE);
    }

    const SDL_Color no_ol{0, 0, 0, 0};
    const SDL_Color title_col = has_bg ? SDL_Color{155, 86, 112, 255} : SDL_Color{255, 220, 232, 255};
    const SDL_Color name_col = has_bg ? SDL_Color{185, 76, 110, 255} : SDL_Color{255, 175, 200, 255};
    const SDL_Color text_col = has_bg ? SDL_Color{86, 68, 56, 255} : SDL_Color{245, 242, 248, 255};
    const SDL_Color hint_col = has_bg ? SDL_Color{120, 98, 80, 255} : SDL_Color{200, 195, 210, 255};

    draw_outlined(menu_font_, "BACKLOG", title_col, no_ol, 64, 24);
    char count_buf[48]{};
    std::snprintf(count_buf, sizeof(count_buf), "%d / %d",
                  items.empty() ? 0 : (cursor + 1), static_cast<int>(items.size()));
    draw_outlined(osd_font_, count_buf, hint_col, no_ol, lw - 160, 34);

    constexpr int kRows = 5;
    const int row_h = 104;
    const int start_y = 86;
    const int card_x = 64;
    const int card_w = lw - 128;
    SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
    for (int r = 0; r < kRows; ++r) {
        const int idx = scroll + r;
        if (idx < 0 || idx >= static_cast<int>(items.size())) break;
        const int y = start_y + r * (row_h + 10);
        const bool sel = (idx == cursor);
        SDL_Rect card{card_x, y, card_w, row_h};
        if (sel) {
            SDL_SetRenderDrawColor(renderer_, 255, 110, 155, has_bg ? 55 : 95);
            SDL_RenderFillRect(renderer_, &card);
            SDL_SetRenderDrawColor(renderer_, 235, 80, 130, 240);
            SDL_RenderDrawRect(renderer_, &card);
        } else {
            SDL_SetRenderDrawColor(renderer_, has_bg ? 255 : 46, has_bg ? 250 : 42,
                                   has_bg ? 248 : 58, has_bg ? 170 : 185);
            SDL_RenderFillRect(renderer_, &card);
            SDL_SetRenderDrawColor(renderer_, 190, 165, 175, 110);
            SDL_RenderDrawRect(renderer_, &card);
        }
        const auto& item = items[idx];
        if (!item.speaker.empty()) {
            draw_outlined(menu_font_, item.speaker, name_col, no_ol, card_x + 18, y + 10);
        }
        if (item.has_voice) {
            draw_outlined(osd_font_, "[VOICE]", name_col, no_ol, card_x + card_w - 92, y + 14);
        }
        const auto lines = wrap_text_cached(osd_font_, item.text, card_w - 220);
        for (std::size_t li = 0; li < lines.size() && li < 2; ++li) {
            draw_outlined(osd_font_, lines[li], text_col, no_ol,
                          card_x + 180, y + 18 + static_cast<int>(li) * 26);
        }
    }
    SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_NONE);
    draw_outlined(osd_font_, "A: Voice Replay   Y: Jump Here   L/R: Page   B: Back",
                  hint_col, no_ol, 64, lh - 36);
}

void Renderer::draw_settings(const UserSettings& settings, int cursor, int page) {
    SDL_SetRenderDrawColor(renderer_, 0, 0, 0, 255);
    SDL_RenderClear(renderer_);
    const std::string base = config_.resolve_magic(":ui/");
    const int lw = config_.logical_width();
    const int lh = config_.logical_height();
    if (assets_.exists(base + "conf/btn.png")) {
        const int p = std::clamp(page, 1, 5);
        const std::string bg = "conf/bg0" + std::to_string(p);
        draw_sprite(base + bg, 0, 0, lw, lh);
        // Original 5 page tabs (conf/btn): SYSTEM / TEXT / SOUND / VOICE / GUIDE
        draw_sprite(base + "conf/btn", 533, 26, 128, 64, p == 1 ? 64 : 0, 0);
        draw_sprite(base + "conf/btn", 677, 26, 128, 64, p == 2 ? 64 : 0, 128);
        draw_sprite(base + "conf/btn", 821, 26, 128, 64, p == 3 ? 64 : 0, 256);
        draw_sprite(base + "conf/btn", 965, 26, 128, 64, p == 4 ? 64 : 0, 384);
        draw_sprite(base + "conf/btn", 1109, 26, 128, 64, p == 5 ? 64 : 0, 512);
        // Bottom 4 navigation buttons
        draw_sprite(base + "conf/btn", 580, 662, 144, 40, 192, 0);
        draw_sprite(base + "conf/btn", 766, 662, 144, 40, 192, 144);
        draw_sprite(base + "conf/btn", 941, 662, 144, 40, 192, 288);
        draw_sprite(base + "conf/btn", 1120, 662, 144, 40, 192, 432);

        auto draw_hd_slider = [&](int x, int y, float value) {
            draw_sprite(base + "conf/btn", x, y, 384, 40, 668, 0);
            const int pin_x = x + static_cast<int>(std::clamp(value, 0.0f, 1.0f) * 349.0f);
            draw_sprite(base + "conf/pin01", pin_x, y, 35, 40, 0, 0);
        };
        auto draw_hd_toggle = [&](int y, int x_on, int x_off, bool on) {
            draw_sprite(base + "conf/btn", x_on, y, 168, 40, 388, on ? 168 : 0);
            draw_sprite(base + "conf/btn", x_off, y, 168, 40, 428, on ? 0 : 168);
        };

        if (p == 1) {
            // Page 1: SYSTEM (matches list_windows.tbl ui_config1 1:1)
            // 0: 画面模式 (全屏 / 窗口)
            draw_sprite(base + "conf/btn", 137, 161, 168, 40, 468, settings.fullscreen ? 168 : 0);
            draw_sprite(base + "conf/btn", 369, 161, 168, 40, 508, settings.fullscreen ? 0 : 168);
            // 1: 动画效果 (ON / OFF)
            draw_hd_toggle(284, 137, 369, settings.effect);
            // 2: 触屏用控制栏 (ON / OFF)
            draw_hd_toggle(406, 137, 369, settings.tablet_ui);
            // 3: 射精场所选择 (每次选择=2 / 内=0 / 外=1)
            draw_sprite(base + "conf/btn", 93, 529, 144, 40, 548, settings.finish_mode == 2 ? 144 : 0);
            draw_sprite(base + "conf/btn", 264, 529, 144, 40, 588, settings.finish_mode == 0 ? 144 : 0);
            draw_sprite(base + "conf/btn", 435, 529, 144, 40, 628, settings.finish_mode == 1 ? 144 : 0);
            // 4: 汝欲何妻声 (4位女主头像)
            draw_sprite(base + "conf/btn", 722, 173, 96, 96, 748, settings.sys_voice_char == 0 ? 96 : 0);
            draw_sprite(base + "conf/btn", 846, 173, 96, 96, 844, settings.sys_voice_char == 1 ? 96 : 0);
            draw_sprite(base + "conf/btn", 970, 173, 96, 96, settings.sys_voice_char == 2 ? 652 : 556, 448);
            draw_sprite(base + "conf/btn", 1094, 173, 96, 96, settings.sys_voice_char == 3 ? 652 : 556, 544);
            // 5: 系统音量滑条 + 右侧开关
            draw_hd_slider(713, 363, settings.sysse_volume);
            draw_sprite(base + "conf/btnvo", 1088, 382, 96, 40, 80, settings.sys_voice_on ? 96 : 0);
            static const int marks[][2] = {
                {60, 130}, {60, 253}, {60, 376}, {60, 499}, {678, 130}, {678, 314},
            };
            const int idx = std::clamp(cursor, 0, 5);
            draw_sprite(base + "conf/btn", marks[idx][0], marks[idx][1], 24, 26, 192, 600);
        } else if (p == 2) {
            // Page 2: TEXT (matches list_windows.tbl ui_config2 1:1)
            draw_hd_slider(94, 179, settings.text_speed / 3.0f);
            draw_hd_slider(94, 312, settings.auto_speed / 3.0f);
            draw_hd_slider(94, 440, settings.window_alpha);
            // 窗口透明度预览框
            if (SDL_Texture* btn_tex = textures_->get(path_of(assets_, base + "conf/btn.png"))) {
                SDL_SetTextureAlphaMod(btn_tex, static_cast<Uint8>(std::clamp(settings.window_alpha, 0.1f, 1.0f) * 255.0f));
                SDL_Rect src{0, 272, 512, 116};
                SDL_Rect dst{81, 494, 512, 116};
                SDL_RenderCopy(renderer_, btn_tex, &src, &dst);
                SDL_SetTextureAlphaMod(btn_tex, 255);
            }
            draw_hd_toggle(161, 756, 988, settings.text_color);
            draw_hd_toggle(266, 756, 988, settings.skip_unread);
            draw_hd_toggle(371, 756, 988, settings.ctrl_skip);
            draw_hd_toggle(476, 756, 988, settings.skip_continue);
            draw_hd_toggle(581, 756, 988, settings.auto_continue);
            static const int marks[][2] = {
                {60, 129}, {60, 262}, {60, 390},
                {678, 129}, {678, 234}, {678, 339}, {678, 444}, {678, 549},
            };
            const int idx = std::clamp(cursor, 0, 7);
            draw_sprite(base + "conf/btn", marks[idx][0], marks[idx][1], 24, 26, 192, 600);
        } else if (p == 3) {
            // Page 3: SOUND (matches list_windows.tbl ui_config3 1:1)
            draw_hd_slider(94, 165, settings.master_volume);
            draw_hd_slider(94, 268, settings.bgm_volume);
            draw_hd_slider(94, 371, settings.se_volume);
            draw_hd_slider(94, 474, settings.voice_volume);
            draw_hd_slider(94, 577, settings.sysse_volume);
            draw_hd_slider(713, 165, settings.bgv_volume);
            draw_hd_slider(713, 268, settings.bgm_voice_volume);
            // 右侧音量 ON/OFF 开关图标 (conf/btnvo)
            draw_sprite(base + "conf/btnvo", 488, 186, 96, 40, 80, settings.master_volume > 0.01f ? 96 : 0);
            draw_sprite(base + "conf/btnvo", 488, 289, 96, 40, 80, settings.bgm_volume > 0.01f ? 96 : 0);
            draw_sprite(base + "conf/btnvo", 488, 392, 96, 40, 80, settings.se_volume > 0.01f ? 96 : 0);
            draw_sprite(base + "conf/btnvo", 488, 495, 96, 40, 80, settings.voice_volume > 0.01f ? 96 : 0);
            draw_sprite(base + "conf/btnvo", 488, 598, 96, 40, 80, settings.sysse_volume > 0.01f ? 96 : 0);
            draw_sprite(base + "conf/btnvo", 1107, 186, 96, 40, 80, settings.bgv_volume > 0.01f ? 96 : 0);
            draw_sprite(base + "conf/btnvo", 1107, 289, 96, 40, 80, settings.bgm_voice_volume > 0.01f ? 96 : 0);
            // 右下 3 组 ON/OFF 开关
            draw_hd_toggle(367, 756, 988, settings.bgm_voice_fade);
            draw_hd_toggle(468, 756, 988, settings.voice_skip);
            draw_hd_toggle(571, 756, 988, settings.auto_stop);
            static const int marks[][2] = {
                {60, 130}, {60, 232}, {60, 334}, {60, 436}, {60, 538},
                {678, 130}, {678, 232}, {678, 334}, {678, 436}, {678, 538},
            };
            const int idx = std::clamp(cursor, 0, 9);
            draw_sprite(base + "conf/btn", marks[idx][0], marks[idx][1], 24, 26, 192, 600);
        } else if (p == 4) {
            // Page 4: VOICE (matches list_windows.tbl ui_config4 1:1)
            struct VoiceRow {
                int sl_x, sl_y, sl_w, sl_cx, sl_range;
                int mu_x, mu_y;
                int ts_x, ts_y;
                int mk_x, mk_y;
            };
            static const VoiceRow rows[10] = {
                {337, 198, 176, 0,   149, 520,  155, 520,  200, 314,  135},
                {928, 198, 176, 0,   149, 1111, 155, 1111, 200, 1042, 135},
                {337, 329, 176, 0,   149, 520,  286, 520,  331, 484,  266},
                {928, 329, 176, 0,   149, 1111, 286, 1111, 331, 1012, 266},
                {175, 453, 146, 178, 119, 328,  412, 328,  455, 299,  395},
                {569, 453, 146, 178, 119, 722,  412, 722,  455, 652,  395},
                {963, 453, 146, 178, 119, 1116, 412, 1116, 455, 1158, 395},
                {175, 574, 146, 178, 119, 328,  533, 328,  576, 278,  516},
                {569, 574, 146, 178, 119, 722,  533, 722,  576, 652,  516},
                {963, 574, 146, 178, 119, 1116, 533, 1116, 576, 1158, 516},
            };
            for (int i = 0; i < 10; ++i) {
                const auto& r = rows[i];
                draw_sprite(base + "conf/btnvo", r.sl_x, r.sl_y, r.sl_w, 40, 0, r.sl_cx);
                const int pin_x = r.sl_x + static_cast<int>(std::clamp(settings.char_voice_volume[i], 0.0f, 1.0f) * r.sl_range);
                draw_sprite(base + "conf/pin02", pin_x, r.sl_y, 27, 40, 0, 0);
                draw_sprite(base + "conf/btnvo", r.mu_x, r.mu_y, 96, 40, 80, settings.char_voice_on[i] ? 96 : 0);
                draw_sprite(base + "conf/btnvo", r.ts_x, r.ts_y, 96, 40, 0, 326);
            }
            const int idx = std::clamp(cursor, 0, 9);
            draw_sprite(base + "conf/btn", rows[idx].mk_x, rows[idx].mk_y, 24, 26, 192, 600);
        }
        return;
    }
    // The source pin is 20x22.  Drawing it at 9x24 stretched it into a
    // half-circle; keep its native aspect and center it on the 24px track.
    auto draw_slider = [&](int x, int y, float value) {
        draw_sprite(base + "conf/bt_slider", x, y, 248, 24, 0);
        const int pin_x = x + static_cast<int>(std::clamp(value, 0.0f, 1.0f) * 228.0f) - 10;
        draw_sprite(base + "conf/pin", pin_x, y - 1, 20, 22);
    };
    if (page <= 1) {
        draw_sprite(base + "conf/bg01", 0, 0, 1024, 768);
        draw_sprite(base + "conf/bt_system", 213, 60, 207, 47, 94);
        draw_sprite(base + "conf/bt_sound", 421, 60, 203, 47);
        draw_sprite(base + "conf/bt_guide", 625, 60, 190, 47);
        draw_sprite(base + "conf/bt_screen", 413, 137, 139, 23, settings.fullscreen ? 46 : 0);
        draw_sprite(base + "conf/bt_window", 241, 137, 153, 23, settings.fullscreen ? 0 : 46);
        draw_sprite(base + "conf/bt_on", 241, 207, 63, 23, settings.effect ? 46 : 0);
        draw_sprite(base + "conf/bt_off", 413, 207, 70, 23, settings.effect ? 0 : 46);
        draw_slider(269, 280, settings.sysse_volume);
        draw_slider(196, 375, settings.text_speed / 3.0f);
        draw_slider(196, 450, settings.auto_speed / 3.0f);
        draw_slider(196, 525, settings.window_alpha);
        draw_sprite(base + "conf/bt_on", 743, 371, 63, 23, settings.text_color ? 46 : 0);
        draw_sprite(base + "conf/bt_off", 865, 371, 70, 23, settings.text_color ? 0 : 46);
        draw_sprite(base + "conf/bt_on", 743, 446, 63, 23, settings.skip_unread ? 46 : 0);
        draw_sprite(base + "conf/bt_off", 865, 446, 70, 23, settings.skip_unread ? 0 : 46);
        draw_sprite(base + "conf/sample", 36, 589, 449, 106);
    } else if (page == 2) {
        draw_sprite(base + "conf/bg02", 0, 0, 1024, 768);
        draw_sprite(base + "conf/bt_system", 213, 60, 207, 47);
        draw_sprite(base + "conf/bt_sound", 421, 60, 203, 47, 94);
        draw_sprite(base + "conf/bt_guide", 625, 60, 190, 47);
        draw_slider(196, 201, settings.master_volume);
        draw_slider(196, 301, settings.bgm_volume);
        draw_slider(196, 401, settings.se_volume);
        draw_slider(196, 501, settings.voice_volume);
        draw_slider(196, 601, settings.sysse_volume);
        draw_slider(698, 201, settings.bgm_voice_fade ? 1.0f : 0.0f);
        draw_sprite(base + "conf/bt_on", 743, 297, 63, 23, settings.bgm_voice_fade ? 46 : 0);
        draw_sprite(base + "conf/bt_off", 865, 297, 70, 23, settings.bgm_voice_fade ? 0 : 46);
        draw_sprite(base + "conf/bt_on", 743, 397, 63, 23, settings.voice_skip ? 46 : 0);
        draw_sprite(base + "conf/bt_off", 865, 397, 70, 23, settings.voice_skip ? 0 : 46);
        draw_sprite(base + "conf/bt_on", 743, 497, 63, 23, settings.auto_stop ? 46 : 0);
        draw_sprite(base + "conf/bt_off", 865, 497, 70, 23, settings.auto_stop ? 0 : 46);
        draw_sprite(base + "conf/bt_mute", 421, 223, 65, 20);
        draw_sprite(base + "conf/bt_mute", 421, 323, 65, 20);
        draw_sprite(base + "conf/bt_mute", 421, 423, 65, 20);
        draw_sprite(base + "conf/bt_mute", 421, 523, 65, 20);
        draw_sprite(base + "conf/bt_mute", 421, 623, 65, 20);
    } else {
        draw_sprite(base + "conf/bg03", 0, 0, 1024, 768);
        draw_sprite(base + "conf/bt_system", 213, 60, 207, 47);
        draw_sprite(base + "conf/bt_sound", 421, 60, 203, 47);
        draw_sprite(base + "conf/bt_guide", 625, 60, 190, 47, 94);
    }
    draw_sprite(base + "conf/bt_default", 484, 726, 90, 34);
    draw_sprite(base + "conf/bt_exit", 624, 727, 56, 33);
    draw_sprite(base + "conf/bt_title", 733, 727, 100, 33);
    draw_sprite(base + "conf/bt_return", 886, 727, 79, 33);

    int highlight_y = -1;
    if (page == 1) {
        static const int rows[] = {137, 207, 280, 375, 450, 525, 371, 446};
        if (cursor >= 0 && cursor < 8) highlight_y = rows[cursor];
    } else if (page == 2) {
        static const int rows[] = {201, 301, 401, 501, 601, 201};
        highlight_y = rows[std::clamp(cursor, 0, 5)];
    }
    if (highlight_y >= 0) {
        SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
        SDL_SetRenderDrawColor(renderer_, 255, 209, 120, 45);
        SDL_Rect highlight{180, highlight_y - 7, 760, 38};
        SDL_RenderFillRect(renderer_, &highlight);
        SDL_SetRenderDrawColor(renderer_, 190, 96, 45, 150);
        SDL_RenderDrawRect(renderer_, &highlight);
        SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_NONE);
    }
}

void Renderer::draw_gallery(const std::vector<GalleryItem>& items, int cursor, int tab,
                            int bgm_cursor,
                            const std::vector<std::string>& bgm_tracks) {
    SDL_SetRenderDrawColor(renderer_, 0, 0, 0, 255);
    SDL_RenderClear(renderer_);
    const std::string base = config_.resolve_magic(":ui/");
    const int lw = config_.logical_width();
    const int lh = config_.logical_height();
    if (assets_.exists(base + "extra/bg01.png")) {
        draw_sprite(base + "extra/bg01", 0, 0, lw, lh);
        // Top navigation tabs (extra/btn)
        draw_sprite(base + "extra/btn", 533, 26, 128, 62, 264, tab == 0 ? 1040 : 912);
        draw_sprite(base + "extra/btn", 676, 26, 128, 62, 326, tab == 1 ? 1040 : 912);
        draw_sprite(base + "extra/btn", 819, 26, 128, 62, 388, tab == 2 ? 1040 : 912);
        draw_sprite(base + "extra/btn", 962, 26, 128, 62, 450, 912);
        draw_sprite(base + "extra/btn", 1105, 26, 128, 62, 512, 912);
        // Left 4 character tabs + arrows
        for (int p = 0; p < 4; ++p) {
            draw_sprite(base + "extra/btn", 58, 126 + p * 134, 304, 130, p * 130, p == 0 ? 304 : 0);
        }
        draw_sprite(base + "extra/btn2", 384, 127, 34, 540, 0, 0);
        draw_sprite(base + "extra/btn2", 1198, 127, 34, 540, 0, 68);
        // 12 CG slots (3x4)
        static const int xs[] = {429, 684, 939};
        static const int ys[] = {126, 260, 394, 528};
        for (int i = 0; i < 12; ++i) {
            const int x = xs[i % 3];
            const int y = ys[i / 3];
            draw_sprite(base + "extra/btn", x, y, 248, 130, 520, i == cursor ? 248 : 0);
            if (i < static_cast<int>(items.size()) && items[i].unlocked) {
                if (SDL_Texture* thumb = textures_->get(path_of(assets_, items[i].thumb))) {
                    SDL_Rect dst{x + 8, y + 8, 232, 114};
                    SDL_RenderCopy(renderer_, thumb, nullptr, &dst);
                }
            }
        }
        return;
    }
    draw_sprite(base + "extra/bg", 0, 0, lw, lh);

    // Original SPECIAL screen: CG / SCENE / BGM tabs.  The selected tab uses
    // the 94px source row in the three tab atlases.
    draw_sprite(base + "extra/bt_excg", 129, 62, 200, 47, tab == 0 ? 94 : 0);
    draw_sprite(base + "extra/bt_exscene", 330, 62, 201, 47, tab == 1 ? 94 : 0);
    draw_sprite(base + "extra/bt_exbgm", 532, 62, 175, 47, tab == 2 ? 94 : 0);
    draw_sprite(base + "extra/bt_return", 751, 71, 109, 33);

    SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
    if (tab == 0) {
        static const int xs[] = {30, 275, 520, 765};
        static const int ys[] = {123, 250, 377, 504, 631};
        for (int i = 0; i < static_cast<int>(items.size()) && i < 20; ++i) {
            const int x = xs[i % 4];
            const int y = ys[i / 4];
            if (items[i].unlocked) {
                if (SDL_Texture* thumb = textures_->get(path_of(assets_, items[i].thumb))) {
                    SDL_Rect dst{x + 5, y + 5, 220, 109};
                    SDL_RenderCopy(renderer_, thumb, nullptr, &dst);
                }
            } else {
                SDL_SetRenderDrawColor(renderer_, 205, 190, 170, 220);
                SDL_Rect locked{x + 5, y + 5, 220, 109};
                SDL_RenderFillRect(renderer_, &locked);
            }
            draw_sprite(base + "extra/bt_thumb", x, y, 230, 119, i == cursor ? 119 : 0);
        }
    } else if (tab == 1) {
        static const int xs[] = {30, 520};
        static const int ys[] = {123, 249, 375, 501};
        for (int i = 0; i < static_cast<int>(items.size()) && i < 8; ++i) {
            const int x = xs[i % 2];
            const int y = ys[i / 2];
            if (items[i].unlocked) {
                if (SDL_Texture* thumb = textures_->get(path_of(assets_, items[i].thumb))) {
                    SDL_Rect dst{x + 5, y + 5, 465, 139};
                    SDL_RenderCopy(renderer_, thumb, nullptr, &dst);
                }
            } else {
                SDL_SetRenderDrawColor(renderer_, 205, 190, 170, 220);
                SDL_Rect locked{x + 5, y + 5, 465, 139};
                SDL_RenderFillRect(renderer_, &locked);
            }
            draw_sprite(base + "extra/bt_thumb_scene", x, y, 475, 149,
                        i == cursor ? 149 : 0);
        }
    } else {
        const int count = bgm_tracks.empty() ? 10 : static_cast<int>(bgm_tracks.size());
        for (int i = 0; i < count && i < 9; ++i) {
            char asset[64]{};
            std::snprintf(asset, sizeof(asset), "extra/bt_bgm%02d", i + 1);
            draw_sprite(base + asset, 315, 160 + i * 55, 395, 45,
                        i == bgm_cursor ? 45 : 0);
        }
        // Selection marker; the original atlas only contains the label art.
        if (count > 0) {
            const int y = 160 + std::clamp(bgm_cursor, 0, count - 1) * 55;
            SDL_SetRenderDrawColor(renderer_, 255, 209, 120, 64);
            SDL_Rect highlight{305, y - 4, 415, 53};
            SDL_RenderFillRect(renderer_, &highlight);
        }
    }
    SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_NONE);
}


void Renderer::draw_brand(const std::string& relative_path, bool white) {
    SDL_SetRenderDrawColor(renderer_, white ? 255 : 0, white ? 255 : 0, white ? 255 : 0, 255);
    SDL_RenderClear(renderer_);
    if (relative_path.empty()) return;
    std::string path = relative_path;
    if (path.size() < 4 || path.substr(path.size() - 4) != ".png") path += ".png";
    if (SDL_Texture* image = textures_->get(path_of(assets_, path))) {
        int width = 0;
        int height = 0;
        SDL_QueryTexture(image, nullptr, nullptr, &width, &height);
        const int logical_width = config_.logical_width();
        const int logical_height = config_.logical_height();
        if (width >= logical_width * 3 / 4 || height >= logical_height * 3 / 4) {
            SDL_Rect dst{0, 0, logical_width, logical_height};
            SDL_RenderCopy(renderer_, image, nullptr, &dst);
        } else {
            SDL_Rect dst{(logical_width - width) / 2, (logical_height - height) / 2,
                         width, height};
            SDL_RenderCopy(renderer_, image, nullptr, &dst);
        }
    }
}

void Renderer::draw_cg_view(const std::string& relative_path) {
    SDL_SetRenderDrawColor(renderer_, 0, 0, 0, 255);
    SDL_RenderClear(renderer_);
    if (!relative_path.empty()) {
        if (SDL_Texture* image = textures_->get(path_of(assets_, relative_path))) {
            SDL_Rect dst{0, 0, config_.logical_width(), config_.logical_height()};
            SDL_RenderCopy(renderer_, image, nullptr, &dst);
        }
    }
    const std::string base = config_.resolve_magic(":ui/");
    draw_sprite(base + "extra/bt_return", 751, 71, 109, 33);
}

namespace {

bool extract_int_field(const std::string& line, const std::string& key, int& out) {
    const std::string pattern = key + "=";
    auto pos = line.find(pattern);
    while (pos != std::string::npos) {
        if (pos == 0 || (!std::isalnum(static_cast<unsigned char>(line[pos - 1])) && line[pos - 1] != '_')) {
            char* end = nullptr;
            long val = std::strtol(line.c_str() + pos + pattern.size(), &end, 10);
            if (end != line.c_str() + pos + pattern.size()) {
                out = static_cast<int>(val);
                return true;
            }
        }
        pos = line.find(pattern, pos + 1);
    }
    return false;
}

bool extract_str_field(const std::string& line, const std::string& key, std::string& out) {
    const std::string pattern = key + "=\"";
    auto pos = line.find(pattern);
    if (pos == std::string::npos) return false;
    pos += pattern.size();
    const auto end = line.find('"', pos);
    if (end == std::string::npos) return false;
    out = line.substr(pos, end - pos);
    return true;
}

}  // namespace

const Renderer::IptSprite* Renderer::load_ipt(const std::string& relative) {
    auto it = ipt_cache_.find(relative);
    if (it != ipt_cache_.end()) return &it->second;

    IptSprite sprite;
    auto text = assets_.read_text(relative);
    if (text) {
        const auto slash = relative.find_last_of('/');
        const std::string dir = (slash == std::string::npos) ? "" : relative.substr(0, slash + 1);
        std::size_t start = 0;
        while (start < text->size()) {
            auto nl = text->find('\n', start);
            if (nl == std::string::npos) nl = text->size();
            const std::string line = text->substr(start, nl - start);
            start = nl + 1;
            if (line.find("base") != std::string::npos && line.find('{') != std::string::npos) {
                extract_int_field(line, "x", sprite.base_x);
                extract_int_field(line, "y", sprite.base_y);
                extract_int_field(line, "w", sprite.base_w);
                extract_int_field(line, "h", sprite.base_h);
            } else if (line.find("file=\"") != std::string::npos) {
                IptTile tile;
                std::string fname;
                if (extract_str_field(line, "file", fname)) {
                    extract_int_field(line, "x", tile.x);
                    extract_int_field(line, "y", tile.y);
                    tile.file = dir + fname + config_.image_ext();
                    sprite.tiles.push_back(std::move(tile));
                }
            }
        }
    }
    auto [inserted, _] = ipt_cache_.emplace(relative, std::move(sprite));
    return &inserted->second;
}

void Renderer::draw_ipt(const std::string& relative) {
    const IptSprite* ipt = load_ipt(relative);
    if (!ipt || ipt->tiles.empty()) return;
    const int lw = config_.logical_width();
    const int lh = config_.logical_height();
    // Scale oversized cut-sheet backgrounds (e.g. 2560x1440 zbg_*) cleanly to
    // the logical screen so the full composition is visible like the PC version.
    const double sx = (ipt->base_w > 0) ? (static_cast<double>(lw) / ipt->base_w) : 1.0;
    const double sy = (ipt->base_h > 0) ? (static_cast<double>(lh) / ipt->base_h) : 1.0;
    const bool fit_screen = (ipt->base_w > lw && ipt->base_h > lh);
    for (const auto& tile : ipt->tiles) {
        if (SDL_Texture* tex = textures_->get(path_of(assets_, tile.file))) {
            int tw = 0;
            int th = 0;
            SDL_QueryTexture(tex, nullptr, nullptr, &tw, &th);
            SDL_Rect dst;
            if (fit_screen) {
                dst.x = static_cast<int>(tile.x * sx);
                dst.y = static_cast<int>(tile.y * sy);
                dst.w = static_cast<int>(tw * sx + 0.99);
                dst.h = static_cast<int>(th * sy + 0.99);
            } else {
                dst.x = ipt->base_x + tile.x;
                dst.y = ipt->base_y + tile.y;
                dst.w = tw;
                dst.h = th;
            }
            SDL_RenderCopy(renderer_, tex, nullptr, &dst);
        }
    }
}

void Renderer::draw_background(const GameSnapshot& snapshot) {
    if (!snapshot.background.empty()) {
        const auto& bg = snapshot.background;
        if (bg.size() >= 4 && bg.substr(bg.size() - 4) == ".ipt") {
            draw_ipt(bg);
        } else {
            const std::string path = path_of(assets_, bg);
            if (SDL_Texture* texture = textures_->get(path)) {
                SDL_Rect dst{0, 0, config_.logical_width(), config_.logical_height()};
                SDL_RenderCopy(renderer_, texture, nullptr, &dst);
            }
        }
    }
    for (const auto& layer : snapshot.cg_layers) {
        if (layer.size() >= 4 && layer.substr(layer.size() - 4) == ".ipt") {
            draw_ipt(layer);
        } else {
            const std::string path = path_of(assets_, layer);
            if (SDL_Texture* texture = textures_->get(path)) {
                const bool is_cinema = (layer.find("cinema") != std::string::npos);
                if (is_cinema) SDL_SetTextureAlphaMod(texture, 192);
                SDL_Rect dst{0, 0, config_.logical_width(), config_.logical_height()};
                SDL_RenderCopy(renderer_, texture, nullptr, &dst);
                if (is_cinema) SDL_SetTextureAlphaMod(texture, 255);
            }
        }
    }
}

void Renderer::draw_characters(const GameSnapshot& snapshot) {
    const double cx = config_.logical_width() * 0.5;
    const double cy = config_.logical_height() * 0.5;
    for (const auto& character : snapshot.active_fgs) {
        const double scale = character.scale;
        const int base_x = (scale != 1.0)
                               ? static_cast<int>(cx + (character.x - cx) * scale)
                               : character.x;
        const int base_y = (scale != 1.0)
                               ? static_cast<int>(cy + (character.y - cy) * scale)
                               : character.y;
        auto draw_texture = [&](const std::string& relative, int x, int y, double s) {
            if (relative.empty()) return;
            SDL_Texture* texture = textures_->get(path_of(assets_, relative));
            if (!texture) return;
            int width = 0;
            int height = 0;
            SDL_QueryTexture(texture, nullptr, nullptr, &width, &height);
            SDL_Rect dst{
                x,
                y,
                static_cast<int>(width * s),
                static_cast<int>(height * s),
            };
            SDL_RenderCopy(renderer_, texture, nullptr, &dst);
        };
        draw_texture(character.body, base_x, base_y, scale);
        if (!character.face.empty()) {
            draw_texture(character.face,
                         base_x + static_cast<int>(character.face_x * scale),
                         base_y + static_cast<int>(character.face_y * scale),
                         scale);
        }
        for (std::size_t i = 0; i < character.ex.size() && i < character.ex_positions.size(); ++i) {
            draw_texture(character.ex[i],
                         base_x + static_cast<int>(character.ex_positions[i].first * scale),
                         base_y + static_cast<int>(character.ex_positions[i].second * scale),
                         scale);
        }
    }
}

void Renderer::draw_filters(const GameSnapshot& snapshot) {
    if (!effects_enabled_) return;
    SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
    if (snapshot.color_tone.active) {
        SDL_SetRenderDrawColor(renderer_, snapshot.color_tone.r, snapshot.color_tone.g,
                               snapshot.color_tone.b, 80);
        SDL_Rect full{0, 0, config_.logical_width(), config_.logical_height()};
        SDL_RenderFillRect(renderer_, &full);
    }
    if (snapshot.flash.active) {
        const int alpha = std::clamp(static_cast<int>(snapshot.flash.alpha * 255.0), 0, 255);
        SDL_SetRenderDrawColor(renderer_, snapshot.flash.r, snapshot.flash.g,
                               snapshot.flash.b, static_cast<Uint8>(alpha));
        SDL_Rect full{0, 0, config_.logical_width(), config_.logical_height()};
        SDL_RenderFillRect(renderer_, &full);
    }
    SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_NONE);
}

void Renderer::draw_message_buttons() {
    const std::string base = config_.resolve_magic(":ui/");
    const std::string textbox_path = path_of(assets_, config_.ui_textbox());
    if (SDL_Texture* sheet = textures_->get(textbox_path)) {
        int sw = 0, sh = 0;
        SDL_QueryTexture(sheet, nullptr, nullptr, &sw, &sh);
        if (sh > 300) {
            // Composite message-window dock & buttons (e.g. Raspberry Cube mw/mw.png)
            auto blit = [&](int sx, int sy, int w, int h, int dx, int dy, bool focused = false) {
                if (sx + w > sw || sy + h > sh) return;
                SDL_Rect src{sx, sy, w, h};
                SDL_Rect dst{dx, dy, w, h};
                SDL_RenderCopy(renderer_, sheet, &src, &dst);
                if (focused) {
                    SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
                    SDL_SetRenderDrawColor(renderer_, 255, 80, 140, 60);
                    SDL_Rect fill{dx - 2, dy + 10, w + 4, h - 12};
                    SDL_RenderFillRect(renderer_, &fill);
                    SDL_SetRenderDrawColor(renderer_, 255, 50, 120, 255);
                    SDL_RenderDrawRect(renderer_, &fill);
                    SDL_Rect inner{dx - 1, dy + 11, w + 2, h - 14};
                    SDL_RenderDrawRect(renderer_, &inner);
                    SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_NONE);
                }
            };
            blit(0, 206, std::min(sw, 1280), 36, 0, 684);      // bt_bg white dock
            blit(0, 244, 38, 48, 341, 672);                   // bt_lock
            blit(38, 244, 38, 48, 379, 672);                  // bt_mute
            blit(76, 244, 38, 48, 417, 672);                  // bt_favo
            blit(114, 244, 38, 48, 455, 672);                 // bt_bsel
            blit(114, 340, 38, 48, 493, 672);                 // bt_nsel
            // Interactive bottom dock order (0..8):
            // 0:voice, 1:auto, 2:skip, 3:qsave, 4:qload, 5:save, 6:load, 7:backlog, 8:config
            struct DockBtn { int sx; int w; int h; int dx; int dy; int hover_sy; };
            static const DockBtn btns[9] = {
                {152, 96, 48, 533, 673, 292},   // 0: voice
                {248, 96, 48, 638, 673, 292},   // 1: auto
                {344, 64, 48, 745, 673, 292},   // 2: skip
                {408, 64, 48, 819, 673, 292},   // 3: qsave
                {472, 64, 48, 894, 673, 292},   // 4: qload
                {536, 62, 48, 962, 673, 292},   // 5: save
                {600, 62, 48, 1021, 673, 292},  // 6: load
                {664, 72, 48, 1089, 673, 292},  // 7: backlog
                {736, 72, 48, 1177, 673, 292},  // 8: config
            };
            for (int i = 0; i < 9; ++i) {
                const bool sel = (dock_cursor_ == i);
                const bool active = (i == 1 && auto_active_) || (i == 2 && skip_active_);
                blit(btns[i].sx, (sel || active) ? btns[i].hover_sy : 244,
                     btns[i].w, btns[i].h, btns[i].dx, btns[i].dy, sel || active);
            }
            blit(808, 244, 64, 64, 1216, 539, false);         // bt_close (touch/B)
            return;
        }
    }
    draw_sprite(base + "mw/dockarea", 0, 718, 1024, 50);
    draw_sprite(base + "mw/dock", 0, 736, 1024, 32);
    struct Icon {
        const char* asset;
        int x;
        int y;
        int w;
        int h;
    };
    static const Icon icons[] = {
        {"mw/bt_lock", 703, 741, 20, 19},
        {"mw/bt_save", 413, 743, 38, 17},
        {"mw/bt_load", 477, 744, 40, 15},
        {"mw/bt_qsave", 543, 743, 54, 17},
        {"mw/bt_qload", 622, 744, 56, 15},
        {"mw/bt_auto", 745, 743, 13, 17},
        {"mw/bt_voice", 785, 742, 21, 19},
        {"mw/bt_skip", 833, 743, 16, 17},
        {"mw/bt_config", 876, 742, 17, 19},
        {"mw/bt_backlog", 920, 743, 15, 17},
        {"mw/bt_textwindow", 962, 743, 15, 17},
    };
    for (const auto& icon : icons) {
        draw_sprite(base + icon.asset, icon.x, icon.y, icon.w, icon.h);
    }
}

void Renderer::draw_textbox(const GameSnapshot& snapshot) {
    const std::string textbox_path = path_of(assets_, config_.ui_textbox());
    if (SDL_Texture* textbox = textures_->get(textbox_path)) {
        int width = 0;
        int height = 0;
        SDL_QueryTexture(textbox, nullptr, nullptr, &width, &height);
        SDL_SetTextureAlphaMod(textbox, textbox_alpha_);
        if (height > 300) {
            // Composite message-window sprite sheet (e.g. Raspberry Cube mw/mw.png):
            // top strip is the 1280x205 textbox (translucent pink like PC original);
            // name plate lives at (1056, 244, 208, 52).
            SDL_SetTextureAlphaMod(textbox, static_cast<Uint8>(textbox_alpha_ * 0.80f));
            const int box_w = std::min(width, config_.logical_width());
            const int box_h = 205;
            SDL_Rect src{0, 0, box_w, box_h};
            SDL_Rect dst{0, config_.logical_height() - box_h, box_w, box_h};
            SDL_RenderCopy(renderer_, textbox, &src, &dst);
            SDL_SetTextureAlphaMod(textbox, textbox_alpha_);
            if (!snapshot.speaker.empty() && width >= 1056 + 208 && height >= 244 + 52) {
                SDL_Rect nsrc{1056, 244, 208, 52};
                SDL_Rect ndst{264, 477, 208, 52};
                SDL_RenderCopy(renderer_, textbox, &nsrc, &ndst);
            }
        } else {
            SDL_Rect dst{0, config_.logical_height() - height, width, height};
            SDL_RenderCopy(renderer_, textbox, nullptr, &dst);
        }
        SDL_SetTextureAlphaMod(textbox, 255);
    } else {
        SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
        SDL_SetRenderDrawColor(renderer_, 0, 0, 0, 170);
        SDL_Rect box{0, config_.logical_height() - 190, config_.logical_width(), 190};
        SDL_RenderFillRect(renderer_, &box);
        SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_NONE);
    }

    if (snapshot.fg_face.active && !snapshot.fg_face.body.empty()) {
        if (SDL_Texture* fbody = textures_->get(path_of(assets_, snapshot.fg_face.body))) {
            int fw = 0, fh = 0;
            SDL_QueryTexture(fbody, nullptr, nullptr, &fw, &fh);
            if (fw > 0 && fh > 0) {
                const float sc = 176.0f / static_cast<float>(fh);
                const int dw = static_cast<int>(fw * sc);
                const int dh = 176;
                const int dx = 36;
                const int dy = config_.logical_height() - dh - 34;
                SDL_Rect dst{dx, dy, dw, dh};
                SDL_RenderCopy(renderer_, fbody, nullptr, &dst);
                if (!snapshot.fg_face.face.empty()) {
                    if (SDL_Texture* fface = textures_->get(path_of(assets_, snapshot.fg_face.face))) {
                        int ew = 0, eh = 0;
                        SDL_QueryTexture(fface, nullptr, nullptr, &ew, &eh);
                        SDL_Rect fdst{dx + static_cast<int>(snapshot.fg_face.face_x * sc),
                                      dy + static_cast<int>(snapshot.fg_face.face_y * sc),
                                      static_cast<int>(ew * sc),
                                      static_cast<int>(eh * sc)};
                        SDL_RenderCopy(renderer_, fface, nullptr, &fdst);
                    }
                }
            }
        }
    }

    if (!snapshot.speaker.empty()) {
        int tw = 0, th = 0;
        if (text_texture(name_font_, snapshot.speaker, name_color_, name_outline_, &tw, &th) &&
            tw > 0 && th > 0) {
            // Center speaker name inside the 208x52 name plate (264, 477)
            const int nx = name_left_ + (208 - tw) / 2;
            const int ny = 477 + (52 - th) / 2;
            draw_outlined(name_font_, snapshot.speaker, name_color_, name_outline_, nx, ny);
        } else {
            draw_outlined(name_font_, snapshot.speaker, name_color_, name_outline_,
                          name_left_, name_top_);
        }
    }
    if (!snapshot.text.empty()) {
        const std::string visible = text_reveal_ == static_cast<std::size_t>(-1)
                                        ? snapshot.text
                                        : utf8_prefix(snapshot.text, text_reveal_);
        if (!visible.empty()) {
            const SDL_Color text_col = line_read_tint_
                                           ? SDL_Color{255, 240, 175, 255}
                                           : body_color_;
            draw_text(visible, body_font_, text_col, body_outline_,
                      body_left_, body_top_, body_width_, body_size_ + 8);
        }
    }
}

void Renderer::draw_text(const std::string& text, TTF_Font* font, SDL_Color color,
                         SDL_Color outline, int x, int y, int wrap_width,
                         int line_height) {
    const auto lines = wrap_text_cached(font, text, wrap_width);
    int cursor = y;
    for (const auto& line : lines) {
        draw_outlined(font, line, color, outline, x, cursor);
        cursor += line_height;
    }
}

std::vector<std::string> Renderer::wrap_text(TTF_Font* font, const std::string& text,
                                             int width) {
    std::vector<std::string> lines;
    for (const auto& paragraph : [&]() {
             std::vector<std::string> result;
             std::size_t begin = 0;
             while (begin <= text.size()) {
                 const auto end = text.find('\n', begin);
                 result.push_back(text.substr(begin, end == std::string::npos ? std::string::npos
                                                                             : end - begin));
                 if (end == std::string::npos) break;
                 begin = end + 1;
             }
             return result;
         }()) {
        std::string line;
        std::size_t pos = 0;
        while (pos < paragraph.size()) {
            const auto len = utf8_char_len(static_cast<unsigned char>(paragraph[pos]));
            const std::string glyph = paragraph.substr(pos, len);
            const std::string candidate = line + glyph;
            int measured = 0;
            if (TTF_SizeUTF8(font, candidate.c_str(), &measured, nullptr) != 0) {
                measured = 0;
            }
            if (!line.empty() && measured > width) {
                lines.push_back(line);
                line = glyph;
            } else {
                line = candidate;
            }
            pos += len;
        }
        lines.push_back(line);
    }
    return lines;
}

void Renderer::draw_select(const GameSnapshot& snapshot) {
    if (!snapshot.select.active || snapshot.select.options.empty()) return;
    if (snapshot.select.is_map) {
        const std::string base = config_.resolve_magic(":ui/");
        const int lw = config_.logical_width();
        const int lh = config_.logical_height();
        draw_sprite(base + "mw/mapbg", 0, 0, lw, lh);
        // 8 map place buttons (matches list_windows.tbl ui_map 1:1)
        static const int btn_pos[8][3] = {
            {66,  516, 0},   // 1: 廊下
            {236, 610, 136}, // 2: 校門前
            {196, 410, 272}, // 3: 屋上
            {419, 516, 408}, // 4: 教室
            {889, 116, 544}, // 5: 商店街
            {948, 305, 680}, // 6: アパート
            {693, 117, 816}, // 7: 悠の店
            {239, 221, 952}, // 8: 畑
        };
        // Character portrait anchor per place (matches mw/map.ipt 1:1)
        static const int icon_pos[8][2] = {
            {50,  394}, {225, 489}, {182, 290}, {405, 394},
            {875, 1},   {934, 184}, {679, 0},   {225, 101},
        };
        int selected_place = 0;
        if (snapshot.select.cursor >= 0 &&
            snapshot.select.cursor < static_cast<int>(snapshot.select.options.size())) {
            selected_place = snapshot.select.options[snapshot.select.cursor].map_place;
        }
        for (int p = 1; p <= 8; ++p) {
            bool active_place = false;
            for (const auto& opt : snapshot.select.options) {
                if (opt.map_place == p) {
                    active_place = true;
                    break;
                }
            }
            const int sy = !active_place ? 176 : (p == selected_place ? 88 : 0);
            draw_sprite(base + "mw/map", btn_pos[p - 1][0], btn_pos[p - 1][1],
                        136, 88, sy, btn_pos[p - 1][2]);
        }
        // Draw character icons standing on their active map locations
        for (std::size_t i = 0; i < snapshot.select.options.size(); ++i) {
            const auto& opt = snapshot.select.options[i];
            if (opt.map_place < 1 || opt.map_place > 8 ||
                opt.map_char < 0 || opt.map_char > 3) continue;
            const int ix = icon_pos[opt.map_place - 1][0];
            const int iy = icon_pos[opt.map_place - 1][1];
            const bool sel = (static_cast<int>(i) == snapshot.select.cursor);
            draw_sprite(base + "mw/map", ix, sel ? iy - 8 : iy,
                        160, 208, 264, opt.map_char * 160);
            if (sel) {
                SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
                SDL_SetRenderDrawColor(renderer_, 255, 70, 140, 230);
                SDL_Rect ring{btn_pos[opt.map_place - 1][0] - 3,
                              btn_pos[opt.map_place - 1][1] - 3, 142, 94};
                SDL_RenderDrawRect(renderer_, &ring);
                SDL_Rect ring2{ring.x - 1, ring.y - 1, ring.w + 2, ring.h + 2};
                SDL_RenderDrawRect(renderer_, &ring2);
                SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_NONE);
            }
        }
        // Bottom 3 system buttons (save / load / config)
        draw_sprite(base + "mw/map", 783, 677, 136, 36, 264, 640);
        draw_sprite(base + "mw/map", 956, 677, 136, 36, 300, 640);
        draw_sprite(base + "mw/map", 1123, 677, 136, 36, 336, 640);
        return;
    }
    const int panel_width = 680;
    const int row_height = 86;
    const int panel_height = static_cast<int>(snapshot.select.options.size()) * row_height + 30;
    const int panel_x = (config_.logical_width() - panel_width) / 2;
    const int panel_y = (config_.logical_height() - panel_height) / 2;

    SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(renderer_, 16, 16, 24, 190);
    SDL_Rect panel{panel_x, panel_y, panel_width, panel_height};
    SDL_RenderFillRect(renderer_, &panel);
    SDL_SetRenderDrawColor(renderer_, 230, 230, 240, 255);
    SDL_RenderDrawRect(renderer_, &panel);
    SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_NONE);

    for (std::size_t i = 0; i < snapshot.select.options.size(); ++i) {
        SDL_Rect row{panel_x + 20, panel_y + 15 + static_cast<int>(i) * row_height,
                     panel_width - 40, row_height - 8};
        if (static_cast<int>(i) == snapshot.select.cursor) {
            SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
            SDL_SetRenderDrawColor(renderer_, 190, 80, 120, 170);
            SDL_RenderFillRect(renderer_, &row);
            SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_NONE);
        }
        const std::string text = snapshot.select.options[i].text;
        int width = 0;
        int height = 0;
        text_texture(select_font_, text, SDL_Color{255, 255, 255, 255},
                     SDL_Color{40, 20, 30, 255}, &width, &height);
        draw_outlined(select_font_, text,
                      SDL_Color{255, 255, 255, 255},
                      SDL_Color{40, 20, 30, 255},
                      panel_x + (panel_width - width) / 2,
                      row.y + (row.h - height) / 2);
    }
}

void Renderer::draw_osd(const GameSnapshot& snapshot) {
    char buffer[400];
    std::snprintf(buffer, sizeof(buffer),
                  "script=%s block=%d  fg=%zu  cache=%zu/%zu hit=%zu miss=%zu",
                  snapshot.script_name.c_str(), snapshot.block_index,
                  snapshot.active_fgs.size(), textures_->size(), textures_->capacity(),
                  textures_->hits(), textures_->misses());
    SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(renderer_, 0, 0, 0, 180);
    SDL_Rect panel{10, 10, 760, 34};
    SDL_RenderFillRect(renderer_, &panel);
    SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_NONE);
    draw_outlined(osd_font_, buffer,
                  SDL_Color{235, 245, 255, 255},
                  SDL_Color{0, 0, 0, 255}, 18, 18);
}

SDL_Color Renderer::parse_color(const std::string& value, SDL_Color fallback) {
    char* end = nullptr;
    const unsigned long parsed = std::strtoul(value.c_str(), &end, 0);
    if (!end || end == value.c_str()) return fallback;
    return SDL_Color{
        static_cast<Uint8>((parsed >> 16) & 0xFF),
        static_cast<Uint8>((parsed >> 8) & 0xFF),
        static_cast<Uint8>(parsed & 0xFF),
        255,
    };
}

std::string Renderer::path_of(const AssetManager& assets, const std::string& relative) {
    if (relative.empty()) return {};
    return (assets.root() / relative).string();
}

}  // namespace artc




