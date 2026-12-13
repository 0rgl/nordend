#include "nordend/formats/document/pdf.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <ios>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <sys/mman.h>
#include <unistd.h>
#include <variant>
#include <vector>
#include <zlib.h>

#include <doctest/doctest.h>

#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/isolate/helpers.hpp"
#include "nordend/preview/preview.hpp"
#include "nordend/text/pdf_info.hpp"
#include "protocol.hpp"
#include "temp_dir.hpp"

namespace {

namespace doc = nordend::formats::document;
namespace fs = std::filesystem;
namespace protocol = nordend::isolate::protocol;

nordend::text::PdfInfo read_bytes(std::string_view bytes) {
    const int fd = ::memfd_create("test-pdf", MFD_CLOEXEC);
    REQUIRE(fd >= 0);
    std::size_t written = 0;
    while (written < bytes.size()) {
        const ssize_t n = ::write(fd, bytes.data() + written, bytes.size() - written);
        REQUIRE(n > 0);
        written += static_cast<std::size_t>(n);
    }
    const nordend::text::PdfInfo info = doc::read_pdf_info(fd);
    ::close(fd);
    return info;
}

std::string zlib_compress(std::string_view input) {
    uLongf bound = ::compressBound(static_cast<uLong>(input.size()));
    std::string out(bound, '\0');
    const int rc = ::compress2(reinterpret_cast<Bytef*>(out.data()),  // NOLINT: zlib API
                               &bound,
                               reinterpret_cast<const Bytef*>(input.data()),  // NOLINT: zlib API
                               static_cast<uLong>(input.size()), Z_BEST_COMPRESSION);
    REQUIRE(rc == Z_OK);
    out.resize(bound);
    return out;
}

std::string make_classic_pdf(std::string_view version, const std::vector<std::string>& objects,
                             std::string_view trailer_entries, std::size_t* xref_out = nullptr) {
    std::string pdf;
    pdf += "%PDF-";
    pdf += version;
    pdf += "\n%\xE2\xE3\xCF\xD3\n";
    std::vector<std::size_t> offsets;
    offsets.reserve(objects.size());
    for (std::size_t i = 0; i < objects.size(); ++i) {
        offsets.push_back(pdf.size());
        pdf += std::format("{} 0 obj\n{}\nendobj\n", i + 1, objects[i]);
    }
    const std::size_t xref_offset = pdf.size();
    if (xref_out != nullptr) {
        *xref_out = xref_offset;
    }
    pdf += std::format("xref\n0 {}\n0000000000 65535 f \n", objects.size() + 1);
    for (const std::size_t off : offsets) {
        pdf += std::format("{:010} 00000 n \n", off);
    }
    pdf += std::format("trailer\n<< /Size {} {} >>\nstartxref\n{}\n%%EOF\n", objects.size() + 1,
                       trailer_entries, xref_offset);
    return pdf;
}

void push_be(std::string& out, std::uint64_t value, std::size_t width) {
    for (std::size_t i = width; i > 0; --i) {
        out.push_back(static_cast<char>((value >> ((i - 1) * 8U)) & 0xFFU));
    }
}

std::string encode_png_up(std::string_view raw, std::size_t columns) {
    REQUIRE(columns > 0);
    REQUIRE(raw.size() % columns == 0);
    const std::size_t rows = raw.size() / columns;
    std::string out;
    out.reserve(rows * (columns + 1));
    std::vector<std::uint8_t> prev(columns, 0);
    for (std::size_t r = 0; r < rows; ++r) {
        out.push_back('\x02');  // PNG Up predictor
        for (std::size_t c = 0; c < columns; ++c) {
            const auto cur = static_cast<std::uint8_t>(raw[(r * columns) + c]);
            const auto diff = static_cast<std::uint8_t>(cur - prev[c]);
            out.push_back(static_cast<char>(diff));
            prev[c] = cur;
        }
    }
    return out;
}

}  // namespace

