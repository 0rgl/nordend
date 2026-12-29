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
Ran run(const std::string& program, const std::vector<std::string>& args,
        const std::filesystem::path& at, std::vector<std::string> env = {}) {
    std::array<int, 2> ends{-1, -1};
    REQUIRE(::pipe2(ends.data(), O_CLOEXEC) == 0);
    posix_spawn_file_actions_t actions{};
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, ends[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, ends[1], STDERR_FILENO);
    posix_spawn_file_actions_addchdir_np(&actions, at.c_str());
    std::vector<std::string> words{program};
    words.insert(words.end(), args.begin(), args.end());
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

TEST_CASE("nordend: --help and -h print usage to stdout with status 0") {
    const nordend::test::TempDir dir;
    for (const char* option : {"--help", "-h"}) {
        CAPTURE(option);
        std::array<int, 2> out_pipe{-1, -1};
        std::array<int, 2> err_pipe{-1, -1};
        REQUIRE(::pipe2(out_pipe.data(), O_CLOEXEC) == 0);
        REQUIRE(::pipe2(err_pipe.data(), O_CLOEXEC) == 0);
        posix_spawn_file_actions_t actions{};
        posix_spawn_file_actions_init(&actions);
        posix_spawn_file_actions_adddup2(&actions, out_pipe[1], STDOUT_FILENO);
        posix_spawn_file_actions_adddup2(&actions, err_pipe[1], STDERR_FILENO);
        posix_spawn_file_actions_addchdir_np(&actions, dir.path.c_str());
        std::string prog{NORDEND_APP};
        std::string arg{option};
        std::array<char*, 3> argv{prog.data(), arg.data(), nullptr};
        pid_t pid = -1;
        const int spawned =
            ::posix_spawn(&pid, prog.c_str(), &actions, nullptr, argv.data(), environ);
        posix_spawn_file_actions_destroy(&actions);
        ::close(out_pipe[1]);
        ::close(err_pipe[1]);
        REQUIRE(spawned == 0);

        const auto drain = [](int fd) {
            std::string text;
            std::array<char, 512> buf{};
            ssize_t got = 0;
            while ((got = ::read(fd, buf.data(), buf.size())) > 0) {
                text.append(buf.data(), static_cast<std::size_t>(got));
            }
            ::close(fd);
            return text;
        };
        const std::string out = drain(out_pipe[0]);
        const std::string err = drain(err_pipe[0]);
        int status = 0;
        ::waitpid(pid, &status, 0);

        CHECK(WIFEXITED(status));
        CHECK(WEXITSTATUS(status) == 0);
        CHECK(contains(out, "usage: nordend"));
        CHECK(contains(out, "--help"));
        CHECK(err.empty());
    }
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

    // Dot segments (. or ..) in --prefix or picked prefix are refused for install and update,
    // while dot-bearing names like .nordend and a..b stay allowed.
    {
        const nordend::test::TempDir dir;
        const std::filesystem::path os_release = dir.path / "os-release";
        std::ofstream{os_release} << "ID=nixos\nPRETTY_NAME=\"NixOS\"\n";
        std::vector<std::string> env = make_env(dir.path);
        env.push_back("NORDEND_SETUP_OS_RELEASE=" + os_release.string());

        for (const std::string& bad :
             {std::string{"/usr/."}, std::string{"/usr/local/.."}, (dir.path / "a/./b").string(),
              (dir.path / "a/../b").string()}) {
            CAPTURE(bad);
            const Ran inst = run(
                "/bin/sh",
                {script.string(), "--yes", "--no-color", "install", "--prefix", bad, "--dry-run"},
                dir.path, env);
            CHECK(exit_code(inst) != 0);
            CHECK(contains(inst.out, "must not contain . or .."));

            const Ran upd = run(
                "/bin/sh",
                {script.string(), "--yes", "--no-color", "update", "--prefix", bad, "--dry-run"},
                dir.path, env);
            CHECK(exit_code(upd) != 0);
            CHECK(contains(upd.out, "must not contain . or .."));
        }

        // Update without --prefix still validates the picked prefix (e.g. HOME containing ..).
        {
            const std::filesystem::path local_install = dir.path / "home" / ".local";
            make_install(local_install, true);
            std::filesystem::create_directories(dir.path / "home" / "sub");
            std::vector<std::string> dot_home_env = env;
            dot_home_env[0] = "HOME=" + (dir.path / "home" / "sub" / "..").string();
            const Ran upd =
                run("/bin/sh", {script.string(), "--yes", "--no-color", "update", "--dry-run"},
                    dir.path, dot_home_env);
            CHECK(exit_code(upd) != 0);
            CHECK(contains(upd.out, "must not contain . or .."));
        }

        // Dot-bearing directory names pass validation and remain uninstallable.
        for (const char* const name : {".nordend", "a..b"}) {
            CAPTURE(name);
            const std::filesystem::path prefix = dir.path / name;
            const Ran inst = run("/bin/sh",
                                 {script.string(), "--yes", "--no-color", "install", "--prefix",
                                  prefix.string(), "--dry-run"},
                                 dir.path, env);
            CHECK(contains(inst.out, "NixOS"));
            CHECK_FALSE(contains(inst.out, "must not contain . or .."));

            make_install(prefix, true);
            const Ran uninst = run(
                "/bin/sh",
                {script.string(), "--yes", "--no-color", "uninstall", "--prefix", prefix.string()},
                dir.path, env);
            CHECK(exit_code(uninst) == 0);
            CHECK_FALSE(std::filesystem::exists(prefix / "bin" / "nordend"));
        }
    }
}

TEST_CASE("nordend-setup: same version skips build but runs the portal step") {
    const std::filesystem::path script =
        std::filesystem::path{NORDEND_TEST_DATA}.parent_path().parent_path() / "scripts" /
        "nordend-setup";
    REQUIRE(std::filesystem::exists(script));

    const auto write_exec = [](const std::filesystem::path& path, std::string_view body) {
        std::filesystem::create_directories(path.parent_path());
        std::ofstream{path} << body;
        REQUIRE(::chmod(path.c_str(), 0755) == 0);
    };

    struct Case {
        std::string mode;
        bool yes;           // --yes; without it there is no terminal to ask on
        bool recorded;      // the portal file was copied before and is gone now
        std::string fails;  // the file that cannot be written; "cache": in the cache folder
        int exit;
        bool copied;
    };

    const std::vector<Case> cases{
        {.mode = "install", .yes = true, .recorded = false, .fails = {}, .exit = 0, .copied = true},
        {.mode = "update", .yes = true, .recorded = true, .fails = {}, .exit = 0, .copied = true},
        {.mode = "update", .yes = true, .recorded = false, .fails = {}, .exit = 0, .copied = false},
        {.mode = "update",
         .yes = false,
         .recorded = false,
         .fails = {},
         .exit = 0,
         .copied = false},
        {.mode = "install",
         .yes = false,
         .recorded = false,
         .fails = {},
         .exit = 0,
         .copied = false},
        {.mode = "install",
         .yes = true,
         .recorded = false,
         .fails = "install-record",
         .exit = 1,
         .copied = false},
        {.mode = "install",
         .yes = true,
         .recorded = false,
         .fails = "installed-files",
         .exit = 1,
         .copied = false},
        {.mode = "install",
         .yes = true,
         .recorded = false,
         .fails = "cache",
         .exit = 1,
         .copied = false},
    };
    for (const Case& at : cases) {
        CAPTURE(at.mode);
        CAPTURE(at.yes);
        CAPTURE(at.recorded);
        CAPTURE(at.fails);
        const nordend::test::TempDir dir;
        const std::filesystem::path fake_bin = dir.path / "fake-bin";
        const std::filesystem::path prefix = dir.path / "opt";
        const std::filesystem::path portal_dir = dir.path / "portals";
        const std::filesystem::path build_marker = dir.path / "build-ran";
        std::filesystem::create_directories(portal_dir);
        std::filesystem::create_directories(dir.path / "home" / ".cache");
        std::filesystem::create_directories(prefix / "share" / "nordend");
        std::filesystem::create_directories(prefix / "share" / "xdg-desktop-portal" / "portals");

        // Stub build tools so the test works offline without dev packages and fails if a build
        // is attempted.
        write_exec(
            fake_bin / "c++",
            "#!/bin/sh\n"
            "case \"$1\" in -dumpfullversion) echo 15.0.0 ;; *) echo 'g++ 15.0.0' ;; esac\n");
        write_exec(fake_bin / "cmake",
                   "#!/bin/sh\n"
                   "if [ \"$1\" = --version ]; then echo 'cmake version 3.30.0'; exit 0; fi\n"
                   "echo ran > \"" +
                       build_marker.string() + "\"\nexit 1\n");
        write_exec(fake_bin / "ninja", "#!/bin/sh\necho 1.12.0\n");
        write_exec(fake_bin / "msgfmt", "#!/bin/sh\necho 'msgfmt 0.22'\n");
        write_exec(fake_bin / "pkg-config", "#!/bin/sh\nexit 0\n");
        write_exec(fake_bin / "git",
                   "#!/bin/sh\n"
                   "if [ \"$1\" = --version ]; then echo 'git version 2.45.0'; exit 0; fi\n"
                   "if [ \"$1\" = ls-remote ]; then\n"
                   "  printf '0000000000000000000000000000000000000000\\trefs/tags/v0.19.2\\n'\n"
                   "  exit 0\n"
                   "fi\n"
                   "echo ran > \"" +
                       build_marker.string() + "\"\nexit 1\n");

        if (at.fails == "cache") {
            std::filesystem::create_directories(dir.path / "home" / ".cache" / "nordend-setup" /
                                                "install-record");
        } else if (!at.fails.empty()) {
            write_exec(fake_bin / "install",
                       "#!/bin/sh\n"
                       "case \"$*\" in */" +
                           at.fails +
                           "*) exit 1 ;; esac\n"
                           "PATH=${PATH#*:} exec install \"$@\"\n");
        }

        write_exec(prefix / "bin" / "nordend", "#!/bin/sh\necho 'nordend 0.19.2'\n");
        std::ofstream{prefix / "share" / "xdg-desktop-portal" / "portals" / "nordend.portal"}
            << "[portal]\nDBusName=io.github.rgl.Nordend.Portal\n";
        std::ofstream{prefix / "share" / "nordend" / "install-record"}
            << "version=0.19.2\ncommit=abcdef\nprefix=" << prefix.string()
            << "\nportal=" << (at.recorded ? (portal_dir / "nordend.portal").string() : "") << '\n';
        std::ofstream{prefix / "share" / "nordend" / "installed-files"}
            << (prefix / "bin" / "nordend").string() << '\n'
            << (prefix / "share" / "nordend" / "install-record").string() << '\n'
            << (prefix / "share" / "nordend" / "installed-files").string() << '\n';

        const char* const sys_path = std::getenv("PATH");  // NOLINT(concurrency-mt-unsafe)
        const std::vector<std::string> env{
            "HOME=" + (dir.path / "home").string(),
            "XDG_CACHE_HOME=" + (dir.path / "home" / ".cache").string(),
            "TMPDIR=" + dir.path.string(),
            "NORDEND_SETUP_PORTAL_DIR=" + portal_dir.string(),
            "PATH=" + fake_bin.string() + ":" + (sys_path != nullptr ? sys_path : "/usr/bin:/bin"),
            "NO_COLOR=1"};

        std::vector<std::string> args{script.string(), "--no-color", at.mode, "--prefix",
                                      prefix.string()};
        if (at.yes) {
            args.emplace_back("--yes");
        }
        const Ran ran = run("/bin/sh", args, dir.path, env);
        CHECK(exit_code(ran) == at.exit);
        CHECK_FALSE(std::filesystem::exists(build_marker));
        CHECK(std::filesystem::exists(portal_dir / "nordend.portal") == at.copied);
        if (!at.copied) {
            CHECK(contains(
                nordend::core::read_text_file(prefix / "share" / "nordend" / "install-record").text,
                "version=0.19.2"));
            continue;
        }
        const nordend::core::TextFile record =
            nordend::core::read_text_file(prefix / "share" / "nordend" / "install-record");
        CHECK(contains(record.text, "portal=" + (portal_dir / "nordend.portal").string()));
        const nordend::core::TextFile files =
            nordend::core::read_text_file(prefix / "share" / "nordend" / "installed-files");
        CHECK(contains(files.text, (portal_dir / "nordend.portal").string()));
    }
}

TEST_CASE("nordend-setup: uninstall keeps a linked mimeapps.list and a package's portal file") {
    const std::filesystem::path script =
        std::filesystem::path{NORDEND_TEST_DATA}.parent_path().parent_path() / "scripts" /
        "nordend-setup";
    const nordend::test::TempDir dir;
    const std::filesystem::path home = dir.path / "home";
    const std::filesystem::path prefix = dir.path / "opt";
    const std::filesystem::path portal = dir.path / "portals" / "nordend.portal";
    const std::filesystem::path fake_bin = dir.path / "fake-bin";
    for (const std::filesystem::path& folder :
         {home / ".config", home / ".cache", home / "dotfiles", prefix / "bin",
          prefix / "share" / "nordend", portal.parent_path(), fake_bin}) {
        std::filesystem::create_directories(folder);
    }
    const auto write_exec = [](const std::filesystem::path& path, std::string_view body) {
        std::ofstream{path} << body;
        REQUIRE(::chmod(path.c_str(), 0755) == 0);
    };
    write_exec(fake_bin / "xdg-mime", "#!/bin/sh\n[ \"$1\" != query ] || echo nordend.desktop\n");
    write_exec(fake_bin / "rpm",
               "#!/bin/sh\ncase $2 in *.portal) echo nordend-9 ;; *) exit 1 ;; esac\n");
    for (const char* name : {"dpkg", "pacman", "xbps-query"}) {
        write_exec(fake_bin / name, "#!/bin/sh\nexit 1\n");
    }
    const std::filesystem::path list = home / "dotfiles" / "mimeapps.list";
    std::ofstream{list}
        << "[Default Applications]\ninode/directory=nordend.desktop\ntext/plain=x\n";
    std::filesystem::create_symlink("../dotfiles/mimeapps.list",
                                    home / ".config" / "mimeapps.list");
    std::ofstream{portal} << "[portal]\n";
    write_exec(prefix / "bin" / "nordend", "#!/bin/sh\n");
    const std::filesystem::path own = prefix / "share" / "nordend";
    std::ofstream{own / "install-record"} << "version=0.19.2\nprefix=" << prefix.string()
                                          << "\nportal=" << portal.string() << '\n';
    std::ofstream{own / "installed-files"} << (prefix / "bin" / "nordend").string() << '\n'
                                           << portal.string() << '\n'
                                           << (own / "install-record").string() << '\n'
                                           << (own / "installed-files").string() << '\n';
    std::ofstream{dir.path / "mine"} << "mine";

    const char* const sys_path = std::getenv("PATH");  // NOLINT(concurrency-mt-unsafe)
    const std::vector<std::string> env{
        "HOME=" + home.string(),
        "TMPDIR=" + dir.path.string(),
        "NORDEND_SETUP_PORTAL_DIR=" + portal.parent_path().string(),
        "NORDEND_SETUP_COPY=" +
            (dir.path / "mine").string(),  // from outside: not the script's copy
        "PATH=" + fake_bin.string() + ":" + (sys_path != nullptr ? sys_path : "/usr/bin:/bin"),
        "NO_COLOR=1"};
    const auto uninstall = [&](const std::vector<std::string>& where) {
        std::vector<std::string> args{script.string(), "--yes", "uninstall"};
        args.insert(args.end(), where.begin(), where.end());
        return run("/bin/sh", args, dir.path, env);
    };

    // An empty value is a mistake, not the default prefix.
    CHECK(exit_code(uninstall({"--prefix", ""})) == 2);
    CHECK(exit_code(uninstall({"--prefix="})) == 2);

    const Ran ran = uninstall({"--prefix", prefix.string()});
    CAPTURE(ran.out);
    CHECK(exit_code(ran) == 0);
    CHECK_FALSE(std::filesystem::exists(prefix / "bin" / "nordend"));
    CHECK(std::filesystem::exists(portal));
    CHECK(std::filesystem::is_symlink(home / ".config" / "mimeapps.list"));
    CHECK(nordend::core::read_text_file(list).text == "[Default Applications]\ntext/plain=x\n");
    CHECK(std::filesystem::exists(dir.path / "mine"));
}

TEST_CASE("nordend-setup: an update that cannot list its files removes nothing") {
    const std::filesystem::path script =
        std::filesystem::path{NORDEND_TEST_DATA}.parent_path().parent_path() / "scripts" /
        "nordend-setup";
    const nordend::test::TempDir dir;
    const std::filesystem::path home = dir.path / "home";
    const std::filesystem::path prefix = dir.path / "opt";
    const std::filesystem::path fake_bin = dir.path / "fake-bin";
    const std::filesystem::path own = prefix / "share" / "nordend";
    for (const std::filesystem::path& folder : {home, prefix / "bin", own, fake_bin}) {
        std::filesystem::create_directories(folder);
    }
    const auto write_exec = [](const std::filesystem::path& path, std::string_view body) {
        std::ofstream{path} << body;
        REQUIRE(::chmod(path.c_str(), 0755) == 0);
    };
    write_exec(fake_bin / "c++", "#!/bin/sh\necho 15.0.0\n");
    write_exec(fake_bin / "ninja", "#!/bin/sh\necho 1.12.0\n");
    write_exec(fake_bin / "msgfmt", "#!/bin/sh\necho 'msgfmt 0.22'\n");
    write_exec(fake_bin / "pkg-config", "#!/bin/sh\nexit 0\n");
    write_exec(fake_bin / "git",
               "#!/bin/sh\n"
               "case \"$*\" in\n"
               "--version) echo 'git version 2.45.0' ;;\n"
               "ls-remote*) printf '0\\trefs/tags/v0.21.1\\n' ;;\n"
               "init*) mkdir -p \"$3\" ;;\n"
               "*checkout*) echo 'project(nordend VERSION 0.21.1' > \"$2/CMakeLists.txt\" ;;\n"
               "*rev-parse*) echo abc ;;\n"
               "esac\n");
    // As on a full disk, the list comes out empty.
    write_exec(fake_bin / "cmake",
               "#!/bin/sh\n"
               "case \"$1\" in\n"
               "--version) echo 'cmake version 3.30.0' ;;\n"
               "-S) mkdir -p \"$4\" ;;\n"
               "--install) printf '#!/bin/sh\\necho nordend 0.21.1\\n' > '" +
                   (prefix / "bin" / "nordend").string() +
                   "'; : > \"$2/install_manifest.txt\"; ln -s /dev/null '" +
                   (home / ".cache" / "nordend-setup" / "installed-files").string() +
                   "' ;;\n"
                   "esac\n");
    write_exec(prefix / "bin" / "nordend", "#!/bin/sh\necho 'nordend 0.19.2'\n");
    std::ofstream{own / "install-record"}
        << "version=0.19.2\ncommit=abcdef\nprefix=" << prefix.string() << "\nportal=\n";
    std::ofstream{own / "installed-files"} << (prefix / "bin" / "nordend").string() << '\n'
                                           << (own / "install-record").string() << '\n'
                                           << (own / "installed-files").string() << '\n';
    const char* const sys_path = std::getenv("PATH");  // NOLINT(concurrency-mt-unsafe)
    const Ran ran =
        run("/bin/sh", {script.string(), "--yes", "update", "--prefix", prefix.string()}, dir.path,
            {"HOME=" + home.string(), "TMPDIR=" + dir.path.string(),
             "NORDEND_SETUP_PORTAL_DIR=" + (dir.path / "portals").string(),
             "PATH=" + fake_bin.string() + ":" + (sys_path != nullptr ? sys_path : "/usr/bin:/bin"),
             "NO_COLOR=1"});
    CAPTURE(ran.out);
    CHECK(exit_code(ran) != 0);
    CHECK(contains(ran.out, "Nordend is installed, but"));
    CHECK(contains(nordend::core::read_text_file(prefix / "bin" / "nordend").text, "0.21.1"));
    CHECK(std::filesystem::exists(own / "install-record"));
    CHECK(std::filesystem::exists(own / "installed-files"));
}
