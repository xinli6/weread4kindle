#include "render/paginator.hpp"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>

namespace wr {

namespace {

bool is_no_start_punct(uint32_t cp) {
    switch (cp) {
        case 0x3001: case 0x3002: case 0xFF0C: case 0xFF0E: case 0xFF1A:
        case 0xFF1B: case 0xFF01: case 0xFF1F: case 0xFF09: case 0x300B:
        case 0x300F: case 0x300D: case 0x201D: case 0x2019: case 0x3011:
        case 0x2026: case 0x2014:
        case ',': case '.': case ':': case ';': case '!': case '?':
        case ')': case ']': case '}':
            return true;
        default:
            return false;
    }
}

void append_utf8(std::string& out, uint32_t cp) {
    if (cp <= 0x7F) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

std::string trim_utf8(const std::string& s) {
    size_t b = 0, e = s.size();
    while (b < e) {
        unsigned char c = static_cast<unsigned char>(s[b]);
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') { ++b; continue; }
        if (b + 3 <= e && static_cast<unsigned char>(s[b]) == 0xE3 &&
            static_cast<unsigned char>(s[b + 1]) == 0x80 &&
            static_cast<unsigned char>(s[b + 2]) == 0x80) { b += 3; continue; }
        break;
    }
    while (e > b) {
        unsigned char c = static_cast<unsigned char>(s[e - 1]);
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') { --e; continue; }
        if (e >= b + 3 && static_cast<unsigned char>(s[e - 3]) == 0xE3 &&
            static_cast<unsigned char>(s[e - 2]) == 0x80 &&
            static_cast<unsigned char>(s[e - 1]) == 0x80) { e -= 3; continue; }
        break;
    }
    return s.substr(b, e - b);
}

std::string decode_html_entities(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '&') {
            size_t semi = in.find(';', i + 1);
            if (semi != std::string::npos && semi - i <= 10) {
                std::string ent = in.substr(i + 1, semi - i - 1);
                if (ent == "nbsp") { out.push_back(' '); i = semi; continue; }
                if (ent == "amp")  { out.push_back('&'); i = semi; continue; }
                if (ent == "lt")   { out.push_back('<'); i = semi; continue; }
                if (ent == "gt")   { out.push_back('>'); i = semi; continue; }
                if (ent == "quot") { out.push_back('"'); i = semi; continue; }
                if (ent == "apos" || ent == "#39") { out.push_back('\''); i = semi; continue; }
                if (!ent.empty() && ent[0] == '#') {
                    uint32_t cp = 0;
                    if (ent.size() > 1 && (ent[1] == 'x' || ent[1] == 'X')) {
                        cp = static_cast<uint32_t>(std::strtoul(ent.c_str() + 2, nullptr, 16));
                    } else {
                        cp = static_cast<uint32_t>(std::strtoul(ent.c_str() + 1, nullptr, 10));
                    }
                    if (cp > 0) { append_utf8(out, cp); i = semi; continue; }
                }
            }
        }
        out.push_back(in[i]);
    }
    return out;
}

std::string extract_attr(const std::string& tag, const std::string& attr_name) {
    std::string low = tag;
    for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    std::string needle = attr_name + "=";
    size_t pos = 0;
    while ((pos = low.find(needle, pos)) != std::string::npos) {
        if (pos > 0 && std::isalnum(static_cast<unsigned char>(low[pos - 1]))) {
            pos += needle.size();
            continue;
        }
        size_t val_start = pos + needle.size();
        while (val_start < tag.size() && (tag[val_start] == ' ' || tag[val_start] == '\t')) ++val_start;
        if (val_start >= tag.size()) return "";
        char quote = tag[val_start];
        if (quote == '"' || quote == '\'') {
            size_t end = tag.find(quote, val_start + 1);
            if (end != std::string::npos) return tag.substr(val_start + 1, end - val_start - 1);
        } else {
            size_t end = val_start;
            while (end < tag.size() && tag[end] != ' ' && tag[end] != '\t' && tag[end] != '/' && tag[end] != '>') ++end;
            return tag.substr(val_start, end - val_start);
        }
        break;
    }
    return "";
}

std::string resolve_weread_image_url(const std::string& raw, const std::string& book_id) {
    if (raw.empty()) return "";
    if (raw.rfind("data:", 0) == 0) return "";
    if (raw.rfind("http://", 0) == 0 || raw.rfind("https://", 0) == 0) return raw;
    if (raw.rfind("//", 0) == 0) return "https:" + raw;
    if (!book_id.empty()) {
        std::string rel = raw;
        std::string low = rel;
        for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (low.rfind("../images/", 0) == 0) rel = rel.substr(10);
        else if (low.rfind("images/", 0) == 0) rel = rel.substr(7);
        return "https://res.weread.qq.com/wrepub/web/" + book_id + "/" + rel;
    }
    return "";
}

std::string normalize_for_title_cmp(const std::string& s) {
    std::string out;
    size_t pos = 0;
    while (pos < s.size()) {
        uint32_t cp = utf8_next(s, pos);
        if (cp == 0 || cp == kStyleBoldOn || cp == kStyleBoldOff) continue;
        if (cp == ' ' || cp == '\t' || cp == '\r' || cp == '\n' || cp == 0x3000 || cp == 0x00A0) continue;
        append_utf8(out, cp);
    }
    return out;
}

bool tag_implies_bold(const std::string& tlow, const std::string& raw_tag) {
    if (tlow == "b" || tlow == "strong" || tlow == "dt" || tlow == "th") {
        return true;
    }
    std::string low = raw_tag;
    for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (low.find("bold") != std::string::npos ||
        low.find("strong") != std::string::npos ||
        low.find("heavy") != std::string::npos ||
        low.find("font-weight:700") != std::string::npos ||
        low.find("font-weight: 700") != std::string::npos ||
        low.find("font-weight:600") != std::string::npos ||
        low.find("font-weight: 600") != std::string::npos ||
        low.find("font-weight:800") != std::string::npos ||
        low.find("font-weight: 800") != std::string::npos ||
        low.find("font-weight:900") != std::string::npos ||
        low.find("class=\"b\"") != std::string::npos ||
        low.find("class='b'") != std::string::npos) {
        return true;
    }
    return false;
}

std::string strip_empty_style_markers(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    bool has_visible = false;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\x01' && i + 1 < s.size() && s[i + 1] == '\x02') {
            ++i;
            continue;
        }
        if (s[i] != '\x01' && s[i] != '\x02') has_visible = true;
        out.push_back(s[i]);
    }
    return has_visible ? out : "";
}

