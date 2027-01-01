#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <vector>

#include <doctest/doctest.h>

#include "nordend/core/config.hpp"
#include "nordend/core/event_loop.hpp"
#include "nordend/core/file.hpp"
#include "nordend/core/spawn.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/entry.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/fs/probe_lanes.hpp"
#include "nordend/fs/scripts.hpp"
#include "nordend/platform/applications.hpp"
#include "nordend/platform/desktop_entry.hpp"
#include "nordend/platform/exec.hpp"
#include "nordend/platform/launcher.hpp"
#include "nordend/platform/opener.hpp"
#include "temp_dir.hpp"

using nordend::core::CancelToken;
using nordend::core::EventLoop;
using nordend::core::WorkerPool;
using nordend::fs::MimeDatabase;
using nordend::fs::ProbeLanes;
using nordend::platform::Applications;
using nordend::platform::DesktopEntry;
using nordend::platform::Environment;
using nordend::platform::Launcher;
using nordend::platform::Opener;
using nordend::platform::OpenFile;
using nordend::platform::OpenPlan;
using nordend::test::TempDir;
using namespace std::chrono_literals;
namespace fs = std::filesystem;
namespace platform = nordend::platform;

namespace {

using Lines = std::vector<std::vector<std::string>>;

// Runs the loop until done() holds or 5 s pass.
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

std::string read_file(const fs::path& file) {
    std::ifstream in{file};
    std::stringstream text;
    text << in.rdbuf();
    return text.str();
}

DesktopEntry entry_with(std::string exec) {
    DesktopEntry entry;
    entry.id = "app.desktop";
    entry.file = "/apps/app.desktop";
    entry.name = "App";
    entry.icon = "app-icon";
    entry.exec = std::move(exec);
    return entry;
}

// A fake system: config and data dirs, a bin dir in the PATH with executable scripts.
struct System {
    TempDir dir;
    Environment environment;
    std::shared_ptr<const MimeDatabase> mime = MimeDatabase::load();

    System() {
        for (const char* const sub :
             {"config", "etc", "home/applications", "share/applications", "bin"}) {
            fs::create_directories(dir.path / sub);
        }
        environment.config_dirs = {dir.path / "config", dir.path / "etc"};
        environment.data_dirs = {dir.path / "home", dir.path / "share"};
        environment.path = (dir.path / "bin").string();
    }

    // An executable script in bin; callers often need only the side effect.
    fs::path program(  // NOLINT(modernize-use-nodiscard)
        const std::string& name, std::string_view body = "exit 0\n") const {
        const fs::path file =
            dir.write("bin/" + name, std::string{"#!/bin/sh\n"} + std::string{body});
        fs::permissions(file, fs::perms::owner_all);
        return file;
    }

    // A desktop entry in a data dir ("home" or "share") running program.
    void app(const std::string& data, const std::string& id, const std::string& program,
             std::string_view extra = "") const {
        static_cast<void>(dir.write(data + "/applications/" + id,
                                    "[Desktop Entry]\nType=Application\nName=" + id +
                                        "\nExec=" + program + " %F\n" + std::string{extra}));
    }

    [[nodiscard]] std::string default_for(std::string_view type) const {
        const Applications apps = Applications::load(environment, *mime);
        const DesktopEntry* const app = apps.default_for(type, *mime);
        return app != nullptr ? app->id : std::string{"-"};
    }
};

}  // namespace

TEST_CASE("desktop entry: the keys, unescaped, Name in the best locale") {
    constexpr std::string_view text =
        "# comment\n"
        "[Desktop Entry]\n"
        "Type = Application\n"
        "Name=Viewer\n"
        "Name[it]=Visore\n"
        "Name[it_IT]=Visore italiano\n"
        "Name[de]=Betrachter\n"
        "Exec=view\\s--x %f\n"
        "TryExec=view\n"
        "Path=/tmp\n"
        "Terminal=true\n"
        "Icon=viewer\n"
        "[Desktop Action new]\n"
        "Name=Other\n"
        "Exec=other\n";
    const std::optional<DesktopEntry> entry = platform::parse_desktop_entry(text, "it_IT.UTF-8");
    REQUIRE(entry.has_value());
    CHECK(entry.value_or(DesktopEntry{}).type == "Application");
    CHECK(entry.value_or(DesktopEntry{}).name == "Visore italiano");
    CHECK(entry.value_or(DesktopEntry{}).exec == "view --x %f");
    CHECK(entry.value_or(DesktopEntry{}).try_exec == "view");
    CHECK(entry.value_or(DesktopEntry{}).working_directory == "/tmp");
    CHECK(entry.value_or(DesktopEntry{}).terminal);
    CHECK_FALSE(entry.value_or(DesktopEntry{}).hidden);

    CHECK(platform::parse_desktop_entry(text, "it_CH.UTF-8").value_or(DesktopEntry{}).name ==
          "Visore");
    CHECK(platform::parse_desktop_entry(text, "fr_FR").value_or(DesktopEntry{}).name == "Viewer");
    CHECK(platform::parse_desktop_entry(text, "C").value_or(DesktopEntry{}).name == "Viewer");
    CHECK(platform::parse_desktop_entry("[Desktop Entry]\nHidden=true\n", "")
              .value_or(DesktopEntry{})
              .hidden);
    CHECK_FALSE(platform::parse_desktop_entry("[Other]\nName=x\n", "").has_value());
}

TEST_CASE("desktop entry: string and list values") {
    CHECK(platform::unescape_value(R"(a\sb\tc\\d\ne)") == "a b\tc\\d\ne");
    CHECK(platform::split_list("image/png;image/jpeg;") ==
          std::vector<std::string>{"image/png", "image/jpeg"});
    CHECK(platform::split_list(R"(a\;b;;c)") == std::vector<std::string>{"a;b", "c"});
}

TEST_CASE("exec: quoting") {
    using Args = std::vector<std::string>;
    CHECK(platform::split_exec("app  --x %F").value_or(Args{}) == Args{"app", "--x", "%F"});
    CHECK(platform::split_exec(R"("/opt/my app/run" "a \"b\" \$c \\d")").value_or(Args{}) ==
          Args{"/opt/my app/run", R"(a "b" $c \d)"});
    CHECK(platform::split_exec("sh -c 'echo \"$1\"' x").value_or(Args{}) ==
          Args{"sh", "-c", "echo \"$1\"", "x"});
    CHECK(platform::split_exec(R"(a\ b)").value_or(Args{}) == Args{"a b"});
    CHECK_FALSE(platform::split_exec("app \"open").has_value());
    CHECK_FALSE(platform::split_exec("   ").has_value());
}

TEST_CASE("exec: field codes, one process for a list, one per file otherwise") {
    const std::vector<fs::path> files{"/d/a.jpg", "/d/b c.jpg"};
    CHECK(platform::expand_exec(entry_with("app %F"), files) ==
          Lines{{"app", "/d/a.jpg", "/d/b c.jpg"}});
    CHECK(platform::expand_exec(entry_with("app --open=%f"), files) ==
          Lines{{"app", "--open=/d/a.jpg"}, {"app", "--open=/d/b c.jpg"}});
    CHECK(platform::expand_exec(entry_with("app %U"), files) ==
          Lines{{"app", "file:///d/a.jpg", "file:///d/b%20c.jpg"}});
    CHECK(platform::expand_exec(entry_with("app %u"), files).size() == 2);
    CHECK(platform::expand_exec(entry_with("app %i --name %c %k 100%% %d %F"),
                                std::span{files}.first(1)) ==
          Lines{{"app", "--icon", "app-icon", "--name", "App", "/apps/app.desktop", "100%",
                 "/d/a.jpg"}});
    // No file code: the file is appended, one process each (as GLib does).
    CHECK(platform::expand_exec(entry_with("app --new"), files) ==
          Lines{{"app", "--new", "/d/a.jpg"}, {"app", "--new", "/d/b c.jpg"}});
    DesktopEntry no_icon = entry_with("app %i %f");
    no_icon.icon.clear();
    CHECK(platform::expand_exec(no_icon, std::span{files}.first(1)) == Lines{{"app", "/d/a.jpg"}});
    CHECK(platform::expand_exec(entry_with("app \"broken"), files).empty());
}

TEST_CASE("exec: an action's command: Exec rules from a line, whole-word codes from a list") {
    const std::vector<fs::path> files{"/d/a.zip", "/d/b c.zip"};
    const fs::path shown{"/d"};
    const auto action = [](std::vector<std::string> exec, bool words = false) {
        nordend::core::Config::Action made;
        made.name = "Act";
        made.exec = std::move(exec);
        made.exec_words = words;
        return made;
    };
    // As a line (split by config.toml): codes anywhere in a word, as Exec has them.
    CHECK(platform::expand_action(action({"peazip", "-ext2here", "%F"}), files, shown) ==
          Lines{{"peazip", "-ext2here", "/d/a.zip", "/d/b c.zip"}});
    CHECK(platform::expand_action(action({"unzip", "-d", "%d/out", "%f"}), files, shown) ==
          Lines{{"unzip", "-d", "/d/out", "/d/a.zip"}, {"unzip", "-d", "/d/out", "/d/b c.zip"}});
    CHECK(platform::expand_action(action({"send", "%U"}), files, shown) ==
          Lines{{"send", "file:///d/a.zip", "file:///d/b%20c.zip"}});
    CHECK(platform::expand_action(action({"tool", "100%%", "%d"}), files, shown) ==
          Lines{{"tool", "100%", "/d", "/d/a.zip"}, {"tool", "100%", "/d", "/d/b c.zip"}});
    // No file code: the files appended, one process each.
    CHECK(platform::expand_action(action({"tool"}), files, shown) ==
          Lines{{"tool", "/d/a.zip"}, {"tool", "/d/b c.zip"}});
    // As a list: a code only as a whole word; a script's text stays as written, the paths go
    // after it as arguments, so a name never becomes shell code.
    CHECK(platform::expand_action(
              action({"sh", "-c", R"(printf '%s\n' "$@" # %F %d)", "sh", "%F"}, true), files,
              shown) ==
          Lines{{"sh", "-c", R"(printf '%s\n' "$@" # %F %d)", "sh", "/d/a.zip", "/d/b c.zip"}});
    CHECK(platform::expand_action(action({"tool", "--in=%d", "%d"}, true), files, shown) ==
          Lines{{"tool", "--in=%d", "/d", "/d/a.zip"}, {"tool", "--in=%d", "/d", "/d/b c.zip"}});
    // On the folder's empty space: the folder is the one file.
    CHECK(platform::expand_action(action({"tool", "%F"}), std::vector<fs::path>{shown}, shown) ==
          Lines{{"tool", "/d"}});
    CHECK(platform::expand_action(action({}), files, shown).empty());
}

TEST_CASE("exec: the terminal: $TERMINAL, then xdg-terminal-exec, then the known ones") {
    System sys;
    const std::vector<std::string> argv{"hx", "/d/a.txt"};
    CHECK_FALSE(platform::in_terminal(argv, sys.environment).has_value());

    const fs::path foot = sys.program("foot");
    CHECK(platform::in_terminal(argv, sys.environment).value_or(std::vector<std::string>{}) ==
          std::vector<std::string>{foot.string(), "--", "hx", "/d/a.txt"});

    const fs::path exec = sys.program("xdg-terminal-exec");
    CHECK(platform::in_terminal(argv, sys.environment).value_or(std::vector<std::string>{}) ==
          std::vector<std::string>{exec.string(), "hx", "/d/a.txt"});

    const fs::path mine = sys.program("myterm");
    sys.environment.terminal = "myterm --big";
    CHECK(platform::in_terminal(argv, sys.environment).value_or(std::vector<std::string>{}) ==
          std::vector<std::string>{mine.string(), "--big", "-e", "hx", "/d/a.txt"});
    sys.environment.terminal = "foot";  // a known one keeps its own form
    CHECK(platform::in_terminal(argv, sys.environment).value_or(std::vector<std::string>{}) ==
          std::vector<std::string>{foot.string(), "--", "hx", "/d/a.txt"});
    sys.environment.terminal = "missing";  // not there: the next way
    CHECK(platform::in_terminal(argv, sys.environment).value_or(std::vector<std::string>{}) ==
          std::vector<std::string>{exec.string(), "hx", "/d/a.txt"});
}

TEST_CASE("exec: config.toml's terminal comes first, in its own form, else the usual order") {
    using Line = std::vector<std::string>;
    System sys;
    const Line argv{"hx", "/d/a.txt"};
    const fs::path foot = sys.program("foot");
    const fs::path mine = sys.program("myterm");
    const fs::path exec = sys.program("xdg-terminal-exec");
    sys.environment.terminal = "foot";

    sys.environment.configured_terminal = {"myterm", "--big"};
    CHECK(platform::in_terminal(argv, sys.environment).value_or(Line{}) ==
          Line{mine.string(), "--big", "-e", "hx", "/d/a.txt"});
    CHECK(platform::terminal_alone(sys.environment).value_or(Line{}) ==
          Line{mine.string(), "--big"});
    // By its path too.
    sys.environment.configured_terminal = {mine.string()};
    CHECK(platform::in_terminal(argv, sys.environment).value_or(Line{}) ==
          Line{mine.string(), "-e", "hx", "/d/a.txt"});
    // A known one keeps its form, its options before it.
    sys.environment.terminal.clear();
    sys.environment.configured_terminal = {"foot", "--app-id=work"};
    CHECK(platform::in_terminal(argv, sys.environment).value_or(Line{}) ==
          Line{foot.string(), "--app-id=work", "--", "hx", "/d/a.txt"});
    // xdg-terminal-exec takes the command as it is.
    sys.environment.configured_terminal = {"xdg-terminal-exec", "--dir=/d"};
    CHECK(platform::in_terminal(argv, sys.environment).value_or(Line{}) ==
          Line{exec.string(), "--dir=/d", "hx", "/d/a.txt"});
    // Not installed: $TERMINAL, then the rest, as without it.
    sys.environment.configured_terminal = {"missing"};
    sys.environment.terminal = "myterm";
    CHECK(platform::in_terminal(argv, sys.environment).value_or(Line{}) ==
          Line{mine.string(), "-e", "hx", "/d/a.txt"});
    sys.environment.terminal.clear();
    CHECK(platform::terminal_alone(sys.environment).value_or(Line{}) == Line{exec.string()});
}

