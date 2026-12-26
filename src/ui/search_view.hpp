#pragma once
#include "hal/display.hpp"
#include "hal/input.hpp"
#include "render/canvas.hpp"
#include "render/font_engine.hpp"
#include "ui/pinyin_engine.hpp"
#include "weread/api.hpp"
#include <string>
#include <vector>

namespace wr {

enum class SearchAction {
    None,
    BackToShelf,
    OpenBook,
    Quit
};

class SearchView {
public:
    SearchView(WeReadApi& api, FontEngine& font, PinyinEngine& pinyin);

    void enter();
    SearchAction handle_event(const InputEvent& ev, BookItem& selected_book);
    void render(Canvas& canvas, Display& display, bool force_full = false);
    bool shelf_modified() const { return shelf_modified_; }

private:
    void update_pinyin();
    void run_search();
    void handle_keyboard_tap(int x, int y);
    void render_keyboard(Canvas& canvas);
    void pop_last_utf8_char(std::string& s);

    WeReadApi& api_;
    FontEngine& font_;
    PinyinEngine& pinyin_;

    std::string query_text_;
    std::string raw_pinyin_;
    std::string seg_pinyin_;
    std::vector<std::string> candidates_;
    int cand_offset_ = 0;
    bool chinese_mode_ = true;
    bool shift_on_ = false;
    bool kb_visible_ = true;

    std::vector<SearchBookResult> results_;
    std::vector<std::string> hot_keywords_;
    bool hot_loaded_ = false;
    int result_page_ = 0;
    std::string status_msg_;
    int view_w_ = 1072;
    int view_h_ = 1448;
    bool shelf_modified_ = false;
    bool dirty_ = true;
    bool fast_kb_refresh_ = false;
};

} // namespace wr
