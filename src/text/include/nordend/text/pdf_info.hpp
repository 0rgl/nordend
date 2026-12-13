#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>

// PDF document metadata read inside the caged preview helper (0.16.5): page count, info
// dictionary fields, version and encryption flag, without rendering pages or spawning external
// programs.
namespace nordend::text {

struct PdfInfo {
    std::string version;  // e.g. "1.7", "2.0"; empty if unknown
    std::uint32_t pages{0};
    bool has_pages{false};  // distinguishes known page count from unknown
    bool encrypted{false};
    std::string title;
    std::string author;
    std::string subject;
    std::string creator;
    std::string producer;
    std::string created;   // formatted "YYYY-MM-DD HH:MM" or "YYYY-MM-DD"
    std::string modified;  // formatted "YYYY-MM-DD HH:MM" or "YYYY-MM-DD"
    std::string problem;   // short translatable reason when unreadable/damaged, else empty
};

using PdfLoader = std::function<PdfInfo(const std::filesystem::path&)>;
void set_pdf_loader(PdfLoader loader);

// Reads PDF metadata through the installed loader; problem set when none is installed. Thread-safe.
[[nodiscard]] PdfInfo load_pdf_info(const std::filesystem::path& path);

}  // namespace nordend::text
