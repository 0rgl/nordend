#include "nordend/formats/text/markdown.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <doctest/doctest.h>

#include "markdown_view.hpp"
#include "nordend/core/event_loop.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/formats/text/read.hpp"
#include "nordend/fs/directory_watcher.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/isolate/helpers.hpp"
#include "nordend/preview/preview.hpp"
#include "nordend/text/text.hpp"
#include "nordend/theme/palette.hpp"
#include "nordend/ui/icons.hpp"
#include "nordend/ui/offscreen.hpp"
#include "nordend/ui/renderer.hpp"
#include "nordend/ui/text.hpp"
#include "nordend/views/browser.hpp"
#include "protocol.hpp"
#include "temp_dir.hpp"

namespace fs = std::filesystem;
namespace text = nordend::text;
namespace md = nordend::formats::text;
namespace protocol = nordend::isolate::protocol;
using nordend::core::EventLoop;
using nordend::core::WorkerPool;
using nordend::views::Browser;
using nordend::views::QuickLook;
using namespace std::chrono_literals;

namespace {

bool run_until(EventLoop& loop, const std::function<bool()>& done) {
    bool ok = false;
    const auto poll = loop.add_timer(1ms, 1ms, [&] {
        if (done()) {
            ok = true;
            loop.quit(0);
        }
    });
    const auto watchdog = loop.add_timer(5s, 0ms, [&loop] { loop.quit(1); });
    loop.run();
    loop.remove(poll);
    loop.remove(watchdog);
    return ok;
}

std::string flatten(std::span<const text::InlineRun> runs) {
    std::string out;
    for (const text::InlineRun& r : runs) {
        out += r.text;
    }
    return out;
}

bool has_run(std::span<const text::InlineRun> runs, text::InlineStyle style,
             std::string_view expected) {
    return std::ranges::any_of(
        runs, [&](const text::InlineRun& r) { return r.style == style && r.text == expected; });
}

}  // namespace

TEST_CASE("markdown: headings, emphasis, inline code, links, images and rules") {
    const std::vector<std::string> lines{
        "---",
        "title: Front matter",
        "---",
        "# Title **Bold**",
        "## Subtitle",
        "Setext H1",
        "=========",
        "Paragraph with **bold**, *italic*, ***both***, snake_case_name, `inline()`, ``a`b``.",
        "See [Nordend](https://example.com/nordend) and <https://example.org> and [ref][1].",
        std::string{
            "Images: ![Diagram](https://evil.example/a.png) and ![Secret](../../etc/passwd) and "} +
            "![](local.png).",
        "",
        "---",
        "[1]: https://example.com/ref",
    };

    const text::MarkdownDocument doc = md::parse_markdown(lines);
    CHECK_FALSE(doc.truncated);
    REQUIRE(doc.blocks.size() == 5);

    // H1 with inline bold.
    CHECK(doc.blocks[0].kind == text::BlockKind::heading);
    CHECK(doc.blocks[0].level == 1);
    CHECK(flatten(doc.blocks[0].inlines) == "Title Bold");
    CHECK(has_run(doc.blocks[0].inlines, text::InlineStyle::bold, "Bold"));

    // H2.
    CHECK(doc.blocks[1].kind == text::BlockKind::heading);
    CHECK(doc.blocks[1].level == 2);
    CHECK(flatten(doc.blocks[1].inlines) == "Subtitle");

    // Setext H1.
    CHECK(doc.blocks[2].kind == text::BlockKind::heading);
    CHECK(doc.blocks[2].level == 1);
    CHECK(flatten(doc.blocks[2].inlines) == "Setext H1");

    // Paragraph: emphasis, snake_case untouched, inline code, links as text, images as alt text.
    CHECK(doc.blocks[3].kind == text::BlockKind::paragraph);
    const auto& para = doc.blocks[3].inlines;
    CHECK(has_run(para, text::InlineStyle::bold, "bold"));
    CHECK(has_run(para, text::InlineStyle::italic, "italic"));
    CHECK(has_run(para, text::InlineStyle::bold_italic, "both"));
    CHECK(has_run(para, text::InlineStyle::code, "inline()"));
    CHECK(has_run(para, text::InlineStyle::code, "a`b"));
    CHECK(has_run(para, text::InlineStyle::link, "Nordend"));
    CHECK(has_run(para, text::InlineStyle::link, "https://example.org"));
    CHECK(has_run(para, text::InlineStyle::link, "ref"));
    const std::string flat = flatten(para);
    CHECK(flat.find("snake_case_name") != std::string::npos);
    CHECK(flat.find("[Diagram]") != std::string::npos);
    CHECK(flat.find("[Secret]") != std::string::npos);
    CHECK(flat.find("[image]") != std::string::npos);
    // Remote and traversal image URLs never appear as text or links.
    CHECK(flat.find("evil.example") == std::string::npos);
    CHECK(flat.find("etc/passwd") == std::string::npos);

    // Horizontal rule; link reference definition omitted.
    CHECK(doc.blocks[4].kind == text::BlockKind::rule);
}

