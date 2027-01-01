#include <GLES3/gl3.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <exception>
#include <expected>
#include <filesystem>
#include <format>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <poll.h>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/signalfd.h>
#include <system_error>
#include <unistd.h>
#include <utility>
#include <vector>

#include "cli.hpp"
#include "network_shares.hpp"
#include "nordend/core/config.hpp"
#include "nordend/core/event_loop.hpp"
#include "nordend/core/file.hpp"
#include "nordend/core/file_watcher.hpp"
#include "nordend/core/i18n.hpp"
#include "nordend/core/log.hpp"
#include "nordend/core/memory.hpp"
#include "nordend/core/settings_overlay.hpp"
#include "nordend/core/spawn.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/engines/engines.hpp"
#include "nordend/fs/directory_model.hpp"
#include "nordend/fs/directory_watcher.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/fs/places.hpp"
#include "nordend/fs/scripts.hpp"
#include "nordend/fs/sort.hpp"
#include "nordend/isolate/helpers.hpp"
#include "nordend/platform/about.hpp"
#include "nordend/platform/application.hpp"
#include "nordend/platform/desktop_entry.hpp"
#include "nordend/platform/file_manager_config.hpp"
#include "nordend/platform/gvfs.hpp"
#include "nordend/platform/notifier.hpp"
#include "nordend/platform/opener.hpp"
#include "nordend/platform/portal.hpp"
#include "nordend/platform/portal_config.hpp"
#include "nordend/platform/program_output.hpp"
#include "nordend/platform/share_session.hpp"
#include "nordend/platform/sleep_inhibitor.hpp"
#include "nordend/platform/systemd_mounts.hpp"
#include "nordend/platform/udisks.hpp"
#include "nordend/platform/usb_devices.hpp"
#include "nordend/theme/app_icon.hpp"
#include "nordend/theme/syntax.hpp"
#include "nordend/theme/theme.hpp"
#include "nordend/thumbs/cache.hpp"
#include "nordend/ui/activation.hpp"
#include "nordend/ui/clipboard.hpp"
#include "nordend/ui/display.hpp"
#include "nordend/ui/egl_context.hpp"
#include "nordend/ui/icons.hpp"
#include "nordend/ui/offscreen.hpp"
#include "nordend/ui/seat.hpp"
#include "nordend/ui/text.hpp"
#include "nordend/ui/window.hpp"
#include "nordend/views/browser.hpp"
#include "nordend/views/file_clipboard.hpp"
#include "nordend/views/scroll_bar.hpp"
#include "nordend/views/state.hpp"
#include "nordend/views/title_bar.hpp"
#include "test_scene.hpp"

namespace {

namespace core = nordend::core;
namespace engines = nordend::engines;
namespace isolate = nordend::isolate;
namespace fs = nordend::fs;
namespace log = nordend::log;
namespace platform = nordend::platform;
namespace theme = nordend::theme;
namespace thumbs = nordend::thumbs;
namespace ui = nordend::ui;
namespace views = nordend::views;

// SIGINT/SIGTERM delivered as a readable fd, so Ctrl+C ends the loop and runs every
// destructor instead of killing the process mid-flight; SIGUSR1 asks for the memory report.
class SignalFd {
public:
    SignalFd() : mask_{block_signals()}, fd_{signalfd(-1, &mask_, SFD_CLOEXEC | SFD_NONBLOCK)} {
        if (fd_ < 0) {
            throw std::runtime_error{"signalfd failed"};
        }
    }

    ~SignalFd() {
        if (fd_ >= 0) {
            close(fd_);
        }
    }

    SignalFd(const SignalFd&) = delete;
    SignalFd& operator=(const SignalFd&) = delete;
    SignalFd(SignalFd&&) = delete;
    SignalFd& operator=(SignalFd&&) = delete;

    [[nodiscard]] int fd() const noexcept { return fd_; }

private:
    static sigset_t block_signals() {
        sigset_t mask{};
        sigemptyset(&mask);
        sigaddset(&mask, SIGINT);
        sigaddset(&mask, SIGTERM);
        sigaddset(&mask, SIGUSR1);
        // Writing to a program that stopped reading the clipboard: EPIPE, not death. Started
        // applications get an empty mask (Launcher).
        sigaddset(&mask, SIGPIPE);
        sigprocmask(SIG_BLOCK, &mask, nullptr);
        return mask;
    }

    sigset_t mask_;
    int fd_;
};

// Start timing (ROADMAP 7.6). nordend-bench-start puts the steady-clock time of its exec, in
// nanoseconds, in NORDEND_STARTUP_NS; every step then prints "startup: STEP MS" on stderr, the
// milliseconds since that exec. With NORDEND_STARTUP_QUIT set, Nordend closes once its folder is
// shown. Without NORDEND_STARTUP_NS nothing is measured.
class StartupTrace {
public:
    StartupTrace() {
        const char* start = std::getenv("NORDEND_STARTUP_NS");  // NOLINT(concurrency-mt-unsafe)
        if (start == nullptr) {
            return;
        }
        const std::string_view text{start};
        std::int64_t nanoseconds = 0;
        const auto [end, error] =
            std::from_chars(text.data(), text.data() + text.size(), nanoseconds);
        if (error != std::errc{} || end != text.data() + text.size()) {
            return;
        }
        start_ = std::chrono::steady_clock::time_point{std::chrono::nanoseconds{nanoseconds}};
        const char* quit = std::getenv("NORDEND_STARTUP_QUIT");  // NOLINT(concurrency-mt-unsafe)
        quit_ = quit != nullptr && *quit != '\0';
    }

    [[nodiscard]] bool active() const noexcept { return start_.has_value(); }

    [[nodiscard]] bool quit_when_shown() const noexcept { return quit_; }

    void mark(std::string_view step) const {
        if (!start_) {
            return;
        }
        const double ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - *start_)
                .count();
        std::fprintf(stderr, "startup: %.*s %.2f ms\n", static_cast<int>(step.size()), step.data(),
                     ms);
    }

private:
    std::optional<std::chrono::steady_clock::time_point> start_;
    bool quit_{false};
};

// "Ctrl+Shift+a  text 'A'  (repeat)": what the test scene shows for the last key.
std::string describe(const ui::KeyEvent& event) {
    std::string out;
    const ui::Modifiers& mods = event.modifiers;
    for (const auto& [active, name] :
         {std::pair{mods.ctrl, "Ctrl+"}, std::pair{mods.alt, "Alt+"},
          std::pair{mods.shift, "Shift+"}, std::pair{mods.super, "Super+"}}) {
        if (active) {
            out += name;
        }
    }
    std::array<char, 64> name{};
    xkb_keysym_get_name(event.keysym, name.data(), name.size());
    out += name.data();
    if (!event.text.empty()) {
        out += std::format("   text \u201c{}\u201d", event.text);
    }
    if (event.repeat) {
        out += "   (repeat)";
    }
    return out;
}

const char* button_name(ui::PointerButton button) {
    switch (button) {
        case ui::PointerButton::left:
            return "left";
        case ui::PointerButton::right:
            return "right";
        case ui::PointerButton::middle:
            return "middle";
        case ui::PointerButton::back:
            return "back";
        case ui::PointerButton::forward:
            return "forward";
        case ui::PointerButton::other:
            break;
    }
    return "other";
}

// The folder to open: DIR as given (made absolute, ".." resolved), else $HOME, else "/".
std::filesystem::path start_folder(const std::filesystem::path& given) {
    std::filesystem::path folder = given;
    if (folder.empty()) {
        const char* home = std::getenv("HOME");  // NOLINT(concurrency-mt-unsafe): startup
        folder = home != nullptr && home[0] != '\0' ? home : "/";
    }
    std::error_code error;
    const std::filesystem::path absolute = std::filesystem::weakly_canonical(folder, error);
    return error ? folder : absolute;
}

// Resolves a folder given on the command line for org.freedesktop.Application.Open into an
// absolute path without requiring it to exist (the target window validates and logs missing
// folders while still bringing itself to the front).
std::filesystem::path resolve_open_folder(const std::filesystem::path& given) {
    std::error_code error;
    std::filesystem::path canonical = std::filesystem::weakly_canonical(given, error);
    if (!error && canonical.is_absolute()) {
        return canonical;
    }
    error.clear();
    const std::filesystem::path abs = std::filesystem::absolute(given, error);
    if (!error && abs.is_absolute()) {
        return abs.lexically_normal();
    }
    return given;
}

