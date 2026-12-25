// The development tools' command lines: --help answers, an unknown option is refused, and nothing
// is written or crashes on the way (nordend-snapshot once wrote a PPM called "--help",
// nordend-decode crashed on it and called an ORF "unknown").
// The shell completions are checked here too: they offer nordend's own options, the ones its
// usage names.

#include <array>
#include <cstddef>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <set>
#include <spawn.h>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>
#include <vector>

#include <doctest/doctest.h>

#include "nordend/core/file.hpp"
#include "temp_dir.hpp"

extern char** environ;  // NOLINT(readability-redundant-declaration): POSIX, not in a header

namespace {

struct Ran {
    std::string out;  // stdout and stderr together
    int status{0};    // the wait status
};

// Runs program with args in the folder at (optional env replaces environ), and collects what it
// printed and how it ended.
Ran run(const std::string& program, std::initializer_list<std::string> args,
        const std::filesystem::path& at, std::vector<std::string> env = {}) {
    std::array<int, 2> ends{-1, -1};
    REQUIRE(::pipe2(ends.data(), O_CLOEXEC) == 0);
    posix_spawn_file_actions_t actions{};
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, ends[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, ends[1], STDERR_FILENO);
    posix_spawn_file_actions_addchdir_np(&actions, at.c_str());
    std::vector<std::string> words{program};
    words.insert(words.end(), args);
    std::vector<char*> argv;
    argv.reserve(words.size() + 1);
    for (std::string& word : words) {
        argv.push_back(word.data());
    }
    argv.push_back(nullptr);
    std::vector<char*> envp;
    if (!env.empty()) {
        envp.reserve(env.size() + 1);
        for (std::string& entry : env) {
            envp.push_back(entry.data());
        }
        envp.push_back(nullptr);
    }
    pid_t pid = -1;
    const int spawned = ::posix_spawn(&pid, program.c_str(), &actions, nullptr, argv.data(),
                                      envp.empty() ? environ : envp.data());
    posix_spawn_file_actions_destroy(&actions);
    ::close(ends[1]);
    REQUIRE(spawned == 0);
    Ran result;
    std::array<char, 512> buffer{};
    ssize_t got = 0;
    while ((got = ::read(ends[0], buffer.data(), buffer.size())) > 0) {
        result.out.append(buffer.data(), static_cast<std::size_t>(got));
    }
    ::close(ends[0]);
    ::waitpid(pid, &result.status, 0);
    return result;
}

int exit_code(const Ran& ran) { return WIFEXITED(ran.status) ? WEXITSTATUS(ran.status) : -1; }

bool contains(const std::string& text, std::string_view part) {
    return text.find(part) != std::string::npos;
}

// The long options a text names: each `before` ("--", or fish's "-l ") followed by a word of
// small letters and dashes.
std::set<std::string> long_options(std::string_view text, std::string_view before) {
    std::set<std::string> options;
    for (std::size_t at = text.find(before); at != std::string_view::npos;
         at = text.find(before, at + 1)) {
        const std::size_t start = at + before.size();
        if (start >= text.size() || text[start] < 'a' || text[start] > 'z') {
            continue;
        }
        std::size_t end = start;
        while (end < text.size() && ((text[end] >= 'a' && text[end] <= 'z') || text[end] == '-')) {
            ++end;
        }
        options.insert("--" + std::string{text.substr(start, end - start)});
    }
    return options;
}

}  // namespace

TEST_CASE("tools: --help prints the usage and writes nothing") {
    const nordend::test::TempDir dir;
    for (const char* option : {"--help", "-h"}) {
        INFO(option);
        const Ran snapshot = run(NORDEND_SNAPSHOT_TOOL, {option}, dir.path);
        CHECK(exit_code(snapshot) == 0);
        CHECK(contains(snapshot.out, "usage: nordend-snapshot"));
        const Ran decode = run(NORDEND_DECODE_TOOL, {option}, dir.path);
        CHECK(exit_code(decode) == 0);
        CHECK(contains(decode.out, "usage: nordend-decode"));
    }
    CHECK(std::filesystem::is_empty(dir.path));
}

