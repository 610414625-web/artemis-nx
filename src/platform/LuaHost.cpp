// LuaHost.cpp - runtime for Artemis titles whose scenario is a Lua program
// (system/first.iet [lua] blocks + calllua + engine:tag{...}).
//
// artemis-nx's core engine interprets .ast command tables; some community
// titles (for example RealLive compatibility ports) instead ship a complete
// Lua runtime that drives the engine through the documented Artemis tag and
// Lua API.  This file implements that API subset on top of SDL2:
//   engine: now/var/tag/enqueueTag/file/isFileExists/isDown/isDownEdge/
//           isUpEdge/getMousePoint/getScriptStatus/overrideKey/
//           setEventHandler/debug
//   tags:   lyc lyprop lydel flip trans chgmsg /chgmsg font print rp rt var
//           caption exit save mouse dialog exec video splay seplay sstop
//           sestop sfade sefade setonsoundfinish delonsoundfinish
//
// Rendering works on a 1280x960 canvas (half of the game's 2560x1920 stage);
// all stage coordinates are scaled by kScale.

#include "LuaHost.hpp"

#include <SDL.h>
#include <SDL_image.h>
#include <SDL_mixer.h>
#include <SDL_ttf.h>

#ifdef __SWITCH__
#include <switch.h>
#endif

extern "C" {
// Explicit path: the executable also links the bundled Lua 5.4 (artc_lua),
// whose headers live under third_party/lua and would otherwise shadow these.
#include "lua51/src/lua.h"
#include "lua51/src/lauxlib.h"
#include "lua51/src/lualib.h"
}

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <tuple>
#include <vector>

#ifdef _WIN32
#include <direct.h>
#include <io.h>
#else
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace artc {
namespace {

// ---------------------------------------------------------------------------
// small utilities
// ---------------------------------------------------------------------------

constexpr float kScale = 0.5f;          // stage -> canvas
constexpr int kCanvasW = 1280;
constexpr int kCanvasH = 960;

std::string g_log_path;
FILE* g_log = nullptr;

double pf_ms() {
    static double freq = (double)SDL_GetPerformanceFrequency();
    return (double)SDL_GetPerformanceCounter() * 1000.0 / freq;
}

// LUAHOST_TAGLOG=<n> enables verbose tag tracing for debugging on desktop.
bool trace_on() {
    static int v = -1;
    if (v < 0) v = std::getenv("LUAHOST_TAGLOG") ? 1 : 0;
    return v != 0;
}

void llog(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (g_log) {
        std::fprintf(g_log, "%s\n", buf);
        std::fflush(g_log);
    }
    std::fprintf(stderr, "[luahost] %s\n", buf);
}

std::string join_path(const std::string& a, const std::string& b) {
    if (a.empty()) return b;
    if (b.empty()) return a;
    if (b[0] == '/' || b.find(':') != std::string::npos) return b;
    if (a.back() == '/' || a.back() == '\\') return a + b;
    return a + "/" + b;
}

bool file_exists(const std::string& p) {
    FILE* f = std::fopen(p.c_str(), "rb");
    if (!f) return false;
    std::fclose(f);
    return true;
}

bool read_file(const std::string& p, std::string& out) {
    FILE* f = std::fopen(p.c_str(), "rb");
    if (!f) return false;
    std::fseek(f, 0, SEEK_END);
    long sz = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    if (sz < 0) { std::fclose(f); return false; }
    out.resize((size_t)sz);
    size_t got = sz > 0 ? std::fread(&out[0], 1, (size_t)sz, f) : 0;
    std::fclose(f);
    out.resize(got);
    return true;
}

void ensure_dir(const std::string& p) {
#ifdef _WIN32
    _mkdir(p.c_str());
#else
    ::mkdir(p.c_str(), 0777);
#endif
}

void change_dir(const std::string& p) {
#ifdef _WIN32
    _chdir(p.c_str());
#else
    ::chdir(p.c_str());
#endif
}

bool is_all_digits(const std::string& s) {
    if (s.empty()) return false;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
    }
    return true;
}

// Artemis layer id order: all-digit ids compare numerically, anything else
// compares as a plain string.
struct LayerIdLess {
    bool operator()(const std::string& a, const std::string& b) const {
        const bool na = is_all_digits(a), nb = is_all_digits(b);
        if (na && nb) {
            if (a.size() != b.size()) return a.size() < b.size();
            return a < b;
        }
        return a < b;
    }
};

void append_utf8(std::string& out, uint32_t cp) {
    if (cp < 0x80) {
        out.push_back((char)cp);
    } else if (cp < 0x800) {
        out.push_back((char)(0xC0 | (cp >> 6)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back((char)(0xE0 | (cp >> 12)));
        out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    } else {
        out.push_back((char)(0xF0 | (cp >> 18)));
        out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    }
}

// decode UTF-8 into code points (invalid bytes are skipped)
std::vector<uint32_t> utf8_decode(const std::string& s) {
    std::vector<uint32_t> out;
    size_t i = 0, n = s.size();
    while (i < n) {
        unsigned char c = (unsigned char)s[i];
        uint32_t cp = 0;
        int len = 0;
        if (c < 0x80) { cp = c; len = 1; }
        else if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; len = 2; }
        else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; len = 3; }
        else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; len = 4; }
        else { ++i; out.push_back(0xFFFD); continue; }
        if (i + len > n) { out.push_back(0xFFFD); break; }
        for (int k = 1; k < len; ++k) cp = (cp << 6) | ((unsigned char)s[i + k] & 0x3F);
        i += len;
        out.push_back(cp);
    }
    return out;
}

