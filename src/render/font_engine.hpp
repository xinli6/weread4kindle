#pragma once
#include "render/canvas.hpp"
#include <cstdint>
#include <list>
#include <string>
#include <unordered_map>
#include <vector>

namespace wr {

struct GlyphBitmap {
    int width = 0;
    int height = 0;
    int bearing_x = 0;
    int bearing_y = 0;
    int advance_x = 0;
    std::vector<uint8_t> alpha;
};

// Inline rich-text style control markers (zero-width inside UTF-8 strings)
constexpr uint32_t kStyleBoldOn  = 0x01;
constexpr uint32_t kStyleBoldOff = 0x02;

// Decode one UTF-8 codepoint starting at `pos` and advance `pos`.
uint32_t utf8_next(const std::string& s, size_t& pos);

class FontEngine {
public:
    FontEngine();
    ~FontEngine();

    bool init(const std::string& preferred_font_path = "");
    bool reload(const std::string& font_path);
    void shutdown();

    const GlyphBitmap& get_glyph(uint32_t codepoint, int pixel_size, bool bold = false);
    int measure_width(const std::string& utf8, int pixel_size, bool initial_bold = false);
    int line_height(int pixel_size) const { return static_cast<int>(pixel_size * 1.25f); }

    // Draw UTF-8 string at (x, baseline_y). Supports inline \x01/\x02 bold markers.
    int draw_text(Canvas& canvas, int x, int baseline_y, const std::string& utf8,
                  int pixel_size, uint8_t gray = 0, bool initial_bold = false);

    // Draw UTF-8 string clipped to max_width with "..." ellipsis if needed.
    void draw_text_clipped(Canvas& canvas, int x, int baseline_y, int max_width,
                           const std::string& utf8, int pixel_size, uint8_t gray = 0,
                           bool initial_bold = false);

    const std::string& loaded_font_path() const { return loaded_path_; }

private:
    struct CacheKey {
        uint32_t cp;
        int px;
        bool bold;
        bool operator==(const CacheKey& o) const { return cp == o.cp && px == o.px && bold == o.bold; }
    };
    struct CacheKeyHash {
        size_t operator()(const CacheKey& k) const {
            return (static_cast<size_t>(k.cp) << 9) ^ (static_cast<size_t>(k.px) << 1) ^ (k.bold ? 1u : 0u);
        }
    };

    GlyphBitmap rasterize(uint32_t cp, int px, bool bold);

#ifdef HAVE_FREETYPE
    void ensure_fallbacks_loaded();
    void* ft_lib_ = nullptr;
    void* ft_face_ = nullptr;
    std::vector<void*> ft_fallbacks_;
    bool fallbacks_loaded_ = false;
    int current_px_ = 0;
#endif
    std::string loaded_path_;

    static constexpr size_t kMaxCachedGlyphs = 4096;
    std::list<std::pair<CacheKey, GlyphBitmap>> lru_list_;
    std::unordered_map<CacheKey, std::list<std::pair<CacheKey, GlyphBitmap>>::iterator, CacheKeyHash> lru_map_;
};

} // namespace wr
