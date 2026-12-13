#include "nordend/formats/document/pdf.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_set>
#include <utility>
#include <vector>
#include <zlib.h>

#include "nordend/core/i18n.hpp"
#include "output.hpp"

namespace nordend::formats::document {
namespace {

constexpr std::size_t kHeaderReadBytes = 1024;
constexpr std::size_t kTailReadBytes = std::size_t{64} * 1024;
constexpr std::size_t kMaxTotalReadBytes = std::size_t{2} * 1024 * 1024;
constexpr std::size_t kInitialObjReadBytes = 4096;
constexpr std::size_t kMaxObjReadBytes = std::size_t{64} * 1024;
constexpr std::size_t kInitialXrefChunkBytes = 4096;
constexpr std::size_t kMaxXrefChunkBytes = std::size_t{64} * 1024;
constexpr std::size_t kMaxXrefTables = 32;
constexpr std::size_t kMaxXrefSubsections = 256;
constexpr std::size_t kMaxNestingDepth = 16;
constexpr std::size_t kMaxParsedValues = 4096;
constexpr std::size_t kMaxDictEntries = 256;
constexpr std::size_t kMaxArrayElements = 256;
constexpr std::size_t kMaxStringBytes = 1024;
constexpr std::size_t kMaxFieldBytes = 255;
constexpr std::size_t kMaxStreamCompressedBytes = std::size_t{1} * 1024 * 1024;
constexpr std::size_t kMaxStreamInflatedBytes = std::size_t{2} * 1024 * 1024;
constexpr std::size_t kMaxInflateRatioThreshold = std::size_t{64} * 1024;
constexpr std::size_t kMaxInflateRatio = 200;
constexpr std::size_t kMaxObjectLookups = 32;
constexpr std::size_t kMaxObjStmEntries = 4096;
constexpr std::size_t kMaxCachedObjStm = 2;
constexpr std::size_t kMaxPredictorColumns = 64;

bool is_pdf_ws(char c) noexcept {
    const auto b = static_cast<unsigned char>(c);
    return b == 0x00U || b == 0x09U || b == 0x0AU || b == 0x0CU || b == 0x0DU || b == 0x20U;
}

bool is_pdf_delim(char c) noexcept {
    return c == '(' || c == ')' || c == '<' || c == '>' || c == '[' || c == ']' || c == '{' ||
           c == '}' || c == '/' || c == '%';
}

bool is_digit(char c) noexcept { return c >= '0' && c <= '9'; }

int hex_val(char c) noexcept {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return 10 + (c - 'a');
    }
    if (c >= 'A' && c <= 'F') {
        return 10 + (c - 'A');
    }
    return -1;
}

std::string_view cut_utf8_field(std::string_view text, std::size_t max_bytes) noexcept {
    if (text.size() <= max_bytes) {
        return text;
    }
    std::size_t end = max_bytes;
    while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0U) == 0x80U) {
        --end;
    }
    return text.substr(0, end);
}

// Bounded pread reader over an open file descriptor: tracks total bytes read across the whole
// parse so a 500 MiB PDF never reads more than kMaxTotalReadBytes.
class BoundedFile {
public:
    BoundedFile(int fd, std::uint64_t size) noexcept : fd_{fd}, size_{size} {}

    [[nodiscard]] std::uint64_t size() const noexcept { return size_; }

    [[nodiscard]] bool io_error() const noexcept { return io_error_; }

    bool read_at(std::uint64_t offset, std::size_t count, std::string& out) {
        out.clear();
        if (offset >= size_ || count == 0 || total_read_ >= kMaxTotalReadBytes) {
            return false;
        }
        const std::uint64_t avail = size_ - offset;
        const std::size_t budget = kMaxTotalReadBytes - total_read_;
        const auto want = static_cast<std::size_t>(
            std::min<std::uint64_t>({count, avail, static_cast<std::uint64_t>(budget)}));
        if (want == 0) {
            return false;
        }
        out.resize(want);
        std::size_t got = 0;
        while (got < want) {
            const ssize_t n =
                ::pread(fd_, out.data() + got, want - got, static_cast<off_t>(offset + got));
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n < 0) {
                io_error_ = true;
                out.clear();
                return false;
            }
            if (n == 0) {
                break;
            }
            got += static_cast<std::size_t>(n);
        }
        out.resize(got);
        total_read_ += got;
        return !out.empty();
    }

private:
    int fd_{-1};
    std::uint64_t size_{0};
    std::size_t total_read_{0};
    bool io_error_{false};
};

// -----------------------------------------------------------------------------------------------
// PDF text encoding: PDFDocEncoding (ISO 32000-1 Annex D) and UTF-16BE / UTF-8 BOM

constexpr std::array<std::uint32_t, 8> kPdfDocLow{
    0x02D8, 0x02C7, 0x02C6, 0x02D9, 0x02DD, 0x02DB, 0x02DA, 0x02DC,
};

constexpr std::array<std::uint32_t, 32> kPdfDocHigh{
    0x2022, 0x2020, 0x2021, 0x2026, 0x2014, 0x2013, 0x0192, 0x2044, 0x2039, 0x203A, 0x2212,
    0x2030, 0x201E, 0x201C, 0x201D, 0x2018, 0x2019, 0x201A, 0x2122, 0xFB01, 0xFB02, 0x0141,
    0x0152, 0x0160, 0x0178, 0x017D, 0x0131, 0x0142, 0x0153, 0x0161, 0x017E, 0x0000,
};

std::string clean_field(std::string_view utf8) {
    std::string out = sanitize_inline(utf8);
    // Collapse runs of spaces and trim ends.
    std::string compact;
    compact.reserve(out.size());
    bool last_space = true;
    for (const char ch : out) {
        if (ch == ' ') {
            if (!last_space) {
                compact.push_back(' ');
                last_space = true;
            }
        } else {
            compact.push_back(ch);
            last_space = false;
        }
    }
    if (!compact.empty() && compact.back() == ' ') {
        compact.pop_back();
    }
    return std::string{cut_utf8_field(compact, kMaxFieldBytes)};
}

std::string decode_pdf_text(std::string_view raw) {
    if (raw.empty()) {
        return {};
    }
    // UTF-16BE with BOM (0xFE 0xFF).
    if (raw.size() >= 2 && static_cast<unsigned char>(raw[0]) == 0xFEU &&
        static_cast<unsigned char>(raw[1]) == 0xFFU) {
        std::string utf8;
        utf8.reserve(raw.size());
        std::size_t i = 2;
        while (i + 1 < raw.size()) {
            const auto hi = static_cast<std::uint32_t>(static_cast<unsigned char>(raw[i]));
            const auto lo = static_cast<std::uint32_t>(static_cast<unsigned char>(raw[i + 1]));
            std::uint32_t cp = (hi << 8U) | lo;
            i += 2;
            if (cp >= 0xD800U && cp <= 0xDBFFU && i + 1 < raw.size()) {
                const auto hi2 = static_cast<std::uint32_t>(static_cast<unsigned char>(raw[i]));
                const auto lo2 = static_cast<std::uint32_t>(static_cast<unsigned char>(raw[i + 1]));
                const std::uint32_t low = (hi2 << 8U) | lo2;
                if (low >= 0xDC00U && low <= 0xDFFFU) {
                    cp = 0x10000U + ((cp - 0xD800U) << 10U) + (low - 0xDC00U);
                    i += 2;
                } else {
                    cp = 0xFFFDU;
                }
            }
            if (cp == 0x0000U) {
                continue;
            }
            append_utf8(utf8, cp);
        }
        return clean_field(utf8);
    }
    // UTF-8 with BOM (0xEF 0xBB 0xBF, PDF 2.0).
    if (raw.size() >= 3 && static_cast<unsigned char>(raw[0]) == 0xEFU &&
        static_cast<unsigned char>(raw[1]) == 0xBBU &&
        static_cast<unsigned char>(raw[2]) == 0xBFU) {
        return clean_field(raw.substr(3));
    }
    // PDFDocEncoding.
    std::string utf8;
    utf8.reserve(raw.size() + (raw.size() / 4));
    for (const char ch : raw) {
        const auto byte = static_cast<unsigned char>(ch);
        if (byte >= 0x20U && byte <= 0x7EU) {
            utf8.push_back(ch);
        } else if (byte == 0x09U || byte == 0x0AU || byte == 0x0DU) {
            utf8.push_back(' ');
        } else if (byte >= 0x18U && byte <= 0x1FU) {
            append_utf8(utf8, kPdfDocLow.at(byte - 0x18U));
        } else if (byte >= 0x80U && byte <= 0x9FU) {
            const std::uint32_t cp = kPdfDocHigh.at(byte - 0x80U);
            if (cp != 0U) {
                append_utf8(utf8, cp);
            }
        } else if (byte == 0xA0U) {
            append_utf8(utf8, 0x20ACU);  // Euro sign in PDFDocEncoding
        } else if (byte >= 0xA1U && byte != 0xADU) {
            append_utf8(utf8, byte);
        }
    }
    return clean_field(utf8);
}