uint32_t parse_color(const std::string& s, uint32_t def_opaque_rgb) {
    // RRGGBB or AARRGGBB (hex)
    if (s.empty()) return def_opaque_rgb;
    uint32_t v = 0;
    for (char c : s) {
        if (c == '#') continue;
        v <<= 4;
        if (c >= '0' && c <= '9') v |= (uint32_t)(c - '0');
        else if (c >= 'a' && c <= 'f') v |= (uint32_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v |= (uint32_t)(c - 'A' + 10);
    }
    if (s.size() <= 6) v |= 0xFF000000u;
    return v;
}

// ---------------------------------------------------------------------------
// data structures
// ---------------------------------------------------------------------------

struct Image {
    SDL_Texture* tex = nullptr;
    int w = 0;  // canvas pixels
    int h = 0;
    ~Image() { if (tex) SDL_DestroyTexture(tex); }
};

struct GlyphTex {
    SDL_Texture* tex = nullptr;
    int w = 0;
    int h = 0;
};

struct Glyph {
    float x = 0, y = 0;   // stage units (font top line origin)
    int size = 24;        // stage px
    uint32_t color = 0xFFFFFF;
    int shadow = 0;
    uint32_t cp = 0;
};

struct MsgState {
    std::string face = "font/rl_moji.otf";
    float f_left = 0, f_top = 0;
    float f_width = 0;            // 0 = no wrapping
    float f_height = 0;
    int f_size = 24;
    uint32_t f_color = 0xFFFFFF;
    int f_shadow = 0;
    int f_outline = 0;
    float f_kerning = 0;
    float f_spacebottom = 0;
    float f_spacetop = 0;
    float pen_x = 0, pen_y = 0;
    std::vector<Glyph> glyphs;
};

enum class LayerKind { Color, Image, Msg };

struct Layer {
    std::string id;
    LayerKind kind = LayerKind::Color;
    std::shared_ptr<Image> img;
    int width = 0, height = 0;     // stage units for colour layers
    uint32_t color = 0x00000000;   // AARRGGBB for colour layers
    bool is_msg = false;
    bool layered = false;          // message layer participates in layer order
    MsgState msg;
    // properties
    float left = 0, top = 0;
    float anchorx = 0, anchory = 0;
    float xscale = 100, yscale = 100;
    float alpha = 255;
    float rotate = 0;
    bool visible = true;
    bool reversex = false, reversey = false;
    bool has_clip = false;
    float clip_x = 0, clip_y = 0, clip_w = 0, clip_h = 0;
    std::string layermode = "normal";
    float colormultiply[3] = {255, 255, 255};
    bool grayscale = false;
    bool negative = false;
    double z_order = 0;

    void reset_props() {
        left = top = 0; anchorx = anchory = 0; xscale = yscale = 100;
        alpha = 255; rotate = 0; visible = true; reversex = reversey = false;
        has_clip = false; layermode = "normal";
        colormultiply[0] = colormultiply[1] = colormultiply[2] = 255;
        grayscale = negative = false;
    }
};

struct Track {
    std::string id;
    bool is_music = false;
    int channel = -1;
    Mix_Chunk* chunk = nullptr;      // owned PCM for non-music tracks
    unsigned chan_epoch = 0;         // channel-busy token for finish events
    bool playing = false;
    bool loop = false;
    double gain = 1.0;
    double gain_from = 1.0, gain_to = 1.0;
    Uint32 gain_start = 0, gain_ms = 0;
    bool stopping = false;
    Uint32 stop_at = 0;
    std::string callback;
    std::string cb_sound_id;
    std::string cb_generation;
    Uint32 started_at = 0;
    bool ab_loop = false;
    std::string loop_file;
};

struct FinishedNote {
    std::string id;
};

// ---------------------------------------------------------------------------
// Host
// ---------------------------------------------------------------------------

struct Host {
    std::string root;
    SDL_Window* window = nullptr;
    SDL_Renderer* renderer = nullptr;
    SDL_Texture* canvas = nullptr;
    SDL_Texture* white = nullptr;       // 1x1 white texture for colour layers
    SDL_Texture* trans_snap = nullptr;  // transition snapshot
    Uint32 start_ms = 0;

    int stage_w = 2560, stage_h = 1920;
    lua_State* L = nullptr;
    bool running = true;
    bool wrote_title = false;

    // layers
    std::map<std::string, Layer, LayerIdLess> layers;
    std::vector<std::string> msg_stack;
    std::string cur_msg = "rl.mw.auto";

    // vars
    std::map<std::string, std::string> vars;

    // images / fonts / glyphs
    std::map<std::string, std::weak_ptr<Image>> image_cache;
    std::map<int, TTF_Font*> fonts;  // raster size -> font
    std::map<std::tuple<int, uint32_t, uint32_t>, GlyphTex> glyphs;  // (raster size, color, cp)
    std::map<int, int> ink_top;      // raster size -> ink offset of reference glyph
    std::map<int, int> line_skip;    // raster size -> line skip (raster px)

    // script
    std::string on_enter_frame;

    // input
    bool key_down[256] = {false};
    bool key_prev[256] = {false};
    bool key_edge_down[256] = {false};
    bool key_edge_up[256] = {false};
    std::map<int, int> override_key;   // vk -> status bits (this frame)
    float mouse_x = 0, mouse_y = 0;    // stage units
    SDL_GameController* pad = nullptr;
    bool pad_click_prev = false;

    // transition
    bool trans_active = false;
    Uint32 trans_start = 0;
    Uint32 trans_ms = 0;

    // video
    bool video_playing = false;
    Uint32 video_start = 0;
    Uint32 video_ms = 0;
    bool video_skippable = false;
    double video_started_clock = 0;

    // audio
    std::map<std::string, Track> tracks;   // key: "rl_bgm" or se id
    std::vector<FinishedNote> finished_notes;
    bool audio_ok = false;
    Track bgm;
    bool music_finished_pending = false;
    struct ChanEvent { int ch; unsigned epoch; };
    std::vector<ChanEvent> channel_finished_pending;
    unsigned chan_epoch[32] = {0};

    // Lua entry functions
    bool have_frame_fn = false;

    // stats
    int frame = 0;
    Uint32 last_frame_ms = 0;

    // exe parameters exposed through var system="get_exe_parameter"
    std::map<std::string, std::string> exe_args;

    // render skipping: only redraw when a tag changed something visual
    bool dirty = true;

    // profiling (accumulated over a log window)
    double pf_ev = 0, pf_audio = 0, pf_lua = 0, pf_render = 0, pf_wait = 0;
    int pf_frames = 0;
    std::map<std::string, double> fn_time;
    long long cnt_file = 0, cnt_exists = 0, cnt_var = 0;

    // debug screenshots
    std::string shot_dir;
    int shot_every = 0;
    int shot_max = 0;
    int shot_count = 0;
};

Host* g = nullptr;
std::map<std::string, std::string> g_exe_args_pending;

void save_canvas_shot(int frame) {
    if (g->shot_dir.empty()) return;
    llog("shot frame=%d layers:", frame);
    for (auto& kv : g->layers) {
        const Layer& Lr = kv.second;
        llog("  layer %s kind=%d vis=%d alpha=%.0f left=%.0f top=%.0f xs=%.0f ys=%.0f rot=%.0f clip=%d(%.0f,%.0f,%.0f,%.0f) img=%dx%d color=%08X",
             Lr.id.c_str(), (int)Lr.kind, (int)Lr.visible, Lr.alpha, Lr.left, Lr.top, Lr.xscale, Lr.yscale,
             Lr.rotate, (int)Lr.has_clip, Lr.clip_x, Lr.clip_y, Lr.clip_w, Lr.clip_h,
             Lr.img ? Lr.img->w : 0, Lr.img ? Lr.img->h : 0, Lr.color);
    }
    const int w = kCanvasW, h = kCanvasH;
    std::vector<Uint32> pixels((size_t)w * h);
    SDL_SetRenderTarget(g->renderer, g->canvas);
    SDL_RenderReadPixels(g->renderer, nullptr, SDL_PIXELFORMAT_ARGB8888, pixels.data(), w * 4);
    SDL_SetRenderTarget(g->renderer, nullptr);
    SDL_Surface* surf = SDL_CreateRGBSurfaceWithFormatFrom(pixels.data(), w, h, 32, w * 4,
                                                           SDL_PIXELFORMAT_ARGB8888);
    if (!surf) return;
    char name[64];
    std::snprintf(name, sizeof(name), "shot_%05d.bmp", frame);
    std::string path = join_path(g->shot_dir, name);
    SDL_SaveBMP(surf, path.c_str());
    SDL_FreeSurface(surf);
    g->shot_count++;
}

// ---------------------------------------------------------------------------
// Image loading
// ---------------------------------------------------------------------------

std::shared_ptr<Image> get_image(const std::string& rel) {
    auto it = g->image_cache.find(rel);
    if (it != g->image_cache.end()) {
        if (auto sp = it->second.lock()) return sp;
    }
    std::string path = join_path(g->root, rel);
    SDL_Surface* s = IMG_Load(path.c_str());
    if (!s) {
        llog("IMG_Load failed: %s (%s)", path.c_str(), IMG_GetError());
        return nullptr;
    }
    int tw = std::max(1, (int)std::lround(s->w * kScale));
    int th = std::max(1, (int)std::lround(s->h * kScale));
    SDL_Surface* conv = SDL_CreateRGBSurfaceWithFormat(0, tw, th, 32, SDL_PIXELFORMAT_ABGR8888);
    if (conv) {
        SDL_SetSurfaceBlendMode(s, SDL_BLENDMODE_NONE);
        SDL_SetSurfaceBlendMode(conv, SDL_BLENDMODE_NONE);
        SDL_BlitScaled(s, nullptr, conv, nullptr);
        SDL_FreeSurface(s);
        s = conv;
    }
    auto img = std::make_shared<Image>();
    img->w = s->w;
    img->h = s->h;
    img->tex = SDL_CreateTextureFromSurface(g->renderer, s);
    SDL_FreeSurface(s);
    if (!img->tex) {
        llog("SDL_CreateTextureFromSurface failed: %s (%s)", rel.c_str(), SDL_GetError());
        return nullptr;
    }
    SDL_SetTextureBlendMode(img->tex, SDL_BLENDMODE_BLEND);
    g->image_cache[rel] = img;
    return img;
}

// ---------------------------------------------------------------------------
// Fonts / glyphs
// ---------------------------------------------------------------------------

TTF_Font* font_for(int raster) {
    raster = std::max(1, raster);
    auto it = g->fonts.find(raster);
    if (it != g->fonts.end()) return it->second;
    std::string face = "font/rl_moji.otf";
    // the message layer may override face; fonts are keyed by size only in
    // this runtime (single game font), so use the default face.
    std::string path = join_path(g->root, face);
    TTF_Font* f = TTF_OpenFont(path.c_str(), raster);
    if (!f) {
        llog("TTF_OpenFont failed: %s size %d (%s)", path.c_str(), raster, TTF_GetError());
        return nullptr;
    }
    g->fonts[raster] = f;
    return f;
}

int ink_top_for(int raster) {
    auto it = g->ink_top.find(raster);
    if (it != g->ink_top.end()) return it->second;
    int off = raster / 4;
    TTF_Font* f = font_for(raster);
    if (f) {
        SDL_Color white{255, 255, 255, 255};
        SDL_Surface* s = TTF_RenderUTF8_Blended(f, "\xE5\x9B\xBD", white);  // U+56FD
        if (s) {
            SDL_Surface* c = SDL_ConvertSurfaceFormat(s, SDL_PIXELFORMAT_ABGR8888, 0);
            SDL_FreeSurface(s);
            if (c) {
                SDL_LockSurface(c);
                int found = -1;
                for (int y = 0; y < c->h && found < 0; ++y) {
                    const Uint8* row = (const Uint8*)c->pixels + y * c->pitch;
                    for (int x = 0; x < c->w; ++x) {
                        if (row[x * 4 + 3] > 16) { found = y; break; }
                    }
                }
                SDL_UnlockSurface(c);
                SDL_FreeSurface(c);
                if (found >= 0) off = found;
            }
        }
    }
    g->ink_top[raster] = off;
    return off;
}

int line_skip_for(int raster) {
    auto it = g->line_skip.find(raster);
    if (it != g->line_skip.end()) return it->second;
    int ls = (int)std::lround(raster * 1.320);
    TTF_Font* f = font_for(raster);
    if (f) {
        int v = TTF_FontLineSkip(f);
        if (v > 0) ls = v;
    }
    g->line_skip[raster] = ls;
    return ls;
}

GlyphTex* get_glyph(uint32_t cp, int stage_size, uint32_t color) {
    int raster = std::max(1, (int)std::lround(stage_size * kScale));
    auto key = std::make_tuple(raster, color, cp);
    auto it = g->glyphs.find(key);
    if (it != g->glyphs.end()) return it->second.tex ? &it->second : nullptr;

    TTF_Font* f = font_for(raster);
    if (!f) return nullptr;
    std::string u8;
    append_utf8(u8, cp);
    SDL_Color col{(Uint8)((color >> 16) & 0xFF), (Uint8)((color >> 8) & 0xFF), (Uint8)(color & 0xFF), 255};
    SDL_Surface* s = TTF_RenderUTF8_Blended(f, u8.c_str(), col);
    if (!s) return nullptr;
    SDL_Surface* c = SDL_ConvertSurfaceFormat(s, SDL_PIXELFORMAT_ABGR8888, 0);
    SDL_FreeSurface(s);
    if (!c) return nullptr;
    GlyphTex gt;
    gt.w = c->w;
    gt.h = c->h;
    gt.tex = SDL_CreateTextureFromSurface(g->renderer, c);
    SDL_FreeSurface(c);
    if (gt.tex) {
        SDL_SetTextureBlendMode(gt.tex, SDL_BLENDMODE_BLEND);
    }
    auto res = g->glyphs.emplace(key, gt);
    return res.first->second.tex ? &res.first->second : nullptr;
}

// advance width of one code point in stage units
float glyph_advance(uint32_t cp, int stage_size) {
    int raster = std::max(1, (int)std::lround(stage_size * kScale));
    TTF_Font* f = font_for(raster);
    if (!f) return (float)stage_size;
    std::string u8;
    append_utf8(u8, cp);
    int w = 0, h = 0;
    if (TTF_SizeUTF8(f, u8.c_str(), &w, &h) != 0) return (float)stage_size;
    if (w <= 0) w = raster;
    return (float)w / kScale;
}

// advance width from the glyph texture (cached path)
float glyph_advance_cached(uint32_t cp, int stage_size, uint32_t color) {
    GlyphTex* gt = get_glyph(cp, stage_size, color);
    if (gt && gt->w > 0) return (float)gt->w / kScale;
    return glyph_advance(cp, stage_size);
}

// ---------------------------------------------------------------------------
// Lua helpers
// ---------------------------------------------------------------------------

struct TagArgs {
    lua_State* L;
    int idx;
    bool has(const char* k) {
        lua_pushstring(L, k);
        lua_rawget(L, idx);
        bool h = !lua_isnil(L, -1);
        lua_pop(L, 1);
        return h;
    }
    std::string str(const char* k, const char* def = "") {
        lua_pushstring(L, k);
        lua_rawget(L, idx);
        std::string out = def;
        if (lua_isstring(L, -1) || lua_isnumber(L, -1)) {
            size_t n = 0;
            const char* s = lua_tolstring(L, -1, &n);
            if (s && n) out.assign(s, n);
        }
        lua_pop(L, 1);
        return out;
    }
    double num(const char* k, double def = 0.0) {
        lua_pushstring(L, k);
        lua_rawget(L, idx);
        double out = def;
        if (lua_isnumber(L, -1)) out = lua_tonumber(L, -1);
        else if (lua_isstring(L, -1)) out = std::atof(lua_tostring(L, -1));
        lua_pop(L, 1);
        return out;
    }
};

// ---------------------------------------------------------------------------
// layer helpers
// ---------------------------------------------------------------------------

Layer* find_layer(const std::string& id) {
    auto it = g->layers.find(id);
    if (it == g->layers.end()) return nullptr;
    return &it->second;
}

Layer& ensure_layer(const std::string& id) {
    auto it = g->layers.find(id);
    if (it != g->layers.end()) return it->second;
    Layer L;
    L.id = id;
    auto res = g->layers.emplace(id, std::move(L));
    return res.first->second;
}

void delete_layer(const std::string& id) {
    g->layers.erase(id);
}

// ---------------------------------------------------------------------------
// text layout
// ---------------------------------------------------------------------------

float message_line_advance(const MsgState& m) {
    int raster = std::max(1, (int)std::lround(m.f_size * kScale));
    return (float)line_skip_for(raster) / kScale + m.f_spacebottom;
}

void message_newline(MsgState& m) {
    m.pen_y += message_line_advance(m);
    m.pen_x = m.f_left;
}

void message_print(MsgState& m, const std::string& text) {
    std::vector<uint32_t> cps = utf8_decode(text);
    for (uint32_t cp : cps) {
        if (cp == '\n') { message_newline(m); continue; }
        if (cp == '\r') continue;
        float adv = glyph_advance_cached(cp, m.f_size, m.f_color) + m.f_kerning;
        if (m.f_width > 0 && m.pen_x > m.f_left + 0.01f && m.pen_x + adv > m.f_left + m.f_width + 0.5f) {
            message_newline(m);
        }
        Glyph gl;
        gl.x = m.pen_x;
        gl.y = m.pen_y;
        gl.size = m.f_size;
        gl.color = m.f_color;
        gl.shadow = m.f_shadow;
        gl.cp = cp;
        m.glyphs.push_back(gl);
        m.pen_x += adv;
    }
}

// ---------------------------------------------------------------------------
// rendering
// ---------------------------------------------------------------------------

void draw_message_layer(Layer& L) {
    SDL_Renderer* R = g->renderer;
    MsgState& m = L.msg;
    if (m.glyphs.empty()) return;
    const int layer_alpha = std::max(0, std::min(255, (int)std::lround(L.alpha)));
    for (const Glyph& gl : m.glyphs) {
        GlyphTex* gt = get_glyph(gl.cp, gl.size, gl.color);
        if (!gt) continue;
        int raster = std::max(1, (int)std::lround(gl.size * kScale));
        int yoff = (int)std::lround(0.5 * gl.size * kScale) - ink_top_for(raster);
        float dx = (L.left + gl.x) * kScale;
        float dy = (L.top + gl.y) * kScale + yoff;
        SDL_Rect dst{(int)std::lround(dx), (int)std::lround(dy), gt->w, gt->h};
        if (gl.shadow > 0) {
            int sh = std::max(1, (int)std::lround(gl.shadow * kScale));
            SDL_Rect sd{dst.x + sh, dst.y + sh, dst.w, dst.h};
            SDL_SetTextureColorMod(gt->tex, 0, 0, 0);
            SDL_SetTextureAlphaMod(gt->tex, (Uint8)layer_alpha);
            SDL_RenderCopy(R, gt->tex, nullptr, &sd);
            SDL_SetTextureColorMod(gt->tex, 255, 255, 255);
        }
        SDL_SetTextureAlphaMod(gt->tex, (Uint8)layer_alpha);
        SDL_RenderCopy(R, gt->tex, nullptr, &dst);
    }
}

void draw_layer(Layer& L) {
    if (!L.visible) return;
    SDL_Renderer* R = g->renderer;
    if (L.kind == LayerKind::Msg) {
        draw_message_layer(L);
        return;
    }
    const int alpha = std::max(0, std::min(255, (int)std::lround(L.alpha)));
    if (alpha <= 0) return;
    SDL_Texture* tex = nullptr;
    int tw = 0, th = 0;
    Uint8 r = 255, gg = 255, b = 255;
    if (L.kind == LayerKind::Image) {
        if (!L.img) return;
        tex = L.img->tex;
        tw = L.img->w;
        th = L.img->h;
    } else {
        if (!g->white || L.width <= 0 || L.height <= 0) return;
        tex = g->white;
        tw = (int)std::lround(L.width * kScale);
        th = (int)std::lround(L.height * kScale);
        if (tw <= 0 || th <= 0) return;
        r = (Uint8)((L.color >> 16) & 0xFF);
        gg = (Uint8)((L.color >> 8) & 0xFF);
        b = (Uint8)(L.color & 0xFF);
        int ca = (int)((L.color >> 24) & 0xFF);
        if ((L.color >> 24) == 0 && (L.color & 0xFF000000u) == 0) ca = 255;
        (void)ca;
    }
    double sx = L.xscale / 100.0, sy = L.yscale / 100.0;
    if (sx == 0 || sy == 0) return;
    SDL_Rect src{0, 0, tw, th};
    double dx = L.left * kScale;
    double dy = L.top * kScale;
    double dw = tw * sx;
    double dh = th * sy;
    double cx = L.anchorx * kScale * sx;
    double cy = L.anchory * kScale * sy;
    if (L.has_clip) {
        int cx0 = (int)std::lround(L.clip_x * kScale);
        int cy0 = (int)std::lround(L.clip_y * kScale);
        int cw = (int)std::lround(L.clip_w * kScale);
        int ch = (int)std::lround(L.clip_h * kScale);
        // intersect with the texture
        int x0 = std::max(0, cx0), y0 = std::max(0, cy0);
        int x1 = std::min(tw, cx0 + cw), y1 = std::min(th, cy0 + ch);
        if (x1 <= x0 || y1 <= y0) return;
        src.x = x0; src.y = y0; src.w = x1 - x0; src.h = y1 - y0;
        // The clip sub-rect is shown AT the layer position (left/top): it is a
        // window onto the source image, not an offset inside the image frame.
        // (Button sprite sheets rely on this: e.g. hover variant rows are
        // selected with clip y=173 while top stays on the button's own row.)
        dw = (x1 - x0) * sx;
        dh = (y1 - y0) * sy;
    }
    SDL_Rect dst{(int)std::lround(dx), (int)std::lround(dy), (int)std::lround(dw), (int)std::lround(dh)};
    SDL_SetTextureColorMod(tex, r, gg, b);
    SDL_SetTextureAlphaMod(tex, (Uint8)alpha);
    SDL_BlendMode mode = SDL_BLENDMODE_BLEND;
    if (L.layermode == "add") mode = SDL_BLENDMODE_ADD;
    else if (L.layermode == "multiply") mode = SDL_BLENDMODE_MOD;
    SDL_SetTextureBlendMode(tex, mode);
    SDL_RendererFlip flip = SDL_FLIP_NONE;
    if (L.reversex) flip = (SDL_RendererFlip)(flip | SDL_FLIP_HORIZONTAL);
    if (L.reversey) flip = (SDL_RendererFlip)(flip | SDL_FLIP_VERTICAL);
    SDL_Point center{(int)std::lround(cx), (int)std::lround(cy)};
    if (L.rotate != 0 || flip != SDL_FLIP_NONE || L.has_clip) {
        SDL_RenderCopyEx(R, tex, &src, &dst, L.rotate, &center, flip);
    } else {
        SDL_RenderCopy(R, tex, &src, &dst);
    }
    SDL_SetTextureColorMod(tex, 255, 255, 255);
    SDL_SetTextureAlphaMod(tex, 255);
    SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);
}

