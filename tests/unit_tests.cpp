#include "core/config.hpp"
#include "core/json.hpp"
#include "render/canvas.hpp"
#include "render/font_engine.hpp"
#include "render/paginator.hpp"
#include "render/pdf_writer.hpp"
#include "render/qrcode.hpp"
#include "ui/pinyin_engine.hpp"
#include "ui/shelf_view.hpp"
#include "weread/api.hpp"
#include "weread/crypto.hpp"
#include "weread/dict_service.hpp"
#include "weread/download_manager.hpp"
#include "weread/http_client.hpp"
#include "weread/sync.hpp"
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <fstream>
#include <sys/stat.h>
#include <iostream>
#include <string>

#define EXPECT(cond) do { \
    if (!(cond)) { \
        std::cerr << "FAIL at " << __FILE__ << ":" << __LINE__ << ": " #cond "\n"; \
        return 1; \
    } \
} while (0)

int main() {
    // 1. JSON parser & serializer
    {
        wr::Json j;
        std::string err;
        EXPECT(wr::Json::parse(R"({"title":"三体\u0020II","progress":42,"ok":true,"arr":[1,2,3]})", j, &err));
        EXPECT(j["title"].as_string() == "三体 II");
        EXPECT(j["progress"].as_int() == 42);
        EXPECT(j["ok"].as_bool() == true);
        EXPECT(j["arr"].size() == 3);
        wr::Json j2;
        EXPECT(wr::Json::parse(j.dump(), j2));
        EXPECT(j2["title"].as_string() == "三体 II");
    }

    // 2. MD5 & SHA-256 standard vectors
    {
        EXPECT(wr::md5_hex("") == "d41d8cd98f00b204e9800998ecf8427e");
        EXPECT(wr::md5_hex("abc") == "900150983cd24fb0d6963f7d28e17f72");
        EXPECT(wr::sha256_hex("") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
        EXPECT(wr::sha256_hex("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    }

    // 3. WeRead ID hash, 0x15051505 sign, WebAppID & SHA-256 signature
    {
        EXPECT(wr::weread_hash_id("43208843") == "c9c321c07293508bc9c79df");
        EXPECT(wr::weread_hash_id("2") == "c81322c012c81e728d9d180");
        EXPECT(wr::weread_hash_id("119") == "07e323f027707e1cd7dc674");

        std::string ua = "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/135.0.0.0 Safari/537.36 Edg/135.0.0.0";
        EXPECT(wr::weread_web_app_id(ua) == "wb115321887466h529830856");

        std::map<std::string, std::string> p = {
            {"b", "x"}, {"c", "y"}, {"r", "1"}, {"ct", "1700000000"},
            {"ps", "z"}, {"pc", "q"}, {"sc", "1"}, {"prevChapter", "false"}, {"st", "0"}
        };
        EXPECT(wr::weread_cal_hash(wr::weread_sorted_query(p)) == "1f5e5484");

        std::string sg = wr::weread_sign_params({{"b", "c9c321c07293508bc9c79df"}, {"ci", "1"}, {"rt", "30"}});
        EXPECT(sg.size() == 64);
    }

    // 4. QR Code encoding for WeRead login URL
    {
        wr::QrCode qr;
        EXPECT(wr::QrCode::encode_text("https://weread.qq.com/web/confirm?pf=2&uid=2f8c0f75-cbcb-4d43-91c9-515849c530b3", qr));
        EXPECT(qr.size() >= 33);
        wr::Canvas c(600, 600);
        c.clear(255);
        qr.draw(c, 300, 300, 480);
        int dark_pixels = 0;
        for (int i = 0; i < 600 * 600; ++i) {
            if (c.data()[i] == 0) ++dark_pixels;
        }
        EXPECT(dark_pixels > 5000);
    }

    // 5. HTML -> Structured Blocks (Text + Images) & Chinese Paginator
    {
        std::string html = "<style>body{color:red}</style><h1>第一章 科学边界</h1>"
                           "<p>汪淼觉得，来找他的这四个人是一个奇怪的组合&nbsp;。</p>"
                           "<img orgwidth=\"360\" orgheight=\"247\" src=\"https://res.weread.qq.com/wrepub/epub_573977_10\" />"
                           "<p>两天后，他又看到了那串倒计时。</p>";
        auto blocks = wr::Paginator::html_to_blocks(html, "573977");
        EXPECT(blocks.size() == 4);
        EXPECT(blocks[0].kind == wr::ContentBlock::Kind::Paragraph && blocks[0].text == "第一章 科学边界");
        EXPECT(blocks[2].kind == wr::ContentBlock::Kind::Image);
        EXPECT(blocks[2].image_url == "https://res.weread.qq.com/wrepub/epub_573977_10");
        EXPECT(blocks[2].orig_w == 360 && blocks[2].orig_h == 247);

        wr::FontEngine font;
        font.init();
        wr::PageMetrics m;
        m.page_width = 1072;
        m.page_height = 1448;
        m.font_size = 34;

        auto img_pages = wr::Paginator::paginate_blocks("第一章", blocks, font, m);
        EXPECT(!img_pages.empty());
        EXPECT(img_pages[0].images.size() == 1);

        // Verify duplicate chapter heading deduplication & inline bold extraction
        auto dedup_pages = wr::Paginator::paginate_blocks("第一章 科学边界", blocks, font, m);
        EXPECT(!dedup_pages.empty());
        EXPECT(dedup_pages[0].lines.size() >= 2);
        EXPECT(dedup_pages[0].lines[0].text == "第一章 科学边界");
        EXPECT(dedup_pages[0].lines[1].text.find("第一章 科学边界") == std::string::npos);

        auto bold_blocks = wr::Paginator::html_to_blocks("<p>普通文本<b>粗体内容</b>结尾</p>");
        EXPECT(bold_blocks.size() == 1);
        EXPECT(bold_blocks[0].text.find('\x01') != std::string::npos);
        EXPECT(bold_blocks[0].text.find('\x02') != std::string::npos);

        std::vector<std::string> long_paras;
        for (int i = 0; i < 40; ++i) {
            long_paras.push_back("这是一段用于测试 Kindle Voyage 墨水屏中文排版与分页引擎的示例文本，包含标点符号，确保避头尾规则与多页切分正常工作。");
        }
        auto pages = wr::Paginator::paginate("第一章 科学边界", long_paras, font, m);
        EXPECT(pages.size() >= 2);
        EXPECT(pages[0].start_char_offset == 0);
        EXPECT(pages[1].start_char_offset == pages[0].end_char_offset);
    }

    // 6. Reading timer & idle timeout logic
    {
        wr::AppConfig cfg;
        cfg.data_dir = "/tmp/weread4kindle_test";
        cfg.idle_timeout_sec = 10;
        cfg.sync_interval_sec = 9999; // prevent network call during unit test
        wr::HttpClient http;
        wr::SyncService sync(http, cfg);

        sync.start_reading("3300024604", 10, 1, 0, 5, "snippet");
        int64_t t = 1700000000;
        sync.on_user_activity(t);
        sync.tick(t);
        sync.tick(t + 5);
        sync.tick(t + 10);
        EXPECT(sync.total_session_seconds() == 10);

        // Idle past timeout (10s) -> should stop accumulating
        sync.tick(t + 15);
        EXPECT(sync.total_session_seconds() == 10);
    }

    // 7. AOSP Google Pinyin full-sentence, frequency memory, prediction & prefix consume
    {
        ::mkdir("/tmp/weread4kindle_py_test", 0755);
        std::remove("/tmp/weread4kindle_py_test/user_pinyin_freq.json");
        std::remove("/tmp/weread4kindle_py_test/user_pinyin.dat");
        {
            std::ifstream src("data/dict_pinyin.dat", std::ios::binary);
            std::ofstream dst("/tmp/weread4kindle_py_test/dict_pinyin.dat", std::ios::binary);
            dst << src.rdbuf();
        }

        wr::PinyinEngine py;
        EXPECT(py.init("/tmp/weread4kindle_py_test"));
        std::string seg;
        std::vector<std::string> cands;
        py.query("santi", seg, cands, 10);
        EXPECT(!cands.empty());
        EXPECT(seg == "san'ti");

        py.query("fcr", seg, cands, 10);
        EXPECT(!cands.empty());

        // Word frequency memory: promoting a custom/lower-ranked word to #1
        py.record_selection("qianqianyi", "钱谦益");
        py.query("qianqianyi", seg, cands, 10);
        EXPECT(!cands.empty());
        EXPECT(cands[0] == "钱谦益");

        // Next-word association/prediction
        std::vector<std::string> preds;
        py.predict("经济", preds, 10);
        EXPECT(!preds.empty());

        // Partial multi-syllable prefix consumption
        py.query("jingjixue", seg, cands, 10);
        std::string rem = py.consume_prefix_pinyin("jingjixue", "经济");
        EXPECT(rem == "xue");
    }

    // 8. StarDict on-disk binary search with 0x00-containing metadata & UTF-8 headwords
    {
        ::mkdir("/tmp/weread4kindle_dict_test", 0755);
        ::mkdir("/tmp/weread4kindle_dict_test/dict", 0755);
        std::vector<std::pair<std::string, std::string>> entries;
        for (int i = 0; i < 600; ++i) {
            char buf[32];
            std::snprintf(buf, sizeof(buf), "word_%04d", i);
            entries.push_back({buf, std::string("Definition for ") + buf});
        }
        entries.push_back({"apple", "n. 苹果"});
        entries.push_back({"running", "adj. 奔跑的"});
        entries.push_back({"run", "v. 跑"});
        entries.push_back({"一", "数词：最小的正整数"});
        entries.push_back({"啤酒", "一种以麦芽、啤酒花酿造的酒"});
        entries.push_back({"经济", "社会物质生产和再生产活动"});
        entries.push_back({"一丁不識", "連最簡單的字都不認識"});
        std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
            const unsigned char* pa = reinterpret_cast<const unsigned char*>(a.first.c_str());
            const unsigned char* pb = reinterpret_cast<const unsigned char*>(b.first.c_str());
            while (*pa && *pb) {
                if (*pa != *pb) return *pa < *pb;
                ++pa; ++pb;
            }
            return *pa < *pb;
        });

        std::ofstream df("/tmp/weread4kindle_dict_test/dict/test.dict", std::ios::binary);
        std::ofstream xf("/tmp/weread4kindle_dict_test/dict/test.idx", std::ios::binary);
        uint32_t offset = 0;
        for (const auto& kv : entries) {
            uint32_t len = static_cast<uint32_t>(kv.second.size());
            df.write(kv.second.data(), len);
            xf.write(kv.first.data(), kv.first.size());
            char nul = 0;
            xf.write(&nul, 1);
            unsigned char meta[8] = {
                static_cast<unsigned char>((offset >> 24) & 0xFF),
                static_cast<unsigned char>((offset >> 16) & 0xFF),
                static_cast<unsigned char>((offset >> 8) & 0xFF),
                static_cast<unsigned char>(offset & 0xFF),
                static_cast<unsigned char>((len >> 24) & 0xFF),
                static_cast<unsigned char>((len >> 16) & 0xFF),
                static_cast<unsigned char>((len >> 8) & 0xFF),
                static_cast<unsigned char>(len & 0xFF),
            };
            xf.write(reinterpret_cast<char*>(meta), 8);
            offset += len;
        }
        df.close();
        xf.close();
        struct stat st{};
        ::stat("/tmp/weread4kindle_dict_test/dict/test.idx", &st);
        std::ofstream ifo("/tmp/weread4kindle_dict_test/dict/test.ifo");
        ifo << "StarDict's dict ifo file\nversion=3.0.0\nbookname=TestDict\n"
            << "wordcount=" << entries.size() << "\nidxfilesize=" << st.st_size
            << "\nsametypesequence=m\n";
        ifo.close();

        wr::AppConfig cfg;
        cfg.data_dir = "/tmp/weread4kindle_dict_test";
        wr::HttpClient http;
        wr::DictService dict(http, cfg);
        dict.reload_local_dicts();
        EXPECT(dict.local_dict_count() >= 1);

        auto r1 = dict.lookup("啤酒");
        EXPECT(!r1.empty());
        EXPECT(!r1[0].from_online);
        EXPECT(r1[0].definition.find("麦芽") != std::string::npos);

        auto r2 = dict.lookup("word_0347");
        EXPECT(!r2.empty());
        EXPECT(r2[0].definition == "Definition for word_0347");

        auto r3 = dict.lookup("apples");
        EXPECT(!r3.empty());
        EXPECT(r3[0].headword == "apple");

        auto r4 = dict.lookup("一");
        EXPECT(!r4.empty());
        EXPECT(r4[0].definition.find("正整数") != std::string::npos);

        // Simplified <-> Traditional cross-lookup (简繁互通)
        auto r5 = dict.lookup("經濟"); // Traditional query -> Simplified entry "经济"
        EXPECT(!r5.empty());
        EXPECT(r5[0].headword == "经济");

        auto r6 = dict.lookup("一丁不识"); // Simplified query -> Traditional entry "一丁不識"
        EXPECT(!r6.empty());
        EXPECT(r6[0].headword == "一丁不識");

        // 9. Streaming g0v/moedict-data JSON -> local StarDict conversion + 简繁互通 lookup
        std::string moe_json = "/tmp/weread4kindle_dict_test/sample_moedict.json";
        {
            std::ofstream mf(moe_json);
            mf << R"([
                {"title":"{[8e40]}","heteronyms":[{"definitions":[{"def":"異體字"}]}]},
                {"title":"經濟","heteronyms":[{"pinyin":"jīng jì","definitions":[{"type":"名","def":"經世濟民。","quote":["《宋史》：「以道德經濟為己任。」"]}]}]},
                {"title":"啤酒","heteronyms":[{"pinyin":"pí jiǔ","definitions":[{"def":"以大麥與啤酒花釀製的酒。"}]}]}
            ])";
        }
        std::string merr;
        EXPECT(dict.install_moedict_json_file(moe_json, "moedict_unit", nullptr, &merr));
        auto mr = dict.lookup("经济"); // Simplified query -> Traditional Moedict "經濟"
        bool hit_moedict = false;
        for (const auto& item : mr) {
            if (item.dict_name.find("萌典") != std::string::npos &&
                item.definition.find("經世濟民") != std::string::npos) {
                hit_moedict = true;
            }
        }
        EXPECT(hit_moedict);

        // 10. Local dictionary priority ordering (dict_order.json) & deletion
        auto locals_before = dict.list_local_dicts();
        EXPECT(locals_before.size() >= 2);
        std::string first_id = locals_before[0].id;
        std::string second_id = locals_before[1].id;
        EXPECT(dict.move_local_dict(second_id, -1));
        dict.reload_local_dicts();
        auto locals_after_move = dict.list_local_dicts();
        EXPECT(locals_after_move.size() >= 2);
        EXPECT(locals_after_move[0].id == second_id);
        EXPECT(locals_after_move[1].id == first_id);

        EXPECT(dict.remove_local_dict(second_id));
        auto locals_after_del = dict.list_local_dicts();
        EXPECT(locals_after_del.size() == locals_before.size() - 1);
    }

    // 11. Streaming FlateDecode PDF writer
    {
        std::string pdf_path = "/tmp/weread4kindle_test_notes.pdf";
        wr::PdfWriter pdf;
        EXPECT(pdf.begin(pdf_path, 300));
        wr::Canvas pg1(200, 300);
        pg1.clear(255);
        pg1.fill_rect(20, 20, 160, 40, 0);
        EXPECT(pdf.add_page(pg1));
        EXPECT(pdf.add_page(pg1));
        EXPECT(pdf.finish());
        EXPECT(pdf.page_count() == 2);

        std::ifstream ifs(pdf_path, std::ios::binary);
        std::string raw((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        EXPECT(raw.rfind("%PDF-1.4", 0) == 0);
        EXPECT(raw.find("/Count 2") != std::string::npos);
        EXPECT(raw.find("%%EOF") != std::string::npos);
    }

    // 12. Bookshelf pinning (cloud isTop, local pin/unpin override, sorting & bump_book_to_top)
    {
        const std::string dir = "/tmp/weread4kindle_pin_test";
        ::mkdir(dir.c_str(), 0755);
        std::remove((dir + "/pinned_books.json").c_str());
        std::remove((dir + "/recent_reads.json").c_str());
        {
            std::ofstream ofs(dir + "/bookshelf_cache.json");
            ofs << R"({
                "books": [
                    {"bookId":"b_recent","title":"Recent Unpinned","author":"A","readUpdateTime":2000},
                    {"bookId":"b_cloud_pin","title":"Cloud Pinned","author":"B","readUpdateTime":1000,"isTop":true},
                    {"bookId":"b_old","title":"Old Unpinned","author":"C","readUpdateTime":500}
                ],
                "bookProgress": []
            })";
        }

        wr::AppConfig cfg;
        cfg.data_dir = dir;
        wr::HttpClient http;
        wr::WeReadApi api(http, cfg);

        // Cloud isTop book sorts before newer unpinned book
        std::vector<wr::BookItem> books;
        EXPECT(api.fetch_bookshelf(books, nullptr, true));
        EXPECT(books.size() == 3);
        EXPECT(books[0].book_id == "b_cloud_pin" && books[0].is_top);
        EXPECT(books[1].book_id == "b_recent" && !books[1].is_top);
        EXPECT(books[2].book_id == "b_old" && !books[2].is_top);

        // Local pin promotes b_old to slot #1 ahead of b_cloud_pin
        EXPECT(api.set_book_pinned("b_old", true, 3000));
        EXPECT(api.fetch_bookshelf(books, nullptr, true));
        EXPECT(books[0].book_id == "b_old" && books[0].is_top);
        EXPECT(books[1].book_id == "b_cloud_pin" && books[1].is_top);
        EXPECT(books[2].book_id == "b_recent" && !books[2].is_top);

        // Local unpin overrides cloud isTop: true
        EXPECT(api.set_book_pinned("b_cloud_pin", false, 3100));
        EXPECT(api.fetch_bookshelf(books, nullptr, true));
        EXPECT(books[0].book_id == "b_old" && books[0].is_top);
        EXPECT(books[1].book_id == "b_recent" && !books[1].is_top);
        EXPECT(books[2].book_id == "b_cloud_pin" && !books[2].is_top);

        // ShelfView::bump_book_to_top keeps pinned b_old at slot 0 when reading unpinned b_cloud_pin
        wr::DownloadManager dl_mgr(api);
        wr::FontEngine font;
        wr::ShelfView shelf(api, dl_mgr, font);
        shelf.enter(true);
        shelf.bump_book_to_top("b_cloud_pin");
        EXPECT(shelf.books().size() == 3);
        EXPECT(shelf.books()[0].book_id == "b_old" && shelf.books()[0].is_top);
        EXPECT(shelf.books()[1].book_id == "b_cloud_pin" && !shelf.books()[1].is_top);
        EXPECT(shelf.books()[2].book_id == "b_recent" && !shelf.books()[2].is_top);
        dl_mgr.stop();
    }

    std::cout << "ALL UNIT TESTS PASSED!\n";
    return 0;
}