// Formats a PDF date string "D:YYYYMMDDHHmmSSOHH'mm'" into "YYYY-MM-DD HH:MM" or "YYYY-MM-DD".
std::string format_pdf_date(std::string_view raw) {
    std::string text = decode_pdf_text(raw);
    std::string_view view = text;
    if (view.starts_with("D:") || view.starts_with("d:")) {
        view.remove_prefix(2);
    }
    const auto digits = [&](std::size_t offset, std::size_t len, int& value) noexcept {
        if (offset + len > view.size()) {
            return false;
        }
        int out = 0;
        for (std::size_t i = 0; i < len; ++i) {
            if (!is_digit(view[offset + i])) {
                return false;
            }
            out = (out * 10) + (view[offset + i] - '0');
        }
        value = out;
        return true;
    };
    int year = 0;
    if (!digits(0, 4, year) || year < 1900 || year > 2999) {
        return {};
    }
    std::string out{view.substr(0, 4)};
    int month = 0;
    if (!digits(4, 2, month) || month < 1 || month > 12) {
        return out;
    }
    out.push_back('-');
    out.append(view.substr(4, 2));
    int day = 0;
    if (!digits(6, 2, day) || day < 1 || day > 31) {
        return out;
    }
    out.push_back('-');
    out.append(view.substr(6, 2));
    int hour = 0;
    int minute = 0;
    if (digits(8, 2, hour) && hour >= 0 && hour <= 23 && digits(10, 2, minute) && minute >= 0 &&
        minute <= 59) {
        out.push_back(' ');
        out.append(view.substr(8, 2));
        out.push_back(':');
        out.append(view.substr(10, 2));
    }
    return out;
}

// -----------------------------------------------------------------------------------------------
// FlateDecode (zlib) and PNG predictors (10..15) for xref streams and object streams

struct InflateGuard {
    z_stream stream{};
    bool active{false};

    InflateGuard() = default;

    ~InflateGuard() {
        if (active) {
            ::inflateEnd(&stream);
        }
    }

    InflateGuard(const InflateGuard&) = delete;
    InflateGuard& operator=(const InflateGuard&) = delete;
    InflateGuard(InflateGuard&&) = delete;
    InflateGuard& operator=(InflateGuard&&) = delete;
};

bool inflate_flate(std::span<const std::uint8_t> compressed, std::vector<std::uint8_t>& out) {
    out.clear();
    if (compressed.empty() || compressed.size() > kMaxStreamCompressedBytes) {
        return false;
    }
    InflateGuard guard;
    if (::inflateInit(&guard.stream) != Z_OK) {
        return false;
    }
    guard.active = true;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast): zlib Bytef* input
    guard.stream.next_in = const_cast<Bytef*>(compressed.data());
    guard.stream.avail_in = static_cast<uInt>(compressed.size());
    std::array<std::uint8_t, 16384> chunk{};
    while (true) {
        guard.stream.next_out = chunk.data();
        guard.stream.avail_out = static_cast<uInt>(chunk.size());
        const int ret = ::inflate(&guard.stream, Z_NO_FLUSH);
        const std::size_t produced = chunk.size() - guard.stream.avail_out;
        if (produced > 0) {
            if (out.size() + produced > kMaxStreamInflatedBytes) {
                out.clear();
                return false;
            }
            out.insert(out.end(), chunk.begin(),
                       chunk.begin() + static_cast<std::ptrdiff_t>(produced));
            if (out.size() > kMaxInflateRatioThreshold &&
                out.size() / std::max<std::size_t>(compressed.size(), 1) > kMaxInflateRatio) {
                out.clear();
                return false;
            }
        }
        if (ret == Z_STREAM_END) {
            return true;
        }
        if (ret != Z_OK) {
            out.clear();
            return false;
        }
        if (produced == 0 && guard.stream.avail_in == 0) {
            out.clear();
            return false;
        }
    }
}

std::uint8_t paeth(std::uint8_t a, std::uint8_t b, std::uint8_t c) noexcept {
    const int p = static_cast<int>(a) + static_cast<int>(b) - static_cast<int>(c);
    const int pa = std::abs(p - static_cast<int>(a));
    const int pb = std::abs(p - static_cast<int>(b));
    const int pc = std::abs(p - static_cast<int>(c));
    if (pa <= pb && pa <= pc) {
        return a;
    }
    if (pb <= pc) {
        return b;
    }
    return c;
}

bool unpredict_png(std::span<const std::uint8_t> in, std::size_t columns,
                   std::vector<std::uint8_t>& out) {
    out.clear();
    if (columns == 0 || columns > kMaxPredictorColumns) {
        return false;
    }
    const std::size_t stride = columns + 1;
    if (in.empty() || (in.size() % stride) != 0) {
        return false;
    }
    const std::size_t rows = in.size() / stride;
    if (rows > kMaxStreamInflatedBytes / columns) {
        return false;
    }
    out.resize(rows * columns, 0);
    for (std::size_t r = 0; r < rows; ++r) {
        const std::uint8_t filter = in[r * stride];
        const std::span<const std::uint8_t> src = in.subspan((r * stride) + 1, columns);
        std::span<std::uint8_t> dst = std::span{out}.subspan(r * columns, columns);
        const std::span<const std::uint8_t> prev =
            r > 0 ? std::span<const std::uint8_t>{out}.subspan((r - 1) * columns, columns)
                  : std::span<const std::uint8_t>{};
        for (std::size_t c = 0; c < columns; ++c) {
            const std::uint8_t left = c > 0 ? dst[c - 1] : std::uint8_t{0};
            const std::uint8_t up = r > 0 ? prev[c] : std::uint8_t{0};
            const std::uint8_t up_left = (r > 0 && c > 0) ? prev[c - 1] : std::uint8_t{0};
            unsigned val = src[c];
            switch (filter) {
                case 0:
                    break;
                case 1:
                    val = (val + left) & 0xFFU;
                    break;
                case 2:
                    val = (val + up) & 0xFFU;
                    break;
                case 3:
                    val = (val + ((static_cast<unsigned>(left) + up) / 2U)) & 0xFFU;
                    break;
                case 4:
                    val = (val + paeth(left, up, up_left)) & 0xFFU;
                    break;
                default:
                    out.clear();
                    return false;
            }
            dst[c] = static_cast<std::uint8_t>(val);
        }
    }
    return true;
}