constexpr uint32_t kInlineImgMarker = 0x03;

bool is_inline_glyph_img(const std::string& raw_tag, int orig_w, int orig_h) {
    std::string cls = extract_attr(raw_tag, "class");
    for (char& c : cls) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (cls.find("s-pic") != std::string::npos ||
        cls.find("inline") != std::string::npos ||
        cls.find("emoji") != std::string::npos ||
        cls.find("icon") != std::string::npos ||
        cls == "zi" || cls == "char" || cls.find("-zi") != std::string::npos ||
        cls.find("zi-") != std::string::npos) {
        return true;
    }
    if (orig_w > 0 && orig_w <= 150 && (orig_h <= 0 || orig_h <= 150)) {
        return true;
    }
    return false;
}

std::vector<std::string> wrap_paragraph(const std::string& para, FontEngine& font,
                                        int font_size, int content_w, int first_line_indent,
                                        bool initial_bold = false,
                                        const std::vector<InlineImageRef>* inline_imgs = nullptr) {
    std::vector<std::string> lines;
    std::vector<uint32_t> cps;
    size_t pos = 0;
    while (pos < para.size()) {
        uint32_t cp = utf8_next(para, pos);
        if (cp != 0) cps.push_back(cp);
    }

    size_t i = 0;
    size_t img_cursor = 0;
    bool first = true;
    bool cur_bold = initial_bold;
    while (i < cps.size()) {
        int max_w = content_w - (first ? first_line_indent : 0);
        int cur_w = 0;
        size_t start = i;
        bool line_start_bold = cur_bold;
        size_t last_space = std::string::npos;
        bool last_space_bold = cur_bold;
        size_t last_space_img = img_cursor;

        while (i < cps.size()) {
            if (cps[i] == kStyleBoldOn)  { cur_bold = true; ++i; continue; }
            if (cps[i] == kStyleBoldOff) { cur_bold = false; ++i; continue; }

            int adv = 0;
            bool is_img = (cps[i] == kInlineImgMarker);
            if (is_img) {
                float ar = 1.0f;
                if (inline_imgs && img_cursor < inline_imgs->size()) {
                    ar = (*inline_imgs)[img_cursor].aspect_ratio;
                }
                adv = std::max(font_size / 2, static_cast<int>(std::round(font_size * ar)));
            } else {
                adv = font.get_glyph(cps[i], font_size, cur_bold).advance_x;
            }
            if (cur_w + adv > max_w && i > start) {
                if (!is_img && is_no_start_punct(cps[i])) {
                    if (cur_w + adv <= max_w + font_size / 2) {
                        ++i;
                    } else if (i - start > 1) {
                        --i;
                        if (cps[i] == kInlineImgMarker && img_cursor > 0) --img_cursor;
                    }
                } else if (!is_img && cps[i] < 128 && std::isalnum(static_cast<unsigned char>(cps[i])) &&
                           last_space != std::string::npos && last_space > start) {
                    i = last_space + 1;
                    cur_bold = last_space_bold;
                    img_cursor = last_space_img;
                }
                break;
            }
            if (is_img) ++img_cursor;
            if (cps[i] == ' ') {
                last_space = i;
                last_space_bold = cur_bold;
                last_space_img = img_cursor;
            }
            cur_w += adv;
            ++i;
        }

        std::string line;
        if (line_start_bold && !initial_bold) line.push_back(static_cast<char>(kStyleBoldOn));
        for (size_t k = start; k < i; ++k) append_utf8(line, cps[k]);
        lines.push_back(std::move(line));
        first = false;
    }
    return lines;
}

} // namespace

