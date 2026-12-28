#include "nordend/formats/font.hpp"

#include <algorithm>
#include <cerrno>
#include <ft2build.h>
#include <memory>
#include <sys/stat.h>
#include <unistd.h>
#include FT_FREETYPE_H
#include FT_SFNT_NAMES_H
#include FT_TRUETYPE_IDS_H
#include FT_OUTLINE_H

#include "nordend/core/utf8.hpp"

namespace nordend::formats {
namespace {
constexpr unsigned kWidth = 1600;
constexpr unsigned kHeight = 1000;

// Prefer English Unicode name records, falling back to the first usable record.
// FreeType's family_name can be in a legacy encoding.
std::string name(FT_Face face, unsigned id) {
    const unsigned count = std::min(FT_Get_Sfnt_Name_Count(face), 512U);
    std::string fallback;
    for (unsigned i = 0; i < count; ++i) {
        FT_SfntName field{};
        if (FT_Get_Sfnt_Name(face, i, &field) || field.name_id != id ||
            (field.platform_id != TT_PLATFORM_MICROSOFT &&
             field.platform_id != TT_PLATFORM_APPLE_UNICODE) ||
            field.string_len > 128) {
            continue;
        }
        std::string value;
        for (unsigned j = 0; j + 1 < field.string_len; j += 2) {
            const unsigned code = field.string[j] * 256U + field.string[j + 1];
            if (code >= 32 && (code < 0xd800 || code > 0xdfff)) {
                core::append_utf8_codepoint(value, code);
            }
        }
        if (!value.empty()) {
            if (field.platform_id == TT_PLATFORM_MICROSOFT && field.language_id == 0x409) {
                return value;
            }
            if (fallback.empty()) {
                fallback = std::move(value);
            }
        }
    }
    return fallback;
}

// Keep pen positions independent of untrusted advances. Reject oversized outlines before
// asking FreeType to allocate a bitmap, then clip bearings at the edges of the sheet.
bool draw(FT_Face face, picture::Image& sheet, unsigned index, int x, int baseline) {
    if (!index || FT_Load_Glyph(face, index, FT_LOAD_NO_BITMAP | FT_LOAD_NO_HINTING)) {
        return false;
    }
    const auto glyph = face->glyph;
    if (glyph->format != FT_GLYPH_FORMAT_OUTLINE || !glyph->outline.n_points) {
        return false;
    }
    FT_BBox box{};
    FT_Outline_Get_CBox(&glyph->outline, &box);
    constexpr long limit = 512 * 64;
    if (box.xMin < -limit || box.yMin < -limit || box.xMax > limit || box.yMax > limit ||
        FT_Render_Glyph(glyph, FT_RENDER_MODE_NORMAL)) {
        return false;
    }
    const auto& bitmap = glyph->bitmap;
    if (bitmap.pixel_mode != FT_PIXEL_MODE_GRAY || bitmap.pitch <= 0) {
        return false;
    }
    bool ink = false;
    for (unsigned row = 0; row < bitmap.rows; ++row) {
        const unsigned py = static_cast<unsigned>(baseline - glyph->bitmap_top) + row;
        if (py >= sheet.height) {
            continue;
        }
        for (unsigned col = 0; col < bitmap.width; ++col) {
            const unsigned px = static_cast<unsigned>(x + glyph->bitmap_left) + col;
            if (px >= sheet.width) {
                continue;
            }
            const auto alpha = bitmap.buffer[row * static_cast<unsigned>(bitmap.pitch) + col];
            auto* pixel = &sheet.rgba[4 * (py * sheet.width + px)];
            pixel[0] = pixel[1] = pixel[2] =
                std::min(pixel[0], static_cast<unsigned char>(255 - alpha));
            ink |= alpha != 0;
        }
    }
    return ink;
}
}  // namespace

picture::Loaded font_specimen(int fd, unsigned width, unsigned height) {
    picture::Loaded result;
    result.failure = picture::Failure::unreadable;
    struct stat st{};
    if (fstat(fd, &st) || !S_ISREG(st.st_mode)) {
        return result;
    }
    if (st.st_size > 16 * 1024 * 1024) {
        result.failure = picture::Failure::too_large;
        return result;
    }
    result.failure = picture::Failure::damaged;
    if (st.st_size < 12) {
        return result;
    }
    std::vector<unsigned char> bytes(static_cast<size_t>(st.st_size));
    for (size_t at = 0; at < bytes.size();) {
        const auto n = pread(fd, bytes.data() + at, bytes.size() - at, static_cast<off_t>(at));
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return result;
        }
        at += static_cast<size_t>(n);
    }
    const std::string_view magic{reinterpret_cast<const char*>(bytes.data()), 4};
    if (magic != std::string_view{"\0\1\0\0", 4} && magic != "OTTO" && magic != "true") {
        return result;
    }
    FT_Library library{};
    if (FT_Init_FreeType(&library)) {
        return result;
    }
    const std::unique_ptr<FT_LibraryRec_, decltype(&FT_Done_FreeType)> lib{library,
                                                                           FT_Done_FreeType};
    FT_Face face{};
    if (FT_New_Memory_Face(library, bytes.data(), st.st_size, 0, &face)) {
        return result;
    }
    const std::unique_ptr<FT_FaceRec, decltype(&FT_Done_Face)> owner{face, FT_Done_Face};
    if (!FT_IS_SFNT(face) || !FT_IS_SCALABLE(face)) {
        return result;
    }