// -----------------------------------------------------------------------------------------------
// Bounded PDF value parser (dicts, arrays, ints, indirect refs, names, literal/hex strings)

struct PdfValue {
    enum class Kind : std::uint8_t { none, null_val, integer, ref, name, string, array, dict };

    Kind kind{Kind::none};
    std::int64_t integer{0};
    std::uint64_t obj_num{0};
    std::uint32_t gen{0};
    std::string text;
    std::vector<PdfValue> array;
    std::vector<std::string> dict_keys;
    std::vector<PdfValue> dict_values;

    PdfValue() = default;
    PdfValue(const PdfValue&) = delete;
    PdfValue& operator=(const PdfValue&) = delete;
    PdfValue(PdfValue&&) noexcept = default;

    PdfValue& operator=(PdfValue&& other) noexcept {
        if (this != &other) {
            PdfValue temp{std::move(other)};
            swap(temp);
        }
        return *this;
    }

    // NOLINTNEXTLINE(misc-no-recursion): iterative drain; child vectors are emptied before clear
    ~PdfValue() {
        if (array.empty() && dict_values.empty()) {
            return;
        }
        std::vector<PdfValue> stack;
        for (std::vector<PdfValue>* vec : {&array, &dict_values}) {
            for (PdfValue& child : *vec) {
                if (!child.array.empty() || !child.dict_values.empty()) {
                    stack.push_back(std::move(child));
                }
            }
            vec->clear();
        }
        while (!stack.empty()) {
            PdfValue cur = std::move(stack.back());
            stack.pop_back();
            for (std::vector<PdfValue>* vec : {&cur.array, &cur.dict_values}) {
                for (PdfValue& child : *vec) {
                    if (!child.array.empty() || !child.dict_values.empty()) {
                        stack.push_back(std::move(child));
                    }
                }
                vec->clear();
            }
        }
    }

    void swap(PdfValue& other) noexcept {
        std::swap(kind, other.kind);
        std::swap(integer, other.integer);
        std::swap(obj_num, other.obj_num);
        std::swap(gen, other.gen);
        text.swap(other.text);
        array.swap(other.array);
        dict_keys.swap(other.dict_keys);
        dict_values.swap(other.dict_values);
    }

    [[nodiscard]] const PdfValue* get(std::string_view key) const noexcept {
        if (kind != Kind::dict) {
            return nullptr;
        }
        const std::size_t count = std::min(dict_keys.size(), dict_values.size());
        for (std::size_t i = 0; i < count; ++i) {
            if (dict_keys[i] == key) {
                return &dict_values[i];
            }
        }
        return nullptr;
    }

    [[nodiscard]] PdfValue* get_mut(std::string_view key) noexcept {
        if (kind != Kind::dict) {
            return nullptr;
        }
        const std::size_t count = std::min(dict_keys.size(), dict_values.size());
        for (std::size_t i = 0; i < count; ++i) {
            if (dict_keys[i] == key) {
                return &dict_values[i];
            }
        }
        return nullptr;
    }
};

class PdfScanner {
public:
    explicit PdfScanner(std::string_view buf, std::size_t pos = 0) noexcept
        : buf_{buf}, pos_{std::min(pos, buf.size())} {}

    [[nodiscard]] std::size_t pos() const noexcept { return pos_; }

    [[nodiscard]] bool hit_eof() const noexcept { return hit_eof_; }

    void skip_ws_and_comments() noexcept {
        while (pos_ < buf_.size()) {
            if (is_pdf_ws(buf_[pos_])) {
                ++pos_;
                continue;
            }
            if (buf_[pos_] == '%') {
                while (pos_ < buf_.size() && buf_[pos_] != '\n' && buf_[pos_] != '\r') {
                    ++pos_;
                }
                continue;
            }
            break;
        }
        if (pos_ >= buf_.size()) {
            hit_eof_ = true;
        }
    }

    bool read_uint64(std::uint64_t& out) noexcept {
        skip_ws_and_comments();
        const std::size_t start = pos_;
        while (pos_ < buf_.size() && is_digit(buf_[pos_])) {
            ++pos_;
        }
        if (pos_ >= buf_.size()) {
            hit_eof_ = true;
        }
        if (pos_ == start || pos_ - start > 18) {
            pos_ = start;
            return false;
        }
        std::uint64_t value = 0;
        const auto [ptr, ec] = std::from_chars(buf_.data() + start, buf_.data() + pos_, value);
        if (ec != std::errc{} || ptr != buf_.data() + pos_) {
            pos_ = start;
            return false;
        }
        out = value;
        return true;
    }

    bool consume_keyword(std::string_view kw) noexcept {
        skip_ws_and_comments();
        if (buf_.size() - pos_ < kw.size()) {
            hit_eof_ = true;
            return false;
        }
        if (buf_.substr(pos_, kw.size()) != kw) {
            return false;
        }
        const std::size_t after = pos_ + kw.size();
        if (after < buf_.size() && !is_pdf_ws(buf_[after]) && !is_pdf_delim(buf_[after])) {
            return false;
        }
        pos_ = after;
        if (pos_ >= buf_.size()) {
            hit_eof_ = true;
        }
        return true;
    }

    // NOLINTNEXTLINE(misc-no-recursion): bounded by kMaxNestingDepth (16)
    PdfValue parse_value(std::size_t depth = 0) {
        skip_ws_and_comments();
        if (pos_ >= buf_.size()) {
            hit_eof_ = true;
            return {};
        }
        if (depth >= kMaxNestingDepth || nodes_ >= kMaxParsedValues) {
            return {};
        }
        ++nodes_;
        const char ch = buf_[pos_];
        if (ch == '/') {
            return parse_name();
        }
        if (ch == '(') {
            return parse_literal_string();
        }
        if (ch == '<') {
            if (pos_ + 1 >= buf_.size()) {
                hit_eof_ = true;
                return {};
            }
            if (buf_[pos_ + 1] == '<') {
                return parse_dict(depth + 1);
            }
            return parse_hex_string();
        }
        if (ch == '[') {
            return parse_array(depth + 1);
        }
        if (ch == '+' || ch == '-' || ch == '.' || is_digit(ch)) {
            return parse_number_or_ref();
        }
        // Regular token (true, false, null, etc.).
        const std::size_t start = pos_;
        while (pos_ < buf_.size() && !is_pdf_ws(buf_[pos_]) && !is_pdf_delim(buf_[pos_])) {
            ++pos_;
        }
        if (pos_ >= buf_.size()) {
            hit_eof_ = true;
        }
        const std::string_view token = buf_.substr(start, pos_ - start);
        if (token == "null") {
            PdfValue val;
            val.kind = PdfValue::Kind::null_val;
            return val;
        }
        return {};
    }

private:
    PdfValue parse_name() {
        ++pos_;  // skip '/'
        PdfValue val;
        val.kind = PdfValue::Kind::name;
        while (pos_ < buf_.size() && !is_pdf_ws(buf_[pos_]) && !is_pdf_delim(buf_[pos_])) {
            char ch = buf_[pos_++];
            if (ch == '#' && pos_ + 1 < buf_.size()) {
                const int hi = hex_val(buf_[pos_]);
                const int lo = hex_val(buf_[pos_ + 1]);
                if (hi >= 0 && lo >= 0) {
                    ch = static_cast<char>((static_cast<unsigned>(hi) << 4U) |
                                           static_cast<unsigned>(lo));
                    pos_ += 2;
                }
            }
            if (val.text.size() < kMaxFieldBytes) {
                val.text.push_back(ch);
            }
        }
        if (pos_ >= buf_.size()) {
            hit_eof_ = true;
        }
        return val;
    }