// [thumbnails] as the cache takes it: the folders as written, "~" for home (both as $HOME has it
// and with its links resolved), and the mount roots of removable disks when asked.
std::vector<std::filesystem::path> thumbnail_skips(const core::Config::Thumbnails& from,
                                                   std::span<const std::filesystem::path> homes) {
    std::vector<std::filesystem::path> folders;
    for (const std::string& written : from.skip) {
        if (!written.starts_with('~')) {
            folders.emplace_back(written);
            continue;
        }
        if (homes.empty()) {
            log::warn("thumbnails.skip: {} left out, as $HOME is not set", written);
        }
        for (const std::filesystem::path& home : homes) {
            folders.push_back(written == "~" ? home : home / written.substr(2));
        }
    }
    if (from.skip_removable) {
        folders.emplace_back("/run/media");
        folders.emplace_back("/media");
    }
    return folders;
}

// NORDEND_FORCE_CSD set and not "0": Nordend's own title bar even where the compositor draws one.
bool client_decorations_forced() {
    const char* value = std::getenv("NORDEND_FORCE_CSD");  // NOLINT(concurrency-mt-unsafe): startup
    return value != nullptr && *value != '\0' && std::string_view{value} != "0";
}

// --set-file-chooser / --unset-file-chooser: what was done on stdout, a failure on stderr.
int change_file_chooser(bool set) {
    const platform::Environment environment = platform::Environment::from_environment();
    const char* dir =
        std::getenv("XDG_DESKTOP_PORTAL_DIR");  // NOLINT(concurrency-mt-unsafe): startup
    const std::filesystem::path portal_dir = dir != nullptr && dir[0] == '/'
                                                 ? std::filesystem::path{dir}
                                                 : "/usr/share/xdg-desktop-portal/portals";
    const platform::ChooserChange change = set ? platform::set_file_chooser(environment, portal_dir)
                                               : platform::unset_file_chooser(environment);
    std::fputs(change.ok ? change.message.c_str() : ("nordend: " + change.message).c_str(),
               change.ok ? stdout : stderr);
    return change.ok ? 0 : 1;
}

// --set-file-manager / --unset-file-manager (issue #16): what was done on stdout, a failure on
// stderr.
int change_file_manager(bool set) {
    const platform::Environment environment = platform::Environment::from_environment();
    platform::ManagerChange change;
    if (!set) {
        change = platform::unset_file_manager(environment);
    } else if (const std::optional<std::filesystem::path> portal = platform::portal_program()) {
        const std::shared_ptr<const fs::MimeDatabase> mime = fs::MimeDatabase::load();
        const platform::Applications apps = platform::Applications::load(environment, *mime);
        const platform::DesktopEntry* const folders = apps.default_for("inode/directory", *mime);
        change = platform::set_file_manager(
            environment, *portal, platform::bus_name_owner(platform::kFileManagerBusName),
            folders != nullptr ? std::string_view{folders->id} : std::string_view{});
    } else {
        change = {.ok = false, .message = "nordend-portal is not installed beside nordend\n"};
    }
    std::fputs(change.ok ? change.message.c_str() : ("nordend: " + change.message).c_str(),
               change.ok ? stdout : stderr);
    return change.ok ? 0 : 1;
}

// The token Nordend was started with (a launcher's, "Show in Folder"'s): taken out of the
// environment, so programs Nordend starts never reuse it, and handed to xdg-activation once the
// window is up. Empty when there was none.
std::string take_activation_token() {
    std::string token;
    for (const char* const name : {"XDG_ACTIVATION_TOKEN", "DESKTOP_STARTUP_ID"}) {
        const char* value = std::getenv(name);  // NOLINT(concurrency-mt-unsafe): startup
        if (value != nullptr && *value != '\0' && token.empty()) {
            token = value;
        }
        unsetenv(name);  // NOLINT(concurrency-mt-unsafe): startup, one thread
    }
    return token;
}

// Sets LIBGL_ALWAYS_SOFTWARE=1 for Nordend itself (never inherited by children unless it was
// already set before startup) when --software or [render] software asks for CPU rendering.
// Call before any thread starts and before EGL is initialized.
nordend::app::SoftwareRenderSource apply_software_render(bool flag, bool config_software) {
    // NOLINTNEXTLINE(concurrency-mt-unsafe): startup, one thread
    const bool env_software =
        nordend::app::env_enables_software_render(std::getenv("LIBGL_ALWAYS_SOFTWARE"));
    const nordend::app::SoftwareRenderSource source =
        nordend::app::resolve_software_render(flag, config_software, env_software);
    if (source == nordend::app::SoftwareRenderSource::flag ||
        source == nordend::app::SoftwareRenderSource::config) {
        core::set_process_only_env("LIBGL_ALWAYS_SOFTWARE", "1");
    }
    return source;
}

// --about: what Nordend runs on, one "Label: value" line each, to paste into a bug report.
int print_about(nordend::app::SoftwareRenderSource software_source) {
    std::vector<platform::AboutLine> lines;
    const std::string_view commit = NORDEND_COMMIT;
    lines.push_back({.label = "Nordend",
                     .value = commit.empty() ? std::string{NORDEND_VERSION}
                                             : std::format("{} ({})", NORDEND_VERSION, commit)});
    std::ranges::move(platform::system_about(), std::back_inserter(lines));
    // The engines found, and where their programs are: an installation in one line.
    const std::filesystem::path directory = engines::default_directory();
    const engines::Registry registry = engines::Registry::load(directory, engines::locate_program);
    std::string found;
    for (const engines::Engine& engine : registry.engines()) {
        found += std::format("{}{} ({})", found.empty() ? "" : ", ", engine.manifest.name,
                             engine.program.string());
    }
    if (found.empty()) {
        found = directory.empty() ? "none found" : std::format("none in {}", directory.string());
    }
    lines.push_back({.label = "Engines", .value = found});
    // The GPU as OpenGL names it, from a context without a window.
    try {
        const ui::Offscreen offscreen{1, 1};
        const auto* name = reinterpret_cast<const char*>(glGetString(GL_RENDERER));  // NOLINT
        if (name != nullptr && *name != '\0') {
            std::string detail{offscreen.robust() ? "robust" : "non-robust"};
            if (software_source != nordend::app::SoftwareRenderSource::none) {
                detail += std::format(", software via {}",
                                      nordend::app::software_render_source_label(software_source));
            }
            lines.push_back({.label = "Graphics", .value = std::format("{} ({})", name, detail)});
        }
    } catch (const std::exception& error) {
        lines.push_back({.label = "Graphics", .value = std::format("unknown ({})", error.what())});
    }
    std::size_t width = 0;
    for (const platform::AboutLine& line : lines) {
        width = std::max(width, line.label.size());
    }
    for (const platform::AboutLine& line : lines) {
        std::printf("%-*s %s\n", static_cast<int>(width + 1), (line.label + ":").c_str(),
                    line.value.c_str());
    }
    return 0;
}

// What --pick prints: one file:// URI a line, then "filter:N" when filters were offered and
// "choice:ID=VALUE" for each choice; written at once. false when it could not be written.
bool print_choice(const views::Browser::Picked& picked) {
    std::string out;
    for (const std::filesystem::path& path : picked.paths) {
        out += core::file_uri(path);
        out += '\n';
    }
    if (picked.filter) {
        out += std::format("filter:{}\n", *picked.filter);
    }
    for (const auto& [id, value] : picked.choices) {
        out += std::format("choice:{}={}\n", id, value);
    }
    std::string_view rest{out};
    while (!rest.empty()) {
        const ssize_t written = write(STDOUT_FILENO, rest.data(), rest.size());
        if (written < 0 && errno == EINTR) {
            continue;
        }
        if (written <= 0) {
            return false;
        }
        rest.remove_prefix(static_cast<std::size_t>(written));
    }
    return true;
}

fs::SidebarRules sidebar_rules(const core::Config::Sidebar& sidebar) {
    return fs::with_filesystem_in_drives({.places_order = sidebar.places_order,
                                          .places_hidden = sidebar.places_hidden,
                                          .drives_order = sidebar.drives_order,
                                          .drives_hidden = sidebar.drives_hidden},
                                         true);
}