TEST_CASE("exec: a terminal alone: the same one, with its options and nothing to run") {
    using Line = std::vector<std::string>;
    System sys;
    CHECK_FALSE(platform::terminal_alone(sys.environment).has_value());

    const fs::path foot = sys.program("foot");
    CHECK(platform::terminal_alone(sys.environment).value_or(Line{}) == Line{foot.string()});
    const fs::path exec = sys.program("xdg-terminal-exec");
    CHECK(platform::terminal_alone(sys.environment).value_or(Line{}) == Line{exec.string()});
    const fs::path mine = sys.program("myterm");
    sys.environment.terminal = "myterm --big";
    CHECK(platform::terminal_alone(sys.environment).value_or(Line{}) ==
          Line{mine.string(), "--big"});
    sys.environment.terminal = "missing";
    CHECK(platform::terminal_alone(sys.environment).value_or(Line{}) == Line{exec.string()});
}

TEST_CASE("applications: defaults, associations and the cache, by priority") {
    System sys;
    sys.program("viewer");
    sys.program("editor");
    sys.program("other");
    sys.app("share", "viewer.desktop", "viewer");
    sys.app("share", "editor.desktop", "editor");
    sys.app("share", "other.desktop", "other");
    static_cast<void>(sys.dir.write("share/applications/mimeinfo.cache",
                                    "[MIME Cache]\nimage/png=other.desktop;viewer.desktop;\n"
                                    "text/plain=editor.desktop;\n"));

    // The cache, in its order.
    CHECK(sys.default_for("image/png") == "other.desktop");
    // A data dir's mimeapps.list, then the user's config, then a desktop-specific one.
    static_cast<void>(sys.dir.write("share/applications/mimeapps.list",
                                    "[Default Applications]\nimage/png=editor.desktop\n"));
    CHECK(sys.default_for("image/png") == "editor.desktop");
    static_cast<void>(
        sys.dir.write("config/mimeapps.list",
                      "[Default Applications]\nimage/png=missing.desktop;viewer.desktop;\n"));
    CHECK(sys.default_for("image/png") == "viewer.desktop");  // the first installed one
    sys.environment.desktops = {"umbriel"};
    static_cast<void>(sys.dir.write("config/umbriel-mimeapps.list",
                                    "[Default Applications]\nimage/png=other.desktop\n"));
    CHECK(sys.default_for("image/png") == "other.desktop");

    // A type with no application of its own falls back to its parents: C source is plain text.
    CHECK(sys.default_for("text/x-csrc") == "editor.desktop");

    // Removed associations drop cached entries of their dir and below, not defaults.
    static_cast<void>(sys.dir.write("etc/mimeapps.list",
                                    "[Removed Associations]\ntext/plain=editor.desktop;\n"
                                    "[Added Associations]\ntext/x-csrc=viewer.desktop;\n"));
    CHECK(sys.default_for("text/plain") == "-");
    CHECK(sys.default_for("text/x-csrc") == "viewer.desktop");  // added for it
    // An alias is its canonical type.
    static_cast<void>(sys.dir.write("share/applications/mimeinfo.cache",
                                    "[MIME Cache]\nimage/x-targa=viewer.desktop;\n"));
    CHECK(sys.default_for("image/x-tga") == "viewer.desktop");
}

TEST_CASE("applications: an ID hides lower ones; hidden, broken or missing apps do not count") {
    System sys;
    sys.program("viewer");
    sys.app("share", "viewer.desktop", "viewer");
    static_cast<void>(sys.dir.write("share/applications/mimeinfo.cache",
                                    "[MIME Cache]\nimage/png=viewer.desktop;\n"));
    CHECK(sys.default_for("image/png") == "viewer.desktop");

    sys.app("home", "viewer.desktop", "viewer", "Hidden=true\n");  // the user deleted it
    CHECK(sys.default_for("image/png") == "-");
    sys.app("home", "viewer.desktop", "viewer", "TryExec=not-installed\n");
    CHECK(sys.default_for("image/png") == "-");
    sys.app("home", "viewer.desktop", "not-installed");
    CHECK(sys.default_for("image/png") == "-");
    sys.app("home", "viewer.desktop", "viewer", "Type=Link\n");
    CHECK(sys.default_for("image/png") == "-");
    // A good copy still hides the lower one's cache line: without a mimeinfo.cache of its own it
    // declares nothing (GLib does the same: measured with gio mime).
    sys.app("home", "viewer.desktop", "viewer");
    CHECK(sys.default_for("image/png") == "-");
    static_cast<void>(sys.dir.write("home/applications/mimeinfo.cache",
                                    "[MIME Cache]\nimage/png=viewer.desktop;\n"));
    CHECK(sys.default_for("image/png") == "viewer.desktop");

    // Subfolders give IDs with dashes.
    fs::create_directories(sys.dir.path / "share/applications/kde");
    sys.app("share", "kde/okular.desktop", "viewer");
    static_cast<void>(sys.dir.write("share/applications/mimeinfo.cache",
                                    "[MIME Cache]\napplication/pdf=kde-okular.desktop;\n"));
    CHECK(sys.default_for("application/pdf") == "kde-okular.desktop");
}

TEST_CASE("open plan: one process per application when it takes a list, problems listed") {
    System sys;
    sys.program("viewer");
    sys.program("hx");
    const fs::path foot = sys.program("foot");
    sys.app("share", "viewer.desktop", "viewer");
    static_cast<void>(sys.dir.write("share/applications/editor.desktop",
                                    "[Desktop Entry]\nType=Application\nName=Helix\n"
                                    "Exec=hx %f\nTerminal=true\n"));
    static_cast<void>(sys.dir.write("share/applications/mimeinfo.cache",
                                    "[MIME Cache]\nimage/png=viewer.desktop;\n"
                                    "text/plain=editor.desktop;\n"));
    const Applications apps = Applications::load(sys.environment, *sys.mime);
    const std::vector<OpenFile> files{{.path = "/d/a.png", .mime = "image/png"},
                                      {.path = "/d/b.txt", .mime = "text/plain"},
                                      {.path = "/e/c.png", .mime = "image/png"},
                                      {.path = "/d/d.zip", .mime = "application/zip"}};
    const OpenPlan plan = platform::plan_open(files, apps, *sys.mime, sys.environment);
    REQUIRE(plan.launches.size() == 2);
    CHECK(plan.launches[0].app_name == "viewer.desktop");
    CHECK(plan.launches[0].argv ==
          std::vector<std::string>{(sys.dir.path / "bin/viewer").string(), "/d/a.png", "/e/c.png"});
    CHECK(plan.launches[0].directory == "/d");
    CHECK(plan.launches[0].files == 2);
    CHECK(plan.launches[1].app_name == "Helix");
    CHECK(plan.launches[1].argv == std::vector<std::string>{foot.string(), "--", "hx", "/d/b.txt"});
    CHECK(plan.files == 3);
    CHECK(plan.first_name == "a.png");
    CHECK(plan.problems == std::vector<std::string>{"No application opens application/zip"});
}

TEST_CASE("open plan: splits long %F lists at exact budget boundary and preserves order") {
    System sys;
    const fs::path viewer = sys.program("viewer");
    sys.app("share", "viewer.desktop", "viewer");
    static_cast<void>(sys.dir.write("share/applications/mimeinfo.cache",
                                    "[MIME Cache]\nimage/png=viewer.desktop;\n"));
    const Applications apps = Applications::load(sys.environment, *sys.mime);

    const std::vector<OpenFile> files{
        {.path = "/d/a.png", .mime = "image/png"},
        {.path = "/d/b.png", .mime = "image/png"},
        {.path = "/d/c.png", .mime = "image/png"},
    };
    const std::vector<std::string> full_argv{viewer.string(), "/d/a.png", "/d/b.png", "/d/c.png"};
    const std::size_t exact =
        platform::measure_spawn(full_argv).bytes + platform::kActivationEnvBytes;

    // Fits to the exact byte: one launch with all files.
    const OpenPlan fits = platform::plan_open(files, apps, *sys.mime, sys.environment, {}, exact);
    REQUIRE(fits.launches.size() == 1);
    CHECK(fits.launches[0].argv == full_argv);
    CHECK(fits.launches[0].files == 3);
    CHECK(fits.files == 3);
    CHECK(fits.first_name == "a.png");
    CHECK(fits.problems.empty());

    // One byte tighter: splits across two launches while preserving order and fitting the budget.
    const OpenPlan split =
        platform::plan_open(files, apps, *sys.mime, sys.environment, {}, exact - 1);
    REQUIRE(split.launches.size() == 2);
    CHECK(split.files == 3);
    CHECK(split.first_name == "a.png");
    std::vector<std::string> split_seen;
    std::size_t split_total = 0;
    for (const OpenPlan::Launch& launch : split.launches) {
        CHECK(platform::measure_spawn(launch.argv).bytes + platform::kActivationEnvBytes <=
              exact - 1);
        REQUIRE(launch.argv.size() >= 2);
        CHECK(launch.argv.front() == viewer.string());
        CHECK(launch.files == launch.argv.size() - 1);
        split_total += launch.files;
        split_seen.insert(split_seen.end(), launch.argv.begin() + 1, launch.argv.end());
    }
    CHECK(split_total == 3);
    CHECK(split_seen == std::vector<std::string>{"/d/a.png", "/d/b.png", "/d/c.png"});

    // Five files under a budget that fits two at a time: three launches, exact order and sum.
    const std::vector<OpenFile> five{
        {.path = "/d/1.png", .mime = "image/png"}, {.path = "/d/2.png", .mime = "image/png"},
        {.path = "/d/3.png", .mime = "image/png"}, {.path = "/d/4.png", .mime = "image/png"},
        {.path = "/d/5.png", .mime = "image/png"},
    };
    const std::size_t two_budget =
        platform::measure_spawn({viewer.string(), "/d/1.png", "/d/2.png"}).bytes +
        platform::kActivationEnvBytes;
    const OpenPlan multi =
        platform::plan_open(five, apps, *sys.mime, sys.environment, {}, two_budget);
    REQUIRE(multi.launches.size() == 3);
    CHECK(multi.files == 5);
    std::size_t total_files = 0;
    std::vector<std::string> seen;
    for (const OpenPlan::Launch& launch : multi.launches) {
        CHECK(platform::measure_spawn(launch.argv).bytes + platform::kActivationEnvBytes <=
              two_budget);
        REQUIRE(launch.argv.size() >= 2);
        CHECK(launch.argv.front() == viewer.string());
        CHECK(launch.files == launch.argv.size() - 1);
        total_files += launch.files;
        seen.insert(seen.end(), launch.argv.begin() + 1, launch.argv.end());
    }
    CHECK(total_files == 5);
    CHECK(seen ==
          std::vector<std::string>{"/d/1.png", "/d/2.png", "/d/3.png", "/d/4.png", "/d/5.png"});
}