    PdfValue parse_literal_string() {
        ++pos_;  // skip '('
        PdfValue val;
        val.kind = PdfValue::Kind::string;
        std::size_t parens = 1;
        while (pos_ < buf_.size() && parens > 0) {
            const char ch = buf_[pos_++];
            if (ch == '\\' && pos_ < buf_.size()) {
                const char esc = buf_[pos_++];
                if (esc == '\r') {
                    if (pos_ < buf_.size() && buf_[pos_] == '\n') {
                        ++pos_;
                    }
                    continue;
                }
                if (esc == '\n') {
                    continue;
                }
                char out = esc;
                if (esc == 'n') {
                    out = '\n';
                } else if (esc == 'r') {
                    out = '\r';
                } else if (esc == 't') {
                    out = '\t';
                } else if (esc == 'b') {
                    out = '\b';
                } else if (esc == 'f') {
                    out = '\f';
                } else if (esc >= '0' && esc <= '7') {
                    auto octal = static_cast<unsigned>(esc - '0');
                    for (int k = 0;
                         k < 2 && pos_ < buf_.size() && buf_[pos_] >= '0' && buf_[pos_] <= '7';
                         ++k) {
                        octal = (octal * 8U) + static_cast<unsigned>(buf_[pos_++] - '0');
                    }
                    out = static_cast<char>(octal & 0xFFU);
                }
                if (val.text.size() < kMaxStringBytes) {
                    val.text.push_back(out);
                }
                continue;
            }
            if (ch == '(') {
                ++parens;
                if (val.text.size() < kMaxStringBytes) {
                    val.text.push_back(ch);
                }
                continue;
            }
            if (ch == ')') {
                --parens;
                if (parens > 0 && val.text.size() < kMaxStringBytes) {
                    val.text.push_back(ch);
                }
                continue;
            }
            if (val.text.size() < kMaxStringBytes) {
                val.text.push_back(ch);
            }
        }
        if (parens > 0) {
            hit_eof_ = true;
        }
        return val;
    }

    PdfValue parse_hex_string() {
        ++pos_;  // skip '<'
        PdfValue val;
        val.kind = PdfValue::Kind::string;
        int high = -1;
        bool closed = false;
        while (pos_ < buf_.size()) {
            const char ch = buf_[pos_++];
            if (ch == '>') {
                closed = true;
                break;
            }
            if (is_pdf_ws(ch)) {
                continue;
            }
            const int nib = hex_val(ch);
            if (nib < 0) {
                continue;
            }
            if (high < 0) {
                high = nib;
            } else {
                if (val.text.size() < kMaxStringBytes) {
                    val.text.push_back(static_cast<char>((static_cast<unsigned>(high) << 4U) |
                                                         static_cast<unsigned>(nib)));
                }
                high = -1;
            }
        }
        if (!closed) {
            hit_eof_ = true;
        }
        if (high >= 0 && val.text.size() < kMaxStringBytes) {
            val.text.push_back(static_cast<char>(static_cast<unsigned>(high) << 4U));
        }
        return val;
    }

    PdfValue parse_number_or_ref() {
        const std::size_t start = pos_;
        while (pos_ < buf_.size() && !is_pdf_ws(buf_[pos_]) && !is_pdf_delim(buf_[pos_])) {
            ++pos_;
        }
        if (pos_ >= buf_.size()) {
            hit_eof_ = true;
        }
        const std::string_view token = buf_.substr(start, pos_ - start);
        if (token.find('.') != std::string_view::npos) {
            return {};  // real number, not needed for metadata
        }
        std::int64_t number = 0;
        const auto [ptr, ec] = std::from_chars(token.data(), token.data() + token.size(), number);
        if (ec != std::errc{} || ptr != token.data() + token.size()) {
            return {};
        }
        // Check for indirect reference: N G R
        if (number >= 0) {
            const std::size_t saved = pos_;
            std::uint64_t gen = 0;
            if (read_uint64(gen) && gen <= 65535 && consume_keyword("R")) {
                PdfValue val;
                val.kind = PdfValue::Kind::ref;
                val.obj_num = static_cast<std::uint64_t>(number);
                val.gen = static_cast<std::uint32_t>(gen);
                return val;
            }
            if (pos_ >= buf_.size()) {
                hit_eof_ = true;
            }
            pos_ = saved;
        }
        PdfValue val;
        val.kind = PdfValue::Kind::integer;
        val.integer = number;
        return val;
    }

    // NOLINTNEXTLINE(misc-no-recursion): bounded by kMaxNestingDepth (16)
    PdfValue parse_array(std::size_t depth) {
        ++pos_;  // skip '['
        PdfValue val;
        val.kind = PdfValue::Kind::array;
        bool closed = false;
        while (pos_ < buf_.size() && nodes_ < kMaxParsedValues) {
            skip_ws_and_comments();
            if (pos_ >= buf_.size()) {
                hit_eof_ = true;
                break;
            }
            if (buf_[pos_] == ']') {
                ++pos_;
                closed = true;
                break;
            }
            const std::size_t before = pos_;
            PdfValue item = parse_value(depth);
            if (val.array.size() < kMaxArrayElements) {
                val.array.push_back(std::move(item));
            }
            if (pos_ == before) {
                ++pos_;
            }
        }
        if (!closed && pos_ >= buf_.size()) {
            hit_eof_ = true;
        }
        return val;
    }

    // NOLINTNEXTLINE(misc-no-recursion): bounded by kMaxNestingDepth (16)
    PdfValue parse_dict(std::size_t depth) {
        pos_ += 2;  // skip "<<"
        PdfValue val;
        val.kind = PdfValue::Kind::dict;
        bool closed = false;
        while (pos_ < buf_.size() && nodes_ < kMaxParsedValues) {
            skip_ws_and_comments();
            if (pos_ >= buf_.size()) {
                hit_eof_ = true;
                break;
            }
            if (buf_[pos_] == '>') {
                if (pos_ + 1 < buf_.size() && buf_[pos_ + 1] == '>') {
                    pos_ += 2;
                    closed = true;
                    break;
                }
                if (pos_ + 1 >= buf_.size()) {
                    hit_eof_ = true;
                    break;
                }
            }
            const std::size_t before = pos_;
            if (buf_[pos_] != '/') {
                ++pos_;
                continue;
            }
            PdfValue key = parse_name();
            PdfValue item = parse_value(depth);
            if (val.dict_keys.size() < kMaxDictEntries) {
                val.dict_keys.push_back(std::move(key.text));
                val.dict_values.push_back(std::move(item));
            }
            if (pos_ == before) {
                ++pos_;
            }
        }
        if (!closed && pos_ >= buf_.size()) {
            hit_eof_ = true;
        }
        return val;
    }

    std::string_view buf_;
    std::size_t pos_{0};
    std::size_t nodes_{0};
    bool hit_eof_{false};
};

// -----------------------------------------------------------------------------------------------
// XRef tables and object lookup

struct XrefEntry {
    std::uint8_t type{0};  // 0: free, 1: file offset, 2: in ObjStm
    std::uint64_t field1{0};
    std::uint64_t field2{0};
};

struct ClassicSection {
    std::uint64_t first_obj{0};
    std::uint64_t count{0};
    std::uint64_t data_offset{0};
    std::uint64_t stride{20};
};

struct XrefStreamTable {
    std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges;  // (first_obj, count)
    std::array<std::uint8_t, 3> w{};
    std::vector<std::uint8_t> data;
};

struct CachedObjStm {
    std::uint64_t obj_num{0};
    std::size_t first_offset{0};
    std::vector<std::pair<std::uint64_t, std::size_t>> entries;  // (obj_id, rel_offset)
    std::string bytes;
};

struct TrailerRefs {
    bool encrypted{false};
    std::optional<std::uint64_t> root_ref;
    std::optional<std::uint64_t> info_ref;
    std::optional<PdfValue> info_inline;
    std::vector<std::uint64_t> pending_xrefs;
};