TEST_CASE("markdown: lists, nesting, task checkboxes, blockquotes, code blocks and GFM tables") {
    const std::vector<std::string> lines{
        "- first item",
        "  - nested *bullet*",
        "    - deep bullet",
        "1. numbered one",
        "2) numbered two",
        "- [ ] todo task",
        "- [x] done task",
        "",
        "> Single quote",
        "> continued line",
        ">> Nested quote",
        "",
        "```cpp",
        "int main() {",
        "    return 0;",
        "}",
        "```",
        "",
        "| Name | Count | Align |",
        "|:-----|:-----:|------:|",
        "| **Alpha** | `1|2` | 10 |",
        "| Beta \\| Gamma | 20 | 30 |",
    };

    const text::MarkdownDocument doc = md::parse_markdown(lines);
    CHECK_FALSE(doc.truncated);
    REQUIRE(doc.blocks.size() == 11);

    CHECK(doc.blocks[0].kind == text::BlockKind::list_item);
    CHECK(doc.blocks[0].level == 0);
    CHECK(doc.blocks[0].marker == "•");

    CHECK(doc.blocks[1].kind == text::BlockKind::list_item);
    CHECK(doc.blocks[1].level == 1);
    CHECK(has_run(doc.blocks[1].inlines, text::InlineStyle::italic, "bullet"));

    CHECK(doc.blocks[2].kind == text::BlockKind::list_item);
    CHECK(doc.blocks[2].level == 2);

    CHECK(doc.blocks[3].kind == text::BlockKind::list_item);
    CHECK(doc.blocks[3].marker == "1.");
    CHECK(doc.blocks[4].marker == "2.");

    CHECK(doc.blocks[5].task == text::TaskState::unchecked);
    CHECK(flatten(doc.blocks[5].inlines) == "todo task");
    CHECK(doc.blocks[6].task == text::TaskState::checked);
    CHECK(flatten(doc.blocks[6].inlines) == "done task");

    // Blockquotes.
    CHECK(doc.blocks[7].kind == text::BlockKind::blockquote);
    CHECK(doc.blocks[7].level == 1);
    CHECK(flatten(doc.blocks[7].inlines) == "Single quote continued line");
    CHECK(doc.blocks[8].kind == text::BlockKind::blockquote);
    CHECK(doc.blocks[8].level == 2);
    CHECK(flatten(doc.blocks[8].inlines) == "Nested quote");

    // Fenced C++ code block with syntax highlighting spans.
    CHECK(doc.blocks[9].kind == text::BlockKind::code_block);
    CHECK(doc.blocks[9].marker == "C++");
    REQUIRE(doc.blocks[9].code_lines.size() == 3);
    REQUIRE(doc.blocks[9].code_spans.size() == 3);
    CHECK_FALSE(doc.blocks[9].code_spans[0].empty());
    CHECK_FALSE(doc.blocks[9].code_spans[1].empty());

    // GFM table with alignments, inline code pipe and escaped pipe.
    const text::MarkdownBlock& tbl = doc.blocks[10];
    CHECK(tbl.kind == text::BlockKind::table);
    REQUIRE(tbl.alignments.size() == 3);
    CHECK(tbl.alignments[0] == text::TableAlign::left);
    CHECK(tbl.alignments[1] == text::TableAlign::center);
    CHECK(tbl.alignments[2] == text::TableAlign::right);
    REQUIRE(tbl.table_rows.size() == 3);
    CHECK(flatten(tbl.table_rows[0][0]) == "Name");
    CHECK(has_run(tbl.table_rows[1][0], text::InlineStyle::bold, "Alpha"));
    CHECK(has_run(tbl.table_rows[1][1], text::InlineStyle::code, "1|2"));
    CHECK(flatten(tbl.table_rows[2][0]) == "Beta | Gamma");
}