TEST_CASE(
    "open plan: splits %U, inline %F, terminal apps, and handles no code and oversized files") {
    System sys;
    const fs::path viewer = sys.program("viewer");
    sys.program("hx");
    const fs::path foot = sys.program("foot");
    static_cast<void>(sys.dir.write("share/applications/uri.desktop",
                                    "[Desktop Entry]\nType=Application\nName=URI\n"
                                    "Exec=viewer %U\n"));
    static_cast<void>(sys.dir.write("share/applications/inline.desktop",
                                    "[Desktop Entry]\nType=Application\nName=Inline\n"
                                    "Exec=viewer --files=%F\n"));
    static_cast<void>(sys.dir.write("share/applications/nocode.desktop",
                                    "[Desktop Entry]\nType=Application\nName=NoCode\n"
                                    "Exec=viewer --new\n"));
    static_cast<void>(sys.dir.write("share/applications/term.desktop",
                                    "[Desktop Entry]\nType=Application\nName=Term\n"
                                    "Exec=hx %F\nTerminal=true\n"));
    sys.app("share", "viewer.desktop", "viewer");
    const Applications apps = Applications::load(sys.environment, *sys.mime);

    // %U: escaped file:// URI lengths govern the budget split.
    {
        const std::vector<OpenFile> files{
            {.path = "/d/a 1.png", .mime = "image/png"},
            {.path = "/d/b 2.png", .mime = "image/png"},
            {.path = "/d/c 3.png", .mime = "image/png"},
        };
        const std::vector<std::string> full_argv{viewer.string(), "file:///d/a%201.png",
                                                 "file:///d/b%202.png", "file:///d/c%203.png"};
        const std::size_t exact =
            platform::measure_spawn(full_argv).bytes + platform::kActivationEnvBytes;
        const OpenPlan fits =
            platform::plan_open(files, apps, *sys.mime, sys.environment, "uri.desktop", exact);
        REQUIRE(fits.launches.size() == 1);
        CHECK(fits.launches[0].argv == full_argv);
        CHECK(fits.launches[0].files == 3);

        const OpenPlan split =
            platform::plan_open(files, apps, *sys.mime, sys.environment, "uri.desktop", exact - 1);
        REQUIRE(split.launches.size() == 2);
        CHECK(split.files == 3);
        std::vector<std::string> seen;
        std::size_t total = 0;
        for (const OpenPlan::Launch& launch : split.launches) {
            CHECK(platform::measure_spawn(launch.argv).bytes + platform::kActivationEnvBytes <=
                  exact - 1);
            REQUIRE(launch.argv.size() >= 2);
            CHECK(launch.argv.front() == viewer.string());
            CHECK(launch.files == launch.argv.size() - 1);
            total += launch.files;
            seen.insert(seen.end(), launch.argv.begin() + 1, launch.argv.end());
        }
        CHECK(total == 3);
        CHECK(seen == std::vector<std::string>{"file:///d/a%201.png", "file:///d/b%202.png",
                                               "file:///d/c%203.png"});
    }

    // %F inside a word (--files=%F): honors both total budget and the 128 KiB single-arg limit.
    {
        const std::vector<OpenFile> files{
            {.path = "/d/a.png", .mime = "image/png"},
            {.path = "/d/b.png", .mime = "image/png"},
            {.path = "/d/c.png", .mime = "image/png"},
        };
        const std::vector<std::string> full_argv{viewer.string(),
                                                 "--files=/d/a.png /d/b.png /d/c.png"};
        const std::size_t exact =
            platform::measure_spawn(full_argv).bytes + platform::kActivationEnvBytes;
        const OpenPlan fits =
            platform::plan_open(files, apps, *sys.mime, sys.environment, "inline.desktop", exact);
        REQUIRE(fits.launches.size() == 1);
        CHECK(fits.launches[0].argv == full_argv);
        CHECK(fits.launches[0].files == 3);

        const OpenPlan split = platform::plan_open(files, apps, *sys.mime, sys.environment,
                                                   "inline.desktop", exact - 1);
        REQUIRE(split.launches.size() == 2);
        CHECK(split.files == 3);
        std::string combined;
        std::size_t total = 0;
        for (const OpenPlan::Launch& launch : split.launches) {
            CHECK(platform::measure_spawn(launch.argv).bytes + platform::kActivationEnvBytes <=
                  exact - 1);
            REQUIRE(launch.argv.size() == 2);
            CHECK(launch.argv[0] == viewer.string());
            REQUIRE(launch.argv[1].starts_with("--files="));
            if (!combined.empty()) {
                combined.push_back(' ');
            }
            combined += launch.argv[1].substr(std::string_view{"--files="}.size());
            total += launch.files;
        }
        CHECK(total == 3);
        CHECK(combined == "/d/a.png /d/b.png /d/c.png");

        // Exact 128 KiB single-argument boundary under a much larger total budget.
        const std::size_t large_budget = platform::measure_spawn({}).bytes +
                                         platform::kActivationEnvBytes + (std::size_t{4} << 20U);
        const std::string p0 = "/" + std::string(65530, 'a');
        const std::string p1_fits = "/" + std::string(65530, 'b');
        const std::string p1_over = "/" + std::string(65531, 'b');
        REQUIRE(("--files=" + p0 + " " + p1_fits).size() == platform::kMaxSingleArgBytes - 1);
        REQUIRE(("--files=" + p0 + " " + p1_over).size() == platform::kMaxSingleArgBytes);

        const std::vector<OpenFile> fits_pair{{.path = p0, .mime = "image/png"},
                                              {.path = p1_fits, .mime = "image/png"}};
        const OpenPlan arg_fits = platform::plan_open(fits_pair, apps, *sys.mime, sys.environment,
                                                      "inline.desktop", large_budget);
        REQUIRE(arg_fits.launches.size() == 1);
        CHECK(arg_fits.launches[0].files == 2);

        const std::vector<OpenFile> over_pair{{.path = p0, .mime = "image/png"},
                                              {.path = p1_over, .mime = "image/png"}};
        const OpenPlan arg_split = platform::plan_open(over_pair, apps, *sys.mime, sys.environment,
                                                       "inline.desktop", large_budget);
        REQUIRE(arg_split.launches.size() == 2);
        CHECK(arg_split.launches[0].argv ==
              std::vector<std::string>{viewer.string(), "--files=" + p0});
        CHECK(arg_split.launches[0].files == 1);
        CHECK(arg_split.launches[1].argv ==
              std::vector<std::string>{viewer.string(), "--files=" + p1_over});
        CHECK(arg_split.launches[1].files == 1);
        CHECK(arg_split.files == 2);
    }

    // No file code: one launch per file (GLib rule), preserving order.
    {
        const std::vector<OpenFile> files{
            {.path = "/d/a.png", .mime = "image/png"},
            {.path = "/d/b.png", .mime = "image/png"},
            {.path = "/d/c.png", .mime = "image/png"},
        };
        const OpenPlan plan =
            platform::plan_open(files, apps, *sys.mime, sys.environment, "nocode.desktop");
        REQUIRE(plan.launches.size() == 3);
        CHECK(plan.launches[0].argv ==
              std::vector<std::string>{viewer.string(), "--new", "/d/a.png"});
        CHECK(plan.launches[1].argv ==
              std::vector<std::string>{viewer.string(), "--new", "/d/b.png"});
        CHECK(plan.launches[2].argv ==
              std::vector<std::string>{viewer.string(), "--new", "/d/c.png"});
        CHECK(plan.launches[0].files == 1);
        CHECK(plan.launches[1].files == 1);
        CHECK(plan.launches[2].files == 1);
        CHECK(plan.files == 3);
    }

    // Terminal=true: terminal prefix bytes are counted in the budget and repeated per launch.
    {
        const std::vector<OpenFile> files{
            {.path = "/d/a.txt", .mime = "text/plain"},
            {.path = "/d/b.txt", .mime = "text/plain"},
            {.path = "/d/c.txt", .mime = "text/plain"},
        };
        const std::vector<std::string> full_argv{foot.string(), "--",       "hx",
                                                 "/d/a.txt",    "/d/b.txt", "/d/c.txt"};
        const std::size_t exact =
            platform::measure_spawn(full_argv).bytes + platform::kActivationEnvBytes;
        const OpenPlan fits =
            platform::plan_open(files, apps, *sys.mime, sys.environment, "term.desktop", exact);
        REQUIRE(fits.launches.size() == 1);
        CHECK(fits.launches[0].argv == full_argv);
        CHECK(fits.launches[0].files == 3);

        const OpenPlan split =
            platform::plan_open(files, apps, *sys.mime, sys.environment, "term.desktop", exact - 1);
        REQUIRE(split.launches.size() == 2);
        CHECK(split.files == 3);
        std::vector<std::string> seen;
        std::size_t total = 0;
        for (const OpenPlan::Launch& launch : split.launches) {
            CHECK(platform::measure_spawn(launch.argv).bytes + platform::kActivationEnvBytes <=
                  exact - 1);
            REQUIRE(launch.argv.size() >= 4);
            CHECK(launch.argv[0] == foot.string());
            CHECK(launch.argv[1] == "--");
            CHECK(launch.argv[2] == "hx");
            CHECK(launch.files == launch.argv.size() - 3);
            total += launch.files;
            seen.insert(seen.end(), launch.argv.begin() + 3, launch.argv.end());
        }
        CHECK(total == 3);
        CHECK(seen == std::vector<std::string>{"/d/a.txt", "/d/b.txt", "/d/c.txt"});
    }

    // Single file that does not fit on its own: emitted as a single launch without looping,
    // and isolated from surrounding normal files.
    {
        const std::vector<OpenFile> one{{.path = "/d/a.png", .mime = "image/png"}};
        const OpenPlan tiny =
            platform::plan_open(one, apps, *sys.mime, sys.environment, "viewer.desktop", 1);
        REQUIRE(tiny.launches.size() == 1);
        CHECK(tiny.launches[0].argv == std::vector<std::string>{viewer.string(), "/d/a.png"});
        CHECK(tiny.launches[0].files == 1);
        CHECK(tiny.files == 1);

        const std::size_t large_budget = platform::measure_spawn({}).bytes +
                                         platform::kActivationEnvBytes + (std::size_t{4} << 20U);
        const std::string huge = "/" + std::string(platform::kMaxSingleArgBytes, 'x');
        const std::vector<OpenFile> mixed{
            {.path = "/d/a.png", .mime = "image/png"},
            {.path = huge, .mime = "image/png"},
            {.path = "/d/b.png", .mime = "image/png"},
            {.path = "/d/c.png", .mime = "image/png"},
        };
        const OpenPlan plan = platform::plan_open(mixed, apps, *sys.mime, sys.environment,
                                                  "viewer.desktop", large_budget);
        REQUIRE(plan.launches.size() == 3);
        CHECK(plan.launches[0].argv == std::vector<std::string>{viewer.string(), "/d/a.png"});
        CHECK(plan.launches[0].files == 1);
        CHECK(plan.launches[1].argv == std::vector<std::string>{viewer.string(), huge});
        CHECK(plan.launches[1].files == 1);
        CHECK(plan.launches[2].argv ==
              std::vector<std::string>{viewer.string(), "/d/b.png", "/d/c.png"});
        CHECK(plan.launches[2].files == 2);
        CHECK(plan.files == 4);
    }

    // Default budget follows the kernel RLIMIT_STACK limit minus headroom: matches the current
    // stack limit (even on musl) and keeps a list just over half of ARG_MAX in a single launch.
    {
        const std::size_t half = platform::argv_budget();
        const std::size_t open_budget = platform::open_argv_budget();
        rlimit stack{};
        REQUIRE(::getrlimit(RLIMIT_STACK, &stack) == 0);
        constexpr rlim_t most = rlim_t{6} << 20U;
        constexpr std::size_t headroom = std::size_t{16} << 10U;
        const rlim_t expected_limit =
            stack.rlim_cur == RLIM_INFINITY
                ? most
                : std::clamp<rlim_t>(stack.rlim_cur / 4,
                                     static_cast<rlim_t>(platform::kFallbackArgvBudget), most);
        CHECK(open_budget == static_cast<std::size_t>(expected_limit) - headroom);
        CHECK(open_budget > half);
        const std::size_t base =
            platform::measure_spawn({viewer.string()}).bytes + platform::kActivationEnvBytes;
        const std::size_t target = half + (std::size_t{4} << 10U);
        if (base < target && target < open_budget) {
            const std::string pad(1000, 'p');
            std::vector<OpenFile> many;
            std::size_t bytes = base;
            for (std::size_t i = 0; bytes <= target; ++i) {
                std::string path = "/d/" + pad + std::to_string(i) + ".png";
                bytes += path.size() + 1 + sizeof(char*);
                many.push_back({.path = std::move(path), .mime = "image/png"});
            }
            const OpenPlan plan =
                platform::plan_open(many, apps, *sys.mime, sys.environment, "viewer.desktop");
            REQUIRE(plan.launches.size() == 1);
            CHECK(plan.launches[0].files == many.size());
            CHECK(plan.files == many.size());
            const std::size_t used = platform::measure_spawn(plan.launches[0].argv).bytes +
                                     platform::kActivationEnvBytes;
            CHECK(used > half);
            CHECK(used <= open_budget);
        }
    }
}

TEST_CASE("launcher: exit status, errors, a clean environment and signal mask") {
    TempDir dir;
    EventLoop loop;
    Launcher launcher{loop};
    std::optional<Launcher::Exit> exit;
    const std::vector<std::string> env{"NORDEND_TEST_VAR=hello"};
    // The child sees the added variable, runs in the folder given, and blocks no signal (Nordend
    // blocks SIGINT and SIGTERM for its signalfd).
    REQUIRE_FALSE(launcher.spawn({"sh", "-c",
                                  "echo \"$NORDEND_TEST_VAR $(pwd)\" > out; "
                                  "grep SigBlk /proc/self/status >> out; exit 3"},
                                 dir.path, env, [&](Launcher::Exit e) { exit = e; }));
    CHECK(launcher.running() == 1);
    REQUIRE(run_until(loop, [&] { return exit.has_value(); }));
    CHECK(exit.value_or(Launcher::Exit{}).status == 3);
    CHECK(exit.value_or(Launcher::Exit{}).signal == 0);
    CHECK(launcher.running() == 0);
    CHECK(read_file(dir.path / "out") ==
          "hello " + dir.path.string() + "\nSigBlk:\t0000000000000000\n");

    exit.reset();
    REQUIRE_FALSE(
        launcher.spawn({"sh", "-c", "kill -TERM $$"}, {}, {}, [&](Launcher::Exit e) { exit = e; }));
    REQUIRE(run_until(loop, [&] { return exit.has_value(); }));
    CHECK(exit.value_or(Launcher::Exit{}).signal == SIGTERM);

    const std::error_code error =
        launcher.spawn({"nordend-no-such-program"}, {}, {}, [](Launcher::Exit /*e*/) {});
    CHECK(error == std::errc::no_such_file_or_directory);
    CHECK(launcher.running() == 0);
}