// --check-config: every problem on stderr, a one-line verdict on stdout; the scripts folder's
// problems (issue #26), what [sidebar] names that is not there now (a disk unplugged is no
// mistake in the file) and the [syntax] colours hard to read on their page (the palette in use
// decides it) said too, without changing the verdict on the file.
int check_config(const std::filesystem::path& path, const core::ConfigResult& result) {
    for (const std::string& problem : result.problems) {
        std::fprintf(stderr, "%s\n", problem.c_str());
    }
    for (const std::string& problem : fs::find_scripts(fs::default_scripts_folder()).problems) {
        std::fprintf(stderr, "%s\n", problem.c_str());
    }
    const core::Config::Sidebar& sidebar = result.config.sidebar;  // as written, "filesystem" too
    for (const std::string& note : fs::sidebar_rule_notes({.places_order = sidebar.places_order,
                                                           .places_hidden = sidebar.places_hidden,
                                                           .drives_order = sidebar.drives_order,
                                                           .drives_hidden = sidebar.drives_hidden},
                                                          fs::PlaceSources::from_environment())) {
        std::fprintf(stderr, "%s: %s\n", path.c_str(), note.c_str());
    }
    if (std::getenv("NORDEND_LOG") == nullptr) {  // NOLINT(concurrency-mt-unsafe): no threads
        log::set_level(log::Level::warn);         // the palette's problems, not where it came from
    }
    const theme::Theme theme{theme::default_colors_path()};
    const std::filesystem::path overlay_path = core::settings_overlay_path(path);
    for (const theme::SyntaxContrastNote& note :
         theme::syntax_contrast_entries(theme.palette(), result.config.syntax)) {
        const bool from_overlay = result.syntax_colour_from_overlay.at(note.index) ||
                                  result.syntax_background_from_overlay;
        const std::filesystem::path& source =
            from_overlay && !overlay_path.empty() ? overlay_path : path;
        std::fprintf(stderr, "%s: %s\n", source.c_str(), note.text.c_str());
    }
    if (!result.overlay_present) {
        if (!result.problems.empty()) {
            std::printf("%s: %zu problem(s)\n", path.c_str(), result.problems.size());
            return 1;
        }
        std::printf("%s: %s\n", path.c_str(),
                    result.from_file ? "ok" : "not found, defaults in use");
        return 0;
    }
    const std::size_t config_problems = result.problems.size() - result.overlay_problems;
    if (config_problems > 0) {
        std::printf("%s: %zu problem(s)\n", path.c_str(), config_problems);
    } else {
        std::printf("%s: %s\n", path.c_str(),
                    result.from_file ? "ok" : "not found, defaults in use");
    }
    if (result.overlay_problems > 0) {
        std::printf("%s: %zu problem(s)\n", overlay_path.c_str(), result.overlay_problems);
    } else {
        std::printf("%s: ok\n", overlay_path.c_str());
    }
    return result.problems.empty() ? 0 : 1;
}

// How long operations take before their end is worth a notification.
constexpr std::chrono::seconds kLongOperation{10};

// Without names of files, folders or servers: it may be seen on the lock screen.
platform::Notification done_notification(const views::Browser::OperationsDone& operations) {
    const std::size_t count = operations.count;
    if (operations.problems) {
        return {
            .summary = core::trnf("File operation finished, but needs a look",
                                  "{} file operations finished, some need a look", count, count),
            .body = core::tr("Open Nordend to see what happened."),
            .error = true};
    }
    return {.summary =
                core::trnf("File operation finished", "{} file operations finished", count, count),
            .body = {}};
}

// The frames the scrollbars want to fade out (views::ScrollBar::set_wake()): one timer, for the
// earliest, while it lives.
class ScrollBarWake {
public:
    using Clock = views::ScrollBar::Clock;

    ScrollBarWake(core::EventLoop& loop, std::function<void()> redraw)
        : loop_{loop}, redraw_{std::move(redraw)} {
        views::ScrollBar::set_wake([this](Clock::time_point when) { wake(when); });
    }

    ~ScrollBarWake() {
        views::ScrollBar::set_wake({});
        loop_.remove(timer_);
    }

    ScrollBarWake(const ScrollBarWake&) = delete;
    ScrollBarWake& operator=(const ScrollBarWake&) = delete;
    ScrollBarWake(ScrollBarWake&&) = delete;
    ScrollBarWake& operator=(ScrollBarWake&&) = delete;

private:
    void wake(Clock::time_point when) {
        const Clock::time_point now = Clock::now();
        if (when <= now) {
            redraw_();
            return;
        }
        if (timer_ != 0 && due_ <= when) {
            return;  // that frame asks again
        }
        loop_.remove(timer_);
        due_ = when;
        timer_ = loop_.add_timer(std::chrono::ceil<std::chrono::milliseconds>(when - now),
                                 std::chrono::milliseconds{0}, [this] {
                                     timer_ = 0;
                                     redraw_();
                                 });
    }

    core::EventLoop& loop_;
    std::function<void()> redraw_;
    core::EventLoop::SourceId timer_{0};
    Clock::time_point due_;
};

}  // namespace

