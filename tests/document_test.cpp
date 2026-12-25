#include "nordend/formats/document/document.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <sys/mman.h>
#include <unistd.h>
#include <utility>
#include <variant>
#include <vector>
#include <zlib.h>

#include <doctest/doctest.h>

#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/isolate/helpers.hpp"
#include "nordend/preview/preview.hpp"
#include "output.hpp"
#include "temp_dir.hpp"
#include "xml.hpp"

namespace doc = nordend::formats::document;
namespace fs = std::filesystem;

namespace {

std::string joined(const nordend::text::Text& text) {
    std::string out;
    for (std::size_t i = 0; i < text.lines.size(); ++i) {
        if (i > 0) {
            out.push_back('\n');
        }
        out += text.lines[i];
    }
    return out;
}

void put16(std::string& out, std::uint32_t value) {
    out.push_back(static_cast<char>(value & 0xFFU));
    out.push_back(static_cast<char>((value >> 8U) & 0xFFU));
}

void put32(std::string& out, std::uint32_t value) {
    put16(out, value & 0xFFFFU);
    put16(out, value >> 16U);
}

std::string raw_deflate(std::string_view data) {
    z_stream z{};
    REQUIRE(deflateInit2(&z, 9, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) == Z_OK);
    std::string out(deflateBound(&z, static_cast<uLong>(data.size())), '\0');
    z.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(data.data()));  // NOLINT: zlib API
    z.avail_in = static_cast<uInt>(data.size());
    z.next_out = reinterpret_cast<Bytef*>(out.data());  // NOLINT: zlib API
    z.avail_out = static_cast<uInt>(out.size());
    REQUIRE(deflate(&z, Z_FINISH) == Z_STREAM_END);
    out.resize(z.total_out);
    deflateEnd(&z);
    return out;
}

struct ZipEntry {
    std::string name;
    std::string data;
    bool deflate{false};
};

std::string make_zip(const std::vector<ZipEntry>& entries) {
    std::string out;
    std::vector<std::uint32_t> locals;
    locals.reserve(entries.size());
    std::vector<std::string> packed;
    packed.reserve(entries.size());
    for (const ZipEntry& item : entries) {
        const std::string data = item.deflate ? raw_deflate(item.data) : item.data;
        const auto crc = static_cast<std::uint32_t>(
            crc32(0, reinterpret_cast<const Bytef*>(item.data.data()),  // NOLINT: zlib API
                  static_cast<uInt>(item.data.size())));
        locals.push_back(static_cast<std::uint32_t>(out.size()));
        put32(out, 0x04034B50);
        put16(out, 20);
        put16(out, 0);
        put16(out, item.deflate ? 8 : 0);
        put16(out, 0);
        put16(out, 0x5B6F);
        put32(out, crc);
        put32(out, static_cast<std::uint32_t>(data.size()));
        put32(out, static_cast<std::uint32_t>(item.data.size()));
        put16(out, static_cast<std::uint32_t>(item.name.size()));
        put16(out, 0);
        out += item.name;
        out += data;
        packed.push_back(data);
    }
    const auto dir_offset = static_cast<std::uint32_t>(out.size());
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const ZipEntry& item = entries[i];
        const auto crc = static_cast<std::uint32_t>(
            crc32(0, reinterpret_cast<const Bytef*>(item.data.data()),  // NOLINT: zlib API
                  static_cast<uInt>(item.data.size())));
        put32(out, 0x02014B50);
        put16(out, (3U << 8U) | 20U);
        put16(out, 20);
        put16(out, 0);
        put16(out, item.deflate ? 8 : 0);
        put16(out, 0);
        put16(out, 0x5B6F);
        put32(out, crc);
        put32(out, static_cast<std::uint32_t>(packed[i].size()));
        put32(out, static_cast<std::uint32_t>(item.data.size()));
        put16(out, static_cast<std::uint32_t>(item.name.size()));
        put16(out, 0);
        put16(out, 0);
        put16(out, 0);
        put16(out, 0);
        put32(out, 0100644U << 16U);
        put32(out, locals[i]);
        out += item.name;
    }
    const auto dir_size = static_cast<std::uint32_t>(out.size()) - dir_offset;
    put32(out, 0x06054B50);
    put16(out, 0);
    put16(out, 0);
    put16(out, static_cast<std::uint32_t>(entries.size()));
    put16(out, static_cast<std::uint32_t>(entries.size()));
    put32(out, dir_size);
    put32(out, dir_offset);
    put16(out, 0);
    return out;
}

nordend::text::Loaded read_bytes(std::string_view bytes, doc::Format format,
                                 const nordend::text::Limits& limits = {}) {
    const int fd = ::memfd_create("doc-test", MFD_CLOEXEC);
    REQUIRE(fd >= 0);
    REQUIRE(::write(fd, bytes.data(), bytes.size()) == static_cast<ssize_t>(bytes.size()));
    nordend::text::Loaded loaded = doc::read_format(fd, format, limits);
    ::close(fd);
    return loaded;
}

}  // namespace