TEST_CASE("launcher: children inherit LIBGL_ALWAYS_SOFTWARE only when set before startup") {
    struct ScopedSoftwareEnv {
        bool had_value{false};
        std::string old_value;

        explicit ScopedSoftwareEnv(const char* value) {
            // NOLINTNEXTLINE(concurrency-mt-unsafe): single-threaded test
            if (const char* const old = std::getenv("LIBGL_ALWAYS_SOFTWARE"); old != nullptr) {
                had_value = true;
                old_value = old;
            }
            if (value != nullptr) {
                // NOLINTNEXTLINE(concurrency-mt-unsafe): single-threaded test
                ::setenv("LIBGL_ALWAYS_SOFTWARE", value, 1);
            } else {
                // NOLINTNEXTLINE(concurrency-mt-unsafe): single-threaded test
                ::unsetenv("LIBGL_ALWAYS_SOFTWARE");
            }
        }

        ~ScopedSoftwareEnv() {
            nordend::core::clear_process_only_env();
            if (had_value) {
                // NOLINTNEXTLINE(concurrency-mt-unsafe): single-threaded test
                ::setenv("LIBGL_ALWAYS_SOFTWARE", old_value.c_str(), 1);
            } else {
                // NOLINTNEXTLINE(concurrency-mt-unsafe): single-threaded test
                ::unsetenv("LIBGL_ALWAYS_SOFTWARE");
            }
        }

        ScopedSoftwareEnv(const ScopedSoftwareEnv&) = delete;
        ScopedSoftwareEnv& operator=(const ScopedSoftwareEnv&) = delete;
        ScopedSoftwareEnv(ScopedSoftwareEnv&&) = delete;
        ScopedSoftwareEnv& operator=(ScopedSoftwareEnv&&) = delete;
    };

    static constexpr const char* kProbe =
        R"(if [ "${LIBGL_ALWAYS_SOFTWARE+x}" = x ]; then printf 'set:%s\n' "$LIBGL_ALWAYS_SOFTWARE" > out; else printf 'unset\n' > out; fi)";

    SUBCASE("removed when set by Nordend") {
        const ScopedSoftwareEnv guard{nullptr};
        CHECK(nordend::core::set_process_only_env("LIBGL_ALWAYS_SOFTWARE", "1"));
        TempDir dir;
        EventLoop loop;
        Launcher launcher{loop};
        bool done = false;
        REQUIRE_FALSE(launcher.spawn({"sh", "-c", kProbe}, dir.path, {},
                                     [&](Launcher::Exit /*e*/) { done = true; }));
        REQUIRE(run_until(loop, [&] { return done; }));
        CHECK(read_file(dir.path / "out") == "unset\n");
    }

    SUBCASE("kept when set by the user before startup") {
        const ScopedSoftwareEnv guard{"1"};
        CHECK_FALSE(nordend::core::set_process_only_env("LIBGL_ALWAYS_SOFTWARE", "1"));
        TempDir dir;
        EventLoop loop;
        Launcher launcher{loop};
        bool done = false;
        REQUIRE_FALSE(launcher.spawn({"sh", "-c", kProbe}, dir.path, {},
                                     [&](Launcher::Exit /*e*/) { done = true; }));
        REQUIRE(run_until(loop, [&] { return done; }));
        CHECK(read_file(dir.path / "out") == "set:1\n");
    }
}

TEST_CASE("opener: the files reach their application, and what happened is reported") {
    System sys;
    const fs::path log = sys.dir.path / "args";
    sys.program("viewer", R"(for a in "$@"; do echo "$a"; done > )" + log.string() + "\n");
    sys.program("broken", "exit 1\n");
    sys.app("share", "viewer.desktop", "viewer");
    sys.app("share", "broken.desktop", "broken");
    static_cast<void>(sys.dir.write("share/applications/mimeinfo.cache",
                                    "[MIME Cache]\nimage/jpeg=viewer.desktop;\n"
                                    "text/plain=broken.desktop;\n"));
    fs::create_directories(sys.dir.path / "photos");
    // Types left to detection, as the views leave them until needed.
    static_cast<void>(sys.dir.write("photos/a.jpg", "x"));
    static_cast<void>(sys.dir.write("photos/b.jpg", "x"));

    EventLoop loop;
    WorkerPool pool{loop, 2};
    std::vector<std::pair<std::string, bool>> reports;
    Opener opener{
        loop, pool, sys.mime, sys.environment,
        [&](const std::string& message, bool error) { reports.emplace_back(message, error); }};
    using Kind = nordend::fs::EntryKind;
    opener.open(sys.dir.path / "photos", {{.name = "a.jpg", .kind = Kind::file, .size = 1},
                                          {.name = "b.jpg", .kind = Kind::file, .size = 1},
                                          {.name = "sub", .kind = Kind::directory}});
    REQUIRE(
        run_until(loop, [&] { return !opener.planning() && opener.launcher().running() == 0; }));
    REQUIRE(reports.size() == 1);
    CHECK(reports[0] ==
          std::pair<std::string, bool>{"Opening 2 files with viewer.desktop…", false});
    const std::string photos = (sys.dir.path / "photos").string();
    CHECK(read_file(log) == photos + "/a.jpg\n" + photos + "/b.jpg\n");

    // An application that quits at once with an error is reported.
    reports.clear();
    opener.open(sys.dir.path / "photos",
                {{.name = "c.txt", .kind = Kind::file, .mime = sys.mime->find("text/plain")}});
    REQUIRE(run_until(loop, [&] { return reports.size() == 2; }));
    CHECK(reports[1] ==
          std::pair<std::string, bool>{"broken.desktop quit at once with status 1", true});

    // An empty file opens as its name says (GLib calls it application/x-zerosize): a new notes.txt
    // goes to the text application, and so do its "Open With" choices.
    reports.clear();
    static_cast<void>(sys.dir.write("photos/empty.txt", ""));
    static_cast<void>(sys.dir.write("photos/empty", ""));
    opener.open(sys.dir.path / "photos", {{.name = "empty.txt", .kind = Kind::file, .size = 0}});
    REQUIRE(run_until(loop, [&] { return reports.size() == 2; }));
    CHECK(reports[0] ==
          std::pair<std::string, bool>{"Opening empty.txt with broken.desktop…", false});
    platform::AppChoices choices;
    bool answered = false;
    opener.choices(sys.dir.path / "photos", {.name = "empty.txt", .kind = Kind::file, .size = 0},
                   [&](platform::AppChoices found) {
                       choices = std::move(found);
                       answered = true;
                   });
    REQUIRE(run_until(loop, [&] { return answered; }));
    CHECK(choices.mime == "text/plain");
    REQUIRE(choices.apps.size() == 1);
    CHECK(choices.apps[0].id == "broken.desktop");
    // Without a type in its name, an empty file is still empty.
    reports.clear();
    opener.open(sys.dir.path / "photos", {{.name = "empty", .kind = Kind::file, .size = 0}});
    REQUIRE(run_until(loop, [&] { return !reports.empty(); }));
    CHECK(reports[0] ==
          std::pair<std::string, bool>{"No application opens application/x-zerosize", true});

    // No application at all.
    reports.clear();
    opener.open(sys.dir.path / "photos",
                {{.name = "d.zip", .kind = Kind::file, .mime = sys.mime->find("application/zip")}});
    REQUIRE(run_until(loop, [&] { return !reports.empty(); }));
    CHECK(reports[0] == std::pair<std::string, bool>{"No application opens application/zip", true});
}

TEST_CASE("opener: a terminal in a folder, and a folder with a chosen application") {
    System sys;
    const fs::path log = sys.dir.path / "where";
    sys.program("editor", R"(for a in "$@"; do echo "$a"; done > )" + log.string() + "\n");
    sys.app("share", "editor.desktop", "editor");
    fs::create_directories(sys.dir.path / "photos" / "sub");

    EventLoop loop;
    WorkerPool pool{loop, 2};
    std::vector<std::pair<std::string, bool>> reports;
    Opener opener{
        loop, pool, sys.mime, sys.environment,
        [&](const std::string& message, bool error) { reports.emplace_back(message, error); }};
    opener.open_terminal(sys.dir.path / "photos");
    REQUIRE(run_until(loop, [&] { return !reports.empty(); }));
    CHECK(reports[0] == std::pair<std::string, bool>{
                            "No terminal found: set terminal.program in config.toml", true});

    // The terminal starts in the folder: the fake one writes where it is.
    sys.program("foot", "pwd > " + log.string() + "\n");
    reports.clear();
    opener.open_terminal(sys.dir.path / "photos" / "sub");
    REQUIRE(run_until(loop, [&] {
        return reports.size() == 1 && opener.launcher().running() == 0 && !opener.planning();
    }));
    CHECK(reports[0] == std::pair<std::string, bool>{"Opening sub with foot…", false});
    CHECK(read_file(log) == (sys.dir.path / "photos" / "sub").string() + "\n");

    // config.toml names another terminal: used from the next open on.
    const fs::path mine_log = sys.dir.path / "mine";
    sys.program("myterm", R"(echo "$@" > )" + mine_log.string() + "\n");
    opener.set_terminal({"myterm", "--big"});
    reports.clear();
    opener.open_terminal(sys.dir.path / "photos");
    REQUIRE(run_until(loop, [&] {
        return reports.size() == 1 && opener.launcher().running() == 0 && !opener.planning();
    }));
    CHECK(reports[0] == std::pair<std::string, bool>{"Opening photos with myterm…", false});
    CHECK(read_file(mine_log) == "--big\n");
    opener.set_terminal({});

    // Open With on a folder: the application gets it (without one, folders are left out).
    reports.clear();
    using Kind = nordend::fs::EntryKind;
    opener.open(sys.dir.path / "photos", {{.name = "sub", .kind = Kind::directory}},
                "editor.desktop");
    REQUIRE(run_until(loop, [&] {
        return reports.size() == 1 && opener.launcher().running() == 0 && !opener.planning();
    }));
    CHECK(reports[0] == std::pair<std::string, bool>{"Opening sub with editor.desktop…", false});
    CHECK(read_file(log) == (sys.dir.path / "photos" / "sub").string() + "\n");
}

TEST_CASE("applications: every one for a type, in GLib's order, the default first to choose") {
    System sys;
    for (const char* const name : {"viewer", "editor", "other", "gone"}) {
        sys.program(name);
        sys.app("share", std::string{name} + ".desktop", name);
    }
    static_cast<void>(
        sys.dir.write("share/applications/mimeinfo.cache",
                      "[MIME Cache]\nimage/png=other.desktop;viewer.desktop;missing.desktop;\n"
                      "text/plain=editor.desktop;viewer.desktop;\n"
                      "text/x-csrc=gone.desktop;\n"));
    static_cast<void>(sys.dir.write("config/mimeapps.list",
                                    "[Default Applications]\nimage/png=viewer.desktop\n"
                                    "[Added Associations]\nimage/png=editor.desktop;\n"
                                    "[Removed Associations]\ntext/x-csrc=gone.desktop;\n"));
    const Applications apps = Applications::load(sys.environment, *sys.mime);
    const auto ids = [&](std::string_view type, bool parents) {
        std::vector<std::string> out;
        for (const DesktopEntry* const app : apps.all_for(type, *sys.mime, parents)) {
            out.push_back(app->id);
        }
        return out;
    };
    using Ids = std::vector<std::string>;
    // Added associations first, then the cache; not installed ones left out; no defaults.
    CHECK(ids("image/png", true) == Ids{"editor.desktop", "other.desktop", "viewer.desktop"});
    // C source: its own (removed: none), then plain text's.
    CHECK(ids("text/x-csrc", false).empty());
    CHECK(ids("text/x-csrc", true) == Ids{"editor.desktop", "viewer.desktop"});

    // The choices: the default first, each application once.
    const std::vector<platform::AppChoice> choices =
        platform::choices_for("image/png", apps, *sys.mime);
    REQUIRE(choices.size() == 3);
    CHECK(choices[0].id == "viewer.desktop");
    CHECK(choices[0].is_default);
    CHECK(choices[1].id == "editor.desktop");
    CHECK_FALSE(choices[1].is_default);
    CHECK(choices[2].id == "other.desktop");

    // Open With: every file goes to the chosen application, whatever its type.
    const std::vector<OpenFile> files{{.path = "/d/a.png", .mime = "image/png"},
                                      {.path = "/d/b.zip", .mime = "application/zip"}};
    const OpenPlan plan =
        platform::plan_open(files, apps, *sys.mime, sys.environment, "other.desktop");
    REQUIRE(plan.launches.size() == 1);
    CHECK(plan.launches[0].app_id == "other.desktop");
    CHECK(plan.files == 2);
    CHECK(platform::plan_open(files, apps, *sys.mime, sys.environment, "nope.desktop").problems ==
          std::vector<std::string>{"nope.desktop is not installed"});
}