std::uint64_t read_be_uint(std::span<const std::uint8_t> bytes) noexcept {
    std::uint64_t v = 0;
    for (const std::uint8_t b : bytes) {
        v = (v << 8U) | b;
    }
    return v;
}

class PdfReader {
public:
    explicit PdfReader(BoundedFile& file) noexcept : file_{&file} {}

    static void collect_trailer(PdfValue& dict, TrailerRefs& out) {
        if (dict.kind != PdfValue::Kind::dict) {
            return;
        }
        if (const PdfValue* enc = dict.get("Encrypt"); enc != nullptr &&
                                                       enc->kind != PdfValue::Kind::null_val &&
                                                       enc->kind != PdfValue::Kind::none) {
            out.encrypted = true;
        }
        if (!out.root_ref) {
            if (const PdfValue* root = dict.get("Root");
                root != nullptr && root->kind == PdfValue::Kind::ref) {
                out.root_ref = root->obj_num;
            }
        }
        if (!out.info_ref && !out.info_inline) {
            if (PdfValue* info = dict.get_mut("Info")) {
                if (info->kind == PdfValue::Kind::ref) {
                    out.info_ref = info->obj_num;
                } else if (info->kind == PdfValue::Kind::dict) {
                    out.info_inline = std::move(*info);
                }
            }
        }
        if (const PdfValue* xstm = dict.get("XRefStm");
            xstm != nullptr && xstm->kind == PdfValue::Kind::integer && xstm->integer > 0 &&
            out.pending_xrefs.size() < kMaxXrefTables * 2) {
            out.pending_xrefs.push_back(static_cast<std::uint64_t>(xstm->integer));
        }
        if (const PdfValue* prev = dict.get("Prev");
            prev != nullptr && prev->kind == PdfValue::Kind::integer && prev->integer > 0 &&
            out.pending_xrefs.size() < kMaxXrefTables * 2) {
            out.pending_xrefs.push_back(static_cast<std::uint64_t>(prev->integer));
        }
    }

    // Parses one xref table or xref stream at offset. Returns true if valid.
    bool parse_xref_at(std::uint64_t offset, TrailerRefs& trailer) {
        std::string head;
        if (!file_->read_at(offset, kInitialXrefChunkBytes, head)) {
            return false;
        }
        PdfScanner scanner{head};
        scanner.skip_ws_and_comments();
        if (scanner.consume_keyword("xref")) {
            return parse_classic_xref(offset, head, scanner.pos(), trailer);
        }
        return parse_xref_stream(offset, head, trailer);
    }

    std::optional<XrefEntry> lookup(std::uint64_t obj_num) {
        // Tables are stored newest-first so incremental updates take precedence.
        for (const auto& table : tables_) {
            if (table.is_stream) {
                const XrefStreamTable& st = stream_tables_[table.index];
                const std::size_t row_bytes = static_cast<std::size_t>(st.w[0]) + st.w[1] + st.w[2];
                if (row_bytes == 0) {
                    continue;
                }
                std::uint64_t row_idx = 0;
                for (const auto& [first, count] : st.ranges) {
                    if (obj_num >= first && obj_num - first < count) {
                        const std::uint64_t target_row = row_idx + (obj_num - first);
                        if (target_row < st.data.size() / row_bytes) {
                            const std::size_t off =
                                static_cast<std::size_t>(target_row) * row_bytes;
                            const std::span<const std::uint8_t> row =
                                std::span{st.data}.subspan(off, row_bytes);
                            const std::uint64_t type_raw =
                                st.w[0] == 0 ? std::uint64_t{1}
                                             : read_be_uint(row.subspan(0, st.w[0]));
                            if (type_raw > 2) {
                                return std::nullopt;
                            }
                            XrefEntry e;
                            e.type = static_cast<std::uint8_t>(type_raw);
                            e.field1 = read_be_uint(row.subspan(st.w[0], st.w[1]));
                            e.field2 = read_be_uint(row.subspan(st.w[0] + st.w[1], st.w[2]));
                            return e;
                        }
                        return std::nullopt;
                    }
                    row_idx += count;
                }
            } else {
                const ClassicSection& sec = classic_sections_[table.index];
                if (obj_num >= sec.first_obj && obj_num - sec.first_obj < sec.count) {
                    const std::uint64_t idx = obj_num - sec.first_obj;
                    if (sec.stride == 0 ||
                        idx > (std::numeric_limits<std::uint64_t>::max() - sec.data_offset) /
                                  sec.stride) {
                        return std::nullopt;
                    }
                    const std::uint64_t entry_off = sec.data_offset + (idx * sec.stride);
                    std::string line;
                    if (!file_->read_at(entry_off, 24, line) || line.size() < 18) {
                        return std::nullopt;
                    }
                    PdfScanner sc{line};
                    std::uint64_t off = 0;
                    std::uint64_t gen = 0;
                    if (!sc.read_uint64(off) || !sc.read_uint64(gen)) {
                        return std::nullopt;
                    }
                    sc.skip_ws_and_comments();
                    if (sc.pos() >= line.size()) {
                        return std::nullopt;
                    }
                    const char flag = line[sc.pos()];
                    if (flag == 'n') {
                        return XrefEntry{.type = 1, .field1 = off, .field2 = gen};
                    }
                    if (flag == 'f') {
                        return XrefEntry{.type = 0, .field1 = off, .field2 = gen};
                    }
                    return std::nullopt;
                }
            }
        }
        return std::nullopt;
    }

    PdfValue read_object(std::uint64_t obj_num) {
        if (lookups_ >= kMaxObjectLookups) {
            return {};
        }
        ++lookups_;
        const std::optional<XrefEntry> entry = lookup(obj_num);
        if (!entry || entry->type == 0) {
            return {};
        }
        if (entry->type == 1) {
            return parse_value_growing(entry->field1, obj_num);
        }
        if (entry->type == 2) {
            return read_from_objstm(entry->field1, obj_num, entry->field2);
        }
        return {};
    }

    // Resolves an indirect reference (if needed) into storage without copying direct values.
    const PdfValue* resolve(const PdfValue& val, PdfValue& storage) {
        if (val.kind != PdfValue::Kind::ref) {
            return &val;
        }
        storage = read_object(val.obj_num);
        return &storage;
    }

private:
    struct TableOrder {
        bool is_stream{false};
        std::size_t index{0};
    };

    bool grow_buffer(std::uint64_t offset, std::string& buf, std::size_t target_size) {
        if (buf.size() >= target_size || offset >= file_->size() ||
            buf.size() >= file_->size() - offset) {
            return false;
        }
        std::string more;
        if (!file_->read_at(offset + buf.size(), target_size - buf.size(), more)) {
            return false;
        }
        buf.append(more);
        return true;
    }

    PdfValue parse_value_growing(std::uint64_t offset, std::optional<std::uint64_t> expected_obj) {
        std::string buf;
        for (const std::size_t cap :
             {kInitialObjReadBytes, kInitialObjReadBytes * 4, kMaxObjReadBytes}) {
            if (!grow_buffer(offset, buf, cap)) {
                return {};
            }
            PdfScanner sc{buf};
            if (expected_obj) {
                std::uint64_t num = 0;
                std::uint64_t gen = 0;
                if (!sc.read_uint64(num) || num != *expected_obj || !sc.read_uint64(gen) ||
                    !sc.consume_keyword("obj")) {
                    if (sc.hit_eof() && cap < kMaxObjReadBytes &&
                        buf.size() < file_->size() - offset) {
                        continue;
                    }
                    return {};
                }
            }
            PdfValue val = sc.parse_value();
            if (!sc.hit_eof() || cap == kMaxObjReadBytes || buf.size() >= file_->size() - offset) {
                return val;
            }
        }
        return {};
    }