std::vector<ContentBlock> Paginator::html_to_blocks(const std::string& html, const std::string& book_id) {
    std::vector<ContentBlock> blocks;
    std::string cur;
    bool in_tag = false;
    bool skip_block = false;
    bool in_heading = false;
    bool has_dual_script = (html.find("wr-traditional") != std::string::npos &&
                            html.find("wr-simplified") != std::string::npos);
    int skip_hidden_depth = 0;
    std::string skip_hidden_tag;
    std::string tag;
    std::vector<std::string> bold_tag_stack;
    std::vector<InlineImageRef> cur_inline_imgs;

    auto flush_para = [&]() {
        if (!bold_tag_stack.empty()) cur.push_back(static_cast<char>(kStyleBoldOff));
        std::string cleaned = strip_empty_style_markers(trim_utf8(decode_html_entities(cur)));
        if (!cleaned.empty()) {
            ContentBlock b;
            b.kind = ContentBlock::Kind::Paragraph;
            b.text = std::move(cleaned);
            b.is_heading = in_heading;
            b.inline_images = std::move(cur_inline_imgs);
            blocks.push_back(std::move(b));
        }
        cur.clear();
        cur_inline_imgs.clear();
        if (!bold_tag_stack.empty()) cur.push_back(static_cast<char>(kStyleBoldOn));
    };

    for (size_t i = 0; i < html.size(); ++i) {
        char c = html[i];
        if (c == '<') {
            in_tag = true;
            tag.clear();
            continue;
        }
        if (in_tag) {
            if (c == '>') {
                in_tag = false;
                std::string tlow;
                for (char tc : tag) {
                    if (tc == ' ' || tc == '\t' || tc == '\n' || (tc == '/' && !tlow.empty())) break;
                    tlow.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(tc))));
                }
                bool self_closing = (!tag.empty() && tag.back() == '/');
                if (skip_hidden_depth > 0) {
                    if (!self_closing && tlow == skip_hidden_tag) {
                        ++skip_hidden_depth;
                    } else if (!tlow.empty() && tlow[0] == '/' && tlow.substr(1) == skip_hidden_tag) {
                        --skip_hidden_depth;
                    }
                    continue;
                }
                if (tlow == "style" || tlow == "script" || tlow == "head") {
                    skip_block = true;
                } else if (tlow == "/style" || tlow == "/script" || tlow == "/head") {
                    skip_block = false;
                } else if (!skip_block && !self_closing && !tlow.empty() && tlow[0] != '/' &&
                           ((has_dual_script && tag.find("wr-simplified") != std::string::npos) ||
                            tag.find("display:none") != std::string::npos ||
                            tag.find("display: none") != std::string::npos)) {
                    flush_para();
                    skip_hidden_tag = tlow;
                    skip_hidden_depth = 1;
                } else if (tlow == "img" && !skip_block) {
                    // Skip inline footnote icons
                    if (tag.find("qqreader-footnote") == std::string::npos) {
                        std::string raw_src = extract_attr(tag, "data-src");
                        if (raw_src.empty()) raw_src = extract_attr(tag, "src");
                        std::string url = resolve_weread_image_url(decode_html_entities(raw_src), book_id);
                        if (!url.empty()) {
                            std::string ow = extract_attr(tag, "orgwidth");
                            if (ow.empty()) ow = extract_attr(tag, "data-w");
                            if (ow.empty()) ow = extract_attr(tag, "data-w-new");
                            if (ow.empty()) ow = extract_attr(tag, "width");
                            std::string oh = extract_attr(tag, "orgheight");
                            if (oh.empty()) oh = extract_attr(tag, "height");
                            int w_px = !ow.empty() ? std::atoi(ow.c_str()) : 0;
                            int h_px = !oh.empty() ? std::atoi(oh.c_str()) : 0;
                            std::string ratio_s = extract_attr(tag, "data-ratio");
                            float ratio = (!ratio_s.empty()) ? static_cast<float>(std::atof(ratio_s.c_str())) : 0.0f;
                            if (h_px <= 0 && w_px > 0 && ratio > 0.02f) {
                                // In WeRead EPUB & WeChat MP HTML, data-ratio is height / width (e.g. data-w="1786px" data-ratio="0.243" -> 434px)
                                h_px = static_cast<int>(std::round(w_px * ratio));
                            }
                            if (is_inline_glyph_img(tag, w_px, h_px)) {
                                float ar = 1.0f;
                                if (w_px > 0 && h_px > 0) ar = static_cast<float>(w_px) / static_cast<float>(h_px);
                                else if (ratio > 0.2f && ratio < 4.0f) ar = 1.0f / ratio;
                                ar = std::clamp(ar, 0.5f, 2.5f);
                                cur.push_back(static_cast<char>(kInlineImgMarker));
                                cur_inline_imgs.push_back({std::move(url), ar});
                            } else {
                                flush_para();
                                ContentBlock ib;
                                ib.kind = ContentBlock::Kind::Image;
                                ib.image_url = std::move(url);
                                ib.orig_w = w_px;
                                ib.orig_h = h_px;
                                blocks.push_back(std::move(ib));
                            }
                        }
                    }
                } else if (!skip_block) {
                    if (tlow == "h1" || tlow == "h2" || tlow == "h3" || tlow == "h4") {
                        flush_para();
                        in_heading = true;
                    }
                    // Track inline bold opening/closing tags
                    if (!tlow.empty() && tlow[0] == '/') {
                        std::string close_name = tlow.substr(1);
                        if (!bold_tag_stack.empty() && bold_tag_stack.back() == close_name) {
                            bold_tag_stack.pop_back();
                            if (bold_tag_stack.empty()) cur.push_back(static_cast<char>(kStyleBoldOff));
                        }
                    } else if (!self_closing && !tlow.empty() && tag_implies_bold(tlow, tag)) {
                        if (bold_tag_stack.empty()) cur.push_back(static_cast<char>(kStyleBoldOn));
                        bold_tag_stack.push_back(tlow);
                    }

                    if (tlow == "/p" || tlow == "p" || tlow == "br" ||
                        tlow == "/div" || tlow == "/section" || tlow == "/h1" || tlow == "/h2" || tlow == "/h3" ||
                        tlow == "/h4" || tlow == "/li" || tlow == "/blockquote") {
                        flush_para();
                        if (tlow == "/h1" || tlow == "/h2" || tlow == "/h3" || tlow == "/h4") {
                            in_heading = false;
                        }
                    }
                }
            } else {
                tag.push_back(c);
            }
            continue;
        }
        if (skip_block || skip_hidden_depth > 0) continue;
        if (c == '\r') continue;
        if (c == '\n') {
            if (html.find('<') == std::string::npos) {
                flush_para();
            } else {
                cur.push_back(' ');
            }
        } else {
            cur.push_back(c);
        }
    }
    flush_para();
    return blocks;
}