TEST_CASE("markdown: pathological input stays linear and respects hard caps") {
    std::vector<std::string> nasty;
    nasty.reserve(text::kMaxMarkdownBlocks + 200);
    // Unclosed emphasis, brackets, backticks and deeply nested quotes/lists.
    nasty.emplace_back(std::size_t{4000}, '*');
    nasty.emplace_back(std::string(4000, '[') + "[ok](https://example.com)");
    nasty.emplace_back(std::size_t{4000}, '`');
    nasty.emplace_back(std::string(50, '>') + " deep quote");
    nasty.emplace_back(std::string(60, ' ') + "- deep list");
    for (std::size_t i = 0; i < text::kMaxMarkdownBlocks + 100; ++i) {
        nasty.emplace_back("---");
    }

    const auto start = std::chrono::steady_clock::now();
    const text::MarkdownDocument doc = md::parse_markdown(nasty);
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - start)
                                .count();

    CHECK(elapsed_ms < 1000);
    CHECK(doc.truncated);
    CHECK(doc.blocks.size() <= text::kMaxMarkdownBlocks);
    // Deep quote and deep list are clamped to kMaxMarkdownNesting.
    for (const text::MarkdownBlock& b : doc.blocks) {
        if (b.kind == text::BlockKind::blockquote) {
            CHECK(b.level <= text::kMaxMarkdownNesting);
        }
        if (b.kind == text::BlockKind::list_item) {
            CHECK(b.level < text::kMaxMarkdownNesting);
        }
    }

    // Regression 1: repeated unclosed autolinks (<https://) stay linear with or without a trailing
    // '>'.
    std::string autolinks;
    autolinks.reserve((std::size_t{4000} * 9) + 1);
    for (int k = 0; k < 4000; ++k) {
        autolinks += "<https://";
    }
    const std::vector<std::string> auto_lines{autolinks, "", autolinks + ">"};
    const auto auto_start = std::chrono::steady_clock::now();
    const text::MarkdownDocument auto_doc = md::parse_markdown(auto_lines);
    const auto auto_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - auto_start)
                             .count();
    CHECK(auto_ms < 1000);
    CHECK(auto_doc.blocks.size() == 2);

    // Regression 2: indented code block spanning tens of thousands of blank lines stays linear.
    std::vector<std::string> blank_code;
    blank_code.reserve(30002);
    blank_code.emplace_back("    first();");
    blank_code.resize(30001);
    blank_code.emplace_back("    last();");
    const auto code_start = std::chrono::steady_clock::now();
    const text::MarkdownDocument code_doc = md::parse_markdown(blank_code);
    const auto code_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - code_start)
                             .count();
    CHECK(code_ms < 1000);
    CHECK(code_doc.truncated);
    REQUIRE(code_doc.blocks.size() == 1);
    CHECK(code_doc.blocks[0].kind == text::BlockKind::code_block);
    CHECK(code_doc.blocks[0].code_lines.size() <= text::kMaxMarkdownCodeLines);

    // Regression 3: many empty tables hit the global kMaxMarkdownTotalTableCells cap.
    std::string header = "|";
    std::string sep = "|";
    std::string empty_row = "|";
    for (std::size_t c = 0; c < text::kMaxMarkdownTableCols; ++c) {
        header += " |";
        sep += "-|";
        empty_row += " |";
    }
    std::vector<std::string> many_tables;
    many_tables.reserve(std::size_t{10} * 50);
    for (int t = 0; t < 10; ++t) {
        many_tables.push_back(header);
        many_tables.push_back(sep);
        for (int r = 0; r < 40; ++r) {
            many_tables.push_back(empty_row);
        }
        many_tables.emplace_back();
    }
    const text::MarkdownDocument tbl_doc = md::parse_markdown(many_tables);
    CHECK(tbl_doc.truncated);
    std::size_t total_cells = 0;
    for (const text::MarkdownBlock& b : tbl_doc.blocks) {
        if (b.kind == text::BlockKind::table) {
            total_cells += b.table_rows.size() * b.alignments.size();
        }
    }
    CHECK(total_cells <= text::kMaxMarkdownTotalTableCells);
}