    // Resolves an indirect integer object stored directly (type 1) — per ISO 32000-1 §7.5.7,
    // /Length of an XRef stream or ObjStm shall not itself live in an ObjStm.
    std::optional<std::int64_t> read_uncompressed_int(std::uint64_t obj_num) {
        if (lookups_ >= kMaxObjectLookups) {
            return std::nullopt;
        }
        ++lookups_;
        const std::optional<XrefEntry> entry = lookup(obj_num);
        if (!entry || entry->type != 1) {
            return std::nullopt;
        }
        std::string buf;
        if (!file_->read_at(entry->field1, 512, buf)) {
            return std::nullopt;
        }
        PdfScanner sc{buf};
        std::uint64_t num = 0;
        std::uint64_t gen = 0;
        if (!sc.read_uint64(num) || num != obj_num || !sc.read_uint64(gen) ||
            !sc.consume_keyword("obj")) {
            return std::nullopt;
        }
        const PdfValue val = sc.parse_value();
        if (val.kind != PdfValue::Kind::integer) {
            return std::nullopt;
        }
        return val.integer;
    }

    bool decode_stream_data(const PdfValue& dict, std::uint64_t stream_start,
                            std::vector<std::uint8_t>& out) {
        const PdfValue* len_val = dict.get("Length");
        if (len_val == nullptr) {
            return false;
        }
        std::int64_t len_int = 0;
        if (len_val->kind == PdfValue::Kind::integer) {
            len_int = len_val->integer;
        } else if (len_val->kind == PdfValue::Kind::ref) {
            const std::optional<std::int64_t> indirect = read_uncompressed_int(len_val->obj_num);
            if (!indirect) {
                return false;
            }
            len_int = *indirect;
        } else {
            return false;
        }
        if (len_int <= 0) {
            return false;
        }
        const auto raw_len = static_cast<std::uint64_t>(len_int);
        if (raw_len > kMaxStreamCompressedBytes) {
            return false;
        }
        std::string raw_bytes;
        if (!file_->read_at(stream_start, static_cast<std::size_t>(raw_len), raw_bytes) ||
            raw_bytes.size() != static_cast<std::size_t>(raw_len)) {
            return false;
        }
        const std::span<const std::uint8_t> raw_span{
            reinterpret_cast<const std::uint8_t*>(raw_bytes.data()), raw_bytes.size()};  // NOLINT

        // Check /Filter: empty (uncompressed), /FlateDecode, or [/FlateDecode].
        bool flate = false;
        if (const PdfValue* filter = dict.get("Filter")) {
            if (filter->kind == PdfValue::Kind::name) {
                if (filter->text != "FlateDecode") {
                    return false;
                }
                flate = true;
            } else if (filter->kind == PdfValue::Kind::array) {
                if (filter->array.size() == 1 &&
                    filter->array.front().kind == PdfValue::Kind::name &&
                    filter->array.front().text == "FlateDecode") {
                    flate = true;
                } else if (!filter->array.empty()) {
                    return false;
                }
            } else if (filter->kind != PdfValue::Kind::null_val) {
                return false;
            }
        }

        std::vector<std::uint8_t> inflated;
        if (flate) {
            if (!inflate_flate(raw_span, inflated)) {
                return false;
            }
        } else {
            inflated.assign(raw_span.begin(), raw_span.end());
        }

        // Optional /DecodeParms PNG predictor (10..15).
        const PdfValue* parms = dict.get("DecodeParms");
        if (parms != nullptr && parms->kind == PdfValue::Kind::array && !parms->array.empty()) {
            parms = &parms->array.front();
        }
        if (parms != nullptr && parms->kind == PdfValue::Kind::dict) {
            std::int64_t predictor = 1;
            if (const PdfValue* p = parms->get("Predictor");
                p != nullptr && p->kind == PdfValue::Kind::integer) {
                predictor = p->integer;
            }
            if (predictor >= 10 && predictor <= 15) {
                std::int64_t columns = 1;
                if (const PdfValue* c = parms->get("Columns");
                    c != nullptr && c->kind == PdfValue::Kind::integer) {
                    columns = c->integer;
                }
                std::int64_t colors = 1;
                if (const PdfValue* cl = parms->get("Colors");
                    cl != nullptr && cl->kind == PdfValue::Kind::integer) {
                    colors = cl->integer;
                }
                std::int64_t bpc = 8;
                if (const PdfValue* b = parms->get("BitsPerComponent");
                    b != nullptr && b->kind == PdfValue::Kind::integer) {
                    bpc = b->integer;
                }
                if (colors != 1 || bpc != 8 || columns <= 0 ||
                    std::cmp_greater(columns, kMaxPredictorColumns)) {
                    return false;
                }
                return unpredict_png(inflated, static_cast<std::size_t>(columns), out);
            }
            if (predictor != 1) {
                return false;  // TIFF predictor 2 not needed for xref/ObjStm
            }
        }
        out = std::move(inflated);
        return true;
    }

    bool parse_classic_xref(std::uint64_t base_offset, std::string& chunk, std::size_t rel_pos,
                            TrailerRefs& trailer) {
        const std::size_t saved_sections = classic_sections_.size();
        const std::size_t saved_tables = tables_.size();
        const auto rollback = [&] {
            classic_sections_.resize(saved_sections);
            tables_.resize(saved_tables);
            return false;
        };
        std::uint64_t cur_file_off = base_offset + rel_pos;
        for (std::size_t sec = 0; sec < kMaxXrefSubsections; ++sec) {
            // Refill window if cursor left chunk.
            if (cur_file_off < base_offset || cur_file_off >= base_offset + chunk.size()) {
                base_offset = cur_file_off;
                if (!file_->read_at(base_offset, kInitialXrefChunkBytes, chunk)) {
                    return rollback();
                }
            }
            auto local = static_cast<std::size_t>(cur_file_off - base_offset);
            // Ensure enough bytes left for header or small trailer dictionary.
            if (chunk.size() - local < 512 && base_offset + chunk.size() < file_->size()) {
                base_offset = cur_file_off;
                if (!file_->read_at(base_offset, kInitialXrefChunkBytes, chunk)) {
                    return rollback();
                }
                local = 0;
            }
            PdfScanner sc{chunk, local};
            sc.skip_ws_and_comments();
            if (sc.consume_keyword("trailer")) {
                const std::uint64_t dict_off = base_offset + sc.pos();
                PdfScanner dsc{chunk, sc.pos()};
                PdfValue dict = dsc.parse_value();
                if (dsc.hit_eof() && base_offset + chunk.size() < file_->size()) {
                    dict = parse_value_growing(dict_off, std::nullopt);
                }
                if (dict.kind != PdfValue::Kind::dict) {
                    return rollback();
                }
                collect_trailer(dict, trailer);
                return true;
            }
            std::uint64_t first = 0;
            std::uint64_t count = 0;
            if (!sc.read_uint64(first) || !sc.read_uint64(count)) {
                return rollback();
            }
            // Advance past line end after subsection header to the first entry.
            std::size_t p = sc.pos();
            while (p < chunk.size() && (chunk[p] == ' ' || chunk[p] == '\t')) {
                ++p;
            }
            if (p < chunk.size() && chunk[p] == '\r') {
                ++p;
            }
            if (p < chunk.size() && chunk[p] == '\n') {
                ++p;
            }
            const std::uint64_t data_off = base_offset + p;
            std::uint64_t stride = 20;
            if (count > 0) {
                std::string sample;
                if (!file_->read_at(data_off, 24, sample)) {
                    return rollback();
                }
                const std::size_t lf = sample.find('\n');
                const std::size_t cr = sample.find('\r');
                std::size_t line_end = std::string::npos;
                if (cr != std::string::npos && (lf == std::string::npos || cr < lf)) {
                    line_end = (cr + 1 < sample.size() && sample[cr + 1] == '\n') ? cr + 2 : cr + 1;
                } else if (lf != std::string::npos) {
                    line_end = lf + 1;
                }
                if (line_end >= 18 && line_end <= 22) {
                    stride = line_end;
                }
                if (count > (file_->size() - data_off) / stride) {
                    return rollback();
                }
                classic_sections_.push_back({.first_obj = first,
                                             .count = count,
                                             .data_offset = data_off,
                                             .stride = stride});
                tables_.push_back({.is_stream = false, .index = classic_sections_.size() - 1});
            }
            cur_file_off = data_off + (count * stride);
        }
        return rollback();
    }