void render_scene() {
    SDL_Renderer* R = g->renderer;
    SDL_SetRenderTarget(R, g->canvas);
    SDL_SetRenderDrawColor(R, 0, 0, 0, 255);
    SDL_RenderClear(R);
    if (g->video_playing) {
        // fullscreen video: no layer tree drawn
    } else {
        // non-layered message layers are drawn above every image layer
        for (auto& kv : g->layers) {
            Layer& L = kv.second;
            if (L.kind == LayerKind::Msg && !L.layered) draw_layer(L);
        }
        for (auto& kv : g->layers) {
            Layer& L = kv.second;
            if (L.kind == LayerKind::Msg && !L.layered) continue;
            draw_layer(L);
        }
    }
    if (!g->shot_dir.empty() && g->shot_every > 0 && g->frame % g->shot_every == 0 &&
        (g->shot_max == 0 || g->shot_count < g->shot_max)) {
        save_canvas_shot(g->frame);
    }
    SDL_SetRenderTarget(R, nullptr);
    SDL_SetRenderDrawColor(R, 0, 0, 0, 255);
    SDL_RenderClear(R);
    if (g->trans_active && g->trans_snap) {
        Uint32 now = SDL_GetTicks();
        float t = g->trans_ms > 0 ? (float)(now - g->trans_start) / (float)g->trans_ms : 1.0f;
        if (t >= 1.0f) {
            g->trans_active = false;
        } else {
            SDL_SetTextureAlphaMod(g->trans_snap, 255);
            SDL_RenderCopy(R, g->trans_snap, nullptr, nullptr);
            SDL_SetTextureAlphaMod(g->canvas, (Uint8)std::max(0, std::min(255, (int)std::lround(t * 255.0f))));
            SDL_RenderCopy(R, g->canvas, nullptr, nullptr);
            SDL_SetTextureAlphaMod(g->canvas, 255);
            SDL_RenderPresent(R);
            return;
        }
    }
    SDL_RenderCopy(R, g->canvas, nullptr, nullptr);
    SDL_RenderPresent(R);
}

// ---------------------------------------------------------------------------
// audio
// ---------------------------------------------------------------------------

void music_finished_cb() {
    if (g) g->music_finished_pending = true;
}

void channel_finished_cb(int channel) {
    if (!g) return;
    if (channel < 0 || channel >= 32) return;
    g->channel_finished_pending.push_back({channel, g->chan_epoch[channel]});
}

std::string base_name_of(const std::string& p) {
    size_t pos = p.find_last_of("/\\");
    return pos == std::string::npos ? p : p.substr(pos + 1);
}

std::string audio_path(const std::string& rel) {
    return join_path(g->root, rel);
}

void set_music_volume(const Track& t) {
    if (!g->audio_ok) return;
    int v = (int)std::lround(std::max(0.0, std::min(1.0, t.gain)) * MIX_MAX_VOLUME);
    Mix_VolumeMusic(v);
}

void set_channel_volume(const Track& t) {
    if (!g->audio_ok || t.channel < 0) return;
    int v = (int)std::lround(std::max(0.0, std::min(1.0, t.gain)) * MIX_MAX_VOLUME);
    Mix_Volume(t.channel, v);
}

void stop_bgm_now() {
    if (!g->audio_ok) return;
    Mix_HaltMusic();
    if (Mix_PlayingMusic()) Mix_HaltMusic();
}

void audio_update() {
    if (!g->audio_ok) return;
    const Uint32 now = SDL_GetTicks();

    // handle finished channels (ignore events that belong to a channel which
    // has already been re-assigned to a newer sound: Mix_HaltChannel fires the
    // callback synchronously and Mix_PlayChannel may immediately reuse the same
    // channel index, which would otherwise mark the new voice as finished and
    // leave the old one playing -> overlapping voices)
    for (const auto& ev : g->channel_finished_pending) {
        if (ev.ch < 0 || ev.ch >= 32) continue;
        if (ev.epoch != g->chan_epoch[ev.ch]) continue;
        for (auto& kv : g->tracks) {
            Track& t = kv.second;
            if (!t.is_music && t.channel == ev.ch && t.playing) {
                t.playing = false;
                t.channel = -1;
                if (t.chunk) { Mix_FreeChunk(t.chunk); t.chunk = nullptr; }
                if (!t.callback.empty()) {
                    g->finished_notes.push_back({t.id});
                }
                break;
            }
        }
    }
    g->channel_finished_pending.clear();

    // music finished
    if (g->music_finished_pending) {
        g->music_finished_pending = false;
        Track& b = g->bgm;
        if (b.playing) {
            if (b.ab_loop && !b.loop_file.empty()) {
                Mix_Music* mus = Mix_LoadMUS(audio_path(b.loop_file).c_str());
                if (mus) {
                    Mix_PlayMusic(mus, -1);
                    b.ab_loop = false;
                    set_music_volume(b);
                } else {
                    llog("cannot load BGM loop: %s", b.loop_file.c_str());
                    b.playing = false;
                }
            } else if (b.stopping) {
                b.playing = false;
                b.stopping = false;
            } else if (!b.loop) {
                b.playing = false;
                if (!b.callback.empty()) g->finished_notes.push_back({b.id});
            }
        }
    }

    auto ramp = [now](Track& t) {
        if (t.gain_ms == 0) { t.gain = t.gain_to; return; }
        double k = (double)(now - t.gain_start) / (double)t.gain_ms;
        if (k >= 1.0) { t.gain = t.gain_to; t.gain_ms = 0; return; }
        if (k < 0) k = 0;
        t.gain = t.gain_from + (t.gain_to - t.gain_from) * k;
    };
    ramp(g->bgm);
    set_music_volume(g->bgm);
    for (auto& kv : g->tracks) {
        Track& t = kv.second;
        if (t.is_music) continue;
        ramp(t);
        set_channel_volume(t);
    }
    if (g->bgm.stopping && now >= g->bgm.stop_at) {
        g->bgm.stopping = false;
        g->bgm.playing = false;
        Mix_HaltMusic();
    }
    for (auto& kv : g->tracks) {
        Track& t = kv.second;
        if (t.is_music) continue;
        if (t.stopping && now >= t.stop_at) {
            t.stopping = false;
            t.playing = false;
            if (t.channel >= 0) Mix_HaltChannel(t.channel);
            if (t.chunk) { Mix_FreeChunk(t.chunk); t.chunk = nullptr; }
            t.channel = -1;
        }
    }
}

void invoke_lua_callback(const Track& t) {
    if (t.callback.empty()) return;
    lua_State* L = g->L;
    if (!L) return;
    int top = lua_gettop(L);
    lua_getglobal(L, t.callback.c_str());
    if (!lua_isfunction(L, -1)) {
        lua_settop(L, top);
        return;
    }
    lua_getglobal(L, "engine");
    lua_newtable(L);
    lua_pushstring(L, t.cb_sound_id.c_str());
    lua_setfield(L, -2, "rl_sound_id");
    lua_pushstring(L, t.cb_generation.c_str());
    lua_setfield(L, -2, "rl_generation");
    if (lua_pcall(L, 2, 0, 0) != 0) {
        llog("sound callback error: %s", lua_tostring(L, -1));
    }
    lua_settop(L, top);
}

// ---------------------------------------------------------------------------
// var helpers
// ---------------------------------------------------------------------------

void var_set(const std::string& k, const std::string& v) { g->vars[k] = v; }

void var_delete(const std::string& k) {
    if (k.empty()) { g->vars.clear(); return; }
    g->vars.erase(k);
    std::string prefix = k + ".";
    for (auto it = g->vars.begin(); it != g->vars.end();) {
        if (it->first.compare(0, prefix.size(), prefix) == 0) it = g->vars.erase(it);
        else ++it;
    }
}

std::string track_playing_value(const std::string& id, int* playing, int* gain) {
    if (id == "rl_bgm" || id == "bgm" || id.empty()) {
        const Track& b = g->bgm;
        *playing = b.playing ? (b.loop ? 2 : 1) : 0;
        *gain = (int)std::lround(b.gain * 1000.0);
        return "";
    }
    auto it = g->tracks.find(id);
    if (it == g->tracks.end()) { *playing = 0; *gain = 0; return ""; }
    const Track& t = it->second;
    *playing = t.playing ? (t.loop ? 2 : 1) : 0;
    *gain = (int)std::lround(t.gain * 1000.0);
    return "";
}

// ---------------------------------------------------------------------------
// video duration (MP4 mvhd parser)
// ---------------------------------------------------------------------------

Uint32 mp4_duration_ms(const std::string& path) {
    std::string data;
    if (!read_file(path, data)) return 3000;
    size_t n = std::min<size_t>(data.size(), 2 * 1024 * 1024);
    for (size_t i = 4; i + 24 < n; ++i) {
        if (data.compare(i, 4, "mvhd") == 0) {
            size_t p = i + 4;
            unsigned char version = (unsigned char)data[p];
            size_t q = p + 4;
            if (version == 1) {
                if (q + 20 > data.size()) break;
                Uint32 timescale = ((unsigned char)data[q + 16] << 24) | ((unsigned char)data[q + 17] << 16) |
                                   ((unsigned char)data[q + 18] << 8) | ((unsigned char)data[q + 19]);
                Uint64 duration = 0;
                for (int k = 0; k < 8; ++k) duration = (duration << 8) | (unsigned char)data[q + 8 + k];
                if (timescale > 0) return (Uint32)(duration * 1000 / timescale);
            } else {
                if (q + 12 > data.size()) break;
                Uint32 timescale = ((unsigned char)data[q + 8] << 24) | ((unsigned char)data[q + 9] << 16) |
                                   ((unsigned char)data[q + 10] << 8) | ((unsigned char)data[q + 11]);
                Uint32 duration = ((unsigned char)data[q + 12] << 24) | ((unsigned char)data[q + 13] << 16) |
                                  ((unsigned char)data[q + 14] << 8) | ((unsigned char)data[q + 15]);
                if (timescale > 0) return (Uint32)((Uint64)duration * 1000 / timescale);
            }
            break;
        }
    }
    return 30000;
}

// ---------------------------------------------------------------------------
// tag processing
// ---------------------------------------------------------------------------

void tag_lyc(lua_State* L, int idx, TagArgs& A) {
    std::string id = A.str("id");
    if (id.empty()) {
        // positional: {"lyc", id, ...}
        lua_rawgeti(L, idx, 2);
        if (lua_isstring(L, -1) || lua_isnumber(L, -1)) id = lua_tostring(L, -1);
        lua_pop(L, 1);
    }
    if (id.empty()) return;
    std::string file = A.str("file");
    {
        static int lyc_logs = 0;
        if (trace_on() || lyc_logs < 40) {
            ++lyc_logs;
            llog("lyc id=%s file=%s w=%.0f h=%.0f color=%s", id.c_str(), file.c_str(),
                 A.num("width"), A.num("height"), A.str("color").c_str());
        }
    }
    Layer& Lr = ensure_layer(id);
    bool was_msg = Lr.is_msg;
    bool was_layered = Lr.layered;
    Lr.reset_props();
    if (!file.empty()) {
        auto img = get_image(file);
        if (!img) return;
        Lr.kind = LayerKind::Image;
        Lr.img = img;
        Lr.is_msg = false;
        Lr.layered = false;
    } else {
        Lr.kind = LayerKind::Color;
        Lr.img.reset();
        Lr.width = (int)std::lround(A.num("width", 0));
        Lr.height = (int)std::lround(A.num("height", 0));
        std::string color = A.str("color");
        Lr.color = color.empty() ? 0x00000000u : parse_color(color, 0xFFFFFFFFu);
        Lr.is_msg = false;
        Lr.layered = false;
        (void)was_msg; (void)was_layered;
    }
}

void tag_lyprop(lua_State* L, int idx, TagArgs& A) {
    std::string id = A.str("id");
    if (id.empty()) return;
    bool is_msg_ref = false;
    if (id[0] == '~') {
        is_msg_ref = true;
        id = id.substr(1);
        if (id.empty()) id = g->cur_msg;
    }
    if (id == "!") return;  // root transform: ignored
    Layer* Lp = find_layer(id);
    if (!Lp) return;
    Layer& Lr = *Lp;
    {
        static int lyprop_logs = 0;
        if (trace_on() || lyprop_logs < 30) {
            ++lyprop_logs;
            llog("lyprop id=%s left=%s top=%s xscale=%s yscale=%s alpha=%s visible=%s clip=%s",
                 id.c_str(), A.str("left").c_str(), A.str("top").c_str(), A.str("xscale").c_str(),
                 A.str("yscale").c_str(), A.str("alpha").c_str(), A.str("visible").c_str(),
                 A.str("clip").c_str());
        }
    }
    auto setf = [&](const char* k, float& dst) { if (A.has(k)) dst = (float)A.num(k, dst); };
    setf("left", Lr.left);
    setf("top", Lr.top);
    setf("alpha", Lr.alpha);
    setf("anchorx", Lr.anchorx);
    setf("anchory", Lr.anchory);
    setf("xscale", Lr.xscale);
    setf("yscale", Lr.yscale);
    setf("rotate", Lr.rotate);
    if (A.has("visible")) {
        Lr.visible = A.num("visible", 1) != 0;
    }
    if (A.has("reversex")) Lr.reversex = A.num("reversex", 0) != 0;
    if (A.has("reversey")) Lr.reversey = A.num("reversey", 0) != 0;
    if (A.has("layermode")) Lr.layermode = A.str("layermode", "normal");
    if (A.has("clip")) {
        std::string clip = A.str("clip");
        float cx = 0, cy = 0, cw = 0, ch = 0;
        char sep = 0;
        std::istringstream ss(clip);
        std::string tok;
        std::vector<float> parts;
        while (std::getline(ss, tok, ',')) parts.push_back((float)std::atof(tok.c_str()));
        (void)sep;
        if (parts.size() >= 4) {
            cx = parts[0]; cy = parts[1]; cw = parts[2]; ch = parts[3];
            Lr.has_clip = true;
            Lr.clip_x = cx; Lr.clip_y = cy; Lr.clip_w = cw; Lr.clip_h = ch;
        }
    }
    (void)is_msg_ref;
}