TEST_CASE("opener: a script runs as Nautilus runs one (issue #26)") {
    System sys;
    const fs::path log = sys.dir.path / "seen";
    const fs::path script = sys.program(
        "resize",
        R"({ pwd; for a in "$@"; do echo "arg $a"; done; printf 'paths %s' )"
        R"("$NAUTILUS_SCRIPT_SELECTED_FILE_PATHS"; printf 'uris %s' )"
        R"("$NAUTILUS_SCRIPT_SELECTED_URIS"; echo "here $NAUTILUS_SCRIPT_CURRENT_URI"; } > )" +
            log.string() + "\n");
    const fs::path photos = sys.dir.path / "my photos";
    fs::create_directories(photos);

    EventLoop loop;
    WorkerPool pool{loop, 2};
    std::vector<std::pair<std::string, bool>> reports;
    Opener opener{
        loop, pool, sys.mime, sys.environment,
        [&](const std::string& message, bool error) { reports.emplace_back(message, error); }};
    const nordend::fs::Script resize{.label = "Photos › resize", .path = script};
    opener.run_script(resize, {photos / "a.jpg", photos / "b c.jpg"}, photos);
    REQUIRE(run_until(loop, [&] {
        return !opener.planning() && opener.launcher().running() == 0 && fs::exists(log);
    }));
    REQUIRE(reports.size() == 1);
    CHECK(reports[0] == std::pair<std::string, bool>{"resize: 2 items…", false});
    const std::string uri = nordend::core::file_uri(photos);
    CHECK(read_file(log) == photos.string() + "\narg a.jpg\narg b c.jpg\npaths " + photos.string() +
                                "/a.jpg\n" + photos.string() + "/b c.jpg\nuris " + uri +
                                "/a.jpg\n" + uri + "/b%20c.jpg\nhere " + uri + "\n");

    // The folder's empty space: no arguments, nothing selected.
    fs::remove(log);
    reports.clear();
    opener.run_script(resize, {}, photos);
    REQUIRE(run_until(loop, [&] {
        return !opener.planning() && opener.launcher().running() == 0 && fs::exists(log);
    }));
    CHECK(reports[0] == std::pair<std::string, bool>{"resize…", false});
    CHECK(read_file(log) == photos.string() + "\npaths uris here " + uri + "\n");
}

TEST_CASE("opener: an action runs in the folder shown, in a terminal when asked, and reports") {
    System sys;
    const fs::path log = sys.dir.path / "args";
    sys.program("tool", R"({ pwd; for a in "$@"; do echo "$a"; done; } > )" + log.string() + "\n");
    sys.program("broken", "exit 2\n");
    fs::create_directories(sys.dir.path / "photos");
    const fs::path photos = sys.dir.path / "photos";

    EventLoop loop;
    WorkerPool pool{loop, 2};
    std::vector<std::pair<std::string, bool>> reports;
    Opener opener{
        loop, pool, sys.mime, sys.environment,
        [&](const std::string& message, bool error) { reports.emplace_back(message, error); }};
    nordend::core::Config::Action action;
    action.name = "Extract Here";
    action.exec = {"tool", "-x", "%F"};
    opener.run_action(action, {photos / "a.zip", photos / "b c.zip"}, photos);
    REQUIRE(run_until(loop, [&] {
        return !opener.planning() && opener.launcher().running() == 0 && fs::exists(log);
    }));
    REQUIRE(reports.size() == 1);
    CHECK(reports[0] == std::pair<std::string, bool>{"Extract Here: 2 items…", false});
    CHECK(read_file(log) == photos.string() + "\n-x\n" + photos.string() + "/a.zip\n" +
                                photos.string() + "/b c.zip\n");

    // A program that is not there, or that fails at once, is said.
    reports.clear();
    action.exec = {"nordend-no-such-tool", "%F"};
    opener.run_action(action, {photos / "a.zip"}, photos);
    REQUIRE(run_until(loop, [&] { return !reports.empty() && !opener.planning(); }));
    REQUIRE(reports.size() == 1);
    CHECK(reports[0] ==
          std::pair<std::string, bool>{"Extract Here: nordend-no-such-tool was not found", true});
    reports.clear();
    action.exec = {"broken", "%F"};
    opener.run_action(action, {photos / "a.zip"}, photos);
    REQUIRE(run_until(loop, [&] { return reports.size() == 2; }));
    CHECK(reports[0] == std::pair<std::string, bool>{"Extract Here: a.zip…", false});
    CHECK(reports[1] ==
          std::pair<std::string, bool>{"Extract Here quit at once with status 2", true});

    // In a terminal: none in this PATH, said; then foot runs the command.
    reports.clear();
    action.exec = {"tool", "%F"};
    action.terminal = true;
    opener.run_action(action, {photos / "a.zip"}, photos);
    REQUIRE(run_until(loop, [&] { return !reports.empty() && !opener.planning(); }));
    REQUIRE(reports.size() == 1);
    CHECK(reports[0].second);
    CHECK(reports[0].first.starts_with("No terminal to run Extract Here in"));
    fs::remove(log);
    sys.program("foot", R"({ pwd; for a in "$@"; do echo "$a"; done; } > )" + log.string() + "\n");
    reports.clear();
    opener.run_action(action, {photos / "a.zip"}, photos);
    REQUIRE(run_until(loop, [&] {
        return !opener.planning() && opener.launcher().running() == 0 && fs::exists(log);
    }));
    CHECK(read_file(log) == photos.string() + "\n--\n" + (sys.dir.path / "bin" / "tool").string() +
                                "\n" + photos.string() + "/a.zip\n");
}

TEST_CASE("launcher: async spawn on ProbeLanes isolates a stalled mount and handles errors") {
    TempDir dir;
    const fs::path dead = dir.path / "dead";
    const fs::path local = dir.path / "local";
    fs::create_directories(dead);
    fs::create_directories(local);
    const fs::path mountinfo = dir.write("mountinfo",
                                         "22 1 0:21 / / rw,relatime - ext4 /dev/a rw\n"
                                         "40 22 0:40 / " +
                                             dead.string() + " rw,relatime - nfs4 host:/x rw\n");
    const fs::path dead_tool = dir.write(
        "dead/tool", "#!/bin/sh\necho ran > " + (local / "from_dead_tool").string() + "\n");
    fs::permissions(dead_tool, fs::perms::owner_all);

    EventLoop loop;
    ProbeLanes lanes{loop, mountinfo};
    Launcher launcher{loop};

    // Normal run: environment, working directory, empty signal mask, exit code.
    std::optional<std::error_code> started;
    std::optional<Launcher::Exit> exit;
    const std::vector<std::string> env{"NORDEND_TEST_VAR=async"};
    launcher.spawn(
        lanes,
        {"sh", "-c",
         "echo \"$NORDEND_TEST_VAR $(pwd)\" > out; "
         "grep SigBlk /proc/self/status >> out; exit 3"},
        local, env, [&](std::error_code e) { started = e; }, [&](Launcher::Exit e) { exit = e; });
    CHECK(launcher.starting() == 1);
    REQUIRE(run_until(loop, [&] { return exit.has_value(); }));
    CHECK(started == std::error_code{});
    CHECK(exit.value_or(Launcher::Exit{}).status == 3);
    CHECK(launcher.starting() == 0);
    CHECK(launcher.running() == 0);
    CHECK(read_file(local / "out") == "async " + local.string() + "\nSigBlk:\t0000000000000000\n");

    // Errors: missing program and empty argv.
    started.reset();
    bool exited = false;
    launcher.spawn(
        lanes, {"nordend-no-such-program"}, local, {}, [&](std::error_code e) { started = e; },
        [&](Launcher::Exit /*e*/) { exited = true; });
    REQUIRE(run_until(loop, [&] { return started.has_value(); }));
    CHECK(started == std::make_error_code(std::errc::no_such_file_or_directory));
    CHECK_FALSE(exited);
    CHECK(launcher.starting() == 0);
    CHECK(launcher.running() == 0);

    started.reset();
    launcher.spawn(
        lanes, {}, local, {}, [&](std::error_code e) { started = e; },
        [&](Launcher::Exit /*e*/) { exited = true; });
    CHECK(started == std::make_error_code(std::errc::invalid_argument));
    CHECK_FALSE(exited);

    // Stall the dead mount's lane: spawns in dead or of a program on dead wait there, while a
    // local spawn runs right away.
    std::promise<void> gate;
    const std::shared_future<void> ready = gate.get_future().share();
    lanes.submit(
        dead,
        [ready](const CancelToken& /*token*/) {
            ready.wait();
            return 0;
        },
        [](int /*value*/) {});

    bool dead_dir_done = false;
    bool dead_prog_done = false;
    bool local_done = false;
    launcher.spawn(
        lanes, {"sh", "-c", "pwd > out"}, dead, {}, [](std::error_code /*e*/) {},
        [&](Launcher::Exit /*e*/) { dead_dir_done = true; });
    launcher.spawn(
        lanes, {dead_tool.string()}, local, {}, [](std::error_code /*e*/) {},
        [&](Launcher::Exit /*e*/) { dead_prog_done = true; });
    launcher.spawn(
        lanes, {"sh", "-c", "pwd > local_out"}, local, {}, [](std::error_code /*e*/) {},
        [&](Launcher::Exit /*e*/) { local_done = true; });
    REQUIRE(run_until(loop, [&] { return local_done; }));
    CHECK_FALSE(dead_dir_done);
    CHECK_FALSE(dead_prog_done);
    CHECK(read_file(local / "local_out") == local.string() + "\n");

    gate.set_value();
    REQUIRE(run_until(loop, [&] { return dead_dir_done && dead_prog_done; }));
    CHECK(read_file(dead / "out") == dead.string() + "\n");
    CHECK(read_file(local / "from_dead_tool") == "ran\n");
    CHECK(launcher.starting() == 0);
    CHECK(launcher.running() == 0);
}

TEST_CASE("launcher: destroying a launcher cancels queued spawns and closes late pidfds") {
    TempDir dir;
    const fs::path dead = dir.path / "dead";
    fs::create_directories(dead);
    const fs::path mountinfo = dir.write("mountinfo",
                                         "22 1 0:21 / / rw,relatime - ext4 /dev/a rw\n"
                                         "40 22 0:40 / " +
                                             dead.string() + " rw,relatime - nfs4 host:/x rw\n");

    EventLoop loop;
    ProbeLanes lanes{loop, mountinfo};
    std::promise<void> gate;
    const std::shared_future<void> ready = gate.get_future().share();
    bool gate_done = false;
    lanes.submit(
        dead,
        [ready](const CancelToken& /*token*/) {
            ready.wait();
            return 0;
        },
        [&](int /*value*/) { gate_done = true; });

    bool called = false;
    const fs::path marker = dir.path / "should_not_exist";
    auto launcher = std::make_unique<Launcher>(loop);
    launcher->spawn(
        lanes, {"sh", "-c", "echo x > " + marker.string()}, dead, {},
        [&](std::error_code /*e*/) { called = true; },
        [&](Launcher::Exit /*e*/) { called = true; });
    const auto before = std::chrono::steady_clock::now();
    launcher.reset();
    CHECK(std::chrono::steady_clock::now() - before < 1s);
    gate.set_value();
    REQUIRE(run_until(loop, [&] { return gate_done; }));
    CHECK_FALSE(called);
    CHECK_FALSE(fs::exists(marker));

    // A spawn that finished on its lane after ~Launcher() must not leak its pidfd.
    const auto open_fds = [] {
        std::size_t count = 0;
        for (const auto& entry : fs::directory_iterator("/proc/self/fd")) {
            static_cast<void>(entry);
            ++count;
        }
        return count;
    };
    const std::size_t baseline = open_fds();
    bool drained = false;
    {
        Launcher transient{loop};
        transient.spawn(
            lanes, {"sh", "-c", "exit 0"}, dir.path, {},
            [&](std::error_code /*e*/) { called = true; },
            [&](Launcher::Exit /*e*/) { called = true; });
        // A second job on the same FIFO lane runs only after run_spawn has opened the pidfd and
        // posted its result to loop (which has not run yet).
        std::promise<void> spawned;
        lanes.submit(
            dir.path,
            [&spawned](const CancelToken& /*token*/) {
                spawned.set_value();
                return 0;
            },
            [&](int /*value*/) { drained = true; });
        spawned.get_future().wait();
    }
    REQUIRE(run_until(loop, [&] { return drained; }));
    CHECK_FALSE(called);
    CHECK(open_fds() == baseline);
}

TEST_CASE("opener: run_action with a path on a stalled mount does not stall other actions") {
    System sys;
    const fs::path dead = sys.dir.path / "dead";
    const fs::path photos = sys.dir.path / "photos";
    fs::create_directories(dead);
    fs::create_directories(photos);
    const fs::path mountinfo =
        sys.dir.write("mountinfo",
                      "22 1 0:21 / / rw,relatime - ext4 /dev/a rw\n"
                      "40 22 0:40 / " +
                          dead.string() + " rw,relatime - nfs4 host:/x rw\n");
    const fs::path dead_log = sys.dir.path / "dead_log";
    const fs::path local_log = sys.dir.path / "local_log";
    const fs::path dead_tool =
        sys.dir.write("dead/tool", "#!/bin/sh\necho dead > " + dead_log.string() + "\n");
    fs::permissions(dead_tool, fs::perms::owner_all);
    sys.program("tool", "echo local > " + local_log.string() + "\n");

    EventLoop loop;
    WorkerPool pool{loop, 2};
    ProbeLanes lanes{loop, mountinfo};
    std::vector<std::pair<std::string, bool>> reports;
    Opener opener{
        loop,
        pool,
        sys.mime,
        sys.environment,
        [&](const std::string& message, bool error) { reports.emplace_back(message, error); },
        nullptr,
        &lanes};

    std::promise<void> gate;
    const std::shared_future<void> ready = gate.get_future().share();
    lanes.submit(
        dead,
        [ready](const CancelToken& /*token*/) {
            ready.wait();
            return 0;
        },
        [](int /*value*/) {});

    nordend::core::Config::Action dead_action;
    dead_action.name = "Dead Tool";
    dead_action.exec = {dead_tool.string(), "%F"};
    opener.run_action(dead_action, {photos / "a.jpg"}, photos);

    nordend::core::Config::Action local_action;
    local_action.name = "Local Tool";
    local_action.exec = {"tool", "%F"};
    opener.run_action(local_action, {photos / "a.jpg"}, photos);

    REQUIRE(run_until(loop, [&] { return fs::exists(local_log) && reports.size() == 1; }));
    CHECK(reports[0] == std::pair<std::string, bool>{"Local Tool: a.jpg…", false});
    CHECK_FALSE(fs::exists(dead_log));

    gate.set_value();
    REQUIRE(run_until(loop, [&] {
        return fs::exists(dead_log) && !opener.planning() && opener.launcher().running() == 0;
    }));
    CHECK(read_file(dead_log) == "dead\n");
    CHECK(read_file(local_log) == "local\n");
}