    bool parse_xref_stream(std::uint64_t offset, std::string& head, TrailerRefs& trailer) {
        PdfValue dict;
        std::size_t s_pos = 0;
        bool ready = false;
        for (const std::size_t cap :
             {kInitialXrefChunkBytes, kInitialXrefChunkBytes * 4, kMaxXrefChunkBytes}) {
            if (head.size() < cap && !grow_buffer(offset, head, cap) &&
                (cap > kInitialXrefChunkBytes || head.empty())) {
                return false;
            }
            PdfScanner sc{head};
            std::uint64_t obj_num = 0;
            std::uint64_t gen = 0;
            if (!sc.read_uint64(obj_num) || !sc.read_uint64(gen) || !sc.consume_keyword("obj")) {
                if (sc.hit_eof() && cap < kMaxXrefChunkBytes &&
                    head.size() < file_->size() - offset) {
                    continue;
                }
                return false;
            }
            dict = sc.parse_value();
            if (!sc.hit_eof() && dict.kind == PdfValue::Kind::dict &&
                sc.consume_keyword("stream")) {
                s_pos = sc.pos();
                if (s_pos < head.size() && head[s_pos] == '\r') {
                    ++s_pos;
                }
                if (s_pos < head.size() && head[s_pos] == '\n') {
                    ++s_pos;
                }
                if (s_pos < head.size() || head.size() >= file_->size() - offset) {
                    ready = true;
                    break;
                }
            }
            if (cap == kMaxXrefChunkBytes || head.size() >= file_->size() - offset) {
                return false;
            }
        }
        if (!ready) {
            return false;
        }
        const PdfValue* type = dict.get("Type");
        if (type == nullptr || type->kind != PdfValue::Kind::name || type->text != "XRef") {
            return false;
        }

        // /W [w0 w1 w2]
        const PdfValue* w_val = dict.get("W");
        if (w_val == nullptr || w_val->kind != PdfValue::Kind::array || w_val->array.size() != 3) {
            return false;
        }
        std::array<std::uint8_t, 3> w{};
        std::size_t row_bytes = 0;
        for (std::size_t k = 0; k < 3; ++k) {
            if (w_val->array[k].kind != PdfValue::Kind::integer || w_val->array[k].integer < 0 ||
                w_val->array[k].integer > 8) {
                return false;
            }
            w.at(k) = static_cast<std::uint8_t>(w_val->array[k].integer);
            row_bytes += w.at(k);
        }
        if (row_bytes == 0) {
            return false;
        }

        // /Index [first count ...] or default [0 Size]
        std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges;
        std::uint64_t total_rows = 0;
        if (const PdfValue* idx = dict.get("Index")) {
            if (idx->kind != PdfValue::Kind::array || idx->array.empty() ||
                (idx->array.size() % 2U) != 0U) {
                return false;
            }
            ranges.reserve(idx->array.size() / 2);
            for (std::size_t k = 0; k < idx->array.size(); k += 2) {
                if (idx->array[k].kind != PdfValue::Kind::integer || idx->array[k].integer < 0 ||
                    idx->array[k + 1].kind != PdfValue::Kind::integer ||
                    idx->array[k + 1].integer < 0) {
                    return false;
                }
                const auto first = static_cast<std::uint64_t>(idx->array[k].integer);
                const auto count = static_cast<std::uint64_t>(idx->array[k + 1].integer);
                if (count > kMaxStreamInflatedBytes - total_rows) {
                    return false;
                }
                total_rows += count;
                ranges.emplace_back(first, count);
            }
        } else if (const PdfValue* sz = dict.get("Size");
                   sz != nullptr && sz->kind == PdfValue::Kind::integer && sz->integer > 0) {
            const auto count = static_cast<std::uint64_t>(sz->integer);
            if (count > kMaxStreamInflatedBytes) {
                return false;
            }
            ranges.emplace_back(0U, count);
        } else {
            return false;
        }

        std::vector<std::uint8_t> data;
        if (!decode_stream_data(dict, offset + s_pos, data)) {
            return false;
        }
        collect_trailer(dict, trailer);
        stream_tables_.push_back({.ranges = std::move(ranges), .w = w, .data = std::move(data)});
        tables_.push_back({.is_stream = true, .index = stream_tables_.size() - 1});
        return true;
    }

    PdfValue read_from_objstm(std::uint64_t stm_obj_num, std::uint64_t target_obj_num,
                              std::uint64_t index_hint) {
        const CachedObjStm* cached = nullptr;
        for (const CachedObjStm& c : objstm_cache_) {
            if (c.obj_num == stm_obj_num) {
                cached = &c;
                break;
            }
        }
        if (cached == nullptr) {
            const std::optional<XrefEntry> stm_entry = lookup(stm_obj_num);
            if (!stm_entry || stm_entry->type != 1) {
                return {};
            }
            std::string head;
            PdfValue dict;
            std::size_t s_pos = 0;
            bool ready = false;
            for (const std::size_t cap :
                 {kInitialObjReadBytes, kInitialObjReadBytes * 4, kMaxObjReadBytes}) {
                if (!grow_buffer(stm_entry->field1, head, cap)) {
                    return {};
                }
                PdfScanner sc{head};
                std::uint64_t num = 0;
                std::uint64_t gen = 0;
                if (!sc.read_uint64(num) || num != stm_obj_num || !sc.read_uint64(gen) ||
                    !sc.consume_keyword("obj")) {
                    if (sc.hit_eof() && cap < kMaxObjReadBytes &&
                        head.size() < file_->size() - stm_entry->field1) {
                        continue;
                    }
                    return {};
                }
                dict = sc.parse_value();
                if (!sc.hit_eof() && dict.kind == PdfValue::Kind::dict &&
                    sc.consume_keyword("stream")) {
                    s_pos = sc.pos();
                    if (s_pos < head.size() && head[s_pos] == '\r') {
                        ++s_pos;
                    }
                    if (s_pos < head.size() && head[s_pos] == '\n') {
                        ++s_pos;
                    }
                    if (s_pos < head.size() || head.size() >= file_->size() - stm_entry->field1) {
                        ready = true;
                        break;
                    }
                }
                if (cap == kMaxObjReadBytes || head.size() >= file_->size() - stm_entry->field1) {
                    return {};
                }
            }
            if (!ready) {
                return {};
            }
            const PdfValue* type = dict.get("Type");
            const PdfValue* n_val = dict.get("N");
            const PdfValue* first_val = dict.get("First");
            if (type == nullptr || type->kind != PdfValue::Kind::name || type->text != "ObjStm" ||
                n_val == nullptr || n_val->kind != PdfValue::Kind::integer || n_val->integer <= 0 ||
                std::cmp_greater(n_val->integer, kMaxObjStmEntries) || first_val == nullptr ||
                first_val->kind != PdfValue::Kind::integer || first_val->integer < 0) {
                return {};
            }
            std::vector<std::uint8_t> data;
            if (!decode_stream_data(dict, stm_entry->field1 + s_pos, data)) {
                return {};
            }
            if (std::cmp_greater(first_val->integer, data.size())) {
                return {};
            }
            const auto first_off = static_cast<std::size_t>(first_val->integer);
            CachedObjStm item;
            item.obj_num = stm_obj_num;
            item.first_offset = first_off;
            item.bytes.assign(reinterpret_cast<const char*>(data.data()), data.size());  // NOLINT
            const auto count = static_cast<std::size_t>(n_val->integer);
            item.entries.reserve(count);
            PdfScanner hsc{std::string_view{item.bytes}.substr(0, first_off)};
            for (std::size_t k = 0; k < count; ++k) {
                std::uint64_t id = 0;
                std::uint64_t rel = 0;
                if (!hsc.read_uint64(id) || !hsc.read_uint64(rel) ||
                    rel > item.bytes.size() - first_off) {
                    break;
                }
                item.entries.emplace_back(id, static_cast<std::size_t>(rel));
            }
            if (objstm_cache_.size() >= kMaxCachedObjStm) {
                objstm_cache_.erase(objstm_cache_.begin());
            }
            objstm_cache_.push_back(std::move(item));
            cached = &objstm_cache_.back();
        }

        std::optional<std::size_t> rel_offset;
        if (index_hint < cached->entries.size() &&
            cached->entries[static_cast<std::size_t>(index_hint)].first == target_obj_num) {
            rel_offset = cached->entries[static_cast<std::size_t>(index_hint)].second;
        } else {
            for (const auto& [id, rel] : cached->entries) {
                if (id == target_obj_num) {
                    rel_offset = rel;
                    break;
                }
            }
        }
        if (!rel_offset || *rel_offset >= cached->bytes.size() - cached->first_offset) {
            return {};
        }
        PdfScanner obj_sc{cached->bytes, cached->first_offset + *rel_offset};
        return obj_sc.parse_value();
    }