TEST_CASE("pdf: classic xref, page count, info dictionary, encodings and dates") {
    const std::string info_dict =
        R"(<< /Title (Hello \(Nordend\) \\ \050ok\051) /Author <FEFF01410075006B00610073007A0020D83DDE00> /Subject (Price: \24010 \233odz \204 test) /Creator <EFBBBF546558> /Producer <4E6F7264656E64> /CreationDate (D:20261213183045+01'00') /ModDate (D:20260501) >>)";
    const std::string pdf = make_classic_pdf("1.7",
                                             {
                                                 "<< /Type /Catalog /Pages 2 0 R >>",
                                                 "<< /Type /Pages /Count 3 0 R /Kids [] >>",
                                                 "42",
                                                 info_dict,
                                             },
                                             "/Root 1 0 R /Info 4 0 R");

    const nordend::text::PdfInfo info = read_bytes(pdf);
    CHECK(info.problem.empty());
    CHECK(info.version == "1.7");
    CHECK(info.has_pages);
    CHECK(info.pages == 42);
    CHECK_FALSE(info.encrypted);
    CHECK(info.title == "Hello (Nordend) \\ (ok)");
    CHECK(info.author == "\xC5\x81ukasz \xF0\x9F\x98\x80");
    CHECK(info.subject ==
          (std::string{"Price: \xE2\x82\xAC"} + "10 \xC5\x82odz \xE2\x80\x94 test"));
    CHECK(info.creator == "TeX");
    CHECK(info.producer == "Nordend");
    CHECK(info.created == "2026-12-13 18:30");
    CHECK(info.modified == "2026-05-01");
}

TEST_CASE("pdf: xref stream with FlateDecode PNG predictor and ObjStm") {
    // Pack objects 1 (Catalog), 2 (Pages), 3 (Info) inside ObjStm object 4.
    const std::string obj1 = "<< /Type /Catalog /Pages 2 0 R >>";
    const std::string obj2 = "<< /Type /Pages /Count 7 /Kids [] >>";
    const std::string obj3 = "<< /Title (Streamed Title) /Author (ObjStm Author) >>";
    const std::string header =
        std::format("1 0 2 {} 3 {} ", obj1.size() + 1, obj1.size() + 1 + obj2.size() + 1);
    const std::string objstm_plain = header + obj1 + " " + obj2 + " " + obj3;
    const std::string objstm_flate = zlib_compress(objstm_plain);

    std::string pdf = "%PDF-1.5\n%\xE2\xE3\xCF\xD3\n";
    const std::size_t off_objstm = pdf.size();
    pdf += std::format(
        "4 0 obj\n<< /Type /ObjStm /N 3 /First {} /Filter /FlateDecode /Length {} "
        ">>\nstream\n",
        header.size(), objstm_flate.size());
    pdf += objstm_flate;
    pdf += "\nendstream\nendobj\n";

    const std::size_t off_xref = pdf.size();
    // 6 entries (objects 0..5), W = [1 4 2] -> 7 bytes per row.
    std::string raw_xref;
    // 0: free
    push_be(raw_xref, 0, 1);
    push_be(raw_xref, 0, 4);
    push_be(raw_xref, 65535, 2);
    // 1..3: compressed in object 4 at index 0, 1, 2
    for (std::uint64_t idx = 0; idx < 3; ++idx) {
        push_be(raw_xref, 2, 1);
        push_be(raw_xref, 4, 4);
        push_be(raw_xref, idx, 2);
    }
    // 4: ObjStm uncompressed at off_objstm
    push_be(raw_xref, 1, 1);
    push_be(raw_xref, off_objstm, 4);
    push_be(raw_xref, 0, 2);
    // 5: XRef stream itself at off_xref
    push_be(raw_xref, 1, 1);
    push_be(raw_xref, off_xref, 4);
    push_be(raw_xref, 0, 2);

    const std::string xref_flate = zlib_compress(encode_png_up(raw_xref, 7));
    pdf += std::format(
        "5 0 obj\n<< /Type /XRef /Size 6 /W [1 4 2] /Filter /FlateDecode "
        "/DecodeParms << /Predictor 12 /Columns 7 >> /Root 1 0 R /Info 3 0 R "
        "/Length {} >>\nstream\n",
        xref_flate.size());
    pdf += xref_flate;
    pdf += std::format("\nendstream\nendobj\nstartxref\n{}\n%%EOF\n", off_xref);

    const nordend::text::PdfInfo info = read_bytes(pdf);
    CHECK(info.problem.empty());
    CHECK(info.version == "1.5");
    CHECK(info.has_pages);
    CHECK(info.pages == 7);
    CHECK_FALSE(info.encrypted);
    CHECK(info.title == "Streamed Title");
    CHECK(info.author == "ObjStm Author");
}