void tag_chgmsg(lua_State* L, int idx, TagArgs& A) {
    std::string id = A.str("id");
    if (id.empty()) id = "rl.mw.auto";
    double stack = A.num("stack", 1);
    if (stack != 0) g->msg_stack.push_back(g->cur_msg);
    g->cur_msg = id;
    Layer& Lr = ensure_layer(id);
    if (!Lr.is_msg) {
        Lr.is_msg = true;
        Lr.kind = LayerKind::Msg;
        Lr.img.reset();
        Lr.msg = MsgState{};
    }
    double layered = A.num("layered", 0);
    if (trace_on()) llog("chgmsg id=%s layered=%.0f", id.c_str(), layered);
    Lr.layered = layered != 0;
    Lr.width = Lr.height = 0;
}

void tag_chgmsg_close() {
    if (!g->msg_stack.empty()) {
        g->cur_msg = g->msg_stack.back();
        g->msg_stack.pop_back();
    }
}

void tag_font(lua_State* L, int idx, TagArgs& A) {
    Layer* Lp = find_layer(g->cur_msg);
    if (!Lp) return;
    MsgState& m = Lp->msg;
    if (A.has("face")) {
        std::string face = A.str("face");
        if (!face.empty()) m.face = face;
    }
    if (A.has("size")) m.f_size = std::max(1, (int)std::lround(A.num("size", m.f_size)));
    if (A.has("left")) { m.f_left = (float)A.num("left", m.f_left); m.pen_x = m.f_left; }
    if (A.has("top")) { m.f_top = (float)A.num("top", m.f_top); m.pen_y = m.f_top; }
    if (A.has("width")) m.f_width = (float)A.num("width", m.f_width);
    if (A.has("height")) m.f_height = (float)A.num("height", m.f_height);
    if (A.has("color")) {
        uint32_t c = parse_color(A.str("color"), 0xFFFFFFFFu);
        m.f_color = c & 0xFFFFFFu;
    }
    if (A.has("shadow")) m.f_shadow = (int)std::lround(A.num("shadow", m.f_shadow));
    if (A.has("outline")) m.f_outline = (int)std::lround(A.num("outline", m.f_outline));
    if (A.has("kerning")) m.f_kerning = (float)A.num("kerning", m.f_kerning);
    if (A.has("spacebottom")) m.f_spacebottom = (float)A.num("spacebottom", m.f_spacebottom);
    if (A.has("spacetop")) m.f_spacetop = (float)A.num("spacetop", m.f_spacetop);
    if (trace_on()) {
        llog("font layer=%s face=%s size=%d left=%.1f top=%.1f width=%.1f height=%.1f color=%06X shadow=%d",
             g->cur_msg.c_str(), m.face.c_str(), m.f_size, m.f_left, m.f_top, m.f_width, m.f_height,
             m.f_color, m.f_shadow);
    }
}

void tag_print(lua_State* L, int idx, TagArgs& A) {
    Layer* Lp = find_layer(g->cur_msg);
    if (!Lp) return;
    std::string data = A.str("data");
    {
        static int print_logs = 0;
        if (trace_on() || print_logs < 10) {
            ++print_logs;
            llog("print msg=%s len=%d data=%s", g->cur_msg.c_str(), (int)data.size(), data.substr(0, 60).c_str());
        }
    }
    if (!data.empty()) message_print(Lp->msg, data);
}

void tag_rp() {
    Layer* Lp = find_layer(g->cur_msg);
    if (!Lp) return;
    MsgState& m = Lp->msg;
    m.glyphs.clear();
    m.pen_x = m.f_left;
    m.pen_y = m.f_top;
}

void tag_rt() {
    Layer* Lp = find_layer(g->cur_msg);
    if (!Lp) return;
    message_newline(Lp->msg);
}

void snapshot_canvas_to_trans() {
    SDL_Texture* snap = g->trans_snap;
    if (!snap) {
        snap = SDL_CreateTexture(g->renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_TARGET, kCanvasW, kCanvasH);
        g->trans_snap = snap;
    }
    if (!snap) return;
    SDL_SetTextureBlendMode(snap, SDL_BLENDMODE_BLEND);
    // copy the current canvas into the snapshot
    SDL_SetRenderTarget(g->renderer, snap);
    SDL_SetRenderDrawColor(g->renderer, 0, 0, 0, 0);
    SDL_RenderClear(g->renderer);
    SDL_SetTextureBlendMode(g->canvas, SDL_BLENDMODE_NONE);
    SDL_RenderCopy(g->renderer, g->canvas, nullptr, nullptr);
    SDL_SetTextureBlendMode(g->canvas, SDL_BLENDMODE_BLEND);
    SDL_SetRenderTarget(g->renderer, nullptr);
}

void tag_trans(lua_State* L, int idx, TagArgs& A) {
    double type = A.num("type", 1);
    double time = A.num("time", 0);
    if (type != 1.0 || time <= 0) {
        g->trans_active = false;
        return;
    }
    // Make sure the canvas holds the last presented frame.
    snapshot_canvas_to_trans();
    g->trans_active = true;
    g->trans_start = SDL_GetTicks();
    g->trans_ms = (Uint32)time;
}

void tag_var(lua_State* L, int idx, TagArgs& A) {
    std::string name = A.str("name");
    std::string sys = A.str("system");
    if (name.empty() && sys.empty()) return;
    if (sys.empty()) {
        std::string data = A.str("data");
        var_set(name, data);
        return;
    }
    if (sys == "os") {
        var_set(name, "windows");
    } else if (sys == "get_exe_parameter") {
        for (const auto& kv : g->exe_args) {
            var_set("t.args." + kv.first, kv.second);
        }
    } else if (sys == "screen_width") {
        var_set(name, std::to_string(g->stage_w));
    } else if (sys == "screen_height") {
        var_set(name, std::to_string(g->stage_h));
    } else if (sys == "delete") {
        var_delete(name);
    } else if (sys == "random") {
        int lo = (int)A.num("min", 0), hi = (int)A.num("max", RAND_MAX);
        if (hi < lo) std::swap(lo, hi);
        int v = lo + (int)(std::rand() % (hi - lo + 1));
        var_set(name, std::to_string(v));
    } else if (sys == "fullscreen") {
        var_set(name, "0");
    } else if (sys == "get_sound_info") {
        std::string id = A.str("id");
        if (!id.empty()) {
            int playing = 0, gain = 0;
            track_playing_value(id, &playing, &gain);
            var_set(name + ".playing", std::to_string(playing));
            var_set(name + ".gain", std::to_string(gain));
            var_set(name + ".pan", "0");
        } else {
            int playing = 0, gain = 0;
            track_playing_value("", &playing, &gain);
            var_set(name + ".playing", std::to_string(playing));
            var_set(name + ".gain", std::to_string(gain));
            var_set(name + ".pan", "0");
            int idx2 = 0;
            for (auto& kv : g->tracks) {
                const Track& t = kv.second;
                if (t.is_music) continue;
                std::string base = name + "." + std::to_string(idx2++);
                var_set(base + ".id", t.id);
                var_set(base + ".playing", t.playing ? (t.loop ? "2" : "1") : "0");
                var_set(base + ".gain", std::to_string((int)std::lround(t.gain * 1000.0)));
                var_set(base + ".pan", "0");
            }
            var_set(name + ".size", std::to_string(idx2));
        }
    } else if (sys == "get_layer_info") {
        std::string id = A.str("id");
        if (!id.empty()) {
            Layer* Lp = find_layer(id);
            if (Lp) {
                Layer& Lr = *Lp;
                var_set(name + ".id", Lr.id);
                var_set(name + ".left", std::to_string((int)std::lround(Lr.left)));
                var_set(name + ".top", std::to_string((int)std::lround(Lr.top)));
                int w = Lr.kind == LayerKind::Image && Lr.img ? (int)std::lround(Lr.img->w / kScale) : Lr.width;
                int h = Lr.kind == LayerKind::Image && Lr.img ? (int)std::lround(Lr.img->h / kScale) : Lr.height;
                var_set(name + ".width", std::to_string(w));
                var_set(name + ".height", std::to_string(h));
                var_set(name + ".alpha", std::to_string((int)std::lround(Lr.alpha)));
                var_set(name + ".visible", Lr.visible ? "1" : "0");
            }
        } else {
            int i = 0;
            for (auto& kv : g->layers) {
                Layer& Lr = kv.second;
                std::string base = name + "." + std::to_string(i++);
                var_set(base + ".id", Lr.id);
                var_set(base + ".left", std::to_string((int)std::lround(Lr.left)));
                var_set(base + ".top", std::to_string((int)std::lround(Lr.top)));
                var_set(base + ".alpha", std::to_string((int)std::lround(Lr.alpha)));
            }
            var_set(name + ".size", std::to_string(i));
        }
    } else {
        llog("unknown var system: %s", sys.c_str());
    }
}

void tag_splay(TagArgs& A) {
    if (!g->audio_ok) return;
    std::string file = A.str("file");
    double loop = A.num("loop", 1);
    double gain = A.num("gain", 1000);
    double time = A.num("time", 0);
    Track& b = g->bgm;
    b = Track{};
    b.id = "rl_bgm";
    b.is_music = true;
    b.loop = loop != 0;
    b.gain = b.gain_from = b.gain_to = std::max(0.0, std::min(1.0, gain / 1000.0));
    b.gain_ms = 0;
    Mix_HaltMusic();
    if (file.empty()) return;
    std::string loop_file;
    bool ab = false;
    if (b.loop) {
        // foo_a.ogg -> intro foo_a.ogg then loop foo_b.ogg
        if (file.size() > 6 && file.compare(file.size() - 6, 6, "_a.ogg") == 0) {
            std::string cand = file.substr(0, file.size() - 6) + "_b.ogg";
            if (file_exists(audio_path(cand))) {
                loop_file = cand;
                ab = true;
            }
        }
    }
    Mix_Music* mus = Mix_LoadMUS(audio_path(file).c_str());
    if (!mus) {
        llog("Mix_LoadMUS failed: %s (%s)", file.c_str(), Mix_GetError());
        return;
    }
    b.playing = true;
    b.ab_loop = ab;
    b.loop_file = loop_file;
    b.started_at = SDL_GetTicks();
    int loops = 0;
    if (b.loop && !ab) loops = -1;
    if (time > 0) {
        Mix_FadeInMusic(mus, loops, (int)time);
    } else {
        Mix_PlayMusic(mus, loops);
    }
    set_music_volume(b);
}

Track* find_track(const std::string& id) {
    auto it = g->tracks.find(id);
    if (it == g->tracks.end()) return nullptr;
    return &it->second;
}

void tag_seplay(TagArgs& A) {
    if (!g->audio_ok) return;
    std::string id = A.str("id");
    if (id.empty()) id = "rl_se";
    std::string file = A.str("file");
    double loop = A.num("loop", 0);
    double gain = A.num("gain", 1000);
    double time = A.num("time", 0);
    Track& t = g->tracks[id];
    if (t.channel >= 0) Mix_HaltChannel(t.channel);
    if (t.chunk) { Mix_FreeChunk(t.chunk); t.chunk = nullptr; }
    t = Track{};
    t.id = id;
    t.is_music = false;
    t.loop = loop != 0;
    t.gain = t.gain_from = t.gain_to = std::max(0.0, std::min(1.0, gain / 1000.0));
    t.started_at = SDL_GetTicks();
    if (file.empty()) return;
    std::string path = audio_path(file);
    Mix_Chunk* chunk = nullptr;
    bool from_ogg = false;
    // Mix_LoadWAV does not decode Ogg Vorbis; use Mix_LoadMUS-like decoding by
    // loading the Ogg file through Mix_LoadWAV only for WAV, and SDL_mixer's
    // mixer(2.8) Mix_LoadWAV can not decode ogg -> use Mix_LoadMUS route only
    // for music.  For Ogg SE we decode via Mix_Parse... Actually SDL_mixer
    // 2.8's Mix_LoadWAV supports OGG through its internal decoders.
    chunk = Mix_LoadWAV(path.c_str());
    if (!chunk) {
        llog("Mix_LoadWAV failed: %s (%s)", file.c_str(), Mix_GetError());
        return;
    }
    from_ogg = true;
    (void)from_ogg;
    int ch = -1;
    int loops = t.loop ? -1 : 0;
    if (time > 0) ch = Mix_FadeInChannel(-1, chunk, loops, (int)time);
    else ch = Mix_PlayChannel(-1, chunk, loops);
    if (ch < 0) {
        llog("Mix_PlayChannel failed: %s (%s)", file.c_str(), Mix_GetError());
        Mix_FreeChunk(chunk);
        return;
    }
    t.channel = ch;
    t.chunk = chunk;
    t.playing = true;
    g->chan_epoch[ch]++;
    t.chan_epoch = g->chan_epoch[ch];
    set_channel_volume(t);
}

void tag_sstop(TagArgs& A) {
    if (!g->audio_ok) return;
    double time = A.num("time", 0);
    Track& b = g->bgm;
    if (!b.playing) return;
    if (time <= 0) {
        Mix_HaltMusic();
        b.playing = false;
        b.stopping = false;
    } else {
        Mix_FadeOutMusic((int)time);
        b.stopping = true;
        b.stop_at = SDL_GetTicks() + (Uint32)time;
    }
}