TEST_CASE("launcher: symlinked program and symlinked directory route to the remote mount lane") {
    TempDir dir;
    const fs::path local = dir.path / "local";
    const fs::path home = dir.path / "home";
    const fs::path dead = dir.path / "dead";
    fs::create_directories(local);
    fs::create_directories(home / "bin");
    fs::create_directories(dead);
    const fs::path link_from_root = local / "nas";
    const fs::path link_from_home = home / "nas";
    fs::create_directory_symlink(dead, link_from_root);
    fs::create_directory_symlink(dead, link_from_home);
    const fs::path mountinfo = dir.write("mountinfo",
                                         "22 1 0:21 / / rw,relatime - ext4 /dev/a rw\n"
                                         "30 22 0:30 / " +
                                             home.string() +
                                             " rw,relatime - btrfs /dev/b rw\n"
                                             "40 22 0:40 / " +
                                             dead.string() + " rw,relatime - nfs4 host:/x rw\n");
    const fs::path dead_tool = dir.write(
        "dead/tool", "#!/bin/sh\necho link-prog > " + (local / "from_link_prog").string() + "\n");
    const fs::path home_tool = dir.write(
        "home/bin/tool", "#!/bin/sh\npwd > " + (local / "from_home_link_dir").string() + "\n");
    fs::permissions(dead_tool, fs::perms::owner_all);
    fs::permissions(home_tool, fs::perms::owner_all);

    EventLoop loop;
    ProbeLanes lanes{loop, mountinfo};
    Launcher launcher{loop};

    std::promise<void> gate;
    const std::shared_future<void> ready = gate.get_future().share();
    lanes.submit(
        dead,
        [ready](const CancelToken& /*token*/) {
            ready.wait();
            return 0;
        },
        [](int /*value*/) {});

    bool link_prog_done = false;
    bool link_dir_done = false;
    bool home_link_dir_done = false;
    bool local_done = false;
    bool home_done = false;
    // Program reached through a symlink on "/" to nfs4: must route to dead's lane, not stall "/".
    launcher.spawn(
        lanes, {(link_from_root / "tool").string()}, local, {}, [](std::error_code /*e*/) {},
        [&](Launcher::Exit /*e*/) { link_prog_done = true; });
    // Directory reached through a symlink on "/" to nfs4: must route to dead's lane.
    launcher.spawn(
        lanes, {"/bin/sh", "-c", "pwd > " + (local / "from_link_dir").string()}, link_from_root, {},
        [](std::error_code /*e*/) {}, [&](Launcher::Exit /*e*/) { link_dir_done = true; });
    // Directory reached through a symlink on btrfs /home to nfs4 with a /home program: must route
    // to dead's lane, not stall /home.
    launcher.spawn(
        lanes, {home_tool.string()}, link_from_home, {}, [](std::error_code /*e*/) {},
        [&](Launcher::Exit /*e*/) { home_link_dir_done = true; });
    launcher.spawn(
        lanes, {"sh", "-c", "echo ok > local_ok"}, local, {}, [](std::error_code /*e*/) {},
        [&](Launcher::Exit /*e*/) { local_done = true; });
    launcher.spawn(
        lanes, {"sh", "-c", "echo ok > home_ok"}, home, {}, [](std::error_code /*e*/) {},
        [&](Launcher::Exit /*e*/) { home_done = true; });

    REQUIRE(run_until(loop, [&] { return local_done && home_done; }));
    CHECK_FALSE(link_prog_done);
    CHECK_FALSE(link_dir_done);
    CHECK_FALSE(home_link_dir_done);
    CHECK(read_file(local / "local_ok") == "ok\n");
    CHECK(read_file(home / "home_ok") == "ok\n");

    gate.set_value();
    REQUIRE(run_until(loop, [&] { return link_prog_done && link_dir_done && home_link_dir_done; }));
    CHECK(read_file(local / "from_link_prog") == "link-prog\n");
    CHECK(fs::exists(local / "from_link_dir"));
    CHECK(fs::exists(local / "from_home_link_dir"));
}

TEST_CASE(
    "launcher: local program in remote directory stays on directory lane; remote program in local "
    "directory moves to program lane") {
    TempDir dir;
    const fs::path home = dir.path / "home";
    const fs::path healthy = dir.path / "data2";
    const fs::path usb = dir.path / "usb";
    const fs::path dead = dir.path / "nas";
    fs::create_directories(home / "bin");
    fs::create_directories(healthy);
    fs::create_directories(usb / "bin");
    fs::create_directories(dead);
    const fs::path link_to_dead = healthy / "nas_link";
    fs::create_directory_symlink(dead, link_to_dead);
    const fs::path mountinfo = dir.write("mountinfo",
                                         "22 1 0:21 / / rw,relatime - ext4 /dev/a rw\n"
                                         "25 22 0:25 / " +
                                             home.string() +
                                             " rw,relatime - btrfs /dev/h rw\n"
                                             "30 22 0:30 / " +
                                             healthy.string() +
                                             " rw,relatime - ext4 /dev/b rw\n"
                                             "35 22 0:35 / " +
                                             usb.string() +
                                             " rw,relatime - fuseblk /dev/u rw\n"
                                             "40 22 0:40 / " +
                                             dead.string() + " rw,relatime - nfs4 host:/x rw\n");
    const fs::path home_tool = dir.write(
        "home/bin/tool", "#!/bin/sh\npwd > " + (home / "from_home_tool_in_nas").string() + "\n");
    const fs::path usb_tool = dir.write(
        "usb/bin/tool", "#!/bin/sh\npwd > " + (usb / "from_usb_tool_in_nas").string() + "\n");
    const fs::path dead_tool = dir.write(
        "nas/tool", "#!/bin/sh\necho ran > " + (healthy / "from_dead_on_data2").string() + "\n");
    fs::permissions(home_tool, fs::perms::owner_all);
    fs::permissions(usb_tool, fs::perms::owner_all);
    fs::permissions(dead_tool, fs::perms::owner_all);

    EventLoop loop;
    ProbeLanes lanes{loop, mountinfo};
    Launcher launcher{loop};

    std::promise<void> gate;
    const std::shared_future<void> ready = gate.get_future().share();
    lanes.submit(
        dead,
        [ready](const CancelToken& /*token*/) {
            ready.wait();
            return 0;
        },
        [](int /*value*/) {});

    bool home_prog_in_nas_done = false;
    bool usb_prog_in_nas_done = false;
    bool remote_prog_in_data2_done = false;
    bool remote_link_in_data2_done = false;
    bool home_done = false;
    bool usb_done = false;
    bool healthy_done = false;
    // Local btrfs /home program + dead nfs4 directory: must stay on nfs4, never stall /home.
    launcher.spawn(
        lanes, {home_tool.string()}, dead, {}, [](std::error_code /*e*/) {},
        [&](Launcher::Exit /*e*/) { home_prog_in_nas_done = true; });
    // Local fuseblk program + dead nfs4 directory: fuseblk is local, so stay on nfs4.
    launcher.spawn(
        lanes, {usb_tool.string()}, dead, {}, [](std::error_code /*e*/) {},
        [&](Launcher::Exit /*e*/) { usb_prog_in_nas_done = true; });
    // Remote nfs4 program + local data2 directory: move to nfs4 so data2 stays unblocked.
    launcher.spawn(
        lanes, {dead_tool.string()}, healthy, {}, [](std::error_code /*e*/) {},
        [&](Launcher::Exit /*e*/) { remote_prog_in_data2_done = true; });
    // Remote nfs4 program via local symlink + local data2 directory: move to nfs4.
    launcher.spawn(
        lanes, {(link_to_dead / "tool").string()}, healthy, {}, [](std::error_code /*e*/) {},
        [&](Launcher::Exit /*e*/) { remote_link_in_data2_done = true; });

    launcher.spawn(
        lanes, {"sh", "-c", "pwd > home_out"}, home, {}, [](std::error_code /*e*/) {},
        [&](Launcher::Exit /*e*/) { home_done = true; });
    launcher.spawn(
        lanes, {"sh", "-c", "pwd > usb_out"}, usb, {}, [](std::error_code /*e*/) {},
        [&](Launcher::Exit /*e*/) { usb_done = true; });
    launcher.spawn(
        lanes, {"sh", "-c", "pwd > healthy_out"}, healthy, {}, [](std::error_code /*e*/) {},
        [&](Launcher::Exit /*e*/) { healthy_done = true; });

    // Every local mount's lane must stay unblocked while dead's nfs4 lane is stalled.
    REQUIRE(run_until(loop, [&] { return home_done && usb_done && healthy_done; }));
    CHECK_FALSE(home_prog_in_nas_done);
    CHECK_FALSE(usb_prog_in_nas_done);
    CHECK_FALSE(remote_prog_in_data2_done);
    CHECK_FALSE(remote_link_in_data2_done);
    CHECK(read_file(home / "home_out") == home.string() + "\n");
    CHECK(read_file(usb / "usb_out") == usb.string() + "\n");
    CHECK(read_file(healthy / "healthy_out") == healthy.string() + "\n");

    gate.set_value();
    REQUIRE(run_until(loop, [&] {
        return home_prog_in_nas_done && usb_prog_in_nas_done && remote_prog_in_data2_done &&
               remote_link_in_data2_done;
    }));
    CHECK(read_file(home / "from_home_tool_in_nas") == dead.string() + "\n");
    CHECK(read_file(usb / "from_usb_tool_in_nas") == dead.string() + "\n");
    CHECK(read_file(healthy / "from_dead_on_data2") == "ran\n");
}

TEST_CASE(
    "launcher: removable media and autofs programs route to their own lane without stalling "
    "fixed local lanes") {
    TempDir dir;
    const fs::path local = dir.path / "local";
    const fs::path home = dir.path / "home";
    const fs::path autofs_nas = dir.path / "autofs_nas";
    const fs::path autofs_target = dir.path / "autofs_target";
    fs::create_directories(local);
    fs::create_directories(home);
    fs::create_directories(autofs_nas);
    fs::create_directories(autofs_target);
    const fs::path target_tool =
        dir.write("autofs_target/tool",
                  "#!/bin/sh\necho autofs > " + (local / "from_autofs").string() + "\n");
    fs::permissions(target_tool, fs::perms::owner_all);
    // If the directory lane wrongly walked past the autofs mount boundary and called readlink()
    // inside autofs_nas, it would follow this symlink back to "/" and skip the stalled autofs lane.
    fs::create_directory_symlink(autofs_target, autofs_nas / "bin");
    const fs::path mountinfo =
        dir.write("mountinfo",
                  "22 1 0:21 / / rw,relatime - ext4 /dev/a rw\n"
                  "25 22 0:25 / " +
                      home.string() +
                      " rw,relatime - btrfs /dev/h rw\n"
                      "50 22 0:50 / /run/media/u/USB rw,relatime - ext4 "
                      "/dev/sdu rw\n"
                      "60 22 0:60 / " +
                      autofs_nas.string() + " rw,relatime - autofs systemd-1 rw\n");

    EventLoop loop;
    ProbeLanes lanes{loop, mountinfo};
    Launcher launcher{loop};

    std::promise<void> usb_gate;
    std::promise<void> autofs_gate;
    const std::shared_future<void> usb_ready = usb_gate.get_future().share();
    const std::shared_future<void> autofs_ready = autofs_gate.get_future().share();
    lanes.submit(
        "/run/media/u/USB",
        [usb_ready](const CancelToken& /*token*/) {
            usb_ready.wait();
            return 0;
        },
        [](int /*value*/) {});
    lanes.submit(
        autofs_nas / "hold",
        [autofs_ready](const CancelToken& /*token*/) {
            autofs_ready.wait();
            return 0;
        },
        [](int /*value*/) {});

    bool usb_started_cb = false;
    std::error_code usb_error;
    bool autofs_root_done = false;
    bool autofs_home_done = false;
    bool root_done = false;
    bool home_done = false;
    launcher.spawn(
        lanes, {"/run/media/u/USB/bin/tool"}, local, {},
        [&](std::error_code err) {
            usb_started_cb = true;
            usb_error = err;
        },
        [](Launcher::Exit /*e*/) {});
    launcher.spawn(
        lanes, {(autofs_nas / "bin" / "tool").string()}, local, {}, [](std::error_code /*e*/) {},
        [&](Launcher::Exit /*e*/) { autofs_root_done = true; });
    launcher.spawn(
        lanes, {(autofs_nas / "bin" / "tool").string()}, home, {}, [](std::error_code /*e*/) {},
        [&](Launcher::Exit /*e*/) { autofs_home_done = true; });
    launcher.spawn(
        lanes, {"sh", "-c", "echo ok > root_ok"}, local, {}, [](std::error_code /*e*/) {},
        [&](Launcher::Exit /*e*/) { root_done = true; });
    launcher.spawn(
        lanes, {"sh", "-c", "echo ok > home_ok"}, home, {}, [](std::error_code /*e*/) {},
        [&](Launcher::Exit /*e*/) { home_done = true; });

    REQUIRE(run_until(loop, [&] { return root_done && home_done; }));
    CHECK_FALSE(usb_started_cb);
    CHECK_FALSE(autofs_root_done);
    CHECK_FALSE(autofs_home_done);
    CHECK(read_file(local / "root_ok") == "ok\n");
    CHECK(read_file(home / "home_ok") == "ok\n");

    usb_gate.set_value();
    autofs_gate.set_value();
    REQUIRE(
        run_until(loop, [&] { return usb_started_cb && autofs_root_done && autofs_home_done; }));
    CHECK(usb_error);
    CHECK(read_file(local / "from_autofs") == "autofs\n");
}