    BoundedFile* file_{nullptr};
    std::vector<ClassicSection> classic_sections_;
    std::vector<XrefStreamTable> stream_tables_;
    std::vector<TableOrder> tables_;
    std::vector<CachedObjStm> objstm_cache_;
    std::size_t lookups_{0};
};

// Finds the last "startxref" in the file's tail and returns the byte offset following it.
std::optional<std::uint64_t> find_startxref(std::string_view tail,
                                            std::uint64_t file_size) noexcept {
    const std::size_t pos = tail.rfind("startxref");
    if (pos == std::string_view::npos) {
        return std::nullopt;
    }
    PdfScanner sc{tail, pos + 9};
    std::uint64_t offset = 0;
    if (!sc.read_uint64(offset) || offset >= file_size) {
        return std::nullopt;
    }
    return offset;
}

}  // namespace

nordend::text::PdfInfo read_pdf_info(int fd) {
    nordend::text::PdfInfo info;
    struct stat st{};
    if (fd < 0 || ::fstat(fd, &st) != 0 || st.st_size < 0) {
        info.problem = core::translatable("the file could not be read");
        return info;
    }
    const auto file_size = static_cast<std::uint64_t>(st.st_size);
    if (file_size < 16) {
        info.problem = core::translatable("not a PDF file");
        return info;
    }

    BoundedFile file{fd, file_size};
    std::string header;
    if (!file.read_at(0, kHeaderReadBytes, header)) {
        info.problem = file.io_error() ? core::translatable("the file could not be read")
                                       : core::translatable("not a PDF file");
        return info;
    }
    const std::size_t magic = header.find("%PDF-");
    if (magic == std::string::npos || magic + 8 > header.size() || !is_digit(header[magic + 5]) ||
        header[magic + 6] != '.' || !is_digit(header[magic + 7])) {
        info.problem = core::translatable("not a PDF file");
        return info;
    }
    info.version = header.substr(magic + 5, 3);

    const std::uint64_t tail_off = file_size > kTailReadBytes ? file_size - kTailReadBytes : 0;
    std::string tail;
    if (!file.read_at(tail_off, kTailReadBytes, tail)) {
        info.problem = file.io_error() ? core::translatable("the file could not be read")
                                       : core::translatable("damaged PDF");
        return info;
    }
    const std::optional<std::uint64_t> startxref = find_startxref(tail, file_size);
    if (!startxref) {
        info.problem = core::translatable("damaged PDF");
        return info;
    }

    PdfReader reader{file};
    TrailerRefs trailer;
    trailer.pending_xrefs.push_back(*startxref);
    std::unordered_set<std::uint64_t> visited;
    std::size_t parsed_tables = 0;
    while (!trailer.pending_xrefs.empty() && parsed_tables < kMaxXrefTables) {
        const std::uint64_t next_off = trailer.pending_xrefs.front();
        trailer.pending_xrefs.erase(trailer.pending_xrefs.begin());
        if (next_off >= file_size || !visited.insert(next_off).second) {
            continue;
        }
        if (reader.parse_xref_at(next_off, trailer)) {
            ++parsed_tables;
        }
    }
    if (parsed_tables == 0) {
        info.problem = core::translatable("damaged PDF");
        return info;
    }

    info.encrypted = trailer.encrypted;

    // /Root -> /Pages -> /Count (read integer count directly without walking the page tree).
    if (trailer.root_ref) {
        const PdfValue root = reader.read_object(*trailer.root_ref);
        if (const PdfValue* pages_ref = root.get("Pages")) {
            PdfValue pages_buf;
            const PdfValue* pages = reader.resolve(*pages_ref, pages_buf);
            if (const PdfValue* count_val = pages->get("Count")) {
                PdfValue count_buf;
                const PdfValue* count = reader.resolve(*count_val, count_buf);
                if (count->kind == PdfValue::Kind::integer && count->integer >= 0 &&
                    std::cmp_less_equal(count->integer,
                                        std::numeric_limits<std::uint32_t>::max())) {
                    info.has_pages = true;
                    info.pages = static_cast<std::uint32_t>(count->integer);
                }
            }
        }
    }

    // Encrypted PDF: never attempt to decrypt /Info string fields.
    if (info.encrypted) {
        return info;
    }

    PdfValue info_dict;
    if (trailer.info_ref) {
        info_dict = reader.read_object(*trailer.info_ref);
    } else if (trailer.info_inline) {
        info_dict = std::move(*trailer.info_inline);
    }
    if (info_dict.kind == PdfValue::Kind::dict) {
        const auto get_string = [&](std::string_view key) -> std::string {
            const PdfValue* raw = info_dict.get(key);
            if (raw == nullptr) {
                return {};
            }
            PdfValue buf;
            const PdfValue* resolved = reader.resolve(*raw, buf);
            if (resolved->kind != PdfValue::Kind::string) {
                return {};
            }
            return resolved->text;
        };
        info.title = decode_pdf_text(get_string("Title"));
        info.author = decode_pdf_text(get_string("Author"));
        info.subject = decode_pdf_text(get_string("Subject"));
        info.creator = decode_pdf_text(get_string("Creator"));
        info.producer = decode_pdf_text(get_string("Producer"));
        info.created = format_pdf_date(get_string("CreationDate"));
        info.modified = format_pdf_date(get_string("ModDate"));
    }

    return info;
}

nordend::text::PdfInfo load_pdf_info(const std::filesystem::path& path) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOCTTY | O_NONBLOCK);
    if (fd < 0) {
        nordend::text::PdfInfo info;
        info.problem = core::translatable("the file could not be read");
        return info;
    }
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        nordend::text::PdfInfo info;
        info.problem = core::translatable("the file could not be read");
        return info;
    }
    nordend::text::PdfInfo info = read_pdf_info(fd);
    ::close(fd);
    return info;
}

}  // namespace nordend::formats::document