TEST_CASE("pdf: incremental updates via /Prev and /Prev cycle protection") {
    std::size_t first_xref = 0;
    std::string pdf = make_classic_pdf("1.6",
                                       {
                                           "<< /Type /Catalog /Pages 2 0 R >>",
                                           "<< /Type /Pages /Count 10 /Kids [] >>",
                                           "<< /Title (Old Title) >>",
                                       },
                                       "/Root 1 0 R /Info 3 0 R", &first_xref);

    // Append an incremental update replacing object 2 (Pages) and object 3 (Info), while object 1
    // (Catalog) still lives only in the first xref table reached via /Prev.
    const std::size_t off_pages2 = pdf.size();
    pdf += "2 0 obj\n<< /Type /Pages /Count 12 /Kids [] >>\nendobj\n";
    const std::size_t off_info2 = pdf.size();
    pdf += "3 0 obj\n<< /Title (New Title) >>\nendobj\n";
    const std::size_t second_xref = pdf.size();
    pdf += std::format("xref\n2 2\n{:010} 00000 n \n{:010} 00000 n \n", off_pages2, off_info2);
    pdf += std::format(
        "trailer\n<< /Size 4 /Prev {} /Root 1 0 R /Info 3 0 R >>\nstartxref\n{}\n"
        "%%EOF\n",
        first_xref, second_xref);

    const nordend::text::PdfInfo updated = read_bytes(pdf);
    CHECK(updated.problem.empty());
    CHECK(updated.has_pages);
    CHECK(updated.pages == 12);
    CHECK(updated.title == "New Title");

    // Self-referential /Prev cycle must terminate cleanly without hanging.
    std::string cyclic = "%PDF-1.7\n";
    const std::size_t cyc_xref = cyclic.size();
    cyclic += "xref\n0 1\n0000000000 65535 f \n";
    cyclic +=
        std::format("trailer\n<< /Size 1 /Prev {} >>\nstartxref\n{}\n%%EOF\n", cyc_xref, cyc_xref);
    const nordend::text::PdfInfo cycle_info = read_bytes(cyclic);
    CHECK(cycle_info.version == "1.7");
    CHECK_FALSE(cycle_info.has_pages);

    // 20 incremental updates with substantial padding between them must not exhaust the 2 MiB
    // total read budget; /Root, /Pages and /Info (including fields from the newest update and
    // objects only in the initial xref) must all be readable.
    std::size_t prev_xref = 0;
    std::string many = make_classic_pdf("1.7",
                                        {
                                            "<< /Type /Catalog /Pages 2 0 R >>",
                                            "<< /Type /Pages /Count 5 /Kids [] >>",
                                            "<< /Title (Initial) /Author (Original Author) >>",
                                        },
                                        "/Root 1 0 R /Info 3 0 R", &prev_xref);
    const std::string pad(std::size_t{10} * 1024, 'x');
    for (int step = 1; step <= 20; ++step) {
        many += '%';
        many += pad;
        many += '\n';
        const std::size_t off_pages = many.size();
        many += std::format("2 0 obj\n<< /Type /Pages /Count {} /Kids [] >>\nendobj\n", 5 + step);
        const std::size_t off_info = many.size();
        many += std::format("3 0 obj\n<< /Title (Update {}) /Author (Original Author) >>\nendobj\n",
                            step);
        const std::size_t cur_xref = many.size();
        many += std::format("xref\n2 2\n{:010} 00000 n \n{:010} 00000 n \n", off_pages, off_info);
        many += std::format(
            "trailer\n<< /Size 4 /Prev {} /Root 1 0 R /Info 3 0 R >>\nstartxref\n"
            "{}\n%%EOF\n",
            prev_xref, cur_xref);
        prev_xref = cur_xref;
    }
    const nordend::text::PdfInfo many_info = read_bytes(many);
    CHECK(many_info.problem.empty());
    CHECK(many_info.has_pages);
    CHECK(many_info.pages == 25);
    CHECK(many_info.title == "Update 20");
    CHECK(many_info.author == "Original Author");

    // Indirect reference (N G R) and integer split across the 4 KiB initial read boundary must
    // trigger window growth rather than returning a truncated integer.
    constexpr std::size_t obj_prefix_len = 8;  // "1 0 obj\n" and "4 0 obj\n"
    const std::string cat_head = "<< /Type /Catalog /Note (";
    const std::string cat_tail = ") /Pages 2 0 ";
    const std::string cat_pad(4096 - obj_prefix_len - cat_head.size() - cat_tail.size(), 'a');
    const std::string cnt_pad(4096 - obj_prefix_len - 3, 'b');  // "%", "\n", "1"
    const std::string split_ref_pdf =
        make_classic_pdf("1.7",
                         {
                             cat_head + cat_pad + cat_tail + "R >>",
                             "<< /Type /Pages /Count 4 0 R /Kids [] >>",
                             "<< /Title (Boundary Ref) >>",
                             "%" + cnt_pad + "\n19",
                         },
                         "/Root 1 0 R /Info 3 0 R");
    const nordend::text::PdfInfo split_info = read_bytes(split_ref_pdf);
    CHECK(split_info.problem.empty());
    CHECK(split_info.has_pages);
    CHECK(split_info.pages == 19);
    CHECK(split_info.title == "Boundary Ref");
}