void tag_sestop(TagArgs& A) {
    if (!g->audio_ok) return;
    std::string id = A.str("id");
    double time = A.num("time", 0);
    if (id.empty()) {
        for (auto& kv : g->tracks) {
            Track& t = kv.second;
            if (t.is_music) continue;
            if (t.channel >= 0) Mix_HaltChannel(t.channel);
            if (t.chunk) { Mix_FreeChunk(t.chunk); t.chunk = nullptr; }
            t.playing = false;
            t.channel = -1;
        }
        return;
    }
    Track* t = find_track(id);
    if (!t) return;
    if (!t->playing) {
        // already marked finished: make sure no stray channel keeps playing
        if (t->channel >= 0) { Mix_HaltChannel(t->channel); t->channel = -1; }
        if (t->chunk) { Mix_FreeChunk(t->chunk); t->chunk = nullptr; }
        return;
    }
    if (time <= 0) {
        if (t->channel >= 0) Mix_HaltChannel(t->channel);
        if (t->chunk) { Mix_FreeChunk(t->chunk); t->chunk = nullptr; }
        t->playing = false;
        t->channel = -1;
    } else {
        if (t->channel >= 0) Mix_FadeOutChannel(t->channel, (int)time);
        t->stopping = true;
        t->stop_at = SDL_GetTicks() + (Uint32)time;
    }
}

void tag_sfade(TagArgs& A, bool bgm) {
    double gain = A.num("gain", 1000);
    double time = A.num("time", 0);
    Track* t = nullptr;
    if (bgm) t = &g->bgm;
    else {
        std::string id = A.str("id");
        t = find_track(id);
        if (!t) return;
    }
    double g_to = std::max(0.0, std::min(1.0, gain / 1000.0));
    if (time <= 0) {
        t->gain = g_to;
        t->gain_ms = 0;
    } else {
        t->gain_from = t->gain;
        t->gain_to = g_to;
        t->gain_start = SDL_GetTicks();
        t->gain_ms = (Uint32)time;
    }
}

void tag_setonsoundfinish(TagArgs& A) {
    std::string id = A.str("id");
    std::string fn = A.str("function");
    std::string handler = A.str("handler", "calllua");
    std::string snd = A.str("rl_sound_id");
    std::string gen = A.str("rl_generation");
    if (id.empty()) {
        g->bgm.callback = fn;
        g->bgm.cb_sound_id = snd.empty() ? "rl_bgm" : snd;
        g->bgm.cb_generation = gen;
    } else {
        Track& t = g->tracks[id];
        t.id = id;
        t.callback = fn;
        t.cb_sound_id = snd.empty() ? id : snd;
        t.cb_generation = gen;
    }
    (void)handler;
}

void tag_delonsoundfinish(TagArgs& A) {
    std::string id = A.str("id");
    if (id.empty()) {
        g->bgm.callback.clear();
    } else {
        Track* t = find_track(id);
        if (t) t->callback.clear();
    }
}

// the single tag dispatcher
void process_tag(lua_State* L, int idx) {
    if (idx < 0) idx = lua_gettop(L) + idx + 1;
    lua_rawgeti(L, idx, 1);
    std::string name;
    if (lua_isstring(L, -1)) name = lua_tostring(L, -1);
    else if (lua_isnumber(L, -1)) name = lua_tostring(L, -1);
    lua_pop(L, 1);
    if (name.empty()) return;
    if (name != "flip" && name != "var" && name != "mouse" && name != "caption" && name != "save" &&
        name != "dialog" && name != "exec" && name != "splay" && name != "seplay" && name != "sstop" &&
        name != "sestop" && name != "sfade" && name != "sefade" && name != "setonsoundfinish" &&
        name != "delonsoundfinish")
        g->dirty = true;
    {
        static int tag_count = 0;
        static int tag_cap = -1;
        if (tag_cap < 0) {
            tag_cap = 60;
            if (const char* tl = std::getenv("LUAHOST_TAGLOG")) tag_cap = std::atoi(tl);
        }
        if (tag_count < tag_cap) {
            ++tag_count;
            llog("tag: %s", name.c_str());
        }
    }
    TagArgs A{L, idx};

    if (name == "lyc") tag_lyc(L, idx, A);
    else if (name == "lyprop") tag_lyprop(L, idx, A);
    else if (name == "lydel") {
        std::string id = A.str("id");
        if (trace_on()) llog("lydel id=%s", id.c_str());
        if (!id.empty()) delete_layer(id);
    } else if (name == "flip") {
        // presented every frame
    } else if (name == "trans") tag_trans(L, idx, A);
    else if (name == "chgmsg") tag_chgmsg(L, idx, A);
    else if (name == "/chgmsg") tag_chgmsg_close();
    else if (name == "font") tag_font(L, idx, A);
    else if (name == "print") tag_print(L, idx, A);
    else if (name == "rp") tag_rp();
    else if (name == "rt") tag_rt();
    else if (name == "var") tag_var(L, idx, A);
    else if (name == "caption") {
        if (g->window) {
            std::string data = A.str("data");
            if (!data.empty()) SDL_SetWindowTitle(g->window, data.c_str());
        }
    } else if (name == "exit") {
        g->running = false;
    } else if (name == "mouse") {
        // cursor visibility only
    } else if (name == "exec") {
        // fullscreen toggle etc.: ignored
    } else if (name == "dialog") {
        // auto-confirm: OK button
        std::string varname = A.str("varname");
        if (!varname.empty()) var_set(varname, "1");
    } else if (name == "save") {
        // engine state save: variables are in memory only
    } else if (name == "video") {
        std::string file = A.str("file");
        double skip = A.num("skip", 1);
        g->video_playing = true;
        g->video_start = SDL_GetTicks();
        g->video_ms = mp4_duration_ms(join_path(g->root, file));
        g->video_skippable = skip != 0;
        llog("video start: %s (%ums skip=%d)", file.c_str(), g->video_ms, (int)skip);
    } else if (name == "splay") tag_splay(A);
    else if (name == "seplay") tag_seplay(A);
    else if (name == "sstop") tag_sstop(A);
    else if (name == "sestop") tag_sestop(A);
    else if (name == "sfade") tag_sfade(A, true);
    else if (name == "sefade") tag_sfade(A, false);
    else if (name == "setonsoundfinish") tag_setonsoundfinish(A);
    else if (name == "delonsoundfinish") tag_delonsoundfinish(A);
    else if (name == "rb" || name == "wait" || name == "stop") {
        // no-op
    } else {
        llog("unhandled tag: %s", name.c_str());
    }
}

// ---------------------------------------------------------------------------
// Lua engine object
// ---------------------------------------------------------------------------

Host* self(lua_State* L) {
    (void)L;
    return g;
}

int l_now(lua_State* L) {
    lua_pushnumber(L, (double)SDL_GetTicks());
    return 1;
}

int l_var(lua_State* L) {
    g->cnt_var++;
    const char* name = lua_tostring(L, 2);
    if (!name) { lua_pushnil(L); return 1; }
    auto it = g->vars.find(name);
    if (it == g->vars.end()) lua_pushnil(L);
    else lua_pushstring(L, it->second.c_str());
    return 1;
}

int l_tag(lua_State* L) {
    if (lua_istable(L, 2)) process_tag(L, 2);
    return 0;
}

int l_file(lua_State* L) {
    g->cnt_file++;
    const char* path = lua_tostring(L, 2);
    if (!path) { lua_pushnil(L); return 1; }
    std::string data;
    std::string p = join_path(g->root, path);
    if (!read_file(p, data)) {
        lua_pushnil(L);
        return 1;
    }
    lua_pushlstring(L, data.data(), data.size());
    return 1;
}

int l_is_file_exists(lua_State* L) {
    g->cnt_exists++;
    const char* path = lua_tostring(L, 2);
    bool ok = path && file_exists(join_path(g->root, path));
    lua_pushboolean(L, ok);
    return 1;
}

int l_is_down(lua_State* L) {
    int key = (int)lua_tonumber(L, 2);
    bool v = false;
    if (key >= 0 && key < 256) v = g->key_down[key];
    auto it = g->override_key.find(key);
    if (it != g->override_key.end()) v = it->second != 0;
    {
        static int dn_logs = 0;
        if (dn_logs < 40 && key == 1 && v) {
            ++dn_logs;
            llog("isDown(1)=%d frame=%d", (int)v, g->frame);
        }
    }
    lua_pushboolean(L, v);
    return 1;
}

int l_is_down_edge(lua_State* L) {
    int key = (int)lua_tonumber(L, 2);
    bool v = false;
    if (key >= 0 && key < 256) v = g->key_edge_down[key];
    auto it = g->override_key.find(key);
    if (it != g->override_key.end()) v = it->second != 0;
    {
        static int ed_logs = 0;
        if (ed_logs < 40 && (key == 1 || key == 2) && v) {
            ++ed_logs;
            llog("edge_down(%d)=%d frame=%d mouse=%.0f,%.0f", key, (int)v, g->frame, g->mouse_x, g->mouse_y);
            if (key == 1 && ed_logs <= 4) {
                for (auto& kv : g->layers) {
                    const Layer& Lr = kv.second;
                    llog("  L %s k=%d vis=%d a=%.0f l=%.0f t=%.0f xs=%.0f ys=%.0f rot=%.0f img=%dx%d col=%08X",
                         Lr.id.c_str(), (int)Lr.kind, (int)Lr.visible, Lr.alpha, Lr.left, Lr.top,
                         Lr.xscale, Lr.yscale, Lr.rotate, Lr.img ? Lr.img->w : 0, Lr.img ? Lr.img->h : 0, Lr.color);
                }
            }
        }
    }
    lua_pushboolean(L, v);
    return 1;
}

int l_is_up_edge(lua_State* L) {
    int key = (int)lua_tonumber(L, 2);
    bool v = false;
    if (key >= 0 && key < 256) v = g->key_edge_up[key];
    lua_pushboolean(L, v);
    return 1;
}

int l_mouse_point(lua_State* L) {
    lua_pushnumber(L, g->mouse_x);
    lua_pushnumber(L, g->mouse_y);
    return 2;
}

int l_script_status(lua_State* L) {
    lua_pushinteger(L, g->video_playing ? 7 : 0);
    return 1;
}

int l_override_key(lua_State* L) {
    if (lua_istable(L, 2)) {
        TagArgs A{L, 2};
        int key = (int)A.num("key", -1);
        int status = (int)A.num("status", 0);
        if (key < 0) {
            if (status == 0) g->override_key.clear();
        } else {
            if (status == 0) g->override_key.erase(key);
            else g->override_key[key] = status;
        }
    }
    return 0;
}

int l_set_event_handler(lua_State* L) {
    if (lua_istable(L, 2)) {
        TagArgs A{L, 2};
        std::string fn = A.str("onEnterFrame");
        if (A.has("onEnterFrame")) g->on_enter_frame = fn;
    }
    return 0;
}

int l_debug(lua_State* L) {
    const char* s = lua_tostring(L, 2);
    if (s) llog("lua: %s", s);
    return 0;
}

void register_engine(lua_State* L) {
    lua_newtable(L);
    struct Reg { const char* name; lua_CFunction fn; };
    static const Reg regs[] = {
        {"now", l_now}, {"var", l_var}, {"tag", l_tag}, {"enqueueTag", l_tag},
        {"file", l_file}, {"isFileExists", l_is_file_exists}, {"isDown", l_is_down},
        {"isDownEdge", l_is_down_edge}, {"isUpEdge", l_is_up_edge},
        {"getMousePoint", l_mouse_point}, {"getScriptStatus", l_script_status},
        {"overrideKey", l_override_key}, {"setEventHandler", l_set_event_handler},
        {"debug", l_debug},
    };
    for (const auto& r : regs) {
        lua_pushcfunction(L, r.fn);
        lua_setfield(L, -2, r.name);
    }
    lua_setglobal(L, "engine");
}

// ---------------------------------------------------------------------------
// input
// ---------------------------------------------------------------------------

int sdl_to_vk(SDL_Keycode sym) {
    if (sym >= SDLK_a && sym <= SDLK_z) return (int)(sym - SDLK_a) + 'A';
    if (sym >= SDLK_0 && sym <= SDLK_9) return (int)(sym - SDLK_0) + '0';
    switch (sym) {
        case SDLK_RETURN: return 13;
        case SDLK_KP_ENTER: return 13;
        case SDLK_ESCAPE: return 27;
        case SDLK_SPACE: return 32;
        case SDLK_BACKSPACE: return 8;
        case SDLK_TAB: return 9;
        case SDLK_PAGEUP: return 33;
        case SDLK_PAGEDOWN: return 34;
        case SDLK_UP: return 38;
        case SDLK_DOWN: return 40;
        case SDLK_LEFT: return 37;
        case SDLK_RIGHT: return 39;
        case SDLK_LSHIFT: return 160;
        case SDLK_RSHIFT: return 161;
        case SDLK_LCTRL: return 162;
        case SDLK_RCTRL: return 163;
        case SDLK_LALT: return 164;
        case SDLK_RALT: return 165;
        case SDLK_F1: return 112;
        case SDLK_F2: return 113;
        case SDLK_F3: return 114;
        case SDLK_F4: return 115;
        case SDLK_F5: return 116;
        case SDLK_F6: return 117;
        case SDLK_F7: return 118;
        case SDLK_F8: return 119;
        case SDLK_F9: return 120;
        case SDLK_F10: return 121;
        case SDLK_F11: return 122;
        case SDLK_F12: return 123;
        case SDLK_DELETE: return 46;
        case SDLK_INSERT: return 45;
        case SDLK_HOME: return 36;
        case SDLK_END: return 35;
        default: break;
    }
    return -1;
}

void set_key(int vk, bool down) {
    if (vk < 0 || vk >= 256) return;
    if (down && !g->key_down[vk]) g->key_edge_down[vk] = true;
    if (!down && g->key_down[vk]) g->key_edge_up[vk] = true;
    g->key_down[vk] = down;
}

