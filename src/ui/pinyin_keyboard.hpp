#pragma once
#include "render/canvas.hpp"
#include "render/font_engine.hpp"
#include "ui/pinyin_engine.hpp"
#include <string>
#include <vector>

namespace wr {

enum class KbEvent {
    None,
    ComposingChanged, // Only input bar + pinyin preview + candidate strip changed (fast DU partial refresh!)
    TextChanged,      // Committed text changed (word chosen, ASCII typed, cleared, deleted)
    ModeChanged,      // Switched QWERTY / Shift / 123 Symbols panel (redraw keyboard)
    Submit,           // Primary action tapped (搜索 / 发布)
    Dismiss           // Secondary dismiss tapped (收起)
};

// Unified E-Ink Pinyin keyboard shared across Bookstore Search, In-Book Search, and Write Thought.
// Features:
// - Segmented pinyin preview strip with 1-tap raw English commit (mixed Chinese/English input)
// - Adaptive variable-width candidate bar (no wasted 1./2./3. prefixes, zero truncation on long words)
// - Word frequency memory + AOSP next-word predictions + partial multi-syllable prefix commit
// - Dedicated 123 / Chinese punctuation symbol layer
class PinyinKeyboard {
public:
    static constexpr int kHeight = 640;
    static constexpr int kTopStripHeight = 126; // Pinyin preview (40) + candidate bar (84) + borders

    PinyinKeyboard(PinyinEngine& pinyin, FontEngine& font);

    // Configure labels for bottom-right buttons (e.g. "收起"/"搜索" or "，"/"发布").
    void configure(const std::string& submit_label, const std::string& secondary_label, bool secondary_inserts_comma);

    void reset(bool keep_mode = true);
    void clear_composing();

    // Commit any in-progress raw pinyin (e.g. when user taps top Search button outside keyboard).
    bool flush_composing(std::string& text);

    // Handle a tap at (x, y) on a screen of dimensions (W, H).
    KbEvent handle_tap(int x, int y, int W, int H, std::string& text);

    // Render full keyboard at [0, H - kHeight, W, kHeight].
    void render(Canvas& canvas) const;

    // Render ONLY the top preview + candidate strip [0, H - kHeight, W, kTopStripHeight] for < 80ms DU refresh!
    void render_top_strip(Canvas& canvas) const;

    const std::string& raw_pinyin() const { return raw_pinyin_; }
    const std::string& segmented_pinyin() const { return seg_pinyin_; }
    bool has_composing() const { return !raw_pinyin_.empty(); }
    bool is_chinese_mode() const { return mode_ == Mode::Chinese; }

private:
    enum class Mode { Chinese, English, Symbols };

    struct CandChip {
        int x0 = 0;
        int x1 = 0;
        int cand_idx = 0;
    };

    void update_pinyin_candidates();
    void update_predictions(const std::string& committed_text);
    void layout_visible_candidates(int W) const;
    static void pop_utf8_char(std::string& s);

    PinyinEngine& pinyin_;
    FontEngine& font_;

    std::string submit_label_ = "搜索";
    std::string secondary_label_ = "收起";
    bool secondary_inserts_comma_ = false;

    Mode mode_ = Mode::Chinese;
    Mode prev_alpha_mode_ = Mode::Chinese;
    bool shift_on_ = false;

    std::string raw_pinyin_;
    std::string seg_pinyin_;
    std::vector<std::string> candidates_;
    bool showing_predictions_ = false;

    int page_start_ = 0;
    std::vector<int> page_history_;
    mutable int next_page_start_ = 0;
    mutable std::vector<CandChip> visible_chips_;
};

} // namespace wr