TEST_CASE(
    "document xml: predefined entities, numeric refs, CDATA, depth cap and no DTD expansion") {
    struct Collect final : doc::xml::Visitor {
        std::string text;

        bool on_start(std::string_view /*name*/,
                      const std::vector<doc::xml::Attribute>& /*attrs*/) override {
            return true;
        }

        bool on_end(std::string_view /*name*/) override { return true; }

        bool on_text(std::string_view t) override {
            text.append(t);
            return true;
        }
    };

    // Billion laughs DTD must be skipped and custom entities never expanded.
    const std::string_view bomb =
        R"(<?xml version="1.0"?>)"
        R"(<!DOCTYPE lolz [<!ENTITY lol "lol"><!ENTITY lol2 "&lol;&lol;">]>)"
        R"(<root>&lol2;A &amp; B &lt;3&gt; &quot;q&quot; &apos;s&apos; &#65;&#x21;<![CDATA[<raw>]]><!--ignored--></root>)";
    Collect collected;
    CHECK(doc::xml::parse(bomb, collected));
    CHECK(collected.text == "A & B <3> \"q\" 's' A!<raw>");

    // Nesting beyond kMaxDepth fails cleanly without recursion.
    std::string deep;
    for (std::size_t i = 0; i <= doc::xml::kMaxDepth + 5; ++i) {
        deep += "<a>";
    }
    Collect deep_collect;
    CHECK_FALSE(doc::xml::parse(deep, deep_collect));
}

TEST_CASE("document csv/tsv: delimiter detection, quotes, alignment, limits and binary guard") {
    const std::string_view csv =
        "Name,City,Score\r\n"
        "\"Alice, A.\",\"War\nsaw\",98\r\n"
        "\"Bob \"\"B\"\"\",Kraków,87.5\r\n";
    const nordend::text::Loaded loaded = read_bytes(csv, doc::Format::csv);
    REQUIRE(loaded.failure == nordend::text::Failure::none);
    CHECK(loaded.text.extracted);
    CHECK(loaded.text.language == "CSV");
    REQUIRE(loaded.text.lines.size() == 4);  // header, rule, 2 rows
    CHECK(loaded.text.lines[0].find("Name") != std::string::npos);
    CHECK(loaded.text.lines[1].find("\xE2\x94\x80") != std::string::npos);  // ─
    CHECK(loaded.text.lines[2].find("Alice, A.") != std::string::npos);
    CHECK(loaded.text.lines[2].find("War saw") != std::string::npos);
    CHECK(loaded.text.lines[3].find("Bob \"B\"") != std::string::npos);
    CHECK_FALSE(loaded.text.spans.empty());

    // Semicolon-separated CSV.
    const nordend::text::Loaded semi = read_bytes("Kraj;Liczba\nPolska;42\n", doc::Format::csv);
    REQUIRE(semi.failure == nordend::text::Failure::none);
    REQUIRE(semi.text.lines.size() == 3);
    CHECK(semi.text.lines[0].find("Kraj") != std::string::npos);
    CHECK(semi.text.lines[2].find("Polska") != std::string::npos);

    // TSV always uses tab.
    const nordend::text::Loaded tsv = read_bytes("a,b\tc\n1,2\t3\n", doc::Format::tsv);
    REQUIRE(tsv.failure == nordend::text::Failure::none);
    CHECK(tsv.text.language == "TSV");
    REQUIRE(tsv.text.lines.size() == 3);
    CHECK(tsv.text.lines[0].find("a,b") != std::string::npos);

    // Binary (NUL) is refused as binary.
    const std::string nul{"a,b\0c", 5};
    CHECK(read_bytes(nul, doc::Format::csv).failure == nordend::text::Failure::binary);

    // Small InfoPane limits are honoured strictly.
    std::string many;
    many += "col1,col2\n";
    for (int i = 0; i < 200; ++i) {
        many += "row" + std::to_string(i) + "," + std::to_string(i * 10) + "\n";
    }
    const nordend::text::Limits small{
        .max_bytes = 8192, .max_line_bytes = 256, .max_lines = 40, .tab_width = 4, .tail = false};
    const nordend::text::Loaded clipped = read_bytes(many, doc::Format::csv, small);
    REQUIRE(clipped.failure == nordend::text::Failure::none);
    CHECK(clipped.text.truncated);
    CHECK(clipped.text.lines.size() <= 40);
}