TEST_CASE("pdf: encrypted file sets encrypted flag and skips /Info strings") {
    const std::string pdf =
        make_classic_pdf("1.7",
                         {
                             "<< /Type /Catalog /Pages 2 0 R >>",
                             "<< /Type /Pages /Count 5 /Kids [] >>",
                             "<< /Title (EncryptedGarbage) /Author (Secret) /Subject (Hidden) >>",
                         },
                         "/Root 1 0 R /Info 3 0 R /Encrypt << /Filter /Standard /V 2 /R 3 >>");

    const nordend::text::PdfInfo info = read_bytes(pdf);
    CHECK(info.problem.empty());
    CHECK(info.encrypted);
    CHECK(info.has_pages);
    CHECK(info.pages == 5);
    CHECK(info.title.empty());
    CHECK(info.author.empty());
    CHECK(info.subject.empty());
}

TEST_CASE("pdf security: non-PDF, damaged xref, deep nesting and FlateDecode bomb") {
    CHECK(read_bytes("").problem == "not a PDF file");
    CHECK(read_bytes("just plain text").problem == "not a PDF file");

    const nordend::text::PdfInfo no_xref = read_bytes("%PDF-1.7\nno trailer here\n");
    CHECK(no_xref.version == "1.7");
    CHECK(no_xref.problem == "damaged PDF");

    // Deeply nested dictionaries (> kMaxNestingDepth) must not overflow the stack.
    std::string deep;
    for (int i = 0; i < 64; ++i) {
        deep += "<< /A ";
    }
    deep += '1';
    for (int i = 0; i < 64; ++i) {
        deep += " >>";
    }
    const std::string nested_pdf = make_classic_pdf("1.7",
                                                    {
                                                        "<< /Type /Catalog /Pages 2 0 R >>",
                                                        "<< /Type /Pages /Count 1 /Kids [] >>",
                                                        deep,
                                                    },
                                                    "/Root 1 0 R /Info 3 0 R");
    const nordend::text::PdfInfo nested_info = read_bytes(nested_pdf);
    CHECK(nested_info.has_pages);
    CHECK(nested_info.pages == 1);

    // FlateDecode bomb in an xref stream: 512 KiB of zeros compresses to ~500 B (ratio > 200:1).
    const std::string zeros(std::size_t{512} * 1024, '\0');
    const std::string bomb_flate = zlib_compress(zeros);
    std::string bomb_pdf = "%PDF-1.5\n";
    const std::size_t bomb_xref = bomb_pdf.size();
    bomb_pdf += std::format(
        "1 0 obj\n<< /Type /XRef /Size 2 /W [1 4 2] /Filter /FlateDecode "
        "/Length {} >>\nstream\n",
        bomb_flate.size());
    bomb_pdf += bomb_flate;
    bomb_pdf += std::format("\nendstream\nendobj\nstartxref\n{}\n%%EOF\n", bomb_xref);
    const nordend::text::PdfInfo bomb_info = read_bytes(bomb_pdf);
    CHECK(bomb_info.problem == "damaged PDF");
    CHECK_FALSE(bomb_info.has_pages);

    // Huge flat/nested value count inside one object is capped by kMaxParsedValues.
    std::string many = "[ ";
    many.reserve(std::size_t{20000} * 3);
    for (int i = 0; i < 10000; ++i) {
        many += "[] ";
    }
    many += ']';
    const std::string many_pdf = make_classic_pdf("1.7",
                                                  {
                                                      "<< /Type /Catalog /Pages 2 0 R >>",
                                                      "<< /Type /Pages /Count 3 /Kids [] >>",
                                                      many,
                                                  },
                                                  "/Root 1 0 R /Info 3 0 R");
    const nordend::text::PdfInfo many_info = read_bytes(many_pdf);
    CHECK(many_info.has_pages);
    CHECK(many_info.pages == 3);

    // Malformed /Index (odd count) in an xref stream must fail even when /Size is present.
    std::string bad_idx_raw;
    push_be(bad_idx_raw, 0, 1);
    push_be(bad_idx_raw, 0, 4);
    push_be(bad_idx_raw, 65535, 2);
    const std::string bad_idx_flate = zlib_compress(bad_idx_raw);
    std::string bad_idx_pdf = "%PDF-1.5\n";
    const std::size_t bad_idx_xref = bad_idx_pdf.size();
    bad_idx_pdf += std::format(
        "1 0 obj\n<< /Type /XRef /Size 1 /Index [0] /W [1 4 2] /Filter /FlateDecode /Length {} "
        ">>\nstream\n",
        bad_idx_flate.size());
    bad_idx_pdf += bad_idx_flate;
    bad_idx_pdf += std::format("\nendstream\nendobj\nstartxref\n{}\n%%EOF\n", bad_idx_xref);
    CHECK(read_bytes(bad_idx_pdf).problem == "damaged PDF");

    // XRef offset pointing to a different object number (num != obj_num) must be rejected.
    std::string wrong_num = "%PDF-1.7\n";
    const std::size_t off_wrong = wrong_num.size();
    wrong_num += "99 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n";
    const std::size_t off_pages = wrong_num.size();
    wrong_num += "2 0 obj\n<< /Type /Pages /Count 8 /Kids [] >>\nendobj\n";
    const std::size_t off_xref = wrong_num.size();
    wrong_num += std::format(
        "xref\n0 3\n0000000000 65535 f \n{:010} 00000 n \n{:010} 00000 n \n"
        "trailer\n<< /Size 3 /Root 1 0 R >>\nstartxref\n{}\n%%EOF\n",
        off_wrong, off_pages, off_xref);
    CHECK_FALSE(read_bytes(wrong_num).has_pages);

    // Self-referential /Length pointing to a type-2 (ObjStm) entry must fail without recursion.
    std::string cyc_raw;
    // 0: free, 1: compressed in obj 2 idx 0 (this is the /Length target), 2: ObjStm, 3: XRef
    push_be(cyc_raw, 0, 1);
    push_be(cyc_raw, 0, 4);
    push_be(cyc_raw, 65535, 2);
    push_be(cyc_raw, 2, 1);
    push_be(cyc_raw, 2, 4);
    push_be(cyc_raw, 0, 2);
    std::string cyc_pdf = "%PDF-1.5\n";
    const std::size_t off_objstm = cyc_pdf.size();
    cyc_pdf +=
        "2 0 obj\n<< /Type /ObjStm /N 1 /First 4 /Length 1 0 R >>\nstream\n1 0 10\n"
        "endstream\nendobj\n";
    const std::size_t off_cyc_xref = cyc_pdf.size();
    push_be(cyc_raw, 1, 1);
    push_be(cyc_raw, off_objstm, 4);
    push_be(cyc_raw, 0, 2);
    push_be(cyc_raw, 1, 1);
    push_be(cyc_raw, off_cyc_xref, 4);
    push_be(cyc_raw, 0, 2);
    const std::string cyc_xref_flate = zlib_compress(cyc_raw);
    cyc_pdf += std::format(
        "3 0 obj\n<< /Type /XRef /Size 4 /W [1 4 2] /Filter /FlateDecode "
        "/Root 1 0 R /Length {} >>\nstream\n",
        cyc_xref_flate.size());
    cyc_pdf += cyc_xref_flate;
    cyc_pdf += std::format("\nendstream\nendobj\nstartxref\n{}\n%%EOF\n", off_cyc_xref);
    const nordend::text::PdfInfo cyc_info = read_bytes(cyc_pdf);
    CHECK(cyc_info.problem.empty());
    CHECK_FALSE(cyc_info.has_pages);
}