    const unsigned unit = std::min((width ? std::min(width, kWidth) : kWidth) / 16,
                                   (height ? std::min(height, kHeight) : kHeight) / 10);
    if (!unit) {
        result.failure = picture::Failure::too_large;
        return result;
    }
    picture::Image sheet{.width = 16 * unit, .height = 10 * unit, .rgba = {}};
    sheet.rgba.assign(sheet.width * sheet.height * 4, 255);
    bool ink = false;
    const auto line = [&](std::string_view sample, unsigned size, unsigned baseline) {
        if (FT_Set_Pixel_Sizes(face, 0, size)) {
            return;
        }
        int x = static_cast<int>(unit);
        for (const char c : sample) {
            const unsigned index = FT_Get_Char_Index(face, static_cast<unsigned char>(c));
            if (draw(face, sheet, index, x, static_cast<int>(baseline))) {
                ink = true;
                x += static_cast<int>(
                    std::clamp<FT_Pos>(face->glyph->advance.x / 64, size / 5, size));
            } else if (c == ' ') {
                x += static_cast<int>(size / 3);
            }
        }
    };
    line("Aa Bb", unit * 4, unit * 4);
    line("ABCDEFGHIJKLMNOPQRSTUVWXYZ", unit * 3 / 4, unit * 6);
    line("abcdefghijklmnopqrstuvwxyz", unit * 3 / 4, unit * 7);
    line("0123456789 !? & @ # %", unit, unit * 9);
    if (!ink && !FT_Set_Pixel_Sizes(face, 0, unit)) {
        unsigned cell = 0;
        for (unsigned i = 1;
             i < 256 && i < static_cast<unsigned long>(face->num_glyphs) && cell < 56; ++i) {
            if (draw(face, sheet, i, static_cast<int>((1 + cell % 14) * unit),
                     static_cast<int>((2 + 2 * (cell / 14)) * unit))) {
                ++cell;
            }
        }
        ink = cell != 0;
    }
    if (!ink) {
        return result;
    }
    for (int id : {TT_NAME_ID_FONT_FAMILY, TT_NAME_ID_FONT_SUBFAMILY, TT_NAME_ID_VERSION_STRING}) {
        const auto value = name(face, static_cast<unsigned>(id));
        if (!value.empty()) {
            if (!result.specimen_caption.empty()) {
                result.specimen_caption += "   ";
            }
            result.specimen_caption += value;
        }
    }
    result.failure = picture::Failure::none;
    result.image = std::move(sheet);
    return result;
}
}  // namespace nordend::formats
