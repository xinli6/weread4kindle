#pragma once
#include "render/font_engine.hpp"
#include <string>
#include <vector>

namespace wr {

struct InlineImageRef {
    std::string url;
    float aspect_ratio = 1.0f; // width / height
};

struct ContentBlock {
    enum class Kind { Paragraph, Image };
    Kind kind = Kind::Paragraph;
    std::string text;
    std::string image_url;
    int orig_w = 0;
    int orig_h = 0;
    bool dims_probed = false;
    bool is_heading = false;
    std::vector<InlineImageRef> inline_images; // Indexed by '\x03' markers in text
};

struct LayoutLine {
    std::string text;
    int x_offset = 0;
    int y_baseline = 0;
    int font_size = 34;
    bool is_heading = false;
};

struct LayoutImage {
    std::string url;
    int x = 0;
    int y = 0;
    int max_w = 0;
    int max_h = 0;
    bool is_inline = false;
};

struct PageLayout {
    std::vector<LayoutLine> lines;
    std::vector<LayoutImage> images;
    size_t start_char_offset = 0;
    size_t end_char_offset = 0;
};

struct PageMetrics {
    int page_width = 1072;
    int page_height = 1448;
    int margin_x = 58;
    int margin_top = 80;
    int margin_bottom = 84;
    int font_size = 34;
    float line_spacing = 1.55f;
    int paragraph_gap = 18;
};

class Paginator {
public:
    // Convert WeRead HTML/XHTML chapter content into structured paragraphs + image blocks
    static std::vector<ContentBlock> html_to_blocks(const std::string& html, const std::string& book_id = "");

    // Convenience: extract text-only paragraphs
    static std::vector<std::string> html_to_paragraphs(const std::string& html);

    // Layout a chapter (title + structured blocks) into E-Ink pages
    static std::vector<PageLayout> paginate_blocks(const std::string& chapter_title,
                                                   const std::vector<ContentBlock>& blocks,
                                                   FontEngine& font,
                                                   const PageMetrics& metrics);

    // Backwards-compatible text-only paginate
    static std::vector<PageLayout> paginate(const std::string& chapter_title,
                                            const std::vector<std::string>& paragraphs,
                                            FontEngine& font,
                                            const PageMetrics& metrics);
};

} // namespace wr