TEST_CASE("pdf IPC protocol: encode_pdf_info and decode_pdf_info validation") {
    nordend::text::PdfInfo original;
    original.version = "2.0";
    original.has_pages = true;
    original.pages = 1234;
    original.encrypted = true;
    original.title = "Annual Report";
    original.author = "A. Kowalski";
    original.subject = "Finance";
    original.creator = "Writer";
    original.producer = "Engine";
    original.created = "2026-01-15 09:30";
    original.modified = "2026-02-20";
    original.problem = "";

    const std::vector<std::byte> wire = protocol::encode_pdf_info(original);
    const std::optional<nordend::text::PdfInfo> decoded = protocol::decode_pdf_info(wire);
    REQUIRE(decoded.has_value());
    if (decoded) {
        CHECK(decoded->version == original.version);
        CHECK(decoded->has_pages == original.has_pages);
        CHECK(decoded->pages == original.pages);
        CHECK(decoded->encrypted == original.encrypted);
        CHECK(decoded->title == original.title);
        CHECK(decoded->author == original.author);
        CHECK(decoded->subject == original.subject);
        CHECK(decoded->creator == original.creator);
        CHECK(decoded->producer == original.producer);
        CHECK(decoded->created == original.created);
        CHECK(decoded->modified == original.modified);
        CHECK(decoded->problem == original.problem);
    }

    // Long UTF-8 field (> 255 bytes) is cut on a code-point boundary.
    nordend::text::PdfInfo long_info;
    for (int i = 0; i < 140; ++i) {
        long_info.title += "\xC5\x82";  // 2-byte UTF-8 'ł' -> 280 bytes
    }
    const std::vector<std::byte> long_wire = protocol::encode_pdf_info(long_info);
    const std::optional<nordend::text::PdfInfo> long_back = protocol::decode_pdf_info(long_wire);
    REQUIRE(long_back.has_value());
    if (long_back) {
        CHECK(long_back->title.size() ==
              254);  // 127 whole 'ł' characters, never split mid-codepoint
    }

    // Truncated and trailing bytes rejected.
    CHECK_FALSE(protocol::decode_pdf_info(std::span{wire}.subspan(0, wire.size() - 1)).has_value());
    std::vector<std::byte> extra = wire;
    extra.push_back(std::byte{0});
    CHECK_FALSE(protocol::decode_pdf_info(extra).has_value());

    // Bad magic rejected.
    std::vector<std::byte> bad_magic = wire;
    bad_magic[0] ^= std::byte{0xFF};
    CHECK_FALSE(protocol::decode_pdf_info(bad_magic).has_value());

    // has_pages == 0 with non-zero pages rejected.
    std::vector<std::byte> inconsistent_pages = wire;
    inconsistent_pages[8] = std::byte{0};  // has_pages offset
    CHECK_FALSE(protocol::decode_pdf_info(inconsistent_pages).has_value());

    // Invalid boolean flags (> 1) rejected.
    std::vector<std::byte> bad_flag = wire;
    bad_flag[9] = std::byte{2};  // encrypted offset
    CHECK_FALSE(protocol::decode_pdf_info(bad_flag).has_value());

    // Non-zero reserved (bytes 10..11) and pad (bytes 21..23) rejected.
    for (const std::size_t idx :
         {std::size_t{10}, std::size_t{11}, std::size_t{21}, std::size_t{22}, std::size_t{23}}) {
        CAPTURE(idx);
        std::vector<std::byte> dirty = wire;
        dirty[idx] = std::byte{1};
        CHECK_FALSE(protocol::decode_pdf_info(dirty).has_value());
    }

    // Control bytes (< 0x20, including NUL and ESC, and 0x7F) in text fields rejected.
    for (const std::byte ctrl :
         {std::byte{0x00}, std::byte{'\n'}, std::byte{'\r'}, std::byte{0x1B}, std::byte{0x7F}}) {
        CAPTURE(static_cast<unsigned>(ctrl));
        std::vector<std::byte> with_ctrl = wire;
        // First text byte sits right after the 24-byte PdfInfoHeader (in version = "2.0").
        with_ctrl[24] = ctrl;
        CHECK_FALSE(protocol::decode_pdf_info(with_ctrl).has_value());
    }
}