TEST_CASE("tools: an unknown option is refused, not taken for a file") {
    const nordend::test::TempDir dir;
    const Ran snapshot = run(NORDEND_SNAPSHOT_TOOL, {"--nope"}, dir.path);
    CHECK(exit_code(snapshot) == 2);
    CHECK(contains(snapshot.out, "usage: nordend-snapshot"));
    const Ran decode = run(NORDEND_DECODE_TOOL, {"--nope"}, dir.path);
    CHECK(exit_code(decode) == 2);
    CHECK(contains(decode.out, "usage: nordend-decode"));
    CHECK(std::filesystem::is_empty(dir.path));
}

TEST_CASE("nordend-decode: a missing file is a failure, not a crash") {
    const nordend::test::TempDir dir;
    const Ran decode = run(NORDEND_DECODE_TOOL, {"--runs", "1", "missing.png"}, dir.path);
    CHECK(exit_code(decode) == 1);
    CHECK(contains(decode.out, "missing.png: "));
}

TEST_CASE("nordend-decode: a raw without the TIFF magic goes the camera raw way") {
    const nordend::test::TempDir dir;
    // An ORF's magic and nothing behind it: load() calls it damaged; decode() called it unknown.
    dir.write("cut.orf", std::string{"IIRO\x08\0\0\0", 8});
    const Ran decode = run(NORDEND_DECODE_TOOL, {"--runs", "1", "cut.orf"}, dir.path);
    CHECK(exit_code(decode) == 1);
    CHECK(contains(decode.out, "(camera raw)"));
    CHECK_FALSE(contains(decode.out, "unknown"));
}

TEST_CASE("completions: each shell's file offers nordend's options, all of them and no others") {
    const nordend::test::TempDir dir;
    const Ran nordend = run(NORDEND_APP, {"--nope"}, dir.path);
    CHECK(exit_code(nordend) == 2);
    const std::size_t usage = nordend.out.find("usage: nordend");
    REQUIRE(usage != std::string::npos);
    const std::set<std::string> options =
        long_options(std::string_view{nordend.out}.substr(usage), "--");
    CHECK(options.contains("--pick"));
    const std::filesystem::path completions{NORDEND_COMPLETIONS};
    for (const auto& [file, before] :
         {std::pair<std::string_view, std::string_view>{"nordend.bash", "--"},
          {"_nordend", "--"},
          {"nordend.fish", "-l "}}) {
        CAPTURE(file);
        const nordend::core::TextFile text = nordend::core::read_text_file(completions / file);
        REQUIRE(text.exists);
        CHECK(long_options(text.text, before) == options);
    }
}