TEST_CASE("markdown protocol: round-trip, request flag and malformed payload rejection") {
    // TextRequest carries Limits::markdown and rejects values > 1.
    const std::vector<std::byte> req =
        protocol::encode_text_request({.markdown = true}, "README.md", "text/markdown");
    const std::optional<protocol::TextAsk> ask = protocol::decode_text_request(req);
    REQUIRE(ask.has_value());
    if (ask) {
        CHECK(ask->limits.markdown);
    }
    std::vector<std::byte> bad_req = req;
    bad_req[offsetof(protocol::TextRequest, markdown)] = std::byte{2};
    CHECK_FALSE(protocol::decode_text_request(bad_req).has_value());
    std::vector<std::byte> bad_req_reserved = req;
    bad_req_reserved[offsetof(protocol::TextRequest, reserved)] = std::byte{1};
    CHECK_FALSE(protocol::decode_text_request(bad_req_reserved).has_value());

    // Markdown payload round-trip.
    const std::vector<std::string> lines{
        "# Hello",   "Text with **bold** and `code`.",
        "```python", "def f(): return 1",
        "```",       "| A | B |",
        "|---|---|", "| 1 | 2 |",
    };
    const text::MarkdownDocument orig = md::parse_markdown(lines);
    const std::vector<std::byte> bytes = protocol::encode_markdown_payload(orig);
    const std::optional<text::MarkdownDocument> decoded = protocol::decode_markdown_payload(bytes);
    REQUIRE(decoded.has_value());
    if (decoded) {
        CHECK(decoded->blocks.size() == orig.blocks.size());
        CHECK(decoded->truncated == orig.truncated);
        REQUIRE(decoded->blocks.size() == 4);
        CHECK(decoded->blocks[2].marker == "Python");
        CHECK(decoded->blocks[2].code_spans == orig.blocks[2].code_spans);
        CHECK(decoded->blocks[3].table_rows == orig.blocks[3].table_rows);
    }

    // Truncated, trailing bytes, bad block kind and oversized count are rejected.
    CHECK_FALSE(protocol::decode_markdown_payload({}).has_value());
    CHECK_FALSE(
        protocol::decode_markdown_payload(std::span{bytes}.first(bytes.size() - 1)).has_value());
    std::vector<std::byte> trailing = bytes;
    trailing.push_back(std::byte{0});
    CHECK_FALSE(protocol::decode_markdown_payload(trailing).has_value());
    std::vector<std::byte> bad_kind = bytes;
    bad_kind[8] = std::byte{99};
    CHECK_FALSE(protocol::decode_markdown_payload(bad_kind).has_value());

    // Regression 5: non-zero header padding and block reserved bytes are rejected.
    for (const std::size_t pad_offset :
         {std::size_t{5}, std::size_t{6}, std::size_t{7}, std::size_t{11}}) {
        std::vector<std::byte> bad_pad = bytes;
        bad_pad[pad_offset] = std::byte{1};
        CHECK_FALSE(protocol::decode_markdown_payload(bad_pad).has_value());
    }

    // Regression 3 (IPC): decode_markdown_payload rejects payloads exceeding global table-cell or
    // total-run caps even when text bytes are zero.
    {
        text::MarkdownDocument oversized_tables;
        oversized_tables.blocks.reserve(2);
        constexpr std::size_t cols = text::kMaxMarkdownTableCols;
        constexpr std::size_t rows = 150;
        for (int t = 0; t < 2; ++t) {
            text::MarkdownBlock tbl;
            tbl.kind = text::BlockKind::table;
            tbl.alignments.assign(cols, text::TableAlign::left);
            tbl.table_rows.assign(rows, std::vector<std::vector<text::InlineRun>>(cols));
            oversized_tables.blocks.push_back(std::move(tbl));
        }
        // 2 * 150 * 32 = 9600 cells > kMaxMarkdownTotalTableCells (4096).
        const std::vector<std::byte> raw = protocol::encode_markdown_payload(oversized_tables);
        CHECK_FALSE(protocol::decode_markdown_payload(raw).has_value());
    }
    {
        text::MarkdownDocument oversized_runs;
        oversized_runs.blocks.reserve(100);
        for (std::size_t b = 0; b < 100; ++b) {
            text::MarkdownBlock para;
            para.kind = text::BlockKind::paragraph;
            para.inlines.assign(200,
                                text::InlineRun{.text = {}, .style = text::InlineStyle::plain});
            oversized_runs.blocks.push_back(std::move(para));
        }
        // 100 * 200 = 20000 runs > kMaxMarkdownTotalRuns (16384).
        const std::vector<std::byte> raw = protocol::encode_markdown_payload(oversized_runs);
        CHECK_FALSE(protocol::decode_markdown_payload(raw).has_value());
    }
}