TEST_CASE("pdf integration: provider, info pane summary and caged nordend-preview helper") {
    const nordend::test::TempDir dir;
    const fs::path pdf_path = dir.path / "report.pdf";
    {
        const std::string pdf = make_classic_pdf(
            "1.7",
            {
                "<< /Type /Catalog /Pages 2 0 R >>",
                "<< /Type /Pages /Count 9 /Kids [] >>",
                "<< /Title (Caged PDF) /Author (Nordend) /CreationDate (D:202612131200) >>",
            },
            "/Root 1 0 R /Info 3 0 R");
        std::ofstream out{pdf_path, std::ios::binary};
        out.write(pdf.data(), static_cast<std::streamsize>(pdf.size()));
    }
    const fs::path fake_path = dir.path / "fake.pdf";
    {
        std::ofstream out{fake_path, std::ios::binary};
        out << "not really a pdf";
    }

    const std::shared_ptr<const nordend::fs::MimeDatabase> mime = nordend::fs::MimeDatabase::load();
    const nordend::fs::MimeId pdf_mime = mime->by_name("report.pdf").mime;
    const nordend::preview::Provider& provider = nordend::preview::provider_for(*mime, pdf_mime);
    CHECK(provider.kind() == nordend::preview::Kind::pdf);

    const nordend::core::CancelToken cancel;
    const nordend::preview::Content content = provider.load(
        {.path = pdf_path, .mime = "application/pdf", .width = 0, .height = 0, .types = mime},
        cancel);
    REQUIRE(std::holds_alternative<nordend::preview::Pdf>(content));
    const auto& card = std::get<nordend::preview::Pdf>(content);
    CHECK(card.problem.empty());
    CHECK(card.has_pages);
    CHECK(card.pages == 9);
    CHECK(card.title == "Caged PDF");

    // InfoPane summary fills summary.pdf cleanly.
    const nordend::preview::Summary summary =
        nordend::preview::summarize(pdf_path, mime->name(pdf_mime), provider.kind(), mime, cancel);
    REQUIRE(summary.pdf.has_value());
    if (summary.pdf) {
        CHECK(summary.pdf->pages == 9);
        CHECK(summary.pdf->title == "Caged PDF");
        CHECK(summary.pdf->author == "Nordend");
    }

    // End-to-end through the real caged nordend-preview helper (seccomp + landlock + limits).
    nordend::isolate::HelperOptions helper_options;
    helper_options.program = NORDEND_PREVIEW_HELPER;
    nordend::isolate::Helpers helpers{helper_options};
    const nordend::text::PdfInfo from_cage = helpers.pdf_info(pdf_path);
    const nordend::text::PdfInfo local = doc::load_pdf_info(pdf_path);
    CHECK(from_cage.problem.empty());
    CHECK(from_cage.version == local.version);
    CHECK(from_cage.has_pages == local.has_pages);
    CHECK(from_cage.pages == local.pages);
    CHECK(from_cage.encrypted == local.encrypted);
    CHECK(from_cage.title == local.title);
    CHECK(from_cage.author == local.author);
    CHECK(from_cage.created == local.created);

    const nordend::text::PdfInfo fake_cage = helpers.pdf_info(fake_path);
    CHECK(fake_cage.problem == "not a PDF file");
}