int main(int argc, char** argv) {
    core::give_back_large_blocks();  // before any thread: decoded photos go back to the system
    const StartupTrace startup;
    startup.mark("main");

    const std::expected<nordend::app::CliArgs, std::string> parsed =
        nordend::app::parse_args(argc, argv);
    if (!parsed) {
        std::fprintf(stderr, "nordend: %s\n%s", parsed.error().c_str(), nordend::app::kUsage);
        return 2;
    }
    const nordend::app::CliArgs& args = *parsed;

    switch (args.command) {
        case nordend::app::Command::version:
            std::puts("nordend " NORDEND_VERSION);
            return 0;
        case nordend::app::Command::help:
            std::fputs(nordend::app::kUsage, stdout);
            return 0;
        case nordend::app::Command::about: {
            const std::filesystem::path path =
                args.config_path.empty() ? core::default_config_path() : args.config_path;
            const core::ConfigResult loaded = core::load_config(path);
            const nordend::app::SoftwareRenderSource source =
                apply_software_render(args.software, loaded.config.render.software);
            return print_about(source);
        }
        case nordend::app::Command::set_file_chooser:
            return change_file_chooser(true);
        case nordend::app::Command::unset_file_chooser:
            return change_file_chooser(false);
        case nordend::app::Command::set_file_manager:
            return change_file_manager(true);
        case nordend::app::Command::unset_file_manager:
            return change_file_manager(false);
        case nordend::app::Command::check_config:
        case nordend::app::Command::window:
            break;
    }

    // Before any thread: the environment is changed.
    std::string startup_token = take_activation_token();
    log::init_from_env();

    const bool pick = args.pick.asked;
    const nordend::app::PickArgs& pick_args = args.pick;
    const bool test_scene = args.test_scene;
    const bool reveal = args.reveal;
    const bool reveal_details = args.reveal_details;
    const std::vector<std::filesystem::path>& reveal_items = args.reveal_items;
    const std::filesystem::path& start_dir = args.start_dir;
    const bool normal_window =
        args.command == nordend::app::Command::window && !pick && !reveal && !test_scene;

    const auto try_activate_existing = [&] -> bool {
        std::vector<std::filesystem::path> open_paths;
        if (!start_dir.empty()) {
            open_paths.push_back(resolve_open_folder(start_dir));
        }
        const platform::ActivateResult handoff =
            platform::activate_existing(open_paths, startup_token);
        if (handoff.status == platform::ActivateStatus::activated) {
            log::debug("activate: handed off to running window");
            return true;
        }
        if (handoff.status == platform::ActivateStatus::failed) {
            log::warn("activate: existing window did not answer ({}); opening a new window",
                      handoff.reason);
        } else {
            log::debug("activate: no running window ({}); opening a new window", handoff.reason);
        }
        return false;
    };

    // Fast path for explicit --activate: skips config.toml, translations, Wayland, GL, and fonts.
    if (normal_window && args.activate && try_activate_existing()) {
        return 0;
    }

    std::filesystem::path config_path = args.config_path;
    if (config_path.empty()) {
        config_path = core::default_config_path();
    }
    const core::ConfigResult config_result = core::load_config(config_path);
    if (args.command == nordend::app::Command::check_config) {
        return check_config(config_path, config_result);
    }

    // Config-driven hand-off ([window] activate_existing = true): still before translations,
    // Wayland, GL, and fonts.
    if (normal_window && !args.activate && !args.new_window &&
        config_result.config.window.activate_existing && try_activate_existing()) {
        return 0;
    }

    core::init_translations();
    log::info("nordend {}", NORDEND_VERSION);
    if (config_result.from_file && config_result.from_overlay) {
        log::info("config: {} + {}", config_path.string(),
                  core::settings_overlay_path(config_path).string());
    } else if (config_result.from_file) {
        log::info("config: {}", config_path.string());
    } else if (config_result.from_overlay) {
        log::info("config: {}", core::settings_overlay_path(config_path).string());
    } else {
        log::info("config: {} not used, defaults in use", config_path.string());
    }
    for (const std::string& problem : config_result.problems) {
        log::warn("config: {}", problem);
    }
    if (!fs::set_collation("")) {
        log::warn("sorting: the locale's collation is not installed, names sort as in C");
    }
    const core::Config& config = config_result.config;
    // Still single-threaded: set LIBGL_ALWAYS_SOFTWARE before EGL initializes and before any
    // worker thread reads the environment.
    const nordend::app::SoftwareRenderSource software_source =
        apply_software_render(args.software, config.render.software);
    if (software_source != nordend::app::SoftwareRenderSource::none) {
        log::info("render: software mode ({})",
                  nordend::app::software_render_source_label(software_source));
    }

    try {
        // Before any other thread exists, so every thread inherits the blocked signals.
        const SignalFd signals;
        core::EventLoop loop;
        // Set once the browser exists: what it holds, for the memory report.
        std::function<std::vector<std::string>()> memory_lines;
        loop.add_fd(signals.fd(), POLLIN, [&](short /*revents*/) {
            signalfd_siginfo info{};
            if (read(signals.fd(), &info, sizeof info) != sizeof info) {
                return;
            }
            if (info.ssi_signo == SIGPIPE) {
                return;  // a clipboard reader went away: the write already failed with EPIPE
            }
            if (info.ssi_signo == SIGUSR1) {
                // A development report (ROADMAP 6.3b): pkill -USR1 nordend.
                for (const std::string& line : core::describe(core::read_memory_report())) {
                    log::info("memory: {}", line);
                }
                for (const std::string& line :
                     memory_lines ? memory_lines() : std::vector<std::string>{}) {
                    log::info("memory: {}", line);
                }
                return;
            }
            log::info("signal received, closing");
            loop.quit(0);
        });

        // How Nordend was left (ROADMAP 7.5a). Loaded before Wayland/EGL so the startup folder
        // can begin watching and reading in parallel with display and font initialization.
        // The file chooser keeps its own (picker.toml beside it): its folder and view are not
        // Nordend's, and the first time it shows the grid.
        const std::filesystem::path main_state_path = views::default_state_path();
        std::filesystem::path picker_state_path = main_state_path;
        if (!picker_state_path.empty()) {
            picker_state_path.replace_filename("picker.toml");
        }
        const std::filesystem::path& state_path = pick ? picker_state_path : main_state_path;
        const std::filesystem::path& other_state_path = pick ? main_state_path : picker_state_path;
        views::StateResult remembered = views::load_state(state_path);
        for (const std::string& problem : remembered.problems) {
            log::warn("state: {}", problem);
        }
        const views::State other_state =
            other_state_path.empty() ? views::State{} : views::load_state(other_state_path).state;
        remembered.state.extra_trashes =
            views::merge_extra_trashes(remembered.state.extra_trashes, other_state.extra_trashes);
        const views::State on_disk = remembered.state;  // what a write merges against
        if (std::error_code missing; pick && !std::filesystem::exists(state_path, missing)) {
            remembered.state.mode = views::State::Mode::grid;
        }

        std::shared_ptr<const fs::MimeDatabase> mime;
        if (!test_scene) {
            mime = fs::MimeDatabase::load();
        }
        views::StartupPreload preload_plan;
        if (normal_window) {
            std::error_code cwd_error;
            const std::filesystem::path cwd = (!start_dir.empty() && !start_dir.is_absolute())
                                                  ? std::filesystem::current_path(cwd_error)
                                                  : std::filesystem::path{};
            const char* home = std::getenv("HOME");  // NOLINT(concurrency-mt-unsafe): one thread
            preload_plan = views::plan_startup_preload(
                start_dir, remembered.state, config.view.per_folder, mime.get(),
                cwd_error ? std::filesystem::path{} : cwd,
                home != nullptr ? std::filesystem::path{home} : std::filesystem::path{},
                fs::read_proc_file("/proc/self/mountinfo"));
        }

        core::WorkerPool pool{loop};
        fs::DirectoryWatcher watcher{loop};
        if (!preload_plan.directory.empty()) {
            fs::DirectoryModel::preload(pool, watcher, std::move(preload_plan.directory),
                                        {.mime = mime}, preload_plan.order);
        }

        ui::Display display;
        startup.mark("display");
        ui::EglContext egl{display};
        startup.mark("egl");
        ui::FontSystem fonts{config.font.family, config.font.monospace};
        startup.mark("fonts");
        theme::Theme theme{theme::default_colors_path()};
        theme.set_syntax(config.syntax);
        theme.watch(loop);
        // Without colors.toml or GTK's colours, the desktop's light/dark and accent (ROADMAP 7.4).
        std::unique_ptr<platform::DesktopPortal> portal;
        const auto follow_desktop = [&] {
            if (!portal->available()) {
                return;
            }
            const platform::Appearance& appearance = portal->appearance();
            theme::Desktop desktop{.dark = appearance.dark, .accent = std::nullopt};
            if (appearance.accent) {
                const auto [r, g, b] = *appearance.accent;
                desktop.accent = ui::Color{static_cast<float>(r), static_cast<float>(g),
                                           static_cast<float>(b), 1.0F};
            }
            theme.set_desktop(desktop);
        };
        portal = std::make_unique<platform::DesktopPortal>(loop, follow_desktop);
        follow_desktop();
        startup.mark("portal");
        std::string window_title = "Nordend";
        if (!pick_args.title.empty()) {
            window_title = pick_args.title;
        } else if (pick && pick_args.pick.save) {
            window_title =
                pick_args.pick.files.size() > 1 ? core::tr("Save Files") : core::tr("Save File");
        } else if (pick && pick_args.pick.folders) {
            window_title = core::tr("Choose a Folder");
        } else if (pick) {
            window_title =
                pick_args.pick.multiple ? core::tr("Choose Files") : core::tr("Choose a File");
        }
        auto window_owner = std::make_unique<ui::Window>(
            display, egl, fonts,
            ui::WindowOptions{
                .title = window_title,
                .app_id = "nordend",
                .width = remembered.state.window_width,
                .height = remembered.state.window_height,
                .maximized = remembered.state.maximized,
                .background = theme.palette().surface,
                // Nordend's own header (ROADMAP 3⅞) unless config.toml asks for the
                // compositor's title bar.
                .force_client_decorations =
                    client_decorations_forced() ||
                    config.window.title_bar == core::Config::Window::TitleBar::integrated,
                .frame = true,
                .background_opacity = config.window.background_opacity,
                .corner_radius = static_cast<float>(config.window.corner_radius)});
        ui::Window& window = *window_owner;
        platform::ShareSession share_session{!pick && !test_scene};
        bool disconnect_on_quit = config.network.disconnect_on_quit;
        bool notify_long_operations = config.notifications.long_operations;
        const auto keep_share_for_entries = [&](const std::filesystem::path& directory,
                                                const std::vector<fs::Entry>& files) {
            std::vector<std::filesystem::path> paths;
            paths.reserve(files.size() + 1);
            paths.push_back(directory);
            for (const fs::Entry& file : files) {
                paths.push_back(directory / file.name);
            }
            share_session.keep_for_paths(paths);
        };
        window.set_zoom(config.font.zoom());  // [font] size: the whole interface follows it
        startup.mark("window");
        if (std::string_view parent{pick_args.parent}; parent.starts_with("wayland:")) {
            parent.remove_prefix(8);
            if (window.set_parent(std::string{parent})) {
                log::info("pick: over the application's window");
            } else {
                log::info("pick: the compositor has no xdg-foreign: a window of its own");
            }
        }
        ui::Seat seat{display};
        seat.set_multi_click(std::chrono::milliseconds{config.pointer.double_click_ms},
                             static_cast<float>(config.pointer.double_click_distance));
        display.attach(loop);
        seat.attach(loop);

        // Pictures are made by the engines in their cages (ROADMAP 2b, 3a), never here.
        {
            auto registry = std::make_shared<const engines::Registry>(
                engines::Registry::load(engines::default_directory(), engines::locate_program));
            isolate::use_engines(*registry);
            engines::set_installed(std::move(registry));
        }
        // Nordend's icon in the desktop's accent (ROADMAP 9.2), written on a worker.
        bool follow_accent = config.icon.follow_accent;
        theme::AppIconKeeper app_icon{pool, theme::default_app_icon_place()};
        const auto update_icon = [&] {
            app_icon.follow(follow_accent ? theme.accent() : std::nullopt);
        };
        theme.set_change_handler([&] {
            window.set_background(theme.palette().surface);
            update_icon();
        });
        update_icon();
        ui::IconSet icons{fonts};
        ui::Activation activation{display, loop};
        ui::Clipboard clipboard{display, loop};  // before the browser that uses it
        // Before columns, whose destructor cancels mounts and drops folder callbacks.
        std::unique_ptr<platform::LazyGvfs> gvfs;
        std::unique_ptr<platform::UsbDevices> usb_devices;
        // The column view and the grid (ROADMAP 4.2, 4.4), unless the renderer test scene was
        // asked for.
        std::unique_ptr<views::Browser> columns;
        window.set_close_handler([&] {
            if (columns) {
                columns->request_quit();
                return;
            }
            log::info("window closed");
            loop.quit(0);
        });
        window.set_context_lost_handler([&] {
            if (columns) {
                columns->on_context_lost();
            }
        });
        window.set_context_lost_fatal_handler([&] {
            if (columns && columns->transfers_pending() > 0) {
                log::error("GL: closing with {} pending transfer(s) stopped",
                           columns->transfers_pending());
            }
            loop.quit(1);
        });
        const ScrollBarWake scroll_bar_wake{loop, [&] { window.request_redraw(); }};
        views::ScrollBar::set_always_visible(config.view.scrollbar_always_visible);
        std::shared_ptr<thumbs::Cache> thumbnail_cache;
        // The home folder as the sidebar has it ($HOME) and with its links resolved.
        std::vector<std::filesystem::path> homes;
        if (const char* home = std::getenv("HOME");  // NOLINT(concurrency-mt-unsafe): startup
            home != nullptr && home[0] == '/') {
            homes.emplace_back(home);
            if (const std::filesystem::path real = start_folder({}); real != homes.front()) {
                homes.push_back(real);
            }
        }
        // A bookmark's "Choose Folder…": Nordend's own folder chooser, one at a time.
        std::unique_ptr<platform::ProgramOutput> folder_chooser;
        // Files open with their default applications (ROADMAP 6.1); before the config's watcher,
        // which changes its terminal.
        std::unique_ptr<platform::Opener> opener;
        // config.toml and settings.toml are followed while Nordend runs: the double click, the
        // corners, the text size and the terminal change at once, the font families and [render]
        // software at the next start (`config` keeps the ones in use).
        std::unique_ptr<core::ConfigWatcher> config_watcher;
        bool software_restart_logged = false;
        // The settings panel's changes to settings.toml, written on the pool one after another in
        // the order they were made. On quit the rest is written before Nordend exits.
        using SettingsWrite = std::function<std::expected<void, std::string>()>;

        struct SettingsInFlight {
            std::mutex mutex;
            bool taken_back = false;  // quitting: written again on the main thread
            SettingsWrite write;
        };

        std::deque<SettingsWrite> settings_writes;
        std::shared_ptr<SettingsInFlight> settings_in_flight;
        bool settings_writing = false;
        bool quitting = false;
        std::function<void()> next_settings_write = [&] {
            if (quitting || settings_writing || settings_writes.empty()) {
                return;
            }
            settings_writing = true;
            settings_in_flight = std::make_shared<SettingsInFlight>();
            settings_in_flight->write = std::move(settings_writes.front());
            settings_writes.pop_front();
            pool.submit(
                core::Priority::visible,
                [job = settings_in_flight](
                    const core::CancelToken&) -> std::expected<void, std::string> {
                    const std::scoped_lock lock{job->mutex};
                    if (job->taken_back) {
                        return {};
                    }
                    return job->write();
                },
                [&](const std::expected<void, std::string>& written) {
                    settings_writing = false;
                    settings_in_flight.reset();
                    if (!written) {
                        log::warn("settings: {}", written.error());
                        columns->show_message(written.error(), true);
                    }
                    if (settings_writes.empty()) {
                        columns->refresh_settings();
                    }
                    next_settings_write();
                });
        };
        const auto write_settings = [&](SettingsWrite write) {
            settings_writes.push_back(std::move(write));
            next_settings_write();
        };
        // The user's scripts in the context menu (issue #26), followed live; never in the file
        // chooser.
        std::unique_ptr<fs::ScriptsWatcher> scripts;
        // [terminal] as Environment::configured_terminal wants it: the program, then its options.
        const auto configured_terminal = [](const core::Config& from) {
            std::vector<std::string> line;
            if (!from.terminal.program.empty()) {
                line.push_back(from.terminal.program);
                line.insert(line.end(), from.terminal.args.begin(), from.terminal.args.end());
            }
            return line;
        };
        // config.toml's [[action]] entries in the context menu; never in the file chooser.
        const auto give_actions = [&](const core::Config& from) {
            if (!columns || !opener || pick) {
                return;
            }
            columns->set_actions(from.actions, [&](const core::Config::Action& action,
                                                   std::vector<std::filesystem::path> files,
                                                   const std::filesystem::path& directory) {
                share_session.keep_for_paths(files);
                share_session.keep_for_paths({&directory, 1});
                opener->run_action(action, std::move(files), directory);
            });
        };
        const auto apply_config = [&](const core::Config& fresh) {
            disconnect_on_quit = fresh.network.disconnect_on_quit;
            notify_long_operations = fresh.notifications.long_operations;
            window.set_background_opacity(fresh.window.background_opacity);
            window.set_corner_radius(static_cast<float>(fresh.window.corner_radius));
            window.set_zoom(fresh.font.zoom());
            seat.set_multi_click(std::chrono::milliseconds{fresh.pointer.double_click_ms},
                                 static_cast<float>(fresh.pointer.double_click_distance));
            follow_accent = fresh.icon.follow_accent;
            update_icon();
            theme.set_syntax(fresh.syntax);  // redrawn through its change handler
            if (opener) {
                opener->set_terminal(configured_terminal(fresh));
                opener->set_programs(fresh.open.programs);
            }
            if (thumbnail_cache) {
                thumbnail_cache->set_skipped(thumbnail_skips(fresh.thumbnails, homes));
            }
            if (views::ScrollBar::always_visible() != fresh.view.scrollbar_always_visible) {
                views::ScrollBar::set_always_visible(fresh.view.scrollbar_always_visible);
                window.request_redraw();
            }
            if (columns) {
                if (!pick) {
                    columns->set_per_folder(fresh.view.per_folder);
                }
                columns->set_alternate_rows(fresh.view.alternate_rows);
                columns->set_split_new_tabs(fresh.view.split_view);
                columns->set_open_on_drag(fresh.view.open_on_drag);
                columns->set_sidebar_tree(fresh.sidebar.tree);
                columns->set_sidebar_rules(sidebar_rules(fresh.sidebar));
            }
            give_actions(fresh);
            if (!software_restart_logged && fresh.render.software != config.render.software) {
                software_restart_logged = true;
                log::info("config: [render] software takes effect at the next start");
            }
        };
        // Writes state.toml as things change; the window's size is the one it has when neither
        // maximized, fullscreen nor tiled, so a maximized window comes back to it.
        views::StateKeeper keeper{loop, pool, state_path, on_disk};
        std::int32_t restored_width = remembered.state.window_width;
        std::int32_t restored_height = remembered.state.window_height;
        const auto note_state = [&] {
            const ui::WindowState& shown = window.state();
            if (!shown.maximized && !shown.fullscreen && !shown.tiled_left && !shown.tiled_right &&
                !shown.tiled_top && !shown.tiled_bottom) {
                restored_width = window.width();
                restored_height = window.height();
            }
            views::State state = columns->state();
            state.window_width = restored_width;
            state.window_height = restored_height;
            state.maximized = shown.maximized;
            keeper.note(state);
        };
        if (!test_scene) {
            thumbnail_cache =
                std::make_shared<thumbs::Cache>(thumbs::default_root(), "nordend-" NORDEND_VERSION);
            thumbnail_cache->set_skipped(thumbnail_skips(config.thumbnails, homes));
            columns = std::make_unique<views::Browser>(
                loop, pool, watcher, mime, [&] { window.request_redraw(); },
                [&](ui::CursorShape shape) { seat.set_cursor(shape); }, thumbnail_cache);
            platform::Environment environment = platform::Environment::from_environment();
            environment.configured_terminal = configured_terminal(config);
            opener = std::make_unique<platform::Opener>(
                loop, pool, mime, std::move(environment),
                [&](std::string message, bool error) {
                    columns->show_message(std::move(message), error);
                },
                [&](std::function<void(std::string)> done) {
                    activation.request(display.seat(), seat.input_serial(), window.surface(),
                                       std::move(done));
                },
                &watcher.probes());
            opener->set_programs(config.open.programs);
            if (!pick) {
                columns->set_per_folder(config.view.per_folder);
            }
            columns->set_alternate_rows(config.view.alternate_rows);
            columns->set_split_new_tabs(config.view.split_view);
            columns->set_open_on_drag(config.view.open_on_drag);
            columns->set_sidebar_tree(config.sidebar.tree);
            columns->set_sidebar_rules(sidebar_rules(config.sidebar));
            // A program without its execute bit: Nordend's card asks before it runs.
            opener->set_ask_to_run(
                [&](const std::filesystem::path& program, std::function<void()> allow_and_run) {
                    columns->ask_to_run(program, std::move(allow_and_run));
                });
            if (pick) {
                columns->set_pick(
                    pick_args.pick,
                    [&](const views::Browser::Picked& picked) {
                        share_session.keep_for_paths(picked.paths);
                        if (!print_choice(picked)) {
                            log::error("pick: cannot write the choice");
                            loop.quit(2);
                            return;
                        }
                        log::info("pick: {} chosen", picked.paths.size());
                        loop.quit(0);
                    },
                    [&] {
                        log::info("pick: cancelled");
                        loop.quit(0);  // nothing printed: 1 is for errors
                    });
            } else {
                columns->set_open_handler(
                    [&](const std::filesystem::path& directory, std::vector<fs::Entry> files) {
                        keep_share_for_entries(directory, files);
                        opener->open(directory, std::move(files));
                    });
            }
            columns->set_open_with_handlers(
                [&](const std::filesystem::path& directory, fs::Entry entry,
                    std::function<void(views::Browser::AppChoices)> done) {
                    opener->choices(directory, std::move(entry),
                                    [done = std::move(done)](platform::AppChoices found) {
                                        views::Browser::AppChoices out;
                                        out.mime = std::move(found.mime);
                                        out.apps.reserve(found.apps.size());
                                        for (platform::AppChoice& app : found.apps) {
                                            out.apps.push_back({.id = std::move(app.id),
                                                                .name = std::move(app.name),
                                                                .is_default = app.is_default});
                                        }
                                        done(std::move(out));
                                    });
                },
                [&](const std::filesystem::path& directory, std::vector<fs::Entry> files,
                    std::string app_id) {
                    keep_share_for_entries(directory, files);
                    opener->open(directory, std::move(files), std::move(app_id));
                });
            if (!pick) {
                columns->set_default_app_handler([&](std::string mime_type, std::string app_id) {
                    opener->set_default(std::move(mime_type), std::move(app_id));
                });
            }
            // No panel when settings.toml is config.toml itself: it would rewrite or remove it.
            if (!pick && !config_path.empty() && !core::settings_overlay_is_config(config_path)) {
                const std::filesystem::path settings_path =
                    core::settings_overlay_path(config_path);
                columns->set_settings({
                    .config_file = config_path,
                    .settings_file = settings_path,
                    .load = [&] { return core::load_settings_snapshot(config_path); },
                    .set =
                        [&write_settings, settings_path](core::ConfigKeyId id,
                                                         core::SettingValue value) {
                            write_settings([settings_path, id, value = std::move(value)] {
                                return core::set_setting(settings_path, id, value);
                            });
                        },
                    .unset =
                        [&write_settings, settings_path](core::ConfigKeyId id) {
                            write_settings([settings_path, id] {
                                return core::unset_setting(settings_path, id);
                            });
                        },
                    .reset_all =
                        [&write_settings, settings_path] {
                            write_settings(
                                [settings_path] { return core::reset_settings(settings_path); });
                        },
                    .open_file = {},
                });
            }
            columns->set_terminal_handler([&](const std::filesystem::path& directory) {
                share_session.keep_for_paths({&directory, 1});
                opener->open_terminal(directory);
            });
            give_actions(config);
            if (!pick) {
                scripts = std::make_unique<fs::ScriptsWatcher>(
                    loop, pool, watcher, fs::default_scripts_folder(),
                    [&](const fs::ScriptsFound& found) {
                        for (const std::string& problem : found.problems) {
                            log::warn("{}", problem);
                        }
                        columns->set_scripts(
                            found.scripts,
                            [&](const fs::Script& script, std::vector<std::filesystem::path> files,
                                const std::filesystem::path& directory) {
                                share_session.keep_for_paths(files);
                                share_session.keep_for_paths({&directory, 1});
                                opener->run_script(script, std::move(files), directory);
                            });
                    });
                // This very program as the chooser: `nordend --pick --folders START`, a window of
                // its own, printing the folder chosen as a file:// URI.
                columns->set_folder_chooser([&](const std::filesystem::path& start,
                                                std::function<void(std::filesystem::path)> chosen) {
                    if (folder_chooser && folder_chooser->running()) {
                        return;  // one is open already
                    }
                    std::error_code error;
                    const std::filesystem::path self =
                        std::filesystem::read_symlink("/proc/self/exe", error);
                    folder_chooser = std::make_unique<platform::ProgramOutput>(
                        loop, [&, chosen = std::move(chosen)](const std::string& output,
                                                              int /*wait_status*/) {
                            std::string_view lines{output};
                            while (!lines.empty()) {
                                const std::size_t end = std::min(lines.find('\n'), lines.size());
                                if (const std::optional<std::filesystem::path> folder =
                                        views::path_from_uri(lines.substr(0, end))) {
                                    chosen(*folder);
                                    break;
                                }
                                lines.remove_prefix(std::min(end + 1, lines.size()));
                            }
                        });
                    const std::vector<std::string> chooser_args =
                        nordend::app::folder_chooser_args(args, core::tr("Choose Folder"), start);
                    if (error || !folder_chooser->start(self, chooser_args)) {
                        folder_chooser.reset();
                        columns->show_message(core::tr("The folder chooser could not start"), true);
                    }
                });
            }
            columns->set_quit_handler([&] {
                log::info("quit");
                loop.quit(0);
            });
            if (clipboard.available()) {
                columns->set_system_clipboard({
                    .offer =
                        [&](std::vector<views::SystemClipboard::Format> formats) {
                            clipboard.offer(std::move(formats), seat.input_serial());
                        },
                    .clear = [&] { clipboard.clear(seat.input_serial()); },
                    .owned = [&] { return clipboard.owned(); },
                    .generation = [&] { return clipboard.generation(); },
                    .types = [&] { return clipboard.types(); },
                    .read =
                        [&](const std::string& type, views::SystemClipboard::Done done) {
                            clipboard.read(type, std::move(done));
                        },
                    .receive = [&](const std::string& type) { return clipboard.receive(type); },
                });
                clipboard.set_lost_handler([&] { columns->clipboard_lost(); });
                // Drag and drop (ROADMAP 7.1) on the same wl_data_device.
                columns->set_drag_and_drop({
                    .start =
                        [&](std::vector<views::DragAndDrop::Format> formats) {
                            wl_surface* const icon = window.make_drag_icon(
                                views::Browser::kDragIconWidth, views::Browser::kDragIconHeight,
                                [&](ui::Renderer& renderer, const ui::Rect& bounds) {
                                    columns->draw_drag_icon(renderer, bounds, theme.palette(),
                                                            icons);
                                });
                            seat.set_dragging(clipboard.available());
                            clipboard.start_drag(std::move(formats), window.surface(), icon,
                                                 seat.input_serial());
                        },
                    .cancel = [&] { clipboard.cancel_drag(); },
                    .types = [&] { return clipboard.drop_types(); },
                    .source_actions = [&] { return clipboard.drop_source_actions(); },
                    .action = [&] { return clipboard.drop_action(); },
                    .accept =
                        [&](const std::optional<std::string>& type, std::uint32_t actions,
                            std::uint32_t preferred) {
                            clipboard.accept_drop(type, actions, preferred);
                        },
                    .read =
                        [&](std::uint64_t drop, const std::string& type,
                            views::DragAndDrop::Done done) {
                            clipboard.read_drop(drop, type, std::move(done));
                        },
                    .receive =
                        [&](std::uint64_t drop, const std::string& type) {
                            return clipboard.receive_drop(drop, type);
                        },
                    .finish = [&](std::uint64_t drop,
                                  bool taken) { clipboard.finish_drop(drop, taken); },
                    .modifiers = [&] { return seat.modifiers(); },
                });
                clipboard.set_drop_handler([&](const ui::DropEvent& surface_event) {
                    // Surface-local: past the frame's margin, then zoomed.
                    columns->drop_event(window.content_map().to_content(surface_event));
                });
                clipboard.set_drag_end_handler([&](bool dropped) {
                    seat.set_dragging(false);
                    window.drop_drag_icon();
                    columns->drag_ended(dropped);
                });
            }
            columns->apply(remembered.state);
            if (pick) {
                // picker.toml keeps the chooser's own folder and view; the sidebar is Nordend's.
                columns->set_sidebar_menu(other_state.sidebar_menu);
            }
            // Without a folder (Super+E) the tabs come back as they were left; with one
            // (xdg-open) a single tab on it (ROADMAP 9.1d); with --reveal ("Show in Folder",
            // issue #16) a tab for each folder of the items, them selected.
            if (reveal) {
                columns->open(start_folder({}));  // where it starts, if no item's folder is there
                columns->show_items(reveal_items, reveal_details, true);
            } else if (!start_dir.empty() ||
                       !columns->restore_tabs(remembered.state.tabs, remembered.state.shown_tab,
                                              {.folder = start_folder({}), .opened = [&keeper] {
                                                   keeper.opened_without_tabs();
                                               }})) {
                columns->open(start_folder(start_dir));
                columns->split_first_tab();
                keeper.opened_without_tabs();
            }
            watcher.drop_preload();
            memory_lines = [&columns] { return columns->memory_lines(); };
        }
        // The sidebar's places, kept current as things are mounted and bookmarked (ROADMAP 5.9),
        // with the disks udisks2 knows, mounted or not (ROADMAP 7.3).
        std::unique_ptr<fs::PlacesWatcher> places;
        std::unique_ptr<platform::Udisks> udisks;
        std::unique_ptr<platform::SystemdMounts> systemd_mounts;
        std::unique_ptr<platform::SleepInhibitor> sleep_inhibitor;
        bool window_drawn = false;
        bool pending_present = false;
        const auto present_window = [&window_drawn, &pending_present, &startup_token, &activation,
                                     &window](const std::string& token) {
            if (window_drawn) {
                activation.activate(token, window.surface());
                return;
            }
            if (!token.empty() || startup_token.empty()) {
                startup_token = token;
            }
            pending_present = true;
        };
        platform::Notifier notifier{loop};
        if (columns) {
            sleep_inhibitor = std::make_unique<platform::SleepInhibitor>(loop);
            columns->set_working_handler([&sleep_inhibitor](bool working) {
                if (sleep_inhibitor) {
                    sleep_inhibitor->set_active(working);
                }
            });
            columns->set_operations_done_handler(
                [&](const views::Browser::OperationsDone& operations) {
                    if (!notify_long_operations || window.state().activated ||
                        operations.time < kLongOperation) {
                        return;
                    }
                    if (operations.quitting) {
                        notifier.show(done_notification(operations));
                        return;
                    }
                    notifier.show(done_notification(operations),
                                  [present_window, &columns,
                                   result = operations.result](const std::string& token) {
                                      present_window(token);
                                      if (result && columns) {
                                          columns->show_operation_result(*result);
                                      }
                                  });
                });
            const auto show_places = [&] {
                if (places && !places->places().empty()) {
                    std::vector<fs::Place> list =
                        udisks ? platform::with_volumes(places->places(), udisks->volumes())
                               : places->places();
                    if (usb_devices) {
                        list = platform::with_usb_devices(std::move(list), usb_devices->devices());
                    }
                    list = columns->with_typed_shares(std::move(list));
                    if (gvfs) {
                        list = gvfs->apply(std::move(list));
                    }
                    if (usb_devices) {
                        usb_devices->set_mounted_devices(platform::mounted_usb_devices(list));
                    }
                    columns->set_places(std::move(list));
                }
            };
            gvfs = std::make_unique<platform::LazyGvfs>(loop, show_places);
            views::NetworkShares shares =
                nordend::app::make_network_shares(*gvfs, &pool, pick ? nullptr : &share_session);
            shares.refresh = show_places;
            shares.probe_phone = [&usb_devices](const std::filesystem::path& path,
                                                std::function<void(bool)> done) {
                return usb_devices ? usb_devices->probe_path(path, std::move(done)) : false;
            };
            columns->set_network_shares(std::move(shares));
            places = std::make_unique<fs::PlacesWatcher>(
                loop, pool, fs::PlaceSources::from_environment(), show_places);
            udisks = std::make_unique<platform::Udisks>(loop, show_places);
            usb_devices = std::make_unique<platform::UsbDevices>(loop, pool, show_places);
            window.set_activated_handler([&usb_devices, &notifier](bool activated) {
                if (!activated) {
                    return;
                }
                notifier.close_after(std::chrono::milliseconds{500});
                if (usb_devices) {
                    usb_devices->recheck_gone();
                }
            });
            systemd_mounts = std::make_unique<platform::SystemdMounts>(
                loop,
                [](const std::vector<fs::FstabMount>& mounts) { fs::set_systemd_mounts(mounts); });
            if (udisks->available()) {
                columns->set_devices({
                    .mount =
                        [&](const std::string& volume, views::Devices::Mounted done) {
                            udisks->mount(volume, std::move(done));
                        },
                    .unmount =
                        [&](const std::string& volume, views::Devices::Done done) {
                            udisks->unmount(volume, std::move(done));
                        },
                    .eject =
                        [&](const std::string& volume, views::Devices::Done done) {
                            udisks->eject(volume, std::move(done));
                        },
                    .mount_image =
                        [&](const std::filesystem::path& image, views::Devices::Mounted done) {
                            udisks->mount_image(image, std::move(done));
                        },
                    .unlock =
                        [&](const std::string& volume, std::string_view passphrase,
                            views::Devices::Unlocked done) {
                            udisks->unlock(volume, passphrase, std::move(done));
                        },
                    .lock =
                        [&](const std::string& encrypted, views::Devices::Done done) {
                            udisks->lock(encrypted, std::move(done));
                        },
                });
            }
            show_places();
            columns->set_places_reload([&places] { places->reload(); });
        }

        // Nordend's own title bar where the compositor draws none (ROADMAP 7.4).
        views::TitleBar title_bar{
            {.move = [&] { window.move(display.seat(), seat.input_serial()); },
             .resize =
                 [&](ui::Edge edge) { window.resize(display.seat(), seat.input_serial(), edge); },
             .minimize = [&] { window.minimize(); },
             .toggle_maximized = [&] { window.toggle_maximized(); },
             .window_menu =
                 [&](float x, float y) {
                     const ui::ContentMap map = window.content_map();
                     window.show_window_menu(display.seat(), seat.input_serial(), map.to_surface(x),
                                             map.to_surface(y));
                 },
             .close = [&] { window.close(); }},
            [&] { window.request_redraw(); },
            [&](ui::CursorShape shape) { seat.set_cursor(shape); }};
        if (columns) {
            // Integrated into the Browser's header: it says where a press moves the window.
            title_bar.set_integrated(
                [&](float x, float y) { return columns->window_drag_at(x, y); });
        }
        bool bar_has_pointer = false;  // the content heard a leave when the bar took the pointer
        bool content_pressed = false;  // a press in the content keeps the pointer there

        std::string last_key = "Press a key (Ctrl+Q quits)";
        seat.set_key_handler([&](const ui::KeyEvent& event) {
            if (event.modifiers.ctrl && (event.keysym == XKB_KEY_q || event.keysym == XKB_KEY_Q)) {
                if (columns) {
                    columns->request_quit();
                    return;
                }
                log::info("quit requested");
                loop.quit(0);
                return;
            }
            if (columns) {
                columns->key(event, views::Browser::Clock::now());
                return;
            }
            last_key = describe(event);
            log::debug("key: {}", last_key);
            window.request_redraw();
        });
        // Pointer test (ROADMAP 2.2): a hover/click target and the last pointer event.
        const ui::Rect target{760.0F, 32.0F, 160.0F, 48.0F};
        bool hovered = false;
        int clicks = 0;
        std::string last_pointer = "Move the pointer, click the button, scroll";
        seat.set_pointer_handler([&](const ui::PointerEvent& surface_event) {
            using Kind = ui::PointerEvent::Kind;
            // Surface-local: past the frame's margin, then zoomed.
            const ui::PointerEvent event = window.content_map().to_content(surface_event);
            if (window.client_decorations() && !content_pressed) {
                if (title_bar.pointer(event)) {
                    if (!std::exchange(bar_has_pointer, true) && columns) {
                        columns->pointer({.kind = Kind::leave}, views::Browser::Clock::now());
                    }
                    return;
                }
                bar_has_pointer = false;
            }
            if (event.kind == Kind::press) {
                content_pressed = true;
            } else if (event.kind == Kind::release || event.kind == Kind::leave) {
                content_pressed = false;
            }
            if (columns) {
                columns->pointer(event, views::Browser::Clock::now());
                return;
            }
            const bool inside = event.kind != Kind::leave && event.x >= target.x &&
                                event.x < target.right() && event.y >= target.y &&
                                event.y < target.bottom();
            if (inside != hovered) {
                hovered = inside;
                seat.set_cursor(inside ? ui::CursorShape::pointer : ui::CursorShape::standard);
                window.request_redraw();
            }
            switch (event.kind) {
                case Kind::press:
                    if (inside && event.button == ui::PointerButton::left) {
                        ++clicks;
                    }
                    last_pointer =
                        std::format("press {} \u00d7{} at {:.1f}, {:.1f}",
                                    button_name(event.button), event.click_count, event.x, event.y);
                    break;
                case Kind::scroll:
                    last_pointer =
                        std::format("scroll {:.2f}, {:.2f} px   wheel {:.2f}, {:.2f}{}{}",
                                    event.scroll_x, event.scroll_y, event.wheel_x, event.wheel_y,
                                    event.scroll_finger ? "   (touchpad)" : "",
                                    event.scroll_stop ? "   stop" : "");
                    break;
                case Kind::leave:
                    last_pointer = "pointer left the window";
                    break;
                default:
                    return;  // motion and enter only matter for hover
            }
            log::debug("pointer: {}", last_pointer);
            window.request_redraw();
        });

        // Start timing: the first frame, then the first frame drawn with the folder loaded
        // (listed, its thumbnails made), each when the compositor shows it.
        bool first_drawn = false;
        bool first_shown = false;
        bool ready_drawn = false;
        bool ready_shown = false;
        // Each frame the compositor shows: start timing, and Quick Look's debug line saying when
        // a sharp image reached the screen.
        if (startup.active() || log::enabled(log::Level::debug)) {
            window.set_frame_shown_handler([&] {
                if (columns && columns->quick_look().is_open()) {
                    columns->quick_look().frame_shown(views::QuickLook::Clock::now());
                }
                if (!startup.active()) {
                    return;
                }
                if (first_drawn && !first_shown) {
                    first_shown = true;
                    startup.mark("first-frame-shown");
                }
                if (ready_drawn && !ready_shown) {
                    ready_shown = true;
                    startup.mark("folder-shown");
                    if (startup.quit_when_shown()) {
                        loop.quit(0);
                    }
                }
            });
        }
        window.set_draw_handler([&](ui::Renderer& renderer, const ui::Rect& bounds) {
            const bool ready = !columns || !columns->loading();
            seat.set_cursor_scale(window.scale());  // the xcursor fallback's images follow it
            const theme::Palette& palette = theme.palette();
            ui::Rect content = bounds;
            const bool decorated = window.client_decorations();
            if (decorated) {
                title_bar.set_state(window.state());
                title_bar.set_outside_band(window.content_map().length(window.resize_band()));
                if (title_bar.integrated()) {
                    title_bar.layout(bounds);  // its buttons go over the header, drawn after it
                } else {
                    title_bar.draw(renderer, bounds, palette, icons, window.title());
                }
                content = title_bar.content(bounds);
            }
            if (columns) {
                columns->set_window_header(decorated && title_bar.integrated()
                                               ? std::optional<float>{title_bar.buttons_width()}
                                               : std::nullopt);
            }
            window_drawn = true;
            if (startup.active()) {
                if (!first_drawn) {
                    first_drawn = true;
                    startup.mark("first-draw");
                }
                ready_drawn = ready_drawn || ready;
            }
            if (!startup_token.empty() || pending_present) {
                // Once the first frame is committed (after this draw): the window to the front, as
                // the program that started us asked (a launcher, "Show in Folder").
                pending_present = false;
                loop.post([&activation, &window, token = std::exchange(startup_token, {})] {
                    activation.activate(token, window.surface());
                });
            }
            if (columns) {
                columns->draw(renderer, content, palette, icons, views::Browser::Clock::now());
                if (decorated && title_bar.integrated()) {
                    title_bar.draw(renderer, bounds, palette, icons, window.title());
                }
                if (columns->animating()) {
                    window.request_redraw();  // next frame, paced by the compositor
                }
                note_state();  // every change shows in a frame, so frames are where to look
                return;
            }
            nordend::app::draw_test_scene(renderer, content, palette);
            renderer.draw_box(target,
                              {.fill = hovered ? palette.primary : palette.surface_container_high,
                               .radius = ui::Corners::all(10)});
            renderer.draw_text(std::format("Clicks: {}", clicks), target.x + 16.0F,
                               target.y + 14.0F, 15.0F,
                               hovered ? palette.on_primary : palette.on_surface);
            renderer.draw_text(last_pointer, 32.0F, bounds.bottom() - 56.0F, 14.0F,
                               palette.secondary);
            renderer.draw_text(last_key, 32.0F, bounds.bottom() - 32.0F, 14.0F, palette.tertiary);
        });
        if (!config_path.empty()) {
            config_watcher = std::make_unique<core::ConfigWatcher>(loop, config_path, [&] {
                const core::ConfigResult fresh = core::load_config(config_path);
                for (const std::string& problem : fresh.problems) {
                    log::warn("config: {}", problem);
                }
                if (columns && !settings_writing && settings_writes.empty()) {
                    columns->refresh_settings();  // the panel's own writes refresh it when done
                }
                if ((fresh.config_present && !fresh.from_file) ||
                    (!fresh.from_file && fresh.overlay_present && !fresh.from_overlay)) {
                    log::warn("config: keeping the settings in use");
                    return;
                }
                const std::filesystem::path overlay_path = core::settings_overlay_path(config_path);
                if (fresh.from_file && fresh.from_overlay) {
                    log::info("config: reloaded {} + {}", config_path.string(),
                              overlay_path.string());
                } else if (fresh.from_file) {
                    log::info("config: reloaded {}", config_path.string());
                } else if (fresh.from_overlay) {
                    log::info("config: reloaded {}", overlay_path.string());
                } else {
                    log::info("config: reloaded defaults ({} not used)", config_path.string());
                }
                apply_config(fresh.config);
            });
        }
        // Normal windows register org.freedesktop.Application on the session bus without blocking
        // startup; secondary windows queue behind the owner and take over when it closes.
        std::unique_ptr<platform::ApplicationService> app_service;
        if (normal_window && columns) {
            app_service = std::make_unique<platform::ApplicationService>(
                loop,
                platform::ApplicationHandlers{
                    .on_activate =
                        [present_window](const std::string& token) { present_window(token); },
                    .on_open =
                        [present_window, &columns](const std::vector<std::filesystem::path>& paths,
                                                   const std::string& token) {
                            present_window(token);
                            if (!paths.empty() && columns) {
                                columns->open_or_select_tabs(paths);
                            }
                        },
                    .on_name_changed = {},
                });
        }
        const int code = loop.run();
        quitting = true;
        const bool had_transfers = columns && columns->transfers_pending() > 0;
        if (columns) {
            if (!pick) {
                const std::vector<std::filesystem::path> copied = columns->clipboard_paths();
                if (!copied.empty()) {
                    share_session.keep_for_paths(copied);
                }
            }
            columns->close_settings();
        }
        if (!pick && gvfs) {
            for (const auto& [dbus_id, obj_path] : gvfs->pending_push_mounts()) {
                share_session.keep_mount(dbus_id, obj_path);
            }
        }
        // Tear down watchers and handlers referencing columns/window before closing the window.
        sleep_inhibitor.reset();
        app_service.reset();
        config_watcher.reset();
        scripts.reset();
        folder_chooser.reset();
        opener.reset();
        systemd_mounts.reset();
        usb_devices.reset();
        udisks.reset();
        places.reset();
        columns.reset();
        gvfs.reset();
        window_owner.reset();
        wl_display_flush(display.native());
        notifier.finish(std::chrono::milliseconds{500});
        if (settings_in_flight) {
            // Waits while the pool writes it; writing it again is harmless and keeps the order.
            const std::scoped_lock lock{settings_in_flight->mutex};
            settings_in_flight->taken_back = true;
            settings_writes.push_front(std::move(settings_in_flight->write));
        }
        for (const SettingsWrite& write : settings_writes) {
            if (const std::expected<void, std::string> written = write(); !written) {
                log::warn("settings: {}", written.error());
            }
        }
        keeper.flush();
        if (!pick && !test_scene) {
            const std::vector<platform::SessionShare> to_disconnect = share_session.take_for_quit();
            if (disconnect_on_quit && !had_transfers && !to_disconnect.empty()) {
                platform::disconnect_session_shares(to_disconnect, std::chrono::seconds{2});
            }
        }
        return code;
    } catch (const std::exception& e) {
        log::error("{}", e.what());
        return 1;
    }
}