TEST_CASE("markdown integration: caged nordend-preview helper parses only when requested") {
    const nordend::test::TempDir dir;
    const fs::path file = dir.path / "guide.md";
    {
        std::ofstream out{file};
        out << "# Guide\n\nParagraph with **bold** and [link](https://example.com).\n";
    }
    nordend::isolate::HelperOptions opts;
    opts.program = NORDEND_PREVIEW_HELPER;
    opts.max_helpers = 1;
    nordend::isolate::Helpers helpers{opts};

    // Quick Look request (markdown = true): returns both highlighted source and parsed Markdown.
    const text::Loaded rendered =
        helpers.load_text({.path = file, .mime = "text/markdown", .limits = {.markdown = true}});
    REQUIRE(rendered.failure == text::Failure::none);
    CHECK(rendered.text.language == "Markdown");
    CHECK_FALSE(rendered.text.lines.empty());
    REQUIRE(rendered.text.markdown.has_value());
    if (rendered.text.markdown) {
        REQUIRE(rendered.text.markdown->blocks.size() == 2);
        CHECK(rendered.text.markdown->blocks[0].kind == text::BlockKind::heading);
        CHECK(rendered.text.markdown->blocks[1].kind == text::BlockKind::paragraph);
    }

    // Info pane request (markdown = false): no Markdown parsing overhead.
    const text::Loaded summary_only =
        helpers.load_text({.path = file,
                           .mime = "text/markdown",
                           .limits = {.max_bytes = 8192, .max_line_bytes = 256, .max_lines = 40}});
    REQUIRE(summary_only.failure == text::Failure::none);
    CHECK(summary_only.text.language == "Markdown");
    CHECK_FALSE(summary_only.text.markdown.has_value());
}

TEST_CASE("font system: lazy bold and italic typefaces shape and cache distinctly") {
    nordend::ui::FontSystem fonts;
    const std::size_t before = fonts.layouts_shaped();
    const auto& plain = fonts.layout("Hello", 14.0F, 1.0F, 0.0F, nordend::ui::Ellipsis::end,
                                     nordend::ui::Typeface::proportional);
    const auto& bold = fonts.layout("Hello", 14.0F, 1.0F, 0.0F, nordend::ui::Ellipsis::end,
                                    nordend::ui::Typeface::bold);
    const auto& italic = fonts.layout("Hello", 14.0F, 1.0F, 0.0F, nordend::ui::Ellipsis::end,
                                      nordend::ui::Typeface::italic);
    const auto& bi = fonts.layout("Hello", 14.0F, 1.0F, 0.0F, nordend::ui::Ellipsis::end,
                                  nordend::ui::Typeface::bold_italic);
    CHECK(plain.width > 0.0F);
    CHECK(bold.width > 0.0F);
    CHECK(italic.width > 0.0F);
    CHECK(bi.width > 0.0F);
    CHECK(fonts.layouts_shaped() == before + 4);
    // Second lookup hits the cache.
    static_cast<void>(fonts.layout("Hello", 14.0F, 1.0F, 0.0F, nordend::ui::Ellipsis::end,
                                   nordend::ui::Typeface::bold));
    CHECK(fonts.layouts_shaped() == before + 4);
}

