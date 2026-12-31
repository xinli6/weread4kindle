#include "render/font_engine.hpp"
#include "core/log.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <sys/stat.h>

#ifdef HAVE_FREETYPE
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_SYNTHESIS_H
#endif

namespace wr {

uint32_t utf8_next(const std::string& s, size_t& pos) {
    if (pos >= s.size()) return 0;
    unsigned char c = static_cast<unsigned char>(s[pos]);
    if (c < 0x80) {
        ++pos;
        return c;
    }
    uint32_t cp = 0;
    int extra = 0;
    if ((c & 0xE0) == 0xC0)      { cp = c & 0x1F; extra = 1; }
    else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; extra = 2; }
    else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; extra = 3; }
    else { ++pos; return 0xFFFD; }
    ++pos;
    for (int i = 0; i < extra && pos < s.size(); ++i) {
        unsigned char cc = static_cast<unsigned char>(s[pos]);
        if ((cc & 0xC0) != 0x80) break;
        cp = (cp << 6) | (cc & 0x3F);
        ++pos;
    }
    return cp;
}

namespace {

#ifdef HAVE_FREETYPE
bool file_exists(const std::string& p) {
    struct stat st{};
    return !p.empty() && ::stat(p.c_str(), &st) == 0;
}
#endif

// Compact 5x7 ASCII fallback bitmap for host simulator when FreeType2 is not installed
const uint8_t* fallback_glyph_5x7(char c) {
    static const uint8_t kBlank[7] = {0,0,0,0,0,0,0};
    static const uint8_t kBox[7]   = {0x1F,0x11,0x11,0x11,0x11,0x11,0x1F};
    if (c == ' ') return kBlank;
    return kBox;
}

} // namespace

FontEngine::FontEngine() = default;
FontEngine::~FontEngine() { shutdown(); }

bool FontEngine::init(const std::string& preferred_font_path) {
#ifdef HAVE_FREETYPE
    FT_Library lib = nullptr;
    if (FT_Init_FreeType(&lib) != 0) {
        log_error("FontEngine", "FT_Init_FreeType failed");
        return false;
    }
    ft_lib_ = lib;

    std::vector<std::string> candidates;
    if (!preferred_font_path.empty()) candidates.push_back(preferred_font_path);
    // Kindle Voyage built-in & user CJK fonts
    candidates.push_back("/mnt/us/weread4kindle/font.ttf");
    candidates.push_back("/mnt/us/weread4kindle/font.otf");
    candidates.push_back("/mnt/us/fonts/SongTi.ttf");
    candidates.push_back("/usr/java/lib/fonts/STSongMedium.ttf");
    candidates.push_back("/usr/java/lib/fonts/SongTi.ttf");
    candidates.push_back("/usr/java/lib/fonts/MYingHei_B_18030.ttf");
    candidates.push_back("/usr/java/lib/fonts/MHeiM18030_E.ttf");
    candidates.push_back("/usr/java/lib/fonts/Code2000.ttf");
    candidates.push_back("/usr/java/lib/fonts/Caecilia_LT_65_Medium.ttf");
    // macOS / Linux host fonts
    candidates.push_back("/System/Library/Fonts/STHeiti Medium.ttc");
    candidates.push_back("/System/Library/Fonts/PingFang.ttc");
    candidates.push_back("/usr/share/fonts/opentype/noto/NotoSerifCJK-Regular.ttc");
    candidates.push_back("/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf");

    for (const auto& path : candidates) {
        if (!file_exists(path)) continue;
        FT_Face face = nullptr;
        if (FT_New_Face(lib, path.c_str(), 0, &face) == 0) {
            ft_face_ = face;
            loaded_path_ = path;
            log_info("FontEngine", "Loaded FreeType font: " + path);
            break;
        }
    }
    if (!ft_face_) {
        log_warn("FontEngine", "No FreeType font found; using fallback metrics");
        return false;
    }

    // Fallback faces (IPA phonetics / rare CJK) are loaded lazily on first missing glyph
    // so cold startup stays instant and uses zero extra RAM during normal Chinese reading.
    fallbacks_loaded_ = false;
    return true;
#else
    (void)preferred_font_path;
    log_warn("FontEngine", "Built without FreeType2 (simulator fallback mode)");
    return true;
#endif
}

