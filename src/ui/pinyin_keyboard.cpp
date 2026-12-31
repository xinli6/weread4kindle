#include "ui/pinyin_keyboard.hpp"
#include <algorithm>
#include <cctype>

namespace wr {

namespace {

static const char* kRow0[10] = {"q","w","e","r","t","y","u","i","o","p"};
static const char* kRow1[9]  = {"a","s","d","f","g","h","j","k","l"};
static const char* kRow2[7]  = {"z","x","c","v","b","n","m"};

static const char* kSymRow0[10] = {"1","2","3","4","5","6","7","8","9","0"};
static const char* kSymRow1[10] = {"，","。","！","？","；","：","“","”","（","）"};
static const char* kSymRow2[7]  = {"《","》","—","…","·","、","-"};

} // namespace

PinyinKeyboard::PinyinKeyboard(PinyinEngine& pinyin, FontEngine& font)
    : pinyin_(pinyin), font_(font) {}

void PinyinKeyboard::configure(const std::string& submit_label,
                               const std::string& secondary_label,
                               bool secondary_inserts_comma) {
    submit_label_ = submit_label;
    secondary_label_ = secondary_label;
    secondary_inserts_comma_ = secondary_inserts_comma;
}

void PinyinKeyboard::reset(bool keep_mode) {
    if (!keep_mode) {
        mode_ = Mode::Chinese;
        prev_alpha_mode_ = Mode::Chinese;
    } else if (mode_ == Mode::Symbols) {
        mode_ = prev_alpha_mode_;
    }
    shift_on_ = false;
    clear_composing();
}

void PinyinKeyboard::clear_composing() {
    raw_pinyin_.clear();
    seg_pinyin_.clear();
    candidates_.clear();
    showing_predictions_ = false;
    page_start_ = 0;
    page_history_.clear();
    next_page_start_ = 0;
    visible_chips_.clear();
}

bool PinyinKeyboard::flush_composing(std::string& text) {
    if (raw_pinyin_.empty()) return false;
    if (mode_ == Mode::Chinese && !showing_predictions_ && !candidates_.empty()) {
        pinyin_.record_selection(raw_pinyin_, candidates_[0]);
        text += candidates_[0];
    } else {
        text += raw_pinyin_;
    }
    clear_composing();
    return true;
}

void PinyinKeyboard::pop_utf8_char(std::string& s) {
    if (s.empty()) return;
    size_t i = s.size() - 1;
    while (i > 0 && (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80) --i;
    s.erase(i);
}

void PinyinKeyboard::update_pinyin_candidates() {
    page_start_ = 0;
    page_history_.clear();
    showing_predictions_ = false;
    if (mode_ == Mode::Chinese && !raw_pinyin_.empty()) {
        pinyin_.query(raw_pinyin_, seg_pinyin_, candidates_, 48);
    } else {
        seg_pinyin_.clear();
        candidates_.clear();
    }
}

void PinyinKeyboard::update_predictions(const std::string& committed_text) {
    page_start_ = 0;
    page_history_.clear();
    seg_pinyin_.clear();
    candidates_.clear();
    showing_predictions_ = false;
    if (mode_ == Mode::Chinese && !committed_text.empty()) {
        pinyin_.predict(committed_text, candidates_, 24);
        if (!candidates_.empty()) {
            showing_predictions_ = true;
        }
    }
}

void PinyinKeyboard::layout_visible_candidates(int W) const {
    visible_chips_.clear();
    next_page_start_ = page_start_;
    if (candidates_.empty()) return;

    const int left_x = 52;
    const int right_x = W - 52;
    int cx = left_x;
    int idx = std::clamp(page_start_, 0, static_cast<int>(candidates_.size()) - 1);

    while (idx < static_cast<int>(candidates_.size())) {
        int tw = font_.measure_width(candidates_[static_cast<size_t>(idx)], 36);
        int cw = std::clamp(tw + 36, 74, std::max(140, right_x - left_x));
        if (!visible_chips_.empty() && cx + cw > right_x) {
            break;
        }
        int x1 = std::min(right_x, cx + cw);
        visible_chips_.push_back({cx, x1, idx});
        cx = x1;
        ++idx;
        if (cx + 74 > right_x) break;
    }
    next_page_start_ = idx;
}

KbEvent PinyinKeyboard::handle_tap(int x, int y, int W, int H, std::string& text) {
    const int top = H - kHeight;
    if (y < top) return KbEvent::None;

    // 1. Pinyin preview strip (top .. top + 40): tap right side to commit raw ASCII verbatim!
    if (y < top + 40) {
        if (!raw_pinyin_.empty() && x >= W - 300) {
            text += raw_pinyin_;
            clear_composing();
            return KbEvent::TextChanged;
        }
        return KbEvent::None;
    }

    // 2. Adaptive candidate strip (top + 40 .. top + 126)
    if (y < top + kTopStripHeight) {
        if (candidates_.empty()) return KbEvent::None;
        layout_visible_candidates(W);
        if (x < 52) {
            if (!page_history_.empty()) {
                page_start_ = page_history_.back();
                page_history_.pop_back();
                return KbEvent::ComposingChanged;
            }
            return KbEvent::None;
        }
        if (x > W - 52) {
            if (next_page_start_ < static_cast<int>(candidates_.size()) && next_page_start_ > page_start_) {
                page_history_.push_back(page_start_);
                page_start_ = next_page_start_;
                return KbEvent::ComposingChanged;
            }
            return KbEvent::None;
        }
        for (const auto& chip : visible_chips_) {
            if (x >= chip.x0 && x <= chip.x1) {
                std::string chosen = candidates_[static_cast<size_t>(chip.cand_idx)];
                if (showing_predictions_) {
                    // User tapped a next-word association!
                    text += chosen;
                    update_predictions(text);
                    return KbEvent::TextChanged;
                }
                // Record frequency memory & support partial multi-syllable prefix commit
                std::string prev_py = raw_pinyin_;
                std::string rem = pinyin_.consume_prefix_pinyin(prev_py, chosen);
                if (rem.empty()) {
                    pinyin_.record_selection(prev_py, chosen);
                } else {
                    size_t consumed_len = prev_py.size() - rem.size();
                    if (consumed_len > 0) {
                        pinyin_.record_selection(prev_py.substr(0, consumed_len), chosen);
                    }
                }
                text += chosen;
                if (!rem.empty()) {
                    raw_pinyin_ = rem;
                    update_pinyin_candidates();
                } else {
                    raw_pinyin_.clear();
                    update_predictions(text);
                }
                return KbEvent::TextChanged;
            }
        }
        return KbEvent::None;
    }

    // 3. Main 3 key rows (top + 132 .. top + 516)
    if (y >= top + 132 && y < top + 516) {
        int row = std::clamp((y - (top + 132)) / 128, 0, 2);

        if (mode_ == Mode::Symbols) {
            if (row == 0) {
                int col = std::clamp((x - 16) * 10 / std::max(1, W - 32), 0, 9);
                text += kSymRow0[col];
                clear_composing();
                return KbEvent::TextChanged;
            } else if (row == 1) {
                int col = std::clamp((x - 16) * 10 / std::max(1, W - 32), 0, 9);
                text += kSymRow1[col];
                clear_composing();
                return KbEvent::TextChanged;
            } else {
                int side_w = (W - 32 - 8 * 8) * 14 / 100;
                int left_end = 16 + side_w + 4;
                int right_start = W - 16 - side_w - 4;
                if (x < left_end) {
                    mode_ = prev_alpha_mode_;
                    return KbEvent::ModeChanged;
                } else if (x >= right_start) {
                    pop_utf8_char(text);
                    clear_composing();
                    return KbEvent::TextChanged;
                } else {
                    int col = std::clamp((x - left_end) * 7 / std::max(1, right_start - left_end), 0, 6);
                    text += kSymRow2[col];
                    clear_composing();
                    return KbEvent::TextChanged;
                }
            }
        }

        // Alpha QWERTY (Chinese or English)
        auto push_letter = [&](char c) -> KbEvent {
            if (mode_ == Mode::Chinese) {
                if (raw_pinyin_.size() < 32) {
                    raw_pinyin_.push_back(c);
                    update_pinyin_candidates();
                    return KbEvent::ComposingChanged;
                }
                return KbEvent::None;
            } else {
                if (shift_on_ && c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
                text.push_back(c);
                return KbEvent::TextChanged;
            }
        };

        if (row == 0) {
            int col = std::clamp((x - 16) * 10 / std::max(1, W - 32), 0, 9);
            return push_letter(kRow0[col][0]);
        } else if (row == 1) {
            int col = std::clamp((x - 56) * 9 / std::max(1, W - 112), 0, 8);
            return push_letter(kRow1[col][0]);
        } else {
            int side_w = (W - 32 - 8 * 8) * 14 / 100;
            int left_end = 16 + side_w + 4;
            int right_start = W - 16 - side_w - 4;
            if (x < left_end) {
                if (mode_ == Mode::Chinese) {
                    if (!raw_pinyin_.empty()) { text += raw_pinyin_; clear_composing(); }
                    mode_ = Mode::English;
                    prev_alpha_mode_ = Mode::English;
                    shift_on_ = true;
                    return KbEvent::ModeChanged;
                } else {
                    shift_on_ = !shift_on_;
                    return KbEvent::ModeChanged;
                }
            } else if (x >= right_start) {
                if (!raw_pinyin_.empty()) {
                    raw_pinyin_.pop_back();
                    if (raw_pinyin_.empty()) update_predictions(text);
                    else update_pinyin_candidates();
                    return KbEvent::ComposingChanged;
                } else {
                    pop_utf8_char(text);
                    clear_composing();
                    return KbEvent::TextChanged;
                }
            } else {
                int col = std::clamp((x - left_end) * 7 / std::max(1, right_start - left_end), 0, 6);
                return push_letter(kRow2[col][0]);
            }
        }
    }

    // 4. Bottom action row (top + 520 .. H): [123] [中/英] [清空] [空格] [收起/，] [搜索/发布]
    int b0 = W * 13 / 100;
    int b1 = W * 14 / 100;
    int b2 = W * 13 / 100;
    int b3 = W * 25 / 100;
    int b4 = W * 14 / 100;
    int x0 = 16;
    int x1 = x0 + b0 + 8;
    int x2 = x1 + b1 + 8;
    int x3 = x2 + b2 + 8;
    int x4 = x3 + b3 + 8;
    int x5 = x4 + b4 + 8;

    if (x < x1) {
        if (mode_ == Mode::Symbols) {
            mode_ = prev_alpha_mode_;
        } else {
            if (!raw_pinyin_.empty()) flush_composing(text);
            prev_alpha_mode_ = mode_;
            mode_ = Mode::Symbols;
        }
        return KbEvent::ModeChanged;
    } else if (x < x2) {
        if (!raw_pinyin_.empty()) { text += raw_pinyin_; clear_composing(); }
        if (mode_ == Mode::Chinese) {
            mode_ = Mode::English;
            prev_alpha_mode_ = Mode::English;
        } else {
            mode_ = Mode::Chinese;
            prev_alpha_mode_ = Mode::Chinese;
            shift_on_ = false;
        }
        return KbEvent::ModeChanged;
    } else if (x < x3) {
        text.clear();
        clear_composing();
        return KbEvent::TextChanged;
    } else if (x < x4) {
        if (mode_ == Mode::Chinese && !raw_pinyin_.empty() && !showing_predictions_ && !candidates_.empty()) {
            std::string chosen = candidates_[0];
            std::string prev_py = raw_pinyin_;
            std::string rem = pinyin_.consume_prefix_pinyin(prev_py, chosen);
            if (rem.empty()) pinyin_.record_selection(prev_py, chosen);
            text += chosen;
            if (!rem.empty()) {
                raw_pinyin_ = rem;
                update_pinyin_candidates();
            } else {
                raw_pinyin_.clear();
                update_predictions(text);
            }
            return KbEvent::TextChanged;
        }
        text.push_back(' ');
        clear_composing();
        return KbEvent::TextChanged;
    } else if (x < x5) {
        if (secondary_inserts_comma_) {
            if (!raw_pinyin_.empty()) flush_composing(text);
            text += "，";
            clear_composing();
            return KbEvent::TextChanged;
        }
        return KbEvent::Dismiss;
    } else {
        if (!raw_pinyin_.empty()) flush_composing(text);
        return KbEvent::Submit;
    }
}

void PinyinKeyboard::render_top_strip(Canvas& canvas) const {
    const int W = canvas.width();
    const int H = canvas.height();
    const int top = H - kHeight;

    // 1. Segmented pinyin / mode preview strip (top .. top + 40)
    canvas.fill_rect(0, top, W, 3, 0);
    canvas.fill_rect(0, top + 3, W, 37, 246);
    if (!raw_pinyin_.empty()) {
        std::string py_lbl = seg_pinyin_.empty() ? raw_pinyin_ : seg_pinyin_;
        font_.draw_text_clipped(canvas, 24, top + 30, W - 320, py_lbl, 24, 0, true);

        // 1-tap raw English commit button on right side
        std::string raw_btn = "英文: " + raw_pinyin_;
        int rw = std::min(264, font_.measure_width(raw_btn, 21) + 24);
        int rx = W - 16 - rw;
        canvas.fill_rect(rx, top + 7, rw, 29, 255);
        canvas.stroke_rect(rx, top + 7, rw, 29, 1, 90);
        font_.draw_text_clipped(canvas, rx + 12, top + 29, rw - 20, raw_btn, 21, 30);
    } else if (showing_predictions_ && !candidates_.empty()) {
        font_.draw_text(canvas, 24, top + 30, "联想词", 22, 85);
    } else if (mode_ == Mode::Symbols) {
        font_.draw_text(canvas, 24, top + 30, "数字与常用标点", 22, 85);
    } else if (mode_ == Mode::English) {
        font_.draw_text(canvas, 24, top + 30, shift_on_ ? "英文大写" : "英文小写", 22, 85);
    } else {
        font_.draw_text(canvas, 24, top + 30, "拼音输入（支持全拼/简拼/模糊音/联想）", 21, 105);
    }
    canvas.draw_hline(0, top + 40, W, 200);

    // 2. Adaptive variable-width candidate bar (top + 41 .. top + 125)
    canvas.fill_rect(0, top + 41, W, 84, 255);
    layout_visible_candidates(W);

    bool has_prev = !page_history_.empty();
    bool has_next = (!candidates_.empty() && next_page_start_ < static_cast<int>(candidates_.size()));
    font_.draw_text(canvas, 16, top + 98, "‹", 42, has_prev ? 0 : 195);
    font_.draw_text(canvas, W - 38, top + 98, "›", 42, has_next ? 0 : 195);

    for (size_t i = 0; i < visible_chips_.size(); ++i) {
        const auto& chip = visible_chips_[i];
        const std::string& word = candidates_[static_cast<size_t>(chip.cand_idx)];
        if (i > 0) canvas.draw_vline(chip.x0, top + 56, 54, 200);
        int tw = font_.measure_width(word, 36);
        int avail = chip.x1 - chip.x0;
        int tx = chip.x0 + std::max(8, (avail - tw) / 2);
        bool is_first = (i == 0 && page_start_ == 0 && !showing_predictions_);
        font_.draw_text_clipped(canvas, tx, top + 96, std::max(40, avail - 12), word, 36, 0, is_first);
    }
    canvas.draw_hline(0, top + 125, W, 120);
}

void PinyinKeyboard::render(Canvas& canvas) const {
    const int W = canvas.width();
    const int H = canvas.height();
    const int top = H - kHeight;

    canvas.fill_rect(0, top, W, kHeight, 240);
    render_top_strip(canvas);

    auto draw_key = [&](int x, int y, int w, int h, const std::string& lbl, int font_px,
                        bool inverted = false, bool fn = false) {
        uint8_t bg = inverted ? 0 : (fn ? 226 : 255);
        uint8_t fg = inverted ? 255 : 0;
        canvas.fill_rect(x, y, w, h, bg);
        canvas.stroke_rect(x, y, w, h, 2, 0);
        int tw = font_.measure_width(lbl, font_px);
        font_.draw_text_clipped(canvas, x + std::max(4, (w - tw) / 2),
                                y + h / 2 + font_px * 35 / 100, std::max(20, w - 8),
                                lbl, font_px, fg, inverted);
    };

    if (mode_ == Mode::Symbols) {
        int kw0 = (W - 32 - 9 * 8) / 10;
        for (int i = 0; i < 10; ++i) {
            draw_key(16 + i * (kw0 + 8), top + 136, kw0, 114, kSymRow0[i], 42);
            draw_key(16 + i * (kw0 + 8), top + 264, kw0, 114, kSymRow1[i], 40);
        }
        int side_w = (W - 32 - 8 * 8) * 14 / 100;
        int kw2 = (W - 32 - 2 * side_w - 8 * 8) / 7;
        draw_key(16, top + 392, side_w, 114, "返回", 32, false, true);
        int r2_x = 16 + side_w + 8;
        for (int i = 0; i < 7; ++i) {
            draw_key(r2_x + i * (kw2 + 8), top + 392, kw2, 114, kSymRow2[i], 40);
        }
        int bk_x = r2_x + 7 * (kw2 + 8);
        draw_key(bk_x, top + 392, W - 16 - bk_x, 114, "退格", 32, false, true);
    } else {
        bool show_upper = (mode_ == Mode::English && shift_on_);
        auto key_label = [&](const char* lower) -> std::string {
            if (show_upper && lower[0] >= 'a' && lower[0] <= 'z') {
                return std::string(1, static_cast<char>(lower[0] - 'a' + 'A'));
            }
            return std::string(lower);
        };

        int kw0 = (W - 32 - 9 * 8) / 10;
        for (int i = 0; i < 10; ++i) {
            draw_key(16 + i * (kw0 + 8), top + 136, kw0, 114, key_label(kRow0[i]), 44);
        }
        int kw1 = (W - 112 - 8 * 8) / 9;
        for (int i = 0; i < 9; ++i) {
            draw_key(56 + i * (kw1 + 8), top + 264, kw1, 114, key_label(kRow1[i]), 44);
        }
        int side_w = (W - 32 - 8 * 8) * 14 / 100;
        int kw2 = (W - 32 - 2 * side_w - 8 * 8) / 7;
        draw_key(16, top + 392, side_w, 114, "大写", 32, show_upper, true);
        int r2_x = 16 + side_w + 8;
        for (int i = 0; i < 7; ++i) {
            draw_key(r2_x + i * (kw2 + 8), top + 392, kw2, 114, key_label(kRow2[i]), 44);
        }
        int bk_x = r2_x + 7 * (kw2 + 8);
        draw_key(bk_x, top + 392, W - 16 - bk_x, 114, "退格", 32, false, true);
    }

    // Bottom action row: [123] [中/英] [清空] [空格] [收起/，] [搜索/发布]
    int by = top + 520;
    int b0 = W * 13 / 100;
    int b1 = W * 14 / 100;
    int b2 = W * 13 / 100;
    int b3 = W * 25 / 100;
    int b4 = W * 14 / 100;
    int x0 = 16;
    int x1 = x0 + b0 + 8;
    int x2 = x1 + b1 + 8;
    int x3 = x2 + b2 + 8;
    int x4 = x3 + b3 + 8;
    int x5 = x4 + b4 + 8;
    int b5 = W - 16 - x5;

    draw_key(x0, by, b0, 108, "123", 32, mode_ == Mode::Symbols, true);
    draw_key(x1, by, b1, 108, mode_ == Mode::Chinese ? "中/英" : "英/中", 32, false, true);
    draw_key(x2, by, b2, 108, "清空", 32, false, true);
    draw_key(x3, by, b3, 108, "空格", 32, false, false);
    draw_key(x4, by, b4, 108, secondary_label_, secondary_inserts_comma_ ? 40 : 32, false, true);
    draw_key(x5, by, b5, 108, submit_label_, 34, true, false);
}

} // namespace wr
