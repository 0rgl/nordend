#pragma once

#include <functional>
#include <string>

namespace nordend::test {

// While it lives, every renameat2() of this program goes through it (rename_probe.cpp defines the
// function in glibc's place).
struct RenameProbe {
    // Before each: an errno makes it fail without being tried, 0 lets it go on.
    std::function<int(const std::string& from, const std::string& to, unsigned flags)> before;
    std::function<void()> after;

    RenameProbe();
    ~RenameProbe();
    RenameProbe(const RenameProbe&) = delete;
    RenameProbe& operator=(const RenameProbe&) = delete;
    RenameProbe(RenameProbe&&) = delete;
    RenameProbe& operator=(RenameProbe&&) = delete;
};

}  // namespace nordend::test