TEST_CASE("opener: wait_for_open waits for slow starts past quick_exit and reports start timeout") {
    System sys;
    const fs::path slow = sys.dir.path / "slow";
    fs::create_directories(slow);
    const fs::path file = sys.dir.write("slow/note.txt", "hello\n");
    const fs::path log_file = sys.dir.path / "opened.log";
    sys.program("reader", "echo \"$1\" >> " + log_file.string() + "\n");
    sys.app("home", "reader.desktop", "reader", "MimeType=text/plain;\n");
    static_cast<void>(sys.dir.write("config/mimeapps.list",
                                    "[Default Applications]\ntext/plain=reader.desktop\n"));
    const fs::path mountinfo =
        sys.dir.write("mountinfo",
                      "22 1 0:21 / / rw,relatime - ext4 /dev/a rw\n"
                      "40 22 0:40 / " +
                          slow.string() + " rw,relatime - nfs4 host:/x rw\n");

    EventLoop loop;
    WorkerPool pool{loop, 2};
    ProbeLanes lanes{loop, mountinfo};
    std::vector<std::pair<std::string, bool>> reports;
    Opener opener{
        loop,
        pool,
        sys.mime,
        sys.environment,
        [&](const std::string& message, bool error) { reports.emplace_back(message, error); },
        nullptr,
        &lanes};

    // Stall longer than quick_exit (40 ms) but shorter than start_timeout (2000 ms): must still
    // start and finish instead of cancelling on quick_exit.
    std::promise<void> gate;
    const std::shared_future<void> ready = gate.get_future().share();
    lanes.submit(
        slow,
        [ready](const CancelToken& /*token*/) {
            ready.wait();
            return 0;
        },
        [](int /*value*/) {});

    nordend::fs::Entry entry;
    entry.name = "note.txt";
    entry.kind = nordend::fs::EntryKind::file;
    entry.size = 6;
    opener.open(slow, {entry});
    const auto release = loop.add_timer(120ms, 0ms, [&gate] { gate.set_value(); });
    const bool finished = nordend::platform::wait_for_open(loop, opener, 40ms, 2000ms);
    loop.remove(release);
    CHECK(finished);
    REQUIRE(run_until(loop, [&] { return fs::exists(log_file); }));
    CHECK(read_file(log_file) == file.string() + "\n");

    // Stall past start_timeout: wait_for_open cancels queued starts and returns false.
    std::promise<void> stuck;
    const std::shared_future<void> stuck_ready = stuck.get_future().share();
    bool stuck_done = false;
    lanes.submit(
        slow,
        [stuck_ready](const CancelToken& /*token*/) {
            stuck_ready.wait();
            return 0;
        },
        [&](int /*value*/) { stuck_done = true; });
    opener.open(slow, {entry});
    const bool timed_out = !nordend::platform::wait_for_open(loop, opener, 40ms, 120ms);
    CHECK(timed_out);
    CHECK(opener.launcher().starting() == 0);
    bool drained = false;
    lanes.submit(
        slow, [](const CancelToken& /*token*/) { return 0; },
        [&](int /*value*/) { drained = true; });
    stuck.set_value();
    REQUIRE(run_until(loop, [&] {
        return stuck_done && drained && !opener.planning() && opener.launcher().running() == 0;
    }));
    // The cancelled start must never have spawned the application.
    CHECK(read_file(log_file) == file.string() + "\n");
}

TEST_CASE(
    "launcher: destroying a launcher reaps exited children and late pidfds without blocking") {
    TempDir dir;
    const auto read_pid = [](const fs::path& file) -> std::optional<pid_t> {
        if (!fs::exists(file)) {
            return std::nullopt;
        }
        const std::string text = read_file(file);
        if (text.empty() || text.back() != '\n') {
            return std::nullopt;
        }
        return static_cast<pid_t>(std::stoi(text));
    };
    const auto is_zombie = [](pid_t pid) {
        const std::string stat = read_file(fs::path{"/proc"} / std::to_string(pid) / "stat");
        const std::size_t rparen = stat.rfind(')');
        return rparen != std::string::npos && rparen + 2 < stat.size() &&
               stat.at(rparen + 2) == 'Z';
    };
    const auto wait_for = [](const std::function<bool()>& condition) {
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (std::chrono::steady_clock::now() < deadline) {
            if (condition()) {
                return true;
            }
            std::this_thread::sleep_for(5ms);
        }
        return false;
    };

    // Child tracked in children_ that already exited before ~Launcher(): reaped by ~Launcher().
    EventLoop loop;
    const fs::path pid_file = dir.path / "child.pid";
    std::optional<pid_t> watched_pid;
    {
        Launcher launcher{loop};
        REQUIRE_FALSE(launcher.spawn({"sh", "-c", "echo $$ > " + pid_file.string() + "; exit 0"},
                                     dir.path, {}, {}));
        REQUIRE(wait_for([&] {
            watched_pid = read_pid(pid_file);
            return watched_pid.has_value() && is_zombie(watched_pid.value_or(-1));
        }));
    }
    const pid_t reaped_watched = watched_pid.value_or(-1);
    REQUIRE(reaped_watched > 0);
    CHECK(kill(reaped_watched, 0) != 0);
    CHECK(errno == ESRCH);

    // Late pidfd dropped by ~OwnedFd() after ~Launcher(): also reaped without leaving a zombie.
    ProbeLanes lanes{loop};
    const fs::path late_pid_file = dir.path / "late.pid";
    std::optional<pid_t> late_pid;
    bool drained = false;
    {
        Launcher transient{loop};
        transient.spawn(
            lanes, {"sh", "-c", "echo $$ > " + late_pid_file.string() + "; exit 0"}, dir.path, {},
            [](std::error_code /*e*/) {}, [](Launcher::Exit /*e*/) {});
        std::promise<void> spawned;
        lanes.submit(
            dir.path,
            [&spawned](const CancelToken& /*token*/) {
                spawned.set_value();
                return 0;
            },
            [&](int /*value*/) { drained = true; });
        spawned.get_future().wait();
        REQUIRE(wait_for([&] {
            late_pid = read_pid(late_pid_file);
            return late_pid.has_value() && is_zombie(late_pid.value_or(-1));
        }));
    }
    REQUIRE(run_until(loop, [&] { return drained; }));
    const pid_t reaped_late = late_pid.value_or(-1);
    REQUIRE(reaped_late > 0);
    CHECK(kill(reaped_late, 0) != 0);
    CHECK(errno == ESRCH);

    // A still-running child must not block ~Launcher().
    const fs::path alive_pid_file = dir.path / "alive.pid";
    std::optional<pid_t> alive_pid;
    const auto before = std::chrono::steady_clock::now();
    {
        Launcher running_launcher{loop};
        REQUIRE_FALSE(running_launcher.spawn(
            {"sh", "-c", "echo $$ > " + alive_pid_file.string() + "; exec sleep 60"}, dir.path, {},
            {}));
        REQUIRE(wait_for([&] {
            alive_pid = read_pid(alive_pid_file);
            return alive_pid.has_value();
        }));
    }
    CHECK(std::chrono::steady_clock::now() - before < 1s);
    const pid_t running_pid = alive_pid.value_or(-1);
    REQUIRE(running_pid > 0);
    kill(running_pid, SIGKILL);
    int status = 0;
    waitpid(running_pid, &status, 0);
}

TEST_CASE("launcher: cancel_starting still watches and reaps a child that already spawned") {
    TempDir dir;
    EventLoop loop;
    ProbeLanes lanes{loop};
    Launcher launcher{loop};
    const fs::path pid_file = dir.path / "raced.pid";

    bool started_cb = false;
    bool exit_cb = false;
    launcher.spawn(
        lanes, {"sh", "-c", "echo $$ > " + pid_file.string() + "; exit 0"}, dir.path, {},
        [&](std::error_code /*e*/) { started_cb = true; },
        [&](Launcher::Exit /*e*/) { exit_cb = true; });

    // Wait on the same FIFO lane until run_spawn has finished core::spawn and posted done to loop.
    std::promise<void> spawned;
    bool drained = false;
    lanes.submit(
        dir.path,
        [&spawned](const CancelToken& /*token*/) {
            spawned.set_value();
            return 0;
        },
        [&](int /*value*/) { drained = true; });
    spawned.get_future().wait();

    // Cancel before the loop processes done: on_started is skipped, yet pidfd is watched & reaped.
    launcher.cancel_starting();
    CHECK(launcher.starting() == 0);
    REQUIRE(run_until(loop, [&] { return drained && exit_cb && launcher.running() == 0; }));
    CHECK_FALSE(started_cb);
    const pid_t pid = static_cast<pid_t>(std::stoi(read_file(pid_file)));
    REQUIRE(pid > 0);
    CHECK(kill(pid, 0) != 0);
    CHECK(errno == ESRCH);
}