#ifdef HAVE_FREETYPE
void FontEngine::ensure_fallbacks_loaded() {
    if (fallbacks_loaded_ || !ft_lib_) return;
    fallbacks_loaded_ = true;
    FT_Library lib = static_cast<FT_Library>(ft_lib_);
    const std::vector<std::string> fb_candidates = {
        "/usr/java/lib/fonts/Code2000.ttf",
        "/usr/java/lib/fonts/Bookerly-Regular.ttf",
        "/usr/java/lib/fonts/Amazon-Ember-Regular.ttf",
        "/usr/java/lib/fonts/Caecilia_LT_65_Medium.ttf",
        "/mnt/us/koreader/fonts/noto/NotoSans-Regular.ttf",
        "/mnt/us/koreader/fonts/freefont/FreeSerif.ttf",
        "/usr/java/lib/fonts/MYingHei_B_18030.ttf",
        "/usr/java/lib/fonts/STSongMedium.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/System/Library/Fonts/Supplemental/Arial Unicode.ttf"
    };
    for (const auto& path : fb_candidates) {
        if (path == loaded_path_ || !file_exists(path)) continue;
        FT_Face fb = nullptr;
        if (FT_New_Face(lib, path.c_str(), 0, &fb) == 0) {
            ft_fallbacks_.push_back(fb);
            log_info("FontEngine", "Loaded fallback font: " + path);
            if (ft_fallbacks_.size() >= 4) break;
        }
    }
}
#endif

bool FontEngine::reload(const std::string& font_path) {
    shutdown();
    return init(font_path);
}

void FontEngine::shutdown() {
    lru_map_.clear();
    lru_list_.clear();
#ifdef HAVE_FREETYPE
    for (void* fb : ft_fallbacks_) {
        if (fb) FT_Done_Face(static_cast<FT_Face>(fb));
    }
    ft_fallbacks_.clear();
    fallbacks_loaded_ = false;
    if (ft_face_) {
        FT_Done_Face(static_cast<FT_Face>(ft_face_));
        ft_face_ = nullptr;
    }
    current_px_ = 0;
    if (ft_lib_) {
        FT_Done_FreeType(static_cast<FT_Library>(ft_lib_));
        ft_lib_ = nullptr;
    }
#endif
}

GlyphBitmap FontEngine::rasterize(uint32_t cp, int px, bool bold) {
    GlyphBitmap g;
#ifdef HAVE_FREETYPE
    if (ft_face_) {
        FT_Face face = static_cast<FT_Face>(ft_face_);
        FT_UInt gidx = FT_Get_Char_Index(face, cp);
        bool using_fallback = false;
        if (gidx == 0) {
            ensure_fallbacks_loaded();
            for (void* fb_ptr : ft_fallbacks_) {
                FT_Face fb = static_cast<FT_Face>(fb_ptr);
                FT_UInt fidx = FT_Get_Char_Index(fb, cp);
                if (fidx != 0) {
                    face = fb;
                    gidx = fidx;
                    using_fallback = true;
                    break;
                }
            }
        }
        if (using_fallback) {
            FT_Set_Pixel_Sizes(face, 0, static_cast<FT_UInt>(px));
        } else if (current_px_ != px) {
            FT_Set_Pixel_Sizes(face, 0, static_cast<FT_UInt>(px));
            current_px_ = px;
        }
        if (FT_Load_Glyph(face, gidx, FT_LOAD_DEFAULT | FT_LOAD_TARGET_NORMAL) == 0) {
            if (bold) {
                FT_GlyphSlot_Embolden(face->glyph);
            }
            if (FT_Render_Glyph(face->glyph, FT_RENDER_MODE_NORMAL) == 0) {
                FT_GlyphSlot slot = face->glyph;
                g.width = static_cast<int>(slot->bitmap.width);
                g.height = static_cast<int>(slot->bitmap.rows);
                g.bearing_x = slot->bitmap_left;
                g.bearing_y = slot->bitmap_top;
                g.advance_x = static_cast<int>(slot->advance.x >> 6);
                g.alpha.resize(static_cast<size_t>(g.width) * g.height);
                // E-Ink contrast & ink-blackness boost: deepen anti-aliased strokes so CJK text
                // renders crisp, bold, and pure black on 300PPI E-Ink Carta instead of washed-out gray.
                static uint8_t kEinkGamma[256] = {};
                static bool kGammaInit = false;
                if (!kGammaInit) {
                    for (int i = 0; i < 256; ++i) {
                        if (i < 24) {
                            kEinkGamma[i] = 0;
                        } else if (i >= 175) {
                            kEinkGamma[i] = 255;
                        } else {
                            double norm = (i - 24) / 151.0;
                            int v = static_cast<int>(std::pow(norm, 0.58) * 255.0 + 0.5);
                            kEinkGamma[i] = static_cast<uint8_t>(std::clamp(v, 0, 255));
                        }
                    }
                    kGammaInit = true;
                }
                for (int r = 0; r < g.height; ++r) {
                    const uint8_t* src = slot->bitmap.buffer + static_cast<size_t>(r) * slot->bitmap.pitch;
                    uint8_t* dst = g.alpha.data() + static_cast<size_t>(r) * g.width;
                    for (int c = 0; c < g.width; ++c) {
                        dst[c] = kEinkGamma[src[c]];
                    }
                }
                return g;
            }
        }
    }
#endif
    (void)bold;
    // Fallback metrics & simple bitmap for host simulator without FreeType
    bool is_wide = (cp >= 0x2E80);
    g.advance_x = is_wide ? px : std::max(6, (px * 6) / 10);
    g.width = std::max(4, g.advance_x - 4);
    g.height = std::max(6, (px * 7) / 10);
    g.bearing_x = 2;
    g.bearing_y = g.height;
    g.alpha.assign(static_cast<size_t>(g.width) * g.height, 0);
    if (cp > 0x20) {
        const uint8_t* bits = fallback_glyph_5x7(cp < 128 ? static_cast<char>(cp) : '#');
        for (int y = 0; y < g.height; ++y) {
            int sy = (y * 7) / g.height;
            for (int x = 0; x < g.width; ++x) {
                int sx = (x * 5) / g.width;
                if ((bits[sy] >> (4 - sx)) & 1) {
                    g.alpha[static_cast<size_t>(y) * g.width + x] = 220;
                }
            }
        }
    }
    return g;
}