TEST_CASE("document rtf: extracts text, unicode and cp1252 while skipping header groups") {
    const std::string_view rtf =
        R"({\rtf1\ansi\deff0{\fonttbl{\f0 Arial;}}{\colortbl;\red0\green0\blue0;})"
        R"({\*\generator HiddenTool;}Hello \u322?\'f3d\'9f!\par Second \'80 line\emdash ok})";
    const nordend::text::Loaded loaded = read_bytes(rtf, doc::Format::rtf);
    REQUIRE(loaded.failure == nordend::text::Failure::none);
    CHECK(loaded.text.extracted);
    CHECK(loaded.text.language == "RTF");
    const std::string text = joined(loaded.text);
    CHECK(text.find("Arial") == std::string::npos);
    CHECK(text.find("HiddenTool") == std::string::npos);
    CHECK(text.find("Hello łódŸ!") != std::string::npos);
    CHECK(text.find("Second € line—ok") != std::string::npos);

    CHECK(read_bytes("not rtf at all", doc::Format::rtf).failure ==
          nordend::text::Failure::unreadable);

    // Long paragraph without \par must flush periodically and stop once limits are reached.
    std::string huge_rtf = R"({\rtf1\ansi )";
    huge_rtf.reserve(300'000);
    for (int i = 0; i < 30'000; ++i) {
        huge_rtf += "word12345 ";
    }
    huge_rtf += '}';
    const nordend::text::Limits small{
        .max_bytes = 8192, .max_line_bytes = 256, .max_lines = 40, .tab_width = 4, .tail = false};
    const nordend::text::Loaded clipped = read_bytes(huge_rtf, doc::Format::rtf, small);
    REQUIRE(clipped.failure == nordend::text::Failure::none);
    CHECK(clipped.text.truncated);
    CHECK(clipped.text.lines.size() <= 40);
    CHECK(joined(clipped.text).find("word12345") != std::string::npos);

    // Windows-1250 (Polish) and Windows-1251 (Cyrillic) via \ansicpg.
    const std::string_view pl_rtf =
        R"({\rtf1\ansi\ansicpg1250 za\'bf\'f3\'b3\'e6 g\'ea\'9cl\'b9 ja\'9f\'f1})";
    const nordend::text::Loaded pl = read_bytes(pl_rtf, doc::Format::rtf);
    REQUIRE(pl.failure == nordend::text::Failure::none);
    CHECK(joined(pl.text) == "zażółć gęślą jaźń");

    const std::string_view ru_rtf = R"({\rtf1\ansi\ansicpg1251 \'cf\'f0\'e8\'e2\'e5\'f2})";
    const nordend::text::Loaded ru = read_bytes(ru_rtf, doc::Format::rtf);
    REQUIRE(ru.failure == nordend::text::Failure::none);
    CHECK(joined(ru.text) == "Привет");
}

TEST_CASE("document odf: ODT, ODS (with huge repeats) and ODP") {
    const std::string odt = make_zip({
        {"meta.xml",
         "<office:document-meta><office:meta><dc:title>Trip Notes</dc:title>"
         "<dc:creator>Ada</dc:creator></office:meta></office:document-meta>"},
        {"content.xml",
         "<office:document-content><office:body><office:text>"
         "<text:h>Day 1</text:h><text:p>Hello<text:s text:c=\"2\"/>world.</text:p>"
         "</office:text></office:body></office:document-content>"},
    });
    const nordend::text::Loaded odt_res = read_bytes(odt, doc::Format::odt);
    REQUIRE(odt_res.failure == nordend::text::Failure::none);
    CHECK(odt_res.text.language == "ODT");
    const std::string odt_text = joined(odt_res.text);
    CHECK(odt_text.find("Trip Notes") != std::string::npos);
    CHECK(odt_text.find("Ada") != std::string::npos);
    CHECK(odt_text.find("Day 1") != std::string::npos);
    CHECK(odt_text.find("Hello  world.") != std::string::npos);

    // ODS with Calc-style huge empty row/column repeat counts must not blow up memory.
    const std::string ods = make_zip({
        {"content.xml",
         "<office:document-content><office:body><office:spreadsheet>"
         "<table:table table:name=\"Budget\">"
         "<table:table-row><table:table-cell><text:p>Item</text:p></table:table-cell>"
         "<table:table-cell><text:p>Cost</text:p></table:table-cell>"
         "<table:table-cell table:number-columns-repeated=\"16384\"/></table:table-row>"
         "<table:table-row><table:table-cell><text:p>Coffee</text:p></table:table-cell>"
         "<table:table-cell><text:p>12</text:p></table:table-cell></table:table-row>"
         "<table:table-row table:number-rows-repeated=\"1048576\">"
         "<table:table-cell table:number-columns-repeated=\"16384\"/></table:table-row>"
         "</table:table></office:spreadsheet></office:body></office:document-content>"},
    });
    const nordend::text::Loaded ods_res = read_bytes(ods, doc::Format::ods);
    REQUIRE(ods_res.failure == nordend::text::Failure::none);
    CHECK(ods_res.text.language == "ODS");
    const std::string ods_text = joined(ods_res.text);
    CHECK(ods_text.find("Budget") != std::string::npos);
    CHECK(ods_text.find("Coffee") != std::string::npos);
    CHECK(ods_res.text.lines.size() < 10);

    // ODS with huge non-empty repeats (64 cols x 500 rows x 4 KiB text) must stay tightly bounded.
    const std::string big_cell(4096, 'X');
    const std::string ods_repeated = make_zip({
        {"content.xml",
         "<office:document-content><office:body><office:spreadsheet>"
         "<table:table table:name=\"Big\">"
         "<table:table-row table:number-rows-repeated=\"500\">"
         "<table:table-cell table:number-columns-repeated=\"64\"><text:p>" +
             big_cell +
             "</text:p></table:table-cell></table:table-row>"
             "</table:table></office:spreadsheet></office:body></office:document-content>"},
    });
    const nordend::text::Limits small{
        .max_bytes = 8192, .max_line_bytes = 256, .max_lines = 40, .tab_width = 4, .tail = false};
    const nordend::text::Loaded ods_rep_res = read_bytes(ods_repeated, doc::Format::ods, small);
    REQUIRE(ods_rep_res.failure == nordend::text::Failure::none);
    CHECK(ods_rep_res.text.truncated);
    CHECK(ods_rep_res.text.lines.size() <= 40);
    CHECK(joined(ods_rep_res.text).size() <= small.max_bytes);

    const std::string odp = make_zip({
        {"content.xml",
         "<office:document-content><office:body><office:presentation>"
         "<draw:page draw:name=\"Intro\"><draw:frame><draw:text-box>"
         "<text:p>Welcome aboard</text:p></draw:text-box></draw:frame></draw:page>"
         "</office:presentation></office:body></office:document-content>"},
    });
    const nordend::text::Loaded odp_res = read_bytes(odp, doc::Format::odp);
    REQUIRE(odp_res.failure == nordend::text::Failure::none);
    CHECK(odp_res.text.language == "ODP");
    const std::string odp_text = joined(odp_res.text);
    CHECK(odp_text.find("Intro") != std::string::npos);
    CHECK(odp_text.find("Welcome aboard") != std::string::npos);
}

TEST_CASE("document ooxml: DOCX, XLSX (shared strings + inline) and PPTX slide order") {
    const std::string docx = make_zip({
        {"docProps/core.xml", "<cp:coreProperties><dc:title>Report</dc:title></cp:coreProperties>"},
        {"word/document.xml",
         "<w:document><w:body>"
         "<w:p><w:pPr><w:pStyle w:val=\"Heading1\"/></w:pPr><w:r><w:t>Summary</w:t></w:r></w:p>"
         "<w:p><w:r><w:t>First paragraph.</w:t></w:r></w:p>"
         "</w:body></w:document>"},
    });
    const nordend::text::Loaded docx_res = read_bytes(docx, doc::Format::docx);
    REQUIRE(docx_res.failure == nordend::text::Failure::none);
    CHECK(docx_res.text.language == "DOCX");
    const std::string docx_text = joined(docx_res.text);
    CHECK(docx_text.find("Report") != std::string::npos);
    CHECK(docx_text.find("Summary") != std::string::npos);
    CHECK(docx_text.find("First paragraph.") != std::string::npos);

    const std::string xlsx = make_zip({
        {"xl/workbook.xml",
         R"(<workbook><sheets><sheet name="Sales" r:id="rId1"/></sheets></workbook>)"},
        {"xl/_rels/workbook.xml.rels",
         "<Relationships>"
         "<Relationship Id=\"rId1\" "
         "Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet\" "
         "Target=\"worksheets/sheet1.xml\"/>"
         "</Relationships>"},
        {"xl/sharedStrings.xml",
         "<sst><si><t>Product</t></si><si><t>Qty</t></si><si><t>Camera</t></si></sst>"},
        {"xl/worksheets/sheet1.xml",
         "<worksheet><sheetData>"
         "<row r=\"1\"><c r=\"A1\" t=\"s\"><v>0</v></c><c r=\"B1\" t=\"s\"><v>1</v></c></row>"
         "<row r=\"2\"><c r=\"A2\" t=\"s\"><v>2</v></c><c r=\"B2\"><v>7</v></c>"
         "<c r=\"C2\" t=\"inlineStr\"><is><t>New</t></is></c>"
         "<c r=\"ZZ2\" t=\"inlineStr\"><is><t>FarAway</t></is></c></row>"
         "</sheetData></worksheet>"},
    });
    const nordend::text::Loaded xlsx_res = read_bytes(xlsx, doc::Format::xlsx);
    REQUIRE(xlsx_res.failure == nordend::text::Failure::none);
    CHECK(xlsx_res.text.language == "XLSX");
    CHECK(xlsx_res.text.truncated);
    const std::string xlsx_text = joined(xlsx_res.text);
    CHECK(xlsx_text.find("Sales") != std::string::npos);
    CHECK(xlsx_text.find("Product") != std::string::npos);
    CHECK(xlsx_text.find("Camera") != std::string::npos);
    CHECK(xlsx_text.find("New") != std::string::npos);
    CHECK(xlsx_text.find("FarAway") == std::string::npos);

    // PPTX: slide2.xml must appear before slide10.xml (numeric sort, not lexicographic).
    const std::string pptx = make_zip({
        {"ppt/slides/slide10.xml", "<p:sld><a:p><a:r><a:t>Tenth</a:t></a:r></a:p></p:sld>"},
        {"ppt/slides/slide2.xml", "<p:sld><a:p><a:r><a:t>Second</a:t></a:r></a:p></p:sld>"},
    });
    const nordend::text::Loaded pptx_res = read_bytes(pptx, doc::Format::pptx);
    REQUIRE(pptx_res.failure == nordend::text::Failure::none);
    CHECK(pptx_res.text.language == "PPTX");
    const std::string pptx_text = joined(pptx_res.text);
    const std::size_t pos2 = pptx_text.find("Second");
    const std::size_t pos10 = pptx_text.find("Tenth");
    REQUIRE(pos2 != std::string::npos);
    REQUIRE(pos10 != std::string::npos);
    CHECK(pos2 < pos10);
}

TEST_CASE("document epub: spine order, metadata, HTML cleanup and traversal rejection") {
    const std::string epub = make_zip({
        {"META-INF/container.xml",
         "<container><rootfiles>"
         "<rootfile full-path=\"OEBPS/content.opf\"/>"
         "</rootfiles></container>"},
        {"OEBPS/content.opf",
         "<package><metadata><dc:title>Nordend Tale</dc:title><dc:creator>J. Doe</dc:creator>"
         "</metadata><manifest>"
         "<item id=\"c1\" href=\"ch1.xhtml\"/>"
         "<item id=\"nul\" href=\"ch%001.xhtml\"/>"
         "<item id=\"evil\" href=\"../../etc/passwd\"/>"
         "</manifest><spine><itemref idref=\"evil\"/><itemref idref=\"nul\"/><itemref "
         "idref=\"c1\"/></spine></package>"},
        {"OEBPS/ch1.xhtml",
         "<html><head><title>Ignored</title><style>body{color:red}</style></head>"
         "<body><h1>Chapter One</h1><p>It was a\n\tbright day.</p></body></html>"},
    });
    const nordend::text::Loaded res = read_bytes(epub, doc::Format::epub);
    REQUIRE(res.failure == nordend::text::Failure::none);
    CHECK(res.text.language == "EPUB");
    const std::string text = joined(res.text);
    CHECK(text.find("Nordend Tale") != std::string::npos);
    CHECK(text.find("J. Doe") != std::string::npos);
    const std::size_t ch1 = text.find("Chapter One");
    REQUIRE(ch1 != std::string::npos);
    CHECK(text.find("Chapter One", ch1 + 1) == std::string::npos);
    CHECK(text.find("It was a bright day.") != std::string::npos);
    CHECK(text.find("body{color:red}") == std::string::npos);
}

TEST_CASE("document security: zip bomb ratio rejected and damaged archive fails cleanly") {
    // 1 MiB of zeros deflates to ~1 KiB (ratio ~1000:1 > 200:1 limit): must be rejected.
    const std::string bomb = make_zip({
        {"word/document.xml", std::string(std::size_t{1024} * 1024, ' '), true},
    });
    const nordend::text::Loaded bomb_res = read_bytes(bomb, doc::Format::docx);
    CHECK(bomb_res.failure == nordend::text::Failure::unreadable);

    const nordend::text::Loaded junk_res = read_bytes("not a zip", doc::Format::odt);
    CHECK(junk_res.failure == nordend::text::Failure::unreadable);
}

TEST_CASE("document fixes: nested paragraphs, Fallback, entity window, ODS repeats, XLSX rels") {
    // 1. ODT nested paragraph inside text:note keeps outer text intact and emits note separately.
    const std::string odt_nested = make_zip({
        {"content.xml",
         "<office:document-content><office:body><office:text>"
         "<text:p>Sentence<text:note><text:note-body><text:p>Note</text:p></text:note-body>"
         "</text:note> more</text:p>"
         "</office:text></office:body></office:document-content>"},
    });
    const nordend::text::Loaded odt_nested_res = read_bytes(odt_nested, doc::Format::odt);
    REQUIRE(odt_nested_res.failure == nordend::text::Failure::none);
    const std::string odt_nested_text = joined(odt_nested_res.text);
    CHECK(odt_nested_text.find("Sentence more") != std::string::npos);
    CHECK(odt_nested_text.find("Note") != std::string::npos);

    // 6. ODT text:s respects the 65536-byte paragraph cap.
    std::string many_spaces = "<office:document-content><office:body><office:text><text:p>A";
    for (int i = 0; i < 1200; ++i) {
        many_spaces += "<text:s text:c=\"64\"/>";
    }
    many_spaces += "TAIL</text:p></office:text></office:body></office:document-content>";
    const std::string odt_spaces = make_zip({{"content.xml", many_spaces}});
    const nordend::text::Loaded odt_spaces_res = read_bytes(odt_spaces, doc::Format::odt);
    REQUIRE(odt_spaces_res.failure == nordend::text::Failure::none);
    CHECK(joined(odt_spaces_res.text).find("TAIL") == std::string::npos);

    // 1. DOCX nested paragraph in text box and mc:AlternateContent skips mc:Fallback.
    const std::string docx_nested = make_zip({
        {"word/document.xml",
         "<w:document><w:body>"
         "<w:p><w:r><w:t>Before </w:t></w:r>"
         "<w:r><mc:AlternateContent>"
         "<mc:Choice><w:drawing><w:txbxContent><w:p><w:r><w:t>BoxText</w:t></w:r></w:p>"
         "</w:txbxContent></w:drawing></mc:Choice>"
         "<mc:Fallback><w:pict><w:txbxContent><w:p><w:r><w:t>BoxText</w:t></w:r></w:p>"
         "</w:txbxContent></w:pict></mc:Fallback>"
         "</mc:AlternateContent></w:r>"
         "<w:r><w:t>after</w:t></w:r></w:p>"
         "</w:body></w:document>"},
    });
    const nordend::text::Loaded docx_nested_res = read_bytes(docx_nested, doc::Format::docx);
    REQUIRE(docx_nested_res.failure == nordend::text::Failure::none);
    const std::string docx_nested_text = joined(docx_nested_res.text);
    CHECK(docx_nested_text.find("Before after") != std::string::npos);
    const std::size_t first_box = docx_nested_text.find("BoxText");
    REQUIRE(first_box != std::string::npos);
    CHECK(docx_nested_text.find("BoxText", first_box + 1) == std::string::npos);

    // 2. XML entity decoding stays linear on huge text full of '&' without ';'.
    std::string amps(50'000, '&');
    amps += "&amp;ok";
    const std::string decoded = doc::xml::decode_entities(amps);
    CHECK(decoded.size() == 50'003);
    CHECK(decoded.ends_with("&ok"));

    // 3. ODS repeated empty cells in the middle preserve column alignment while trailing are cut.
    const std::string ods_gap = make_zip({
        {"content.xml",
         "<office:document-content><office:body><office:spreadsheet>"
         "<table:table table:name=\"Gap\">"
         "<table:table-row>"
         "<table:table-cell><text:p>C0</text:p></table:table-cell>"
         "<table:table-cell><text:p>C1</text:p></table:table-cell>"
         "<table:table-cell><text:p>C2</text:p></table:table-cell>"
         "<table:table-cell><text:p>C3</text:p></table:table-cell>"
         "<table:table-cell><text:p>C4</text:p></table:table-cell>"
         "<table:table-cell><text:p>C5</text:p></table:table-cell>"
         "<table:table-cell><text:p>C6</text:p></table:table-cell>"
         "<table:table-cell><text:p>C7</text:p></table:table-cell>"
         "<table:table-cell><text:p>C8</text:p></table:table-cell>"
         "<table:table-cell><text:p>C9</text:p></table:table-cell>"
         "<table:table-cell><text:p>C10</text:p></table:table-cell>"
         "<table:table-cell><text:p>C11</text:p></table:table-cell>"
         "</table:table-row>"
         "<table:table-row>"
         "<table:table-cell><text:p>X</text:p></table:table-cell>"
         "<table:table-cell table:number-columns-repeated=\"10\"/>"
         "<table:table-cell><text:p>Y</text:p></table:table-cell>"
         "<table:table-cell table:number-columns-repeated=\"1024\"/>"
         "</table:table-row>"
         "</table:table></office:spreadsheet></office:body></office:document-content>"},
    });
    const nordend::text::Loaded ods_gap_res = read_bytes(ods_gap, doc::Format::ods);
    REQUIRE(ods_gap_res.failure == nordend::text::Failure::none);
    CHECK_FALSE(ods_gap_res.text.truncated);
    std::size_t col_c11 = std::string::npos;
    std::size_t col_y = std::string::npos;
    for (const std::string& line : ods_gap_res.text.lines) {
        if (const std::size_t p = line.find("C11"); p != std::string::npos) {
            col_c11 = p;
        }
        if (const std::size_t p = line.find('Y'); p != std::string::npos) {
            col_y = p;
        }
    }
    REQUIRE(col_c11 != std::string::npos);
    REQUIRE(col_y != std::string::npos);
    CHECK(col_y == col_c11);

    // 4. XLSX maps tabs via workbook.xml.rels in tab order, skips chartsheets, falls back safely.
    const std::string xlsx_rels = make_zip({
        {"xl/workbook.xml",
         "<workbook><sheets>"
         "<sheet id=\"wrong\" name=\"SecondTab\" r:id=\"rId2\"/>"
         "<sheet name=\"ChartTab\" r:id=\"rId3\"/>"
         "<sheet name=\"FirstTab\" r:id=\"rId1\"/>"
         "</sheets></workbook>"},
        {"xl/_rels/workbook.xml.rels",
         "<Relationships>"
         "<Relationship Id=\"rId1\" "
         "Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet\" "
         "Target=\"worksheets/sheet1.xml\"/>"
         "<Relationship Id=\"rId2\" "
         "Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet\" "
         "Target=\"/xl/worksheets/sheet2.xml\"/>"
         "<Relationship Id=\"rId3\" "
         "Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/chartsheet\" "
         "Target=\"chartsheets/chart1.xml\"/>"
         "</Relationships>"},
        {"xl/worksheets/sheet1.xml",
         "<worksheet><sheetData><row r=\"1\"><c r=\"A1\" t=\"inlineStr\"><is><t>ValOne</t></is>"
         "</c></row></sheetData></worksheet>"},
        {"xl/worksheets/sheet2.xml",
         "<worksheet><sheetData><row r=\"1\"><c r=\"A1\" t=\"inlineStr\"><is><t>ValTwo</t></is>"
         "</c></row></sheetData></worksheet>"},
        {"xl/chartsheets/chart1.xml", "<chartsheet/>"},
    });
    const nordend::text::Loaded xlsx_rels_res = read_bytes(xlsx_rels, doc::Format::xlsx);
    REQUIRE(xlsx_rels_res.failure == nordend::text::Failure::none);
    const std::string rels_text = joined(xlsx_rels_res.text);
    const std::size_t pos_second = rels_text.find("SecondTab");
    const std::size_t pos_val_two = rels_text.find("ValTwo");
    const std::size_t pos_first = rels_text.find("FirstTab");
    const std::size_t pos_val_one = rels_text.find("ValOne");
    REQUIRE(pos_second != std::string::npos);
    REQUIRE(pos_val_two != std::string::npos);
    REQUIRE(pos_first != std::string::npos);
    REQUIRE(pos_val_one != std::string::npos);
    CHECK(pos_second < pos_val_two);
    CHECK(pos_val_two < pos_first);
    CHECK(pos_first < pos_val_one);
    CHECK(rels_text.find("ChartTab") == std::string::npos);

    // Without rels, fallback uses "Sheet N" rather than misaligned workbook names.
    const std::string xlsx_no_rels = make_zip({
        {"xl/workbook.xml", "<workbook><sheets><sheet name=\"Unmapped\"/></sheets></workbook>"},
        {"xl/worksheets/sheet1.xml",
         "<worksheet><sheetData><row r=\"1\"><c r=\"A1\" t=\"inlineStr\"><is><t>Only</t></is>"
         "</c></row></sheetData></worksheet>"},
    });
    const nordend::text::Loaded no_rels_res = read_bytes(xlsx_no_rels, doc::Format::xlsx);
    REQUIRE(no_rels_res.failure == nordend::text::Failure::none);
    const std::string no_rels_text = joined(no_rels_res.text);
    CHECK(no_rels_text.find("Sheet") == std::string::npos);
    CHECK(no_rels_text.find("Unmapped") == std::string::npos);
    CHECK(no_rels_text.find("Only") != std::string::npos);
    REQUIRE(no_rels_res.text.headings.size() == 1);
    CHECK(no_rels_res.text.headings.front().kind == nordend::text::HeadingKind::sheet);
    CHECK(no_rels_res.text.headings.front().number == 1);
    CHECK(no_rels_res.text.lines.at(no_rels_res.text.headings.front().line).empty());
}

TEST_CASE("document: unnamed slides and sheets are sent as a kind and a number, not as text") {
    using nordend::text::HeadingKind;
    using nordend::text::PlaceholderHeading;

    // PPTX: the member's number, in numeric order; a number out of range takes its place in
    // the order instead, and its slide is shown all the same.
    const std::string pptx = make_zip({
        {"ppt/slides/slide10.xml", "<p:sld><a:p><a:r><a:t>Tenth</a:t></a:r></a:p></p:sld>"},
        {"ppt/slides/slide2.xml", "<p:sld><a:p><a:r><a:t>Second</a:t></a:r></a:p></p:sld>"},
        {"ppt/slides/slide0.xml", "<p:sld><a:p><a:r><a:t>Zero</a:t></a:r></a:p></p:sld>"},
        {"ppt/slides/slide1000001.xml", "<p:sld><a:p><a:r><a:t>Huge</a:t></a:r></a:p></p:sld>"},
    });
    const nordend::text::Loaded pptx_res = read_bytes(pptx, doc::Format::pptx);
    REQUIRE(pptx_res.failure == nordend::text::Failure::none);
    const std::string pptx_text = joined(pptx_res.text);
    CHECK(pptx_text.find("Slide") == std::string::npos);
    REQUIRE(pptx_res.text.headings.size() == 4);
    constexpr std::array<std::uint32_t, 4> kNumbers{1, 2, 10, 4};
    constexpr std::array<std::string_view, 4> kBodies{"Zero", "Second", "Tenth", "Huge"};
    for (std::size_t i = 0; i < kNumbers.size(); ++i) {
        const PlaceholderHeading heading = pptx_res.text.headings.at(i);
        CHECK(heading.kind == HeadingKind::slide);
        CHECK(heading.number == kNumbers.at(i));
        CHECK(pptx_res.text.lines.at(heading.line).empty());
        CHECK(pptx_res.text.lines.at(heading.line + 1).find(kBodies.at(i)) != std::string::npos);
    }

    // ODP: a name stays text, none gives a placeholder numbered by its place.
    const std::string odp = make_zip({
        {"content.xml",
         "<office:document-content><office:body><office:presentation>"
         "<draw:page draw:name=\"Intro\"><text:p>One</text:p></draw:page>"
         "<draw:page><text:p>Two</text:p></draw:page>"
         "</office:presentation></office:body></office:document-content>"},
    });
    const nordend::text::Loaded odp_res = read_bytes(odp, doc::Format::odp);
    REQUIRE(odp_res.failure == nordend::text::Failure::none);
    const std::string odp_text = joined(odp_res.text);
    CHECK(odp_text.find("Intro") != std::string::npos);
    CHECK(odp_text.find("Two") != std::string::npos);
    CHECK(odp_text.find("Slide") == std::string::npos);
    REQUIRE(odp_res.text.headings.size() == 1);
    CHECK(odp_res.text.headings.front().kind == HeadingKind::slide);
    CHECK(odp_res.text.headings.front().number == 2);

    // ODS: the same for a sheet.
    const std::string ods = make_zip({
        {"content.xml",
         "<office:document-content><office:body><office:spreadsheet>"
         "<table:table table:name=\"Named\"><table:table-row><table:table-cell>"
         "<text:p>A</text:p></table:table-cell></table:table-row></table:table>"
         "<table:table><table:table-row><table:table-cell><text:p>B</text:p></table:table-cell>"
         "</table:table-row></table:table>"
         "</office:spreadsheet></office:body></office:document-content>"},
    });
    const nordend::text::Loaded ods_res = read_bytes(ods, doc::Format::ods);
    REQUIRE(ods_res.failure == nordend::text::Failure::none);
    const std::string ods_text = joined(ods_res.text);
    CHECK(ods_text.find("Named") != std::string::npos);
    CHECK(ods_text.find("Sheet") == std::string::npos);
    REQUIRE(ods_res.text.headings.size() == 1);
    CHECK(ods_res.text.headings.front().kind == HeadingKind::sheet);
    CHECK(ods_res.text.headings.front().number == 2);

    // XLSX: a sheet the workbook names stays text.
    const std::string xlsx = make_zip({
        {"xl/workbook.xml",
         "<workbook><sheets><sheet name=\"Sales\" r:id=\"rId1\"/></sheets></workbook>"},
        {"xl/_rels/workbook.xml.rels",
         "<Relationships><Relationship Id=\"rId1\" "
         "Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet\" "
         "Target=\"worksheets/sheet1.xml\"/></Relationships>"},
        {"xl/worksheets/sheet1.xml",
         "<worksheet><sheetData><row r=\"1\"><c r=\"A1\" t=\"inlineStr\"><is><t>Cell</t></is>"
         "</c></row></sheetData></worksheet>"},
    });
    const nordend::text::Loaded xlsx_res = read_bytes(xlsx, doc::Format::xlsx);
    REQUIRE(xlsx_res.failure == nordend::text::Failure::none);
    CHECK(joined(xlsx_res.text).find("Sales") != std::string::npos);
    CHECK(xlsx_res.text.headings.empty());

    // Cut short, every placeholder still names an empty line of the text.
    const nordend::text::Limits few{
        .max_bytes = 64, .max_line_bytes = 64, .max_lines = 3, .tab_width = 4, .tail = false};
    const nordend::text::Loaded cut = read_bytes(pptx, doc::Format::pptx, few);
    REQUIRE(cut.failure == nordend::text::Failure::none);
    CHECK(cut.text.headings.size() <= cut.text.lines.size());
    for (const PlaceholderHeading& heading : cut.text.headings) {
        REQUIRE(heading.line < cut.text.lines.size());
        CHECK(cut.text.lines.at(heading.line).empty());
    }

    // XLSX without relationships and only sheet0.xml: its table is shown, as sheet 1.
    const std::string sheet0 = make_zip({
        {"xl/worksheets/sheet0.xml",
         "<worksheet><sheetData><row r=\"1\"><c r=\"A1\" t=\"inlineStr\"><is><t>Zeroth</t></is>"
         "</c></row></sheetData></worksheet>"},
    });
    const nordend::text::Loaded sheet0_res = read_bytes(sheet0, doc::Format::xlsx);
    REQUIRE(sheet0_res.failure == nordend::text::Failure::none);
    CHECK(joined(sheet0_res.text).find("Zeroth") != std::string::npos);
    REQUIRE(sheet0_res.text.headings.size() == 1);
    CHECK(sheet0_res.text.headings.front().number == 1);

    // ODP: at most as many slides as PPTX shows, named or not, and the text says it is cut.
    std::string pages = "<office:document-content><office:body><office:presentation>";
    for (std::size_t i = 0; i < 130; ++i) {
        pages += i % 2 == 0 ? "<draw:page draw:name=\"P\"><text:p>x</text:p></draw:page>"
                            : "<draw:page><text:p>y</text:p></draw:page>";
    }
    pages += "</office:presentation></office:body></office:document-content>";
    const nordend::text::Loaded pages_res =
        read_bytes(make_zip({{"content.xml", pages}}), doc::Format::odp);
    REQUIRE(pages_res.failure == nordend::text::Failure::none);
    CHECK(pages_res.text.truncated);
    CHECK(pages_res.text.headings.size() == 50);
    CHECK(pages_res.text.headings.back().number == 100);

    // A number the protocol would refuse is not sent: the text is cut there instead.
    doc::TextBuilder builder{nordend::text::Limits{}, "X"};
    CHECK_FALSE(builder.add_placeholder_heading(HeadingKind::slide, 0));
    CHECK_FALSE(
        builder.add_placeholder_heading(HeadingKind::sheet, nordend::text::kMaxHeadingNumber + 1));
    CHECK(builder.add_placeholder_heading(HeadingKind::sheet, nordend::text::kMaxHeadingNumber));
    const nordend::text::Text built = builder.finish();
    CHECK(built.truncated);
    CHECK(built.headings.size() == 1);
}

TEST_CASE("document integration: provider, info pane summary and caged nordend-preview helper") {
    const nordend::test::TempDir dir;
    const fs::path csv_path = dir.path / "data.csv";
    {
        std::ofstream out{csv_path};
        out << "Item,Price\nLens,1200\nFilter,80\n";
    }
    const fs::path docx_path = dir.path / "memo.docx";
    {
        const std::string docx = make_zip({
            {"word/document.xml",
             "<w:document><w:body><w:p><w:r><w:t>Inside the "
             "cage</w:t></w:r></w:p></w:body></w:document>",
             true},
        });
        std::ofstream out{docx_path, std::ios::binary};
        out.write(docx.data(), static_cast<std::streamsize>(docx.size()));
    }

    const std::shared_ptr<const nordend::fs::MimeDatabase> mime = nordend::fs::MimeDatabase::load();
    const nordend::fs::MimeId docx_mime = mime->by_name("memo.docx").mime;
    const nordend::preview::Provider& provider = nordend::preview::provider_for(*mime, docx_mime);
    CHECK(provider.kind() == nordend::preview::Kind::text);

    // InfoPane summary extracts first lines cleanly.
    const nordend::core::CancelToken cancel;
    const nordend::preview::Summary summary = nordend::preview::summarize(
        docx_path, mime->name(docx_mime), provider.kind(), mime, cancel);
    REQUIRE(summary.text.has_value());
    if (summary.text) {
        CHECK(joined(*summary.text).find("Inside the cage") != std::string::npos);
    }

    // End-to-end through the real caged nordend-preview helper (seccomp + landlock + limits).
    nordend::isolate::HelperOptions helper_options;
    helper_options.program = NORDEND_PREVIEW_HELPER;
    nordend::isolate::Helpers helpers{helper_options};
    const nordend::text::LoadRequest docx_req{
        .path = docx_path, .mime = std::string{mime->name(docx_mime)}, .limits = {}};
    const nordend::text::Loaded from_cage_docx = helpers.load_text(docx_req);
    const nordend::text::Loaded here_docx = doc::load(docx_req);
    REQUIRE_MESSAGE(from_cage_docx.failure == nordend::text::Failure::none, from_cage_docx.detail);
    CHECK(from_cage_docx.text.extracted);
    CHECK(from_cage_docx.text.language == "DOCX");
    CHECK(from_cage_docx.text.lines == here_docx.text.lines);
    CHECK(from_cage_docx.text.spans == here_docx.text.spans);
    CHECK(from_cage_docx.text.headings.empty());
    CHECK(joined(from_cage_docx.text).find("Inside the cage") != std::string::npos);

    // Unnamed slides cross the cage as a kind and a number, and the summary words them here.
    const fs::path pptx_path = dir.path / "deck.pptx";
    {
        const std::string pptx = make_zip({
            {"ppt/slides/slide1.xml", "<p:sld><a:p><a:r><a:t>Opening</a:t></a:r></a:p></p:sld>"},
            {"ppt/slides/slide2.xml", "<p:sld><a:p><a:r><a:t>Closing</a:t></a:r></a:p></p:sld>"},
        });
        std::ofstream out{pptx_path, std::ios::binary};
        out.write(pptx.data(), static_cast<std::streamsize>(pptx.size()));
    }
    const nordend::fs::MimeId pptx_mime = mime->by_name("deck.pptx").mime;
    const nordend::text::LoadRequest pptx_req{
        .path = pptx_path, .mime = std::string{mime->name(pptx_mime)}, .limits = {}};
    const nordend::text::Loaded from_cage_pptx = helpers.load_text(pptx_req);
    const nordend::text::Loaded here_pptx = doc::load(pptx_req);
    REQUIRE_MESSAGE(from_cage_pptx.failure == nordend::text::Failure::none, from_cage_pptx.detail);
    CHECK(from_cage_pptx.text.lines == here_pptx.text.lines);
    CHECK(from_cage_pptx.text.headings == here_pptx.text.headings);
    REQUIRE(from_cage_pptx.text.headings.size() == 2);
    CHECK(from_cage_pptx.text.headings.back().number == 2);
    const nordend::preview::Summary deck = nordend::preview::summarize(
        pptx_path, mime->name(pptx_mime), nordend::preview::Kind::text, mime, cancel);
    REQUIRE(deck.text.has_value());
    if (deck.text) {
        CHECK(deck.text->headings.empty());
        CHECK(joined(*deck.text).find("Slide 1") != std::string::npos);
        CHECK(joined(*deck.text).find("Slide 2") != std::string::npos);
    }

    const nordend::text::Loaded from_cage_csv =
        helpers.load_text({.path = csv_path, .mime = "text/csv", .limits = {}});
    REQUIRE_MESSAGE(from_cage_csv.failure == nordend::text::Failure::none, from_cage_csv.detail);
    CHECK(from_cage_csv.text.extracted);
    CHECK(from_cage_csv.text.language == "CSV");
    CHECK(joined(from_cage_csv.text).find("Lens") != std::string::npos);
}
