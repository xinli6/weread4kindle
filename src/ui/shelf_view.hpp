#pragma once
#include "hal/display.hpp"
#include "hal/input.hpp"
#include "render/canvas.hpp"
#include "render/font_engine.hpp"
#include "render/image.hpp"
#include "weread/api.hpp"
#include <map>
#include <string>
#include <vector>

namespace wr {

enum class ShelfAction {
    None,
    OpenBook,
    OpenSearch,
    OpenProfile,
    NeedLogin,
    Quit
};

class ShelfView {
public:
    ShelfView(WeReadApi& api, FontEngine& font);

    void enter();
    void resume(); // Instant return from Reader without blocking network reload
    void clear_state();
    const std::vector<BookItem>& books() const { return books_; }
    ShelfAction handle_event(const InputEvent& ev, BookItem& selected_book);
    void render(Canvas& canvas, Display& display, bool full_refresh);

private:
    void reload();
    int total_pages() const;

    WeReadApi& api_;
    FontEngine& font_;
    std::vector<BookItem> books_;
    std::map<std::string, GrayImage> cover_cache_;
    int page_ = 0;
    static constexpr int kCols = 3;
    static constexpr int kRows = 3;
    static constexpr int kItemsPerPage = kCols * kRows; // 9 large covers per page
    std::string status_msg_;
    bool dirty_ = true;
};

} // namespace wr