const GlyphBitmap& FontEngine::get_glyph(uint32_t codepoint, int pixel_size, bool bold) {
    CacheKey key{codepoint, pixel_size, bold};
    auto it = lru_map_.find(key);
    if (it != lru_map_.end()) {
        lru_list_.splice(lru_list_.begin(), lru_list_, it->second);
        return it->second->second;
    }
    if (lru_list_.size() >= kMaxCachedGlyphs) {
        auto last = lru_list_.end();
        --last;
        lru_map_.erase(last->first);
        lru_list_.pop_back();
    }
    lru_list_.emplace_front(key, rasterize(codepoint, pixel_size, bold));
    lru_map_[key] = lru_list_.begin();
    return lru_list_.front().second;
}

int FontEngine::measure_width(const std::string& utf8, int pixel_size, bool initial_bold) {
    size_t pos = 0;
    int w = 0;
    bool cur_bold = initial_bold;
    while (pos < utf8.size()) {
        uint32_t cp = utf8_next(utf8, pos);
        if (cp == 0) break;
        if (cp == kStyleBoldOn)  { cur_bold = true; continue; }
        if (cp == kStyleBoldOff) { cur_bold = false; continue; }
        w += get_glyph(cp, pixel_size, cur_bold).advance_x;
    }
    return w;
}

int FontEngine::draw_text(Canvas& canvas, int x, int baseline_y, const std::string& utf8,
                          int pixel_size, uint8_t gray, bool initial_bold) {
    size_t pos = 0;
    int pen_x = x;
    bool cur_bold = initial_bold;
    while (pos < utf8.size()) {
        uint32_t cp = utf8_next(utf8, pos);
        if (cp == 0) break;
        if (cp == kStyleBoldOn)  { cur_bold = true; continue; }
        if (cp == kStyleBoldOff) { cur_bold = false; continue; }
        const GlyphBitmap& g = get_glyph(cp, pixel_size, cur_bold);
        if (g.width > 0 && g.height > 0) {
            canvas.blit_alpha(pen_x + g.bearing_x, baseline_y - g.bearing_y,
                              g.width, g.height, g.alpha.data(), gray);
        }
        pen_x += g.advance_x;
    }
    return pen_x;
}

void FontEngine::draw_text_clipped(Canvas& canvas, int x, int baseline_y, int max_width,
                                   const std::string& utf8, int pixel_size, uint8_t gray,
                                   bool initial_bold) {
    if (measure_width(utf8, pixel_size, initial_bold) <= max_width) {
        draw_text(canvas, x, baseline_y, utf8, pixel_size, gray, initial_bold);
        return;
    }
    int ell_w = measure_width("...", pixel_size, false);
    int limit = std::max(0, max_width - ell_w);
    size_t pos = 0;
    int pen_x = x;
    bool cur_bold = initial_bold;
    while (pos < utf8.size()) {
        uint32_t cp = utf8_next(utf8, pos);
        if (cp == 0) break;
        if (cp == kStyleBoldOn)  { cur_bold = true; continue; }
        if (cp == kStyleBoldOff) { cur_bold = false; continue; }
        const GlyphBitmap& g = get_glyph(cp, pixel_size, cur_bold);
        if (pen_x - x + g.advance_x > limit) break;
        if (g.width > 0 && g.height > 0) {
            canvas.blit_alpha(pen_x + g.bearing_x, baseline_y - g.bearing_y,
                              g.width, g.height, g.alpha.data(), gray);
        }
        pen_x += g.advance_x;
    }
    draw_text(canvas, pen_x, baseline_y, "...", pixel_size, gray, false);
}

} // namespace wr