void window_to_stage(int wx, int wy, float& sx, float& sy) {
    int ww = 0, wh = 0;
    SDL_GetWindowSize(g->window, &ww, &wh);
    if (ww <= 0 || wh <= 0) { sx = 0; sy = 0; return; }
    // logical canvas is letterboxed into the window
    const float sc = std::min((float)ww / (float)kCanvasW, (float)wh / (float)kCanvasH);
    const float ox = (ww - kCanvasW * sc) * 0.5f;
    const float oy = (wh - kCanvasH * sc) * 0.5f;
    const float lx = (wx - ox) / sc;
    const float ly = (wy - oy) / sc;
    sx = lx / kScale;
    sy = ly / kScale;
    // keep the virtual cursor inside the stage (stray window-origin motion
    // events would otherwise land it in the negative letterbox area)
    sx = std::max(0.0f, std::min((float)g->stage_w, sx));
    sy = std::max(0.0f, std::min((float)g->stage_h, sy));
    {
        static int w2s_logs = 0;
        if (w2s_logs < 12) {
            ++w2s_logs;
            llog("w2s wx=%d wy=%d ww=%d wh=%d ox=%.1f oy=%.1f sc=%.2f -> %.1f %.1f", wx, wy, ww, wh, ox, oy, sc, sx, sy);
        }
    }
}

void open_controller() {
    if (g->pad) return;
#ifdef __SWITCH__
    return;  // switch controller input is mapped through the joystick API
#endif
    for (int i = 0; i < SDL_NumJoysticks() && !g->pad; ++i) {
        if (SDL_IsGameController(i)) g->pad = SDL_GameControllerOpen(i);
    }
}

// Quick save / quick load: drive the game's own slot save system through the
// runtime entry point (RL_BOOT.state().vm.save) so we don't duplicate any of
// its serialization. Uses the last regular save slot as the quick slot.
void quick_slot_action(bool save) {
    lua_State* L = g->L;
    if (!L) return;
    int top = lua_gettop(L);
    lua_getglobal(L, save ? "__kud_quick_save" : "__kud_quick_load");
    if (!lua_isfunction(L, -1)) {
        llog("quick action: helper missing");
        lua_settop(L, top);
        return;
    }
    if (lua_pcall(L, 0, 2, 0) != 0) {
        llog("quick %s error: %s", save ? "save" : "load", lua_tostring(L, -1));
        lua_settop(L, top);
        return;
    }
    bool ok = lua_toboolean(L, -2) != 0;
    const char* msg = lua_isstring(L, -1) ? lua_tostring(L, -1) : "";
    llog("quick %s -> %s (%s)", save ? "save" : "load", ok ? "ok" : "FAILED", msg ? msg : "");
    lua_settop(L, top);
}

// D-pad navigation: snap the virtual cursor onto the next selectable item of
// the active menu (object button group or selection list) so a single press
// immediately moves the highlight. Returns false when no menu is active.
bool nav_action(int dir) {
    lua_State* L = g->L;
    if (!L) return false;
    int top = lua_gettop(L);
    lua_getglobal(L, "__kud_nav");
    if (!lua_isfunction(L, -1)) {
        lua_settop(L, top);
        return false;
    }
    static const char* names[4] = {"up", "down", "left", "right"};
    lua_pushstring(L, names[dir & 3]);
    if (lua_pcall(L, 1, 2, 0) != 0) {
        llog("nav error: %s", lua_tostring(L, -1));
        lua_settop(L, top);
        return false;
    }
    bool ok = lua_isnumber(L, -2) && lua_isnumber(L, -1);
    if (ok) {
        double x = lua_tonumber(L, -2), y = lua_tonumber(L, -1);
        g->mouse_x = (float)std::max(0.0, std::min((double)g->stage_w, x));
        g->mouse_y = (float)std::max(0.0, std::min((double)g->stage_h, y));
        llog("nav %s -> %.0f,%.0f", names[dir & 3], g->mouse_x, g->mouse_y);
    }
    lua_settop(L, top);
    return ok;
}

const char* kQuickHelpers =
    "function __kud_quick_slot()\n"
    "  local g = RL_BOOT and RL_BOOT.state and RL_BOOT.state()\n"
    "  local vm = g and g.vm\n"
    "  local c = vm and vm.sys and vm.sys.config and vm.sys.config.SAVE_CNT\n"
    "  if type(c) == 'table' then c = c[1] end\n"
    "  c = tonumber(c) or 100\n"
    "  if c < 2 then c = 100 end\n"
    "  return c - 1\n"
    "end\n"
    "function __kud_quick_save()\n"
    "  local g = RL_BOOT and RL_BOOT.state and RL_BOOT.state()\n"
    "  local vm = g and g.vm\n"
    "  if not (vm and vm.save) then return false, 'no save system' end\n"
    "  local slot = __kud_quick_slot()\n"
    "  local ok, res = pcall(vm.save.save_slot, slot)\n"
    "  if not ok then return false, tostring(res) end\n"
    "  return res and true or false, 'slot ' .. tostring(slot)\n"
    "end\n"
    "function __kud_quick_load()\n"
    "  local g = RL_BOOT and RL_BOOT.state and RL_BOOT.state()\n"
    "  local vm = g and g.vm\n"
    "  if not (vm and vm.save) then return false, 'no save system' end\n"
    "  local slot = __kud_quick_slot()\n"
    "  local ok, res = pcall(vm.save.load_slot, slot)\n"
    "  if not ok then return false, tostring(res) end\n"
    "  return res and true or false, 'slot ' .. tostring(slot)\n"
    "end\n"
    "function __kud_nav(dir)\n"
    "  local g = RL_BOOT and RL_BOOT.state and RL_BOOT.state()\n"
    "  if not g then return nil end\n"
    "  local vm, host = g.vm, g.host\n"
    "  if not (vm and host) then return nil end\n"
    "  local mx, my = 0, 0\n"
    "  if engine and engine.getMousePoint then mx, my = engine:getMousePoint() end\n"
    "  local cand = {}\n"
    "  local function add(x, y, w, h)\n"
    "    if type(x) == 'number' and type(y) == 'number' and type(w) == 'number' and type(h) == 'number' and w > 0 and h > 0 then\n"
    "      cand[#cand + 1] = {cx = x + w * 0.5, cy = y + h * 0.5}\n"
    "    end\n"
    "  end\n"
    "  local sel = host.selection\n"
    "  if sel and sel.bounds and sel.count and sel.count > 0 then\n"
    "    for i = 1, sel.count do\n"
    "      local b = sel.bounds[i]\n"
    "      local ch = b and b.choice\n"
    "      if ch and ch.enabled and not ch.blank and b.x then add(b.x, b.y, b.w, b.h) end\n"
    "    end\n"
    "  end\n"
    "  if #cand == 0 and vm.gfx and vm.gfx.button_group then\n"
    "    if vm.pending and vm.pending.kind == 'object_button' and type(vm.pending.poll) == 'function' and debug and debug.getupvalue then\n"
    "      for i = 1, 64 do\n"
    "        local name, v = debug.getupvalue(vm.pending.poll, i)\n"
    "        if name == nil then break end\n"
    "        local okb, list = pcall(function() return vm.gfx:button_group(v) end)\n"
    "        if okb and type(list) == 'table' and #list > 0 and type(list[1]) == 'table' and type(list[1].x) == 'number' then\n"
    "          for _, b in ipairs(list) do add(b.x, b.y, b.w, b.h) end\n"
    "          break\n"
    "        end\n"
    "      end\n"
    "    end\n"
    "    if #cand == 0 then\n"
    "      for gi = 0, 12 do\n"
    "        local okb, list = pcall(function() return vm.gfx:button_group(gi) end)\n"
    "        if okb and type(list) == 'table' then\n"
    "          for _, b in ipairs(list) do add(b.x, b.y, b.w, b.h) end\n"
    "        end\n"
    "      end\n"
    "    end\n"
    "  end\n"
    "  if #cand == 0 then if TRACE_NAV then engine:debug('nav ' .. tostring(dir) .. ' no candidates pending=' .. tostring(vm.pending and vm.pending.kind) .. ' sel=' .. tostring(host.selection ~= nil) .. ' gfx=' .. tostring(vm.gfx ~= nil)) end return nil end\n"
    "  local dx, dy = 0, 0\n"
    "  if dir == 'up' then dy = -1 elseif dir == 'down' then dy = 1 elseif dir == 'left' then dx = -1 elseif dir == 'right' then dx = 1 else return nil end\n"
    "  local best, bestScore = nil, 1e30\n"
    "  for _, c in ipairs(cand) do\n"
    "    local vx, vy = c.cx - mx, c.cy - my\n"
    "    local dv = vx * dx + vy * dy\n"
    "    local dp = math.abs(vx * dy) + math.abs(vy * dx)\n"
    "    local s = dv + 3.0 * dp\n"
    "    if s < bestScore then bestScore = s; best = c end\n"
    "  end\n"
    "  local nextc, nextScore = nil, 1e30\n"
    "  for _, c in ipairs(cand) do\n"
    "    local vx, vy = c.cx - mx, c.cy - my\n"
    "    local dv = vx * dx + vy * dy\n"
    "    local dp = math.abs(vx * dy) + math.abs(vy * dx)\n"
    "    if dv > 6 and c ~= best then\n"
    "      local s = dv + 3.0 * dp\n"
    "      if s < nextScore then nextScore = s; nextc = c end\n"
    "    end\n"
    "  end\n"
    "  if not nextc then\n"
    "    local minDv = nil\n"
    "    for _, c in ipairs(cand) do\n"
    "      local vx, vy = c.cx - mx, c.cy - my\n"
    "      local dv = vx * dx + vy * dy\n"
    "      if dv <= 0 and (minDv == nil or dv < minDv) then minDv = dv end\n"
    "    end\n"
    "    if minDv then\n"
    "      local bestDp = 1e30\n"
    "      for _, c in ipairs(cand) do\n"
    "        local vx, vy = c.cx - mx, c.cy - my\n"
    "        local dv = vx * dx + vy * dy\n"
    "        local dp = math.abs(vx * dy) + math.abs(vy * dx)\n"
    "        if dv <= minDv + 1.0 and dp < bestDp then bestDp = dp; nextc = c end\n"
    "      end\n"
    "    end\n"
    "  end\n"
    "  if not nextc then return nil end\n"
    "  if TRACE_NAV then engine:debug('nav dir=' .. tostring(dir) .. ' cand=' .. #cand .. ' -> ' .. tostring(nextc.cx) .. ',' .. tostring(nextc.cy)) end\n"
    "  return nextc.cx, nextc.cy\n"
    "end\n";

void handle_event(SDL_Event& e) {
    switch (e.type) {
        case SDL_QUIT:
            g->running = false;
            break;
        case SDL_KEYDOWN:
            if (e.key.repeat) break;
            {
                static int kd_logs = 0;
                if (kd_logs < 30) { ++kd_logs; llog("keydown sym=%d", (int)e.key.keysym.sym); }
            }
            if (e.key.keysym.sym == SDLK_F5) { quick_slot_action(true); break; }
            if (e.key.keysym.sym == SDLK_F9) { quick_slot_action(false); break; }
#ifndef __SWITCH__
            if (e.key.keysym.sym == SDLK_F1) { nav_action(0); break; }
            if (e.key.keysym.sym == SDLK_F2) { nav_action(1); break; }
            if (e.key.keysym.sym == SDLK_F3) { nav_action(2); break; }
            if (e.key.keysym.sym == SDLK_F4) { nav_action(3); break; }
#endif
            {
                int vk = sdl_to_vk(e.key.keysym.sym);
                if (vk >= 0) set_key(vk, true);
            }
            break;
        case SDL_KEYUP: {
            int vk = sdl_to_vk(e.key.keysym.sym);
            if (vk >= 0) set_key(vk, false);
            break;
        }
        case SDL_MOUSEMOTION:
            window_to_stage(e.motion.x, e.motion.y, g->mouse_x, g->mouse_y);
            break;
        case SDL_FINGERDOWN: {
            // touchscreen: tap = move virtual cursor there + left click
            int ww = 0, wh = 0;
            SDL_GetWindowSize(g->window, &ww, &wh);
            window_to_stage((int)std::lround(e.tfinger.x * ww), (int)std::lround(e.tfinger.y * wh),
                            g->mouse_x, g->mouse_y);
            set_key(1, true);
            {
                static int fd_logs = 0;
                if (fd_logs < 40) { ++fd_logs; llog("touch down at %.0f,%.0f (stage %.0f,%.0f)", e.tfinger.x * ww,
                                                     e.tfinger.y * wh, g->mouse_x, g->mouse_y); }
            }
            break;
        }
        case SDL_FINGERMOTION: {
            int ww = 0, wh = 0;
            SDL_GetWindowSize(g->window, &ww, &wh);
            window_to_stage((int)std::lround(e.tfinger.x * ww), (int)std::lround(e.tfinger.y * wh),
                            g->mouse_x, g->mouse_y);
            break;
        }
        case SDL_FINGERUP:
            set_key(1, false);
            break;
        case SDL_MULTIGESTURE:
            break;
        case SDL_MOUSEBUTTONDOWN: {
            static int md_logs = 0;
            if (md_logs < 40) { ++md_logs; llog("mouse down btn=%d at %d,%d", e.button.button, e.button.x, e.button.y); }
            if (e.button.button == SDL_BUTTON_LEFT) set_key(1, true);
            else if (e.button.button == SDL_BUTTON_RIGHT) set_key(2, true);
            else if (e.button.button == SDL_BUTTON_MIDDLE) set_key(4, true);
            break;
        }
        case SDL_MOUSEBUTTONUP: {
            static int mu_logs = 0;
            if (mu_logs < 40) { ++mu_logs; llog("mouse up btn=%d at %d,%d", e.button.button, e.button.x, e.button.y); }
            if (e.button.button == SDL_BUTTON_LEFT) set_key(1, false);
            else if (e.button.button == SDL_BUTTON_RIGHT) set_key(2, false);
            else if (e.button.button == SDL_BUTTON_MIDDLE) set_key(4, false);
            break;
        }
        case SDL_MOUSEWHEEL:
            if (e.wheel.y > 0) set_key(136, true);
            else if (e.wheel.y < 0) set_key(137, true);
            break;
        case SDL_CONTROLLERDEVICEADDED:
            open_controller();
            break;
        case SDL_CONTROLLERDEVICEREMOVED:
            if (g->pad) { SDL_GameControllerClose(g->pad); g->pad = nullptr; }
            break;
        case SDL_CONTROLLERBUTTONDOWN:
            switch (e.cbutton.button) {
                case SDL_CONTROLLER_BUTTON_A: set_key(1, true); break;
                case SDL_CONTROLLER_BUTTON_B: set_key(32, true); break;
                case SDL_CONTROLLER_BUTTON_X: quick_slot_action(true); break;
                case SDL_CONTROLLER_BUTTON_Y: quick_slot_action(false); break;
                case SDL_CONTROLLER_BUTTON_START: set_key(27, true); break;
                case SDL_CONTROLLER_BUTTON_BACK: set_key(27, true); break;
                case SDL_CONTROLLER_BUTTON_DPAD_UP: set_key(38, true); break;
                case SDL_CONTROLLER_BUTTON_DPAD_DOWN: set_key(40, true); break;
                case SDL_CONTROLLER_BUTTON_DPAD_LEFT: set_key(37, true); break;
                case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: set_key(39, true); break;
                case SDL_CONTROLLER_BUTTON_LEFTSHOULDER: set_key(33, true); break;
                case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER: set_key(34, true); break;
                default: break;
            }
            break;
        case SDL_CONTROLLERBUTTONUP:
            switch (e.cbutton.button) {
                case SDL_CONTROLLER_BUTTON_A: set_key(1, false); break;
                case SDL_CONTROLLER_BUTTON_B: set_key(32, false); break;
                case SDL_CONTROLLER_BUTTON_START: set_key(27, false); break;
                case SDL_CONTROLLER_BUTTON_BACK: set_key(27, false); break;
                case SDL_CONTROLLER_BUTTON_DPAD_UP: set_key(38, false); break;
                case SDL_CONTROLLER_BUTTON_DPAD_DOWN: set_key(40, false); break;
                case SDL_CONTROLLER_BUTTON_DPAD_LEFT: set_key(37, false); break;
                case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: set_key(39, false); break;
                case SDL_CONTROLLER_BUTTON_LEFTSHOULDER: set_key(33, false); break;
                case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER: set_key(34, false); break;
                default: break;
            }
            break;
        case SDL_CONTROLLERAXISMOTION:
            if (e.caxis.axis == SDL_CONTROLLER_AXIS_TRIGGERRIGHT) {
                set_key(17, e.caxis.value > 16000);
            }
            break;
        default:
            break;
    }
}