TEST_CASE("mimeapps: with_default rewrites only the target key and preserves everything else") {
    const std::shared_ptr<const MimeDatabase> mime = MimeDatabase::load();

    // Empty text creates the section and key.
    const auto from_empty = platform::with_default("", "image/png", "viewer.desktop", mime.get());
    REQUIRE(from_empty.has_value());
    CHECK(*from_empty == "[Default Applications]\nimage/png=viewer.desktop;\n");

    // Missing section is appended at the end, leaving existing sections untouched.
    constexpr std::string_view no_section =
        "# user associations\n"
        "[Added Associations]\n"
        "image/png=a.desktop;b.desktop;\n";
    const auto added_section =
        platform::with_default(no_section, "image/png", "viewer.desktop", mime.get());
    REQUIRE(added_section.has_value());
    CHECK(*added_section ==
          "# user associations\n"
          "[Added Associations]\n"
          "image/png=a.desktop;b.desktop;\n"
          "\n"
          "[Default Applications]\n"
          "image/png=viewer.desktop;\n");

    // Section at EOF without a trailing newline gets a newline before the inserted key.
    const auto bare_section =
        platform::with_default("[Default Applications]", "image/png", "viewer.desktop", mime.get());
    REQUIRE(bare_section.has_value());
    CHECK(*bare_section == "[Default Applications]\nimage/png=viewer.desktop;\n");

    const auto key_no_nl = platform::with_default("[Default Applications]\ntext/plain=ed.desktop;",
                                                  "image/png", "viewer.desktop", mime.get());
    REQUIRE(key_no_nl.has_value());
    CHECK(*key_no_nl ==
          "[Default Applications]\ntext/plain=ed.desktop;\nimage/png=viewer.desktop;\n");

    // Existing key: new entry goes first, existing entries follow without duplicates.
    constexpr std::string_view with_list =
        "# header comment\n"
        "[Default Applications]\n"
        "# keep comment\n"
        "text/plain=editor.desktop;\n"
        "image/png=a.desktop;b.desktop;\n"
        "\n"
        "[Added Associations]\n"
        "image/png=c.desktop;\n";
    const auto prepended =
        platform::with_default(with_list, "image/png", "new.desktop", mime.get());
    REQUIRE(prepended.has_value());
    CHECK(*prepended ==
          "# header comment\n"
          "[Default Applications]\n"
          "# keep comment\n"
          "text/plain=editor.desktop;\n"
          "image/png=new.desktop;a.desktop;b.desktop;\n"
          "\n"
          "[Added Associations]\n"
          "image/png=c.desktop;\n");

    // Promoting an existing entry moves it to the front without duplicating it.
    const auto promoted = platform::with_default(with_list, "image/png", "b.desktop", mime.get());
    REQUIRE(promoted.has_value());
    CHECK(*promoted ==
          "# header comment\n"
          "[Default Applications]\n"
          "# keep comment\n"
          "text/plain=editor.desktop;\n"
          "image/png=b.desktop;a.desktop;\n"
          "\n"
          "[Added Associations]\n"
          "image/png=c.desktop;\n");

    // Adjacent duplicate [Default Applications] headers: new key lands in the first section.
    constexpr std::string_view two_headers =
        "[Default Applications]\n"
        "text/plain=ed.desktop;\n"
        "[Default Applications]\n"
        "text/html=web.desktop;\n";
    const auto in_first =
        platform::with_default(two_headers, "image/png", "viewer.desktop", mime.get());
    REQUIRE(in_first.has_value());
    CHECK(*in_first ==
          "[Default Applications]\n"
          "text/plain=ed.desktop;\n"
          "image/png=viewer.desktop;\n"
          "[Default Applications]\n"
          "text/html=web.desktop;\n");

    // Duplicate key in the same section: only the first is updated, later ones stay as written.
    constexpr std::string_view dup_key =
        "[Default Applications]\n"
        "image/png=a.desktop;\n"
        "image/png=b.desktop;\n";
    const auto dup_updated =
        platform::with_default(dup_key, "image/png", "new.desktop", mime.get());
    REQUIRE(dup_updated.has_value());
    CHECK(*dup_updated ==
          "[Default Applications]\n"
          "image/png=new.desktop;a.desktop;\n"
          "image/png=b.desktop;\n");

    // CRLF line endings stay CRLF throughout.
    constexpr std::string_view crlf =
        "[Default Applications]\r\n"
        "image/png=a.desktop;b.desktop;\r\n"
        "\r\n"
        "[Added Associations]\r\n"
        "text/plain=ed.desktop;\r\n";
    const auto crlf_updated = platform::with_default(crlf, "image/png", "b.desktop", mime.get());
    REQUIRE(crlf_updated.has_value());
    CHECK(*crlf_updated ==
          "[Default Applications]\r\n"
          "image/png=b.desktop;a.desktop;\r\n"
          "\r\n"
          "[Added Associations]\r\n"
          "text/plain=ed.desktop;\r\n");

    const auto crlf_inserted =
        platform::with_default("[Added Associations]\r\nimage/png=a.desktop;\r\n", "image/png",
                               "viewer.desktop", mime.get());
    REQUIRE(crlf_inserted.has_value());
    CHECK(*crlf_inserted ==
          "[Added Associations]\r\nimage/png=a.desktop;\r\n\r\n"
          "[Default Applications]\r\nimage/png=viewer.desktop;\r\n");

    // MIME alias resolves to its canonical name (both when adding and when matching an existing
    // alias line in the file).
    const auto alias_new =
        platform::with_default("", "image/x-targa", "viewer.desktop", mime.get());
    REQUIRE(alias_new.has_value());
    CHECK(*alias_new == "[Default Applications]\nimage/x-tga=viewer.desktop;\n");

    const auto alias_existing =
        platform::with_default("[Default Applications]\nimage/x-targa=old.desktop;\n",
                               "image/x-tga", "new.desktop", mime.get());
    REQUIRE(alias_existing.has_value());
    CHECK(*alias_existing == "[Default Applications]\nimage/x-tga=new.desktop;old.desktop;\n");

    // Malformed desktop IDs, MIME types, NUL bytes and invalid UTF-8 are refused.
    for (const std::string_view bad_id :
         {"", "a\nb.desktop", "a\rb.desktop", "a;b.desktop", "a=b.desktop", "a[b].desktop",
          "a]b.desktop", "a/b.desktop", "a\\b.desktop", " a.desktop", "a.desktop ", "\xFF.desktop",
          "\xF5\x80\x80.desktop", "\xFF\x80\x80.desktop"}) {
        CAPTURE(bad_id);
        CHECK_FALSE(platform::with_default("", "image/png", bad_id, mime.get()).has_value());
    }
    for (const std::string_view bad_mime : {"", "image", "/png", "image/", "a/b/c", "image/png\n",
                                            "image/png=x", "[Default Applications]/x"}) {
        CAPTURE(bad_mime);
        CHECK_FALSE(platform::with_default("", bad_mime, "a.desktop", mime.get()).has_value());
    }
    using namespace std::string_literals;
    const std::string with_nul = "[Default Applications]\nimage/png=\0a.desktop;\n"s;
    CHECK_FALSE(platform::with_default(with_nul, "image/png", "b.desktop", mime.get()).has_value());
    for (const std::string_view bad_text :
         {"[Default Applications]\n# \xFF\xFE\n", "[Default Applications]\n# \xF5\x80\x80\n",
          "[Default Applications]\n# \xFF\x80\x80\n"}) {
        CAPTURE(bad_text);
        CHECK_FALSE(
            platform::with_default(bad_text, "image/png", "b.desktop", mime.get()).has_value());
    }
}

TEST_CASE("mimeapps: set_default_application writes atomically, keeps mode and symlinks") {
    using namespace std::string_literals;
    System sys;
    sys.program("viewer");
    sys.program("editor");
    sys.app("share", "viewer.desktop", "viewer");
    sys.app("share", "editor.desktop", "editor");
    static_cast<void>(sys.dir.write("share/applications/mimeinfo.cache",
                                    "[MIME Cache]\nimage/png=viewer.desktop;editor.desktop;\n"));
    CHECK(sys.default_for("image/png") == "viewer.desktop");

    // New file created in $XDG_CONFIG_HOME/mimeapps.list (never desktop-specific or data dirs).
    sys.environment.desktops = {"umbriel"};
    const fs::path mimeapps = sys.dir.path / "config" / "mimeapps.list";
    REQUIRE_FALSE(fs::exists(mimeapps));
    REQUIRE(platform::set_default_application(sys.environment, "image/png", "editor.desktop",
                                              sys.mime.get())
                .has_value());
    CHECK(fs::exists(mimeapps));
    CHECK_FALSE(fs::exists(sys.dir.path / "config" / "umbriel-mimeapps.list"));
    CHECK(sys.default_for("image/png") == "editor.desktop");

    // Existing file preserves 0600 permissions.
    using fs::perms;
    fs::permissions(mimeapps, perms::owner_read | perms::owner_write);
    REQUIRE(platform::set_default_application(sys.environment, "image/png", "viewer.desktop",
                                              sys.mime.get())
                .has_value());
    CHECK((fs::status(mimeapps).permissions() & perms::all) ==
          (perms::owner_read | perms::owner_write));
    CHECK(sys.default_for("image/png") == "viewer.desktop");

    // Symbolic link (and chain of symlinks): target is updated atomically, links stay symlinks.
    const fs::path target = sys.dir.path / "dotfiles" / "mimeapps.list";
    fs::create_directories(target.parent_path());
    static_cast<void>(sys.dir.write("dotfiles/mimeapps.list",
                                    "[Default Applications]\nimage/png=viewer.desktop;\n"));
    fs::permissions(target, perms::owner_read | perms::owner_write);
    const fs::path mid = sys.dir.path / "dotfiles" / "mid-mimeapps.list";
    fs::create_symlink("mimeapps.list", mid);
    fs::remove(mimeapps);
    fs::create_symlink("../dotfiles/mid-mimeapps.list", mimeapps);

    REQUIRE(platform::set_default_application(sys.environment, "image/png", "editor.desktop",
                                              sys.mime.get())
                .has_value());
    CHECK(fs::is_symlink(mimeapps));
    CHECK(fs::read_symlink(mimeapps) == "../dotfiles/mid-mimeapps.list");
    CHECK(fs::is_symlink(mid));
    CHECK(read_file(target) ==
          "[Default Applications]\nimage/png=editor.desktop;viewer.desktop;\n");
    CHECK((fs::status(target).permissions() & perms::all) ==
          (perms::owner_read | perms::owner_write));
    CHECK(sys.default_for("image/png") == "editor.desktop");

    // File with NUL byte: refused and left completely untouched.
    const std::string bad_content = "[Default Applications]\nimage/png=editor.desktop;\0\n"s;
    {
        std::ofstream out{target, std::ios::binary | std::ios::trunc};
        out.write(bad_content.data(), static_cast<std::streamsize>(bad_content.size()));
    }
    const auto refused = platform::set_default_application(sys.environment, "image/png",
                                                           "viewer.desktop", sys.mime.get());
    CHECK_FALSE(refused.has_value());
    CHECK(read_file(target) == bad_content);
    CHECK(fs::is_symlink(mimeapps));

    // Files with invalid UTF-8 on disk (including 0xF5..0xFF leads): refused and left untouched.
    for (const std::string_view bad_utf8 :
         {"[Default Applications]\n# \xFF\xFE\nimage/png=editor.desktop;\n",
          "[Default Applications]\n# \xF5\x80\x80\nimage/png=editor.desktop;\n",
          "[Default Applications]\n# \xFF\x80\x80\nimage/png=editor.desktop;\n"}) {
        CAPTURE(bad_utf8);
        {
            std::ofstream out{target, std::ios::binary | std::ios::trunc};
            out.write(bad_utf8.data(), static_cast<std::streamsize>(bad_utf8.size()));
        }
        CHECK_FALSE(platform::set_default_application(sys.environment, "image/png",
                                                      "viewer.desktop", sys.mime.get())
                        .has_value());
        CHECK(read_file(target) == bad_utf8);
    }

    // File larger than kMaxMimeAppsBytes: refused and left untouched.
    const std::string oversized(platform::kMaxMimeAppsBytes + 1U, ' ');
    {
        std::ofstream out{target, std::ios::binary | std::ios::trunc};
        out.write(oversized.data(), static_cast<std::streamsize>(oversized.size()));
    }
    CHECK_FALSE(platform::set_default_application(sys.environment, "image/png", "viewer.desktop",
                                                  sys.mime.get())
                    .has_value());
    CHECK(fs::file_size(target) == oversized.size());

    // Dangling symlink: refused, symlink stays intact and target is not created.
    fs::remove(mimeapps);
    const fs::path missing_target = sys.dir.path / "dotfiles" / "missing-mimeapps.list";
    fs::create_symlink("../dotfiles/missing-mimeapps.list", mimeapps);
    CHECK_FALSE(platform::set_default_application(sys.environment, "image/png", "viewer.desktop",
                                                  sys.mime.get())
                    .has_value());
    CHECK(fs::is_symlink(mimeapps));
    CHECK_FALSE(fs::exists(missing_target));
}

TEST_CASE("opener: set_default queues FIFO, uses choices' type and detects desktop overrides") {
    System sys;
    sys.program("viewer");
    sys.program("editor");
    static_cast<void>(sys.dir.write("share/applications/viewer.desktop",
                                    "[Desktop Entry]\nType=Application\nName=Viewer\n"
                                    "Exec=viewer %F\n"));
    static_cast<void>(sys.dir.write("share/applications/editor.desktop",
                                    "[Desktop Entry]\nType=Application\nName=Editor\n"
                                    "Exec=editor %F\n"));
    static_cast<void>(sys.dir.write("share/applications/mimeinfo.cache",
                                    "[MIME Cache]\nimage/png=viewer.desktop;editor.desktop;\n"
                                    "text/plain=editor.desktop;viewer.desktop;\n"));
    const fs::path photo = sys.dir.write("pic.png", "not-empty");

    EventLoop loop;
    WorkerPool pool{loop, 2};
    std::vector<std::pair<std::string, bool>> reports;
    Opener opener{loop, pool, sys.mime, sys.environment, [&](std::string message, bool error) {
                      reports.emplace_back(std::move(message), error);
                  }};

    nordend::fs::Entry entry;
    entry.name = photo.filename().string();
    entry.kind = nordend::fs::EntryKind::file;
    entry.size = 9;

    // Detect type via choices(), then delete the file before saving: set_default must not re-sniff
    // the missing file into application/octet-stream.
    platform::AppChoices found;
    bool got_choices = false;
    opener.choices(sys.dir.path, entry, [&](platform::AppChoices c) {
        found = std::move(c);
        got_choices = true;
    });
    REQUIRE(run_until(loop, [&] { return got_choices; }));
    REQUIRE(found.mime == "image/png");
    fs::remove(photo);

    // Two saves submitted back-to-back are serialized FIFO with no lost update.
    opener.set_default(found.mime, "editor.desktop");
    opener.set_default("text/plain", "viewer.desktop");
    REQUIRE(run_until(loop, [&] { return reports.size() == 2 && !opener.planning(); }));
    CHECK_FALSE(reports[0].second);
    CHECK(reports[0].first.contains("image/png"));
    CHECK(reports[0].first.contains("Editor"));
    CHECK_FALSE(reports[1].second);
    CHECK(reports[1].first.contains("text/plain"));
    CHECK(reports[1].first.contains("Viewer"));
    CHECK(sys.default_for("image/png") == "editor.desktop");
    CHECK(sys.default_for("text/plain") == "viewer.desktop");

    // Unknown or uninstalled app ID is refused without changing mimeapps.list.
    const std::string before = read_file(sys.dir.path / "config" / "mimeapps.list");
    reports.clear();
    opener.set_default("image/png", "missing.desktop");
    REQUIRE(run_until(loop, [&] { return reports.size() == 1 && !opener.planning(); }));
    CHECK(reports[0].second);
    CHECK(read_file(sys.dir.path / "config" / "mimeapps.list") == before);

    // Higher-priority <desktop>-mimeapps.list overrides mimeapps.list: left untouched, named in
    // the reported message.
    sys.environment.desktops = {"hyprland"};
    const std::string desktop_text = "[Default Applications]\nimage/png=viewer.desktop;\n";
    const fs::path desktop_file = sys.dir.write("config/hyprland-mimeapps.list", desktop_text);
    reports.clear();
    Opener desktop_opener{
        loop, pool, sys.mime, sys.environment,
        [&](std::string message, bool error) { reports.emplace_back(std::move(message), error); }};
    desktop_opener.set_default("image/png", "editor.desktop");
    REQUIRE(run_until(loop, [&] { return reports.size() == 1 && !desktop_opener.planning(); }));
    CHECK(reports[0].second);
    CHECK(reports[0].first.contains("hyprland-mimeapps.list"));
    CHECK(reports[0].first.contains("Viewer"));
    CHECK(read_file(desktop_file) == desktop_text);
    CHECK(
        read_file(sys.dir.path / "config" / "mimeapps.list").contains("image/png=editor.desktop;"));
}