TEST_CASE("quick look: Markdown defaults to rendered preview, toggles to source, info pane plain") {
    const nordend::test::TempDir dir;
    const fs::path md_path = dir.path / "readme.md";
    {
        std::ofstream out{md_path};
        out << "# Heading\n\nSome **bold** text and `code`.\n\n| A | B |\n|---|---|\n| 1 | 2 |\n";
    }
    {
        std::ofstream out{dir.path / "z_other.txt"};
        out << "other\n";
    }

    // Info pane summary keeps plain highlighted first lines (no parsed Markdown).
    const std::shared_ptr<const nordend::fs::MimeDatabase> mime = nordend::fs::MimeDatabase::load();
    const nordend::fs::MimeId md_mime = mime->by_name("readme.md").mime;
    const nordend::preview::Provider& provider = nordend::preview::provider_for(*mime, md_mime);
    const nordend::core::CancelToken cancel;
    const nordend::preview::Summary summary =
        nordend::preview::summarize(md_path, mime->name(md_mime), provider.kind(), mime, cancel);
    REQUIRE(summary.text.has_value());
    if (summary.text) {
        CHECK_FALSE(summary.text->lines.empty());
        CHECK_FALSE(summary.text->markdown.has_value());
    }

    // Quick Look opens Markdown in rendered Preview by default; Ctrl+U toggles to Source.
    EventLoop loop;
    WorkerPool pool{loop, 2};
    nordend::fs::DirectoryWatcher watcher{loop};
    Browser browser{loop, pool, watcher, mime, [] {}, [](nordend::ui::CursorShape /*shape*/) {}};
    std::vector<std::pair<fs::path, std::vector<std::string>>> opened;
    browser.set_open_handler(
        [&](const fs::path& directory, const std::vector<nordend::fs::Entry>& files) {
            std::vector<std::string> names;
            names.reserve(files.size());
            for (const nordend::fs::Entry& file : files) {
                names.push_back(file.name);
            }
            opened.emplace_back(directory, std::move(names));
        });
    std::vector<nordend::views::SystemClipboard::Format> copied;
    nordend::views::SystemClipboard clipboard;
    clipboard.offer = [&](std::vector<nordend::views::SystemClipboard::Format> formats) {
        copied = std::move(formats);
    };
    browser.set_system_clipboard(std::move(clipboard));

    browser.open(dir.path);
    REQUIRE(run_until(loop, [&] { return !browser.loading(); }));
    browser.columns().column(0).folder().sniff(0, 10);
    REQUIRE(run_until(loop, [&] {
        const auto& folder = browser.columns().column(0).folder();
        if (folder.entries().size() < 2) {
            return false;
        }
        return std::ranges::all_of(folder.entries(), [&](const nordend::fs::Entry& entry) {
            return folder.mime_of(entry) != nordend::fs::kUnknownMime;
        });
    }));

    const auto press = [&](xkb_keysym_t key, nordend::ui::Modifiers mods = {}) {
        nordend::ui::KeyEvent event;
        event.keysym = key;
        event.modifiers = mods;
        return browser.key(event, Browser::Clock::now());
    };

    REQUIRE(press(XKB_KEY_Down));
    REQUIRE(press(XKB_KEY_space));
    QuickLook& look = browser.quick_look();
    REQUIRE(look.is_open());
    REQUIRE(run_until(loop, [&] { return !look.loading() && look.content() != nullptr; }));

    CHECK(look.has_markdown());
    CHECK(look.showing_markdown_preview());
    CHECK_FALSE(look.shows_text());

    // In rendered Preview mode, Ctrl+A is swallowed and does not select files underneath.
    REQUIRE(browser.columns().column(0).folder().selected_count() == 1);
    REQUIRE(press(XKB_KEY_a, {.ctrl = true}));
    CHECK(browser.columns().column(0).folder().selected_count() == 1);

    // In Preview mode, Ctrl+C copies the file and Ctrl+O opens it without closing Quick Look.
    REQUIRE(press(XKB_KEY_c, {.ctrl = true}));
    CHECK(look.is_open());
    REQUIRE_FALSE(copied.empty());
    CHECK(copied.front().first == "x-special/gnome-copied-files");
    REQUIRE(press(XKB_KEY_o, {.ctrl = true}));
    CHECK(look.is_open());
    REQUIRE(opened.size() == 1);
    CHECK(opened.front().first == dir.path);
    CHECK(opened.front().second == std::vector<std::string>{"readme.md"});

    // Ctrl+U switches to Source mode where text selection and Ctrl+A / Ctrl+C copy text.
    REQUIRE(press(XKB_KEY_u, {.ctrl = true}));
    CHECK_FALSE(look.showing_markdown_preview());
    CHECK(look.shows_text());
    REQUIRE(press(XKB_KEY_a, {.ctrl = true}));
    CHECK(look.selected_text().find("# Heading") != std::string::npos);
    REQUIRE(press(XKB_KEY_c, {.ctrl = true}));
    REQUIRE_FALSE(copied.empty());
    CHECK(copied.front().first == "text/plain;charset=utf-8");

    // Ctrl+U switches back to rendered Preview.
    REQUIRE(press(XKB_KEY_u, {.ctrl = true}));
    CHECK(look.showing_markdown_preview());

    // Offscreen draw + click on Source / Preview toggle pill buttons when OpenGL is available.
    try {
        nordend::ui::Offscreen gl{960, 700};
        nordend::ui::FontSystem fonts;
        nordend::ui::Renderer renderer{fonts};
        nordend::ui::IconSet icons{fonts};
        const auto draw = [&] {
            renderer.begin_frame(960, 700, 1.0F, {});
            browser.draw(renderer, {0.0F, 0.0F, 960.0F, 700.0F}, nordend::theme::Palette{}, icons,
                         Browser::Clock::now() + 1s);
            renderer.end_frame();
        };
        draw();
        const nordend::ui::Rect src_btn = look.source_button_rect();
        const nordend::ui::Rect prev_btn = look.preview_button_rect();
        REQUIRE_FALSE(src_btn.empty());
        REQUIRE_FALSE(prev_btn.empty());

        // Click Source button: switches to Source without closing Quick Look.
        nordend::ui::PointerEvent click;
        click.kind = nordend::ui::PointerEvent::Kind::press;
        click.button = nordend::ui::PointerButton::left;
        click.click_count = 1;
        click.x = src_btn.x + (src_btn.width / 2.0F);
        click.y = src_btn.y + (src_btn.height / 2.0F);
        browser.pointer(click, Browser::Clock::now() + 1s);
        CHECK(look.is_open());
        CHECK_FALSE(look.showing_markdown_preview());
        draw();

        // Click Preview button: switches back to rendered Preview without closing Quick Look.
        click.x = prev_btn.x + (prev_btn.width / 2.0F);
        click.y = prev_btn.y + (prev_btn.height / 2.0F);
        browser.pointer(click, Browser::Clock::now() + 1s);
        CHECK(look.is_open());
        CHECK(look.showing_markdown_preview());
        draw();
    } catch (const std::runtime_error& error) {
        MESSAGE("no offscreen OpenGL: " << error.what());
    }
}