void poll_events() {
    SDL_Event e;
    while (SDL_PollEvent(&e)) handle_event(e);
    // clear one-shot wheel edges at end of previous frame already done; wheel
    // keys are cleared here so they stay true for exactly one frame.
}

#ifdef __SWITCH__
static PadState s_pad;
static bool s_pad_tried = false;

// Direct libnx HID polling: reliable on hardware and in emulators, independent
// of whether SDL's gamecontroller mapping is available for Switch pads.
void switch_pad_poll() {
    if (!s_pad_tried) {
        s_pad_tried = true;
        padInitializeDefault(&s_pad);
        llog("switch pad initialized");
    }
    padUpdate(&s_pad);
    const u64 down = padGetButtonsDown(&s_pad);
    const u64 up = padGetButtonsUp(&s_pad);
    const u64 held = padGetButtons(&s_pad);
    // Button map (matching the console-style reference table):
    //   A  = confirm / advance dialogue      -> mouse left click (1)
    //   B  = toggle text window              -> space (32)
    //   X  = quick save                      -> action (last save slot)
    //   Y  = quick load                      -> action (last save slot)
    //   + / -  = open menu                   -> escape (27)
    //   L / R  = page up / page down         -> 33 / 34
    //   ZR = skip (hold)                     -> ctrl (17)
    //   ZL = menu (secondary)                -> right click (2)
    //   d-pad / sticks = move the cursor / navigate (handled below)
    static const struct { u64 bit; int vk; } map[] = {
        {HidNpadButton_A, 1},        {HidNpadButton_B, 32},
        {HidNpadButton_Plus, 27},    {HidNpadButton_Minus, 27},
        {HidNpadButton_L, 33},       {HidNpadButton_R, 34},
        {HidNpadButton_ZR, 17},      {HidNpadButton_ZL, 2},
    };
    for (const auto& m : map) {
        if (down & m.bit) set_key(m.vk, true);
        if (up & m.bit) set_key(m.vk, false);
        (void)held;
    }
    if (down & HidNpadButton_X) quick_slot_action(true);
    if (down & HidNpadButton_Y) quick_slot_action(false);
    const HidAnalogStickState ls = padGetStickPos(&s_pad, 0);
    const HidAnalogStickState rs = padGetStickPos(&s_pad, 1);
    {
        static int pad_logs = 0;
        if ((down || std::abs(ls.x) > 12000 || std::abs(ls.y) > 12000) && pad_logs < 40) {
            ++pad_logs;
            llog("pad down=%llx ls=%d,%d rs=%d,%d mouse=%.0f,%.0f", (unsigned long long)down,
                 (int)ls.x, (int)ls.y, (int)rs.x, (int)rs.y, g->mouse_x, g->mouse_y);
        }
    }
    auto move = [](int ax, int ay, float speed) {
        const int dz = 4000;
        float vx = 0.0f, vy = 0.0f;
        if (std::abs(ax) > dz) {
            float t = ((float)ax - (ax > 0 ? dz : -dz)) / (32767.0f - dz);
            vx = t * t * t;  // soft curve near the deadzone
            if (ax < 0) vx = -vx;
        }
        if (std::abs(ay) > dz) {
            float t = ((float)ay - (ay > 0 ? dz : -dz)) / (32767.0f - dz);
            vy = t * t * t;
            if (ay < 0) vy = -vy;
        }
        if (vx != 0.0f || vy != 0.0f) {
            g->mouse_x = std::max(0.0f, std::min((float)g->stage_w, g->mouse_x + vx * speed));
            g->mouse_y = std::max(0.0f, std::min((float)g->stage_h, g->mouse_y + vy * speed));
        }
    };
    // stage units: 2560x1920; full sweep in ~1.2s at full deflection
    move(ls.x, ls.y, 36.0f);
    // d-pad: one navigation step per press. Jumps the virtual cursor onto the
    // next selectable item of the active menu (title / settings / choices) so
    // the highlight moves immediately; outside menus it pans the cursor.
    auto step = [down](u64 bit, int dir, float fx, float fy) {
        if (!(down & bit)) return;
        if (nav_action(dir)) return;
        g->mouse_x = std::max(0.0f, std::min((float)g->stage_w, g->mouse_x + fx));
        g->mouse_y = std::max(0.0f, std::min((float)g->stage_h, g->mouse_y + fy));
    };
    step(HidNpadButton_Up, 0, 0.0f, -128.0f);
    step(HidNpadButton_Down, 1, 0.0f, 128.0f);
    step(HidNpadButton_Left, 2, -96.0f, 0.0f);
    step(HidNpadButton_Right, 3, 96.0f, 0.0f);
    // right stick: fast cursor for menus
    {
        const int rdz = 12000;
        if (std::abs(rs.x) > rdz) g->mouse_x = std::max(0.0f, std::min((float)g->stage_w, g->mouse_x + (rs.x > 0 ? 24.0f : -24.0f)));
        if (std::abs(rs.y) > rdz) g->mouse_y = std::max(0.0f, std::min((float)g->stage_h, g->mouse_y + (rs.y > 0 ? 24.0f : -24.0f)));
    }
}
#endif

void controller_stick_update() {
    if (!g->pad) return;
    const int dz = 8000;
    int ax = SDL_GameControllerGetAxis(g->pad, SDL_CONTROLLER_AXIS_LEFTX);
    int ay = SDL_GameControllerGetAxis(g->pad, SDL_CONTROLLER_AXIS_LEFTY);
    if (std::abs(ax) > dz || std::abs(ay) > dz) {
        float vx = (float)ax / 32767.0f, vy = (float)ay / 32767.0f;
        g->mouse_x += vx * 18.0f;
        g->mouse_y += vy * 14.0f;
        g->mouse_x = std::max(0.0f, std::min((float)g->stage_w, g->mouse_x));
        g->mouse_y = std::max(0.0f, std::min((float)g->stage_h, g->mouse_y));
    }
}

// ---------------------------------------------------------------------------
// script
// ---------------------------------------------------------------------------

bool run_lua_chunk(const std::string& code, const std::string& chunkname) {
    lua_State* L = g->L;
    if (luaL_loadbuffer(L, code.data(), code.size(), chunkname.c_str()) != 0) {
        llog("lua load error (%s): %s", chunkname.c_str(), lua_tostring(L, -1));
        lua_pop(L, 1);
        return false;
    }
    if (lua_pcall(L, 0, 0, 0) != 0) {
        llog("lua error (%s): %s", chunkname.c_str(), lua_tostring(L, -1));
        lua_pop(L, 1);
        return false;
    }
    return true;
}

void call_lua_function(const std::string& fn) {
    lua_State* L = g->L;
    int top = lua_gettop(L);
    lua_getglobal(L, fn.c_str());
    if (!lua_isfunction(L, -1)) {
        llog("calllua %s: not a function", fn.c_str());
        lua_settop(L, top);
        return;
    }
    lua_getglobal(L, "engine");
    double t0 = pf_ms();
    if (lua_pcall(L, 1, 0, 0) != 0) {
        llog("calllua %s error: %s", fn.c_str(), lua_tostring(L, -1));
    }
    double dt = pf_ms() - t0;
    lua_settop(L, top);
    g->fn_time[fn] += dt;
}

// ---------------------------------------------------------------------------
// iet parsing (only the parts first.iet needs)
// ---------------------------------------------------------------------------

struct IetTag {
    std::string name;
    std::map<std::string, std::string> kv;
};

std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

// parse a tag line content like: var name="t.args" system="get_exe_parameter"
IetTag parse_tag_line(const std::string& line) {
    IetTag t;
    size_t i = 0, n = line.size();
    while (i < n && (line[i] == ' ' || line[i] == '\t')) ++i;
    size_t s = i;
    while (i < n && line[i] != ' ' && line[i] != '\t') ++i;
    t.name = line.substr(s, i - s);
    while (i < n) {
        while (i < n && (line[i] == ' ' || line[i] == '\t')) ++i;
        if (i >= n) break;
        size_t ks = i;
        while (i < n && line[i] != '=' && line[i] != ' ' && line[i] != '\t') ++i;
        std::string key = line.substr(ks, i - ks);
        if (i < n && line[i] == '=') {
            ++i;
            std::string val;
            if (i < n && (line[i] == '"' || line[i] == '\'')) {
                char q = line[i++];
                while (i < n && line[i] != q) {
                    if (line[i] == '\\' && i + 1 < n && line[i + 1] == q) { val.push_back(q); i += 2; continue; }
                    val.push_back(line[i++]);
                }
                if (i < n) ++i;
            } else {
                size_t vs = i;
                while (i < n && line[i] != ' ' && line[i] != '\t') ++i;
                val = line.substr(vs, i - vs);
            }
            t.kv[key] = val;
        } else if (!key.empty()) {
            t.kv[key] = "";
        }
    }
    return t;
}

void apply_iet_tag(const IetTag& t) {
    if (t.name == "var") {
        auto itn = t.kv.find("name");
        auto its = t.kv.find("system");
        auto itd = t.kv.find("data");
        std::string name = itn != t.kv.end() ? itn->second : "";
        if (its != t.kv.end()) {
            if (its->second == "get_exe_parameter") {
                // no parameters: leaves the variable group absent
            } else if (its->second == "screen_width") {
                var_set(name, std::to_string(g->stage_w));
            } else if (its->second == "screen_height") {
                var_set(name, std::to_string(g->stage_h));
            } else if (its->second == "os") {
                var_set(name, "windows");
            }
        } else if (itd != t.kv.end()) {
            var_set(name, itd->second);
        }
    } else if (t.name == "caption") {
        // ignore
    }
}

// ---------------------------------------------------------------------------
// main loop
// ---------------------------------------------------------------------------

int l_mkdir(lua_State* L) {
    const char* p = lua_tostring(L, 1);
    if (!p) { lua_pushboolean(L, 0); return 1; }
    std::string path = p;
    // create intermediate directories for sdmc paths
    size_t pos = 0;
    bool ok = true;
    while (true) {
        size_t slash = path.find('/', pos);
        if (slash == std::string::npos) break;
        if (slash > 0) ensure_dir(path.substr(0, slash));
        pos = slash + 1;
    }
    ensure_dir(path);
    lua_pushboolean(L, ok);
    return 1;
}

const char* kOsShim =
    "local orig = os.execute\n"
    "os.execute = function(cmd)\n"
    "  local s = tostring(cmd or '')\n"
    "  local p = s:match('^%s*mkdir%s+\"([^\"]+)\"')\n"
    "  if p then return __host_mkdir(p) end\n"
    "  return false\n"
    "end\n";

