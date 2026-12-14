// Translations: a catalog of its own (tests/data/i18n/xx.po), Polish plural forms, the arguments
// reordered, and a broken translation that falls back to English instead of throwing.
#include "nordend/core/i18n.hpp"

#include <array>
#include <clocale>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <doctest/doctest.h>

#include "nordend/preview/preview.hpp"

using nordend::core::tr;
using nordend::core::trc;
using nordend::core::trf;
using nordend::core::trnf;

namespace {

// The "xx" language for one test, then the environment and the C locale back: the other tests
// read English. gettext ignores LANGUAGE under C and C.UTF-8, so LC_MESSAGES needs a real locale:
// the first one here; LC_ALL would win over it, so it is set aside.
struct Language {
    bool ready{false};
    std::array<std::optional<std::string>, 3> saved;
    static constexpr std::array<const char*, 3> kNames{"LC_ALL", "LANGUAGE", "LC_MESSAGES"};

    Language() {
        for (std::size_t i = 0; i < kNames.size(); ++i) {
            if (const char* const value = std::getenv(kNames.at(i))) {
                saved.at(i) = value;
            }
        }
        if (!std::filesystem::exists(std::filesystem::path{NORDEND_TEST_LOCALE} / "xx" /
                                     "LC_MESSAGES" / "nordend.mo")) {
            return;
        }
        ::unsetenv("LC_ALL");
        ::setenv("LANGUAGE", "xx", 1);
        for (const char* const locale :
             {"en_US.UTF-8", "en_GB.UTF-8", "pl_PL.UTF-8", "de_DE.UTF-8", "fr_FR.UTF-8"}) {
            ::setenv("LC_MESSAGES", locale, 1);
            nordend::core::init_translations(NORDEND_TEST_LOCALE);
            const char* const set = std::setlocale(LC_MESSAGES, nullptr);
            if (set != nullptr && std::string_view{set} == locale) {
                ready = true;
                return;
            }
        }
    }

    ~Language() {
        for (std::size_t i = 0; i < kNames.size(); ++i) {
            if (saved.at(i)) {
                ::setenv(kNames.at(i), saved.at(i)->c_str(), 1);
            } else {
                ::unsetenv(kNames.at(i));
            }
        }
        nordend::core::init_translations(NORDEND_TEST_LOCALE);
    }

    Language(const Language&) = delete;
    Language& operator=(const Language&) = delete;
    Language(Language&&) = delete;
    Language& operator=(Language&&) = delete;
};

}  // namespace

TEST_CASE("i18n: a translation may reorder the arguments; a broken one gives the English text") {
    using nordend::core::detail::format_translated;
    const std::string_view moved = "Moved {} to {}";
    std::string file = "a.txt";
    std::string album = "Album";
    CHECK(format_translated("Przeniesiono do {1}: {0}", moved, file, album) ==
          "Przeniesiono do Album: a.txt");
    CHECK(format_translated("Przeniesiono {} {} {}", moved, file, album) == "Moved a.txt to Album");
    CHECK(format_translated("Przeniesiono {", moved, file, album) == "Moved a.txt to Album");
    CHECK(format_translated(moved.data(), moved, file, album) == "Moved a.txt to Album");
}

TEST_CASE("i18n: texts, contexts and plural forms from the catalog") {
    const Language language;
    if (!language.ready) {
        WARN_MESSAGE(false,
                     "no catalog, or no en_US, en_GB, pl_PL, de_DE or fr_FR locale: skipped");
        return;
    }
    CHECK(std::string_view{tr("Paste")} == "Wklej");
    // gettext's answer to "" is the catalog's header.
    CHECK(std::string_view{tr("")}.empty());
    const char* const missing = "Not in the catalog";
    CHECK(tr(missing) == missing);
    CHECK(std::string_view{trc("verb", "Open")} == "Otwórz");
    CHECK(std::string_view{trc("adjective", "Open")} == "Open");

    CHECK(trf("Copied {} lines", 3) == "Skopiowano wiersze: 3");
    CHECK(trf("Moved {} to {}", "a.txt", "Album") == "Przeniesiono do Album: a.txt");
    for (const auto& [count, text] : {std::pair<unsigned long, std::string_view>{1, "1 element"},
                                      {2, "2 elementy"},
                                      {5, "5 elementów"},
                                      {12, "12 elementów"},
                                      {22, "22 elementy"}}) {
        CHECK(trnf("{} item", "{} items", count, count) == text);
    }
    // The broken translation does not take one argument: English, not an exception.
    CHECK(trf("Copied {}", "a.txt") == "Copied a.txt");
}

TEST_CASE("i18n: the main process words an unnamed slide and sheet") {
    const Language language;
    if (!language.ready) {
        WARN_MESSAGE(false,
                     "no catalog, or no en_US, en_GB, pl_PL, de_DE or fr_FR locale: skipped");
        return;
    }
    nordend::text::Text text;
    text.lines = {"", "", ""};
    text.headings = {{.line = 0, .kind = nordend::text::HeadingKind::slide, .number = 4},
                     {.line = 2, .kind = nordend::text::HeadingKind::sheet, .number = 7}};
    nordend::preview::resolve_headings(text);
    CHECK(text.lines.at(0) == "Slajd 4");
    CHECK(text.lines.at(1).empty());
    CHECK(text.lines.at(2) == "Arkusz 7");
}

TEST_CASE("i18n: without a language every text stays English") {
    CHECK(std::string_view{tr("Paste")} == "Paste");
    CHECK(trnf("{} item", "{} items", 1, 1) == "1 item");
    CHECK(trnf("{} item", "{} items", 5, 5) == "5 items");
    CHECK(trf("Copied {}", "a.txt") == "Copied a.txt");
}