TEST_CASE("nordend-setup: normalizes --prefix and fails on an empty file list") {
    const std::filesystem::path script =
        std::filesystem::path{NORDEND_TEST_DATA}.parent_path().parent_path() / "scripts" /
        "nordend-setup";
    REQUIRE(std::filesystem::exists(script));

    const auto make_install = [](const std::filesystem::path& prefix, bool list_files) {
        std::filesystem::create_directories(prefix / "bin");
        std::filesystem::create_directories(prefix / "share" / "nordend");
        const std::filesystem::path bin = prefix / "bin" / "nordend";
        const std::filesystem::path record = prefix / "share" / "nordend" / "install-record";
        const std::filesystem::path files = prefix / "share" / "nordend" / "installed-files";
        std::ofstream{bin} << "#!/bin/sh\necho called > \"" << (prefix / "unset-called").string()
                           << "\"\n";
        REQUIRE(::chmod(bin.c_str(), 0755) == 0);
        std::ofstream{record} << "version=0.19.2\nprefix=" << prefix.string() << "\nportal=\n";
        std::ofstream list{files};
        if (list_files) {
            list << bin.string() << '\n' << record.string() << '\n' << files.string() << '\n';
        }
    };

    const auto make_env = [](const std::filesystem::path& root) {
        const std::filesystem::path home = root / "home";
        const std::filesystem::path config = home / ".config";
        const std::filesystem::path state = home / ".local" / "state";
        std::filesystem::create_directories(config / "xdg-desktop-portal");
        std::filesystem::create_directories(state);
        const char* const sys_path = std::getenv("PATH");  // NOLINT(concurrency-mt-unsafe)
        return std::vector<std::string>{
            "HOME=" + home.string(),
            "XDG_CONFIG_HOME=" + config.string(),
            "XDG_STATE_HOME=" + state.string(),
            "TMPDIR=" + root.string(),
            std::string{"PATH="} + (sys_path != nullptr ? sys_path : "/usr/bin:/bin"),
            "NO_COLOR=1"};
    };

    // Trailing slash on --prefix: files are removed.
    {
        const nordend::test::TempDir dir;
        const std::vector<std::string> env = make_env(dir.path);
        const std::filesystem::path prefix = dir.path / "opt";
        make_install(prefix, true);
        const Ran ran = run("/bin/sh",
                            {script.string(), "--yes", "--no-color", "uninstall", "--prefix",
                             prefix.string() + "/"},
                            dir.path, env);
        CHECK(exit_code(ran) == 0);
        CHECK_FALSE(std::filesystem::exists(prefix / "bin" / "nordend"));
        CHECK_FALSE(std::filesystem::exists(prefix / "share" / "nordend" / "install-record"));
    }

    // Literal ~ with trailing slash on --prefix=: expanded and files are removed.
    {
        const nordend::test::TempDir dir;
        const std::vector<std::string> env = make_env(dir.path);
        const std::filesystem::path prefix = dir.path / "home" / ".local";
        make_install(prefix, true);
        const Ran ran = run(
            "/bin/sh", {script.string(), "--yes", "--no-color", "uninstall", "--prefix=~/.local/"},
            dir.path, env);
        CHECK(exit_code(ran) == 0);
        CHECK_FALSE(std::filesystem::exists(prefix / "bin" / "nordend"));
        CHECK_FALSE(std::filesystem::exists(prefix / "share" / "nordend" / "install-record"));
    }

    // Empty file list: fails with non-zero exit before touching desktop settings.
    {
        const nordend::test::TempDir dir;
        const std::vector<std::string> env = make_env(dir.path);
        const std::filesystem::path prefix = dir.path / "empty";
        make_install(prefix, false);
        std::ofstream{dir.path / "home" / ".config" / "xdg-desktop-portal" / "portals.conf"}
            << "[preferred]\norg.freedesktop.impl.portal.FileChooser=nordend;\n";
        const Ran ran =
            run("/bin/sh",
                {script.string(), "--yes", "--no-color", "uninstall", "--prefix", prefix.string()},
                dir.path, env);
        CHECK(exit_code(ran) != 0);
        CHECK_FALSE(contains(ran.out, "Nordend is removed"));
        CHECK_FALSE(std::filesystem::exists(prefix / "unset-called"));
        CHECK(std::filesystem::exists(prefix / "bin" / "nordend"));
    }

    // Repeated slashes on --prefix are collapsed so /usr and / are refused.
    {
        const nordend::test::TempDir dir;
        const std::vector<std::string> env = make_env(dir.path);
        const Ran usr =
            run("/bin/sh",
                {script.string(), "--yes", "--no-color", "install", "--prefix=//usr", "--dry-run"},
                dir.path, env);
        CHECK(exit_code(usr) != 0);
        CHECK(contains(usr.out, "/usr belongs to your package manager"));

        const Ran root =
            run("/bin/sh",
                {script.string(), "--yes", "--no-color", "install", "--prefix=///", "--dry-run"},
                dir.path, env);
        CHECK(exit_code(root) != 0);
        CHECK(contains(root.out, "/ belongs to your package manager"));
    }
}