int boot_and_run() {
    std::string ini;
    if (!read_file(join_path(g->root, "system.ini"), ini)) {
        llog("cannot read system.ini");
        return 1;
    }
    std::string iet_path = join_path(g->root, "system/first.iet");
    std::string iet;
    if (!read_file(iet_path, iet)) {
        llog("cannot read first.iet");
        return 1;
    }

    llog("boot: iet parsed");
    // ---- create the Lua state -------------------------------------------
    lua_State* L = luaL_newstate();
    if (!L) return 1;
    g->L = L;
    luaL_openlibs(L);
    register_engine(L);
    llog("boot: lua state %p", (void*)L);
    lua_pushcfunction(L, l_mkdir);
    lua_setglobal(L, "__host_mkdir");
    run_lua_chunk(kOsShim, "=os_shim");
    std::string chik = "math.randomseed(" + std::to_string((long)time(nullptr)) + ") math.random() math.random()";
    run_lua_chunk(chik, "=seed");

    // ---- collect iet blocks in order ------------------------------------
    struct IetItem { int kind; std::string a; };  // 0=lua chunk, 1=calllua
    std::vector<IetItem> items;
    {
        size_t pos = 0;
        std::string lua_buf;
        bool in_lua = false;
        while (pos <= iet.size()) {
            size_t nl = iet.find('\n', pos);
            std::string line = iet.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
            pos = (nl == std::string::npos) ? iet.size() + 1 : nl + 1;
            std::string s = trim(line);
            if (in_lua) {
                if (s == "[/lua]") {
                    items.push_back({0, lua_buf});
                    lua_buf.clear();
                    in_lua = false;
                    continue;
                }
                lua_buf += line;
                lua_buf += "\n";
                continue;
            }
            if (s == "[lua]") {
                in_lua = true;
                continue;
            }
            if (s.size() >= 2 && s.front() == '[' && s.back() == ']') {
                std::string inner = s.substr(1, s.size() - 2);
                IetTag tag = parse_tag_line(inner);
                if (tag.name == "calllua") {
                    auto it = tag.kv.find("function");
                    if (it != tag.kv.end()) items.push_back({1, it->second});
                } else if (tag.name == "var") {
                    apply_iet_tag(tag);
                }
            }
        }
        if (!lua_buf.empty()) items.push_back({0, lua_buf});
    }

    llog("boot: %d items", (int)items.size());
    // run in order: lua chunks define functions, calllua invokes them
    for (const auto& it : items) {
        if (it.kind == 0) {
            llog("boot: run lua chunk (%d bytes)", (int)it.a.size());
            run_lua_chunk(it.a, "=first.iet");
            llog("boot: lua chunk done");
        } else if (it.kind == 1) {
            llog("boot: calllua %s", it.a.c_str());
            call_lua_function(it.a);
            llog("boot: calllua done");
        }
    }

    // ---- frame loop -----------------------------------------------------
    run_lua_chunk(kQuickHelpers, "=quick_helpers");
    if (trace_on()) run_lua_chunk("TRACE_NAV=true", "=trace");
#ifndef __SWITCH__
    open_controller();
#endif
    while (g->running) {
        Uint32 frame_start = SDL_GetTicks();
        double pt0 = pf_ms();
        poll_events();
        controller_stick_update();
#ifdef __SWITCH__
        switch_pad_poll();
#endif
        double pt1 = pf_ms();
        g->pf_ev += pt1 - pt0;

        // input edges
        for (int k = 0; k < 256; ++k) {
            g->key_edge_down[k] = g->key_down[k] && !g->key_prev[k];
            g->key_edge_up[k] = !g->key_down[k] && g->key_prev[k];
        }

        audio_update();
        for (auto& n : g->finished_notes) {
            if (n.id == "rl_bgm") { invoke_lua_callback(g->bgm); }
            else { Track* t = find_track(n.id); if (t) invoke_lua_callback(*t); }
        }
        g->finished_notes.clear();
        double pt2 = pf_ms();
        g->pf_audio += pt2 - pt1;

        // video playback progress
        if (g->video_playing) {
            Uint32 now = SDL_GetTicks();
            bool skip = g->video_skippable && (g->key_edge_down[1] || g->override_key[1] != 0);
            if (skip || now - g->video_start >= g->video_ms) {
                g->video_playing = false;
                llog("video finished");
            }
        }

        if (!g->on_enter_frame.empty()) {
            call_lua_function(g->on_enter_frame);
        }
        g->override_key.clear();
        double pt3 = pf_ms();
        g->pf_lua += pt3 - pt2;

        // wheel keys are single-frame edges
        if (g->key_down[136]) g->key_down[136] = false;
        if (g->key_down[137]) g->key_down[137] = false;

        for (int k = 0; k < 256; ++k) g->key_prev[k] = g->key_down[k];

        if (g->dirty || g->trans_active || g->video_playing) {
            render_scene();
            g->dirty = false;
        }
        double pt4 = pf_ms();
        g->pf_render += pt4 - pt3;

        // frame pacing: target 16.67ms per frame when vsync is not blocking
        {
            double el = pf_ms() - pt0;
            if (el < 15.5) { SDL_Delay((Uint32)(15.5 - el)); }
            g->pf_wait += pf_ms() - pt4;
        }
        g->frame++;
        g->pf_frames++;
        if (g->frame % 120 == 0) {
            int n = g->pf_frames > 0 ? g->pf_frames : 1;
            llog("frames=%d layers=%d vars=%d glyphs=%d perf(ms/frame): ev=%.2f audio=%.2f lua=%.2f render=%.2f wait=%.2f total=%.1f",
                 g->frame, (int)g->layers.size(), (int)g->vars.size(), (int)g->glyphs.size(),
                 g->pf_ev / n, g->pf_audio / n, g->pf_lua / n, g->pf_render / n, g->pf_wait / n,
                 (g->pf_ev + g->pf_audio + g->pf_lua + g->pf_render + g->pf_wait) / n);
            {
                std::vector<std::pair<double, std::string>> top;
                for (auto& kv : g->fn_time) top.push_back({kv.second, kv.first});
                std::sort(top.begin(), top.end(), [](auto& a, auto& b) { return a.first > b.first; });
                std::string s = "perf fn:";
                for (size_t i = 0; i < top.size() && i < 4; ++i) {
                    char b[128];
                    std::snprintf(b, sizeof(b), " %s=%.2f", top[i].second.c_str(), top[i].first / n);
                    s += b;
                }
                llog("%s | file=%lld exists=%lld var=%lld", s.c_str(), g->cnt_file, g->cnt_exists, g->cnt_var);
            }
            g->pf_ev = g->pf_audio = g->pf_lua = g->pf_render = g->pf_wait = 0;
            g->pf_frames = 0;
            g->fn_time.clear();
            g->cnt_file = g->cnt_exists = g->cnt_var = 0;
        }
    }
    return 0;
}

}  // namespace

bool lua_host_applicable(const std::string& root) {
    if (root.empty()) return false;
    std::string ini = join_path(root, "system.ini");
    std::string iet = join_path(root, "system/first.iet");
    if (!file_exists(ini) || !file_exists(iet)) return false;
    std::string data;
    if (!read_file(iet, data)) return false;
    return data.find("[lua]") != std::string::npos;
}

void lua_host_set_args(int argc, char** argv) {
    g_exe_args_pending.clear();
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a.size() < 2 || (a[0] != '/' && a[0] != '-')) continue;
        size_t s = 0;
        while (s < a.size() && (a[s] == '/' || a[s] == '-')) ++s;
        std::string name = a.substr(s);
        if (name.empty()) continue;
        std::string value = "1";
        if (i + 1 < argc) {
            std::string nx = argv[i + 1];
            if (!(nx.size() > 1 && (nx[0] == '/' || nx[0] == '-'))) {
                value = nx;
                ++i;
            }
        }
        g_exe_args_pending[name] = value;
    }
}

int run_lua_host(const std::string& root, int window_w, int window_h) {
    Host host;
    g = &host;
    host.exe_args = g_exe_args_pending;
    host.root = root;
    host.stage_w = 2560;
    host.stage_h = 1920;
    host.start_ms = SDL_GetTicks();
    std::srand((unsigned)time(nullptr));

#ifdef __SWITCH__
    g_log_path = "sdmc:/artemis_lua.log";
    ensure_dir("sdmc:/switch");
    ensure_dir("sdmc:/switch/kudwafter");
    change_dir("sdmc:/switch/kudwafter");
    ensure_dir("savedata-ns2x");
#else
    g_log_path = "lua_host.log";
    ensure_dir("savedata-ns2x");
#endif
    g_log = std::fopen(g_log_path.c_str(), "w");
    llog("=== LuaHost start root=%s ===", root.c_str());
    if (const char* sd = std::getenv("LUAHOST_SHOT_DIR")) {
        host.shot_dir = sd;
        ensure_dir(host.shot_dir);
    }
    if (const char* se = std::getenv("LUAHOST_SHOT_EVERY")) host.shot_every = std::atoi(se);
    if (const char* sm = std::getenv("LUAHOST_SHOT_MAX")) host.shot_max = std::atoi(sm);

    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "1");
    SDL_SetHint(SDL_HINT_TOUCH_MOUSE_EVENTS, "0");
#ifdef __SWITCH__
    // SDL_WINDOW_OPENGL is required by the Switch SDL2 video driver to create
    // a GLES context; without it SDL_CreateRenderer falls back to the software
    // renderer, which is unusably slow on the console's CPU.
    host.window = SDL_CreateWindow("Kud Wafter", 0, 0, 1280, 720, SDL_WINDOW_FULLSCREEN | SDL_WINDOW_OPENGL);
#else
    int ww = window_w > 0 ? window_w : 960;
    int wh = window_h > 0 ? window_h : 720;
    host.window = SDL_CreateWindow("Kud Wafter", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                   ww, wh, SDL_WINDOW_RESIZABLE | SDL_WINDOW_OPENGL);
#endif
    if (!host.window) {
        llog("SDL_CreateWindow failed: %s", SDL_GetError());
        return 1;
    }
    llog("window created videodriver=%s", SDL_GetCurrentVideoDriver());
    {
        int nd = SDL_GetNumRenderDrivers();
        std::string names;
        for (int i = 0; i < nd; ++i) {
            SDL_RendererInfo ri;
            if (SDL_GetRenderDriverInfo(i, &ri) == 0) { names += ri.name; names += " "; }
        }
        llog("render drivers (%d): %s", nd, names.c_str());
    }
    // Prefer explicit accelerated drivers (looked up by driver name, since the
    // SDL_CreateRenderer index is a position in the driver list).
    {
        static const char* prefer[] = {"opengles2", "opengl", "opengles", nullptr};
        int nd = SDL_GetNumRenderDrivers();
        for (int pi = 0; prefer[pi] && !host.renderer; ++pi) {
            for (int i = 0; i < nd && !host.renderer; ++i) {
                SDL_RendererInfo ri;
                if (SDL_GetRenderDriverInfo(i, &ri) != 0 || !ri.name) continue;
                if (std::strcmp(ri.name, prefer[pi]) != 0) continue;
                host.renderer = SDL_CreateRenderer(host.window, i, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
                if (!host.renderer) host.renderer = SDL_CreateRenderer(host.window, i, SDL_RENDERER_ACCELERATED);
                llog("renderer try '%s' (index %d): %s", prefer[pi], i, host.renderer ? "ok" : SDL_GetError());
            }
        }
    }
    if (!host.renderer) {
        host.renderer = SDL_CreateRenderer(host.window, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
        if (!host.renderer) host.renderer = SDL_CreateRenderer(host.window, -1, SDL_RENDERER_ACCELERATED);
        if (!host.renderer) host.renderer = SDL_CreateRenderer(host.window, -1, 0);
    }
    if (!host.renderer) {
        llog("SDL_CreateRenderer failed: %s", SDL_GetError());
        SDL_DestroyWindow(host.window);
        return 1;
    }
    {
        SDL_RendererInfo ri;
        std::memset(&ri, 0, sizeof(ri));
        if (SDL_GetRendererInfo(host.renderer, &ri) == 0) {
            llog("renderer in use: name=%s flags=0x%x %s max_tex=%dx%d", ri.name ? ri.name : "?",
                 (unsigned)ri.flags, (ri.flags & SDL_RENDERER_SOFTWARE) ? "SOFTWARE!" : "accelerated",
                 (int)ri.max_texture_width, (int)ri.max_texture_height);
            if (ri.flags & SDL_RENDERER_SOFTWARE) {
                llog("WARNING: software renderer selected; performance will be poor");
                SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "0");
            }
        }
    }
    SDL_RenderSetLogicalSize(host.renderer, kCanvasW, kCanvasH);
    llog("renderer created");

    host.canvas = SDL_CreateTexture(host.renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_TARGET,
                                    kCanvasW, kCanvasH);
    if (host.canvas) SDL_SetTextureBlendMode(host.canvas, SDL_BLENDMODE_BLEND);
    {
        SDL_Surface* s = SDL_CreateRGBSurfaceWithFormat(0, 1, 1, 32, SDL_PIXELFORMAT_ABGR8888);
        if (s) {
            SDL_FillRect(s, nullptr, SDL_MapRGBA(s->format, 255, 255, 255, 255));
            host.white = SDL_CreateTextureFromSurface(host.renderer, s);
            SDL_FreeSurface(s);
            if (host.white) SDL_SetTextureBlendMode(host.white, SDL_BLENDMODE_BLEND);
        }
    }

    // ---- audio -----------------------------------------------------------
    llog("canvas ready");
    int mix_flags = Mix_Init(MIX_INIT_OGG);
    if (!(mix_flags & MIX_INIT_OGG)) llog("SDL_mixer OGG support unavailable: %s", Mix_GetError());
    if (Mix_OpenAudio(48000, MIX_DEFAULT_FORMAT, 2, 2048) == 0) {
        host.audio_ok = true;
        Mix_AllocateChannels(16);
        Mix_ChannelFinished(channel_finished_cb);
        Mix_HookMusicFinished(music_finished_cb);
    } else {
        llog("Mix_OpenAudio failed: %s", Mix_GetError());
    }

    llog("audio ok=%d", (int)host.audio_ok);
    int rc = boot_and_run();

    if (host.L) lua_close(host.L);
    if (host.pad) SDL_GameControllerClose(host.pad);
    if (host.audio_ok) {
        Mix_HaltMusic();
        Mix_HaltChannel(-1);
        Mix_HookMusicFinished(nullptr);
        Mix_CloseAudio();
    }
    Mix_Quit();
    SDL_DestroyRenderer(host.renderer);
    SDL_DestroyWindow(host.window);
    if (g_log) { std::fclose(g_log); g_log = nullptr; }
    g = nullptr;
    return rc;
}

}  // namespace artc