TEST_CASE("markdown view: word width cache avoids reshaping on resize and clears") {
    const std::vector<std::string> lines{
        "# Title",
        "",
        "Short words wrap cleanly across widths with **bold**, *italic* and `code` runs.",
        "Another line with short words and **bold** runs to exercise cache hits.",
        "",
        "- First item with short words",
        "- Second item with short words",
        "",
        "| Key | Val |",
        "|-----|-----|",
        "| One | Two |",
    };
    const text::MarkdownDocument doc = md::parse_markdown(lines);

    try {
        nordend::ui::Offscreen gl{800, 600};
        nordend::ui::FontSystem fonts;
        nordend::ui::Renderer renderer{fonts};
        nordend::views::MarkdownView view;

        renderer.begin_frame(800, 600, 1.0F, {});
        const float wide_h = view.ensure_layout(renderer, doc, 600.0F);
        CHECK(wide_h > 0.0F);
        const std::size_t cached = view.word_cache_size();
        CHECK(cached > 0);
        const std::size_t shaped_after_first = fonts.layouts_shaped();

        // Resizing to narrower and wider widths reuses cached word widths with zero reshaping.
        const float narrow_h = view.ensure_layout(renderer, doc, 320.0F);
        CHECK(narrow_h >= wide_h);
        CHECK(fonts.layouts_shaped() == shaped_after_first);
        CHECK(view.word_cache_size() == cached);

        static_cast<void>(view.ensure_layout(renderer, doc, 480.0F));
        CHECK(fonts.layouts_shaped() == shaped_after_first);
        renderer.end_frame();

        // Changing display scale drops the word cache and reshapes at the new scale.
        renderer.begin_frame(800, 600, 2.0F, {});
        static_cast<void>(view.ensure_layout(renderer, doc, 480.0F));
        CHECK(fonts.layouts_shaped() > shaped_after_first);
        renderer.end_frame();

        view.clear();
        CHECK(view.word_cache_size() == 0);
    } catch (const std::runtime_error& error) {
        MESSAGE("no offscreen OpenGL: " << error.what());
    }
}