std::vector<std::string> Paginator::html_to_paragraphs(const std::string& html) {
    auto blocks = html_to_blocks(html);
    std::vector<std::string> paras;
    for (auto& b : blocks) {
        if (b.kind == ContentBlock::Kind::Paragraph) paras.push_back(std::move(b.text));
    }
    return paras;
}

std::vector<PageLayout> Paginator::paginate_blocks(const std::string& chapter_title,
                                                   const std::vector<ContentBlock>& blocks,
                                                   FontEngine& font,
                                                   const PageMetrics& m) {
    std::vector<PageLayout> pages;
    const int content_w = m.page_width - m.margin_x * 2;
    const int max_y = m.page_height - m.margin_bottom;
    const int content_h = max_y - m.margin_top;
    const int line_step = static_cast<int>(m.font_size * m.line_spacing);
    const int title_px = m.font_size + 10;
    const int title_step = static_cast<int>(title_px * 1.45f);
    const int indent = m.font_size * 2;

    PageLayout cur_page;
    int y = m.margin_top;
    size_t char_cursor = 0;

    auto push_page = [&]() {
        cur_page.end_char_offset = char_cursor;
        pages.push_back(std::move(cur_page));
        cur_page = PageLayout{};
        cur_page.start_char_offset = char_cursor;
        y = m.margin_top;
    };

    // Deduplicate chapter heading when the chapter's first 1..3 paragraphs repeat chapter_title
    // (handles both single-line duplicates and multi-line EPUB headings like "第3章" + "卡哈马卡的冲突").
    std::string display_title = chapter_title;
    size_t start_block = 0;
    if (!chapter_title.empty() && !blocks.empty() && blocks[0].kind == ContentBlock::Kind::Paragraph) {
        std::string norm_title = normalize_for_title_cmp(chapter_title);
        if (!norm_title.empty()) {
            std::string combined_norm;
            std::string combined_raw;
            size_t max_check = std::min<size_t>(blocks.size(), 3);
            for (size_t k = 0; k < max_check; ++k) {
                if (blocks[k].kind != ContentBlock::Kind::Paragraph) break;
                std::string nf = normalize_for_title_cmp(blocks[k].text);
                if (nf.empty()) break;
                combined_norm += nf;
                if (!combined_raw.empty()) combined_raw += " ";
                combined_raw += blocks[k].text;
                if (combined_norm == norm_title ||
                    (combined_norm.size() <= norm_title.size() + 24 &&
                     combined_norm.find(norm_title) != std::string::npos)) {
                    if (k == 0 && combined_norm.size() > norm_title.size()) {
                        display_title = blocks[0].text;
                    }
                    start_block = k + 1;
                    break;
                }
                // Stop early if combined prefix already isn't a prefix of norm_title (unless k == 0 superset)
                if (norm_title.rfind(combined_norm, 0) != 0) break;
            }
        }
    }

    if (!display_title.empty()) {
        auto tlines = wrap_paragraph(display_title, font, title_px, content_w, 0, true);
        for (const auto& tl : tlines) {
            if (y + title_px > max_y && (!cur_page.lines.empty() || !cur_page.images.empty())) push_page();
            cur_page.lines.push_back({tl, m.margin_x, y + title_px, title_px, true});
            y += title_step;
        }
        y += m.paragraph_gap + 12;
    }

    for (size_t bi = start_block; bi < blocks.size(); ++bi) {
        const auto& blk = blocks[bi];
        if (blk.kind == ContentBlock::Kind::Image) {
            int max_img_h = static_cast<int>(content_h * 0.68f);
            int est_h = std::min(max_img_h, 520);
            if (blk.orig_w > 0 && blk.orig_h > 0) {
                double sc = std::min(static_cast<double>(content_w) / blk.orig_w,
                                     static_cast<double>(max_img_h) / blk.orig_h);
                if (sc > 1.0) sc = 1.0; // Match load_eink_image(allow_upscale=false) 1:1 to avoid blank vertical gaps
                est_h = std::max(40, static_cast<int>(std::round(blk.orig_h * sc)));
            }
            if (y + est_h > max_y && (!cur_page.lines.empty() || !cur_page.images.empty())) {
                // If this is the hero image right under the chapter title on page 1, scale it to fit remaining height
                // instead of pushing it to page 2 and leaving a giant blank gap under the title.
                int avail = max_y - y;
                if (pages.empty() && cur_page.images.empty() && avail >= 240) {
                    est_h = avail;
                } else {
                    push_page();
                }
            }
            LayoutImage li;
            li.url = blk.image_url;
            li.x = m.margin_x;
            li.y = y;
            li.max_w = content_w;
            li.max_h = std::min(est_h, max_y - y);
            cur_page.images.push_back(std::move(li));
            y += est_h + m.paragraph_gap;
            continue;
        }

        if (blk.text.empty()) continue;
        int blk_indent = blk.is_heading ? 0 : indent;
        auto lines = wrap_paragraph(blk.text, font, m.font_size, content_w, blk_indent,
                                    blk.is_heading, blk.inline_images.empty() ? nullptr : &blk.inline_images);
        size_t img_cursor = 0;
        for (size_t li = 0; li < lines.size(); ++li) {
            if (y + m.font_size > max_y && (!cur_page.lines.empty() || !cur_page.images.empty())) {
                push_page();
            }
            int base_x = m.margin_x + (li == 0 ? blk_indent : 0);
            const std::string& ltxt = lines[li];
            if (ltxt.find(static_cast<char>(kInlineImgMarker)) == std::string::npos) {
                cur_page.lines.push_back({ltxt, base_x, y + m.font_size, m.font_size, blk.is_heading});
            } else {
                // Split line around inline glyph markers so text & rare-character images share the exact same baseline!
                int cur_x = base_x;
                bool cur_bold = blk.is_heading;
                size_t seg_start = 0;
                for (size_t k = 0; k <= ltxt.size(); ++k) {
                    if (k == ltxt.size() || ltxt[k] == static_cast<char>(kInlineImgMarker)) {
                        if (k > seg_start) {
                            std::string seg = ltxt.substr(seg_start, k - seg_start);
                            if (cur_bold && !blk.is_heading && (seg.empty() || seg[0] != static_cast<char>(kStyleBoldOn))) {
                                seg.insert(seg.begin(), static_cast<char>(kStyleBoldOn));
                            }
                            // Track bold state through this segment for the next segment after the inline image
                            for (char sc : seg) {
                                if (sc == static_cast<char>(kStyleBoldOn)) cur_bold = true;
                                else if (sc == static_cast<char>(kStyleBoldOff)) cur_bold = false;
                            }
                            cur_page.lines.push_back({seg, cur_x, y + m.font_size, m.font_size, blk.is_heading});
                            cur_x += font.measure_width(seg, m.font_size, blk.is_heading);
                        }
                        if (k < ltxt.size()) {
                            if (img_cursor < blk.inline_images.size()) {
                                const auto& ref = blk.inline_images[img_cursor++];
                                int iw = std::max(m.font_size / 2, static_cast<int>(std::round(m.font_size * ref.aspect_ratio)));
                                LayoutImage li_img;
                                li_img.url = ref.url;
                                li_img.x = cur_x;
                                li_img.y = y + 6;
                                li_img.max_w = iw;
                                li_img.max_h = m.font_size;
                                li_img.is_inline = true;
                                cur_page.images.push_back(std::move(li_img));
                                cur_x += iw;
                            }
                            seg_start = k + 1;
                        }
                    }
                }
            }
            char_cursor += ltxt.size();
            y += line_step;
        }
        y += m.paragraph_gap;
    }

    if (!cur_page.lines.empty() || !cur_page.images.empty() || pages.empty()) {
        cur_page.end_char_offset = char_cursor;
        pages.push_back(std::move(cur_page));
    }
    return pages;
}

std::vector<PageLayout> Paginator::paginate(const std::string& chapter_title,
                                            const std::vector<std::string>& paragraphs,
                                            FontEngine& font,
                                            const PageMetrics& m) {
    std::vector<ContentBlock> blocks;
    blocks.reserve(paragraphs.size());
    for (const auto& p : paragraphs) {
        ContentBlock b;
        b.kind = ContentBlock::Kind::Paragraph;
        b.text = p;
        blocks.push_back(std::move(b));
    }
    return paginate_blocks(chapter_title, blocks, font, m);
}

} // namespace wr
