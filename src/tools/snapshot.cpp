// nordend-snapshot: renders the test scene (or the column view, or the grid) offscreen and writes
// it as a binary PPM.
//
//   nordend-snapshot [--columns DIR [--reveal PATH] [--keys KEYS] [--thumbnails CACHE]
//                    [--sort FIELDS] [--info-expanded] [--info-width W] [--bench FRAMES]
//                    [--walk FRAMES] [--message TEXT] [--transfer TEXT] [--conflict NAME]
//                    [--memory [--trim] [--default-malloc]]] [--font-size PX] [--csd STATE]
//                    [--desktop LOOK]
//                    <out.ppm>
//                    [logical-width logical-height scale [colors.toml]]
//
// KEYS are pressed in the column view before the snapshot: comma-separated xkb key names with
// optional Ctrl+, Shift+, Alt+ prefixes, e.g. "Down,Shift+Down,Ctrl+Down" (a single letter also
// types itself: "F2,L,a,k,e" renames to "Lake"); "Ctrl+2" switches to
// the grid (then --bench scrolls the grid), "Ctrl+3" the details (--bench scrolls them; --sort
// clicks column titles after the keys: "size", "modified,modified" for newest first); with "space"
// last, Quick Look opens (and --bench scrolls its text page, when it shows one). --thumbnails gives
// the grid a thumbnail cache directory (none by default: icons only, nothing written to ~/.cache).
// The sidebar lists the places of $HOME and $XDG_CONFIG_HOME; "Ctrl+B" hides it, "F6" focuses it.
// --drag NAME presses on the entry NAME of the folder shown and drags it a little (the drag image
// drawn under the pointer); --drop-over X,Y then moves that drag (or, alone, another program's
// drag of files) over the point X,Y, which shows where it would drop.
// --band X1,Y1,X2,Y2 presses at X1,Y1 and moves to X2,Y2 with the button down: a rubber band
// when the press is on empty space.
// --fake-disks adds three disks to the sidebar: "kinetic" (not mounted), "SD card" (mounted on the
// folder shown) and "backup" (locked; refuses every passphrase).
// --message shows TEXT in the status bar as opening a file would ("!TEXT": as an error).
// --transfer shows TEXT as a transfer's progress, 40 % done; --conflict asks about NAME as a
// paste would. --memory prints the memory report (ROADMAP 6.3b) at the end, once the workers'
// results are in; with --trim, after malloc_trim(0) and the time it took. --default-malloc leaves
// glibc's mmap threshold as it is (the app sets it: core::give_back_large_blocks), to compare.
// --actions CONFIG puts the [[action]]s of a config.toml in the context menu (run: logged only).
// --settings CONFIG gives the settings panel that config.toml and the settings.toml beside it
// (changes: logged only); Ctrl+comma in --keys opens it.
// --font-size PX draws the interface as [font] size = PX would (13 = as it is); positions given
// to --drag, --drop-over and --band are then in the zoomed content's pixels.
// --csd draws Nordend's own header (the window's buttons in the path row), as where the
// compositor leaves the title bar to Nordend; STATE is
// comma-separated words: "normal", "maximized", "inactive", "no-minimize", and "hover-close",
// "hover-maximize", "press-close" for the pointer over a button, "framed" for the rounded corners
// and the shadow (ui::WindowFrame) over a grey backdrop, "square" for square corners with it.
// --desktop draws with the palette made from a desktop's look, as without colors.toml under GNOME
// or Plasma: LOOK is "dark" or "light", with an accent after a comma: "dark,#3584e4".
// --gtk draws with the palette made from a gtk.css's colours (and what it imports), as Nordend
// reads the user's; read only.
// --record SCRIPT --frames DIR records a short film after the keys: SCRIPT is comma-separated
// steps, each a key as in KEYS, "type=TEXT" (its letters at once, one frame) or "wait=MS"; a frame
// is drawn every 1/30 s of real time (the animations run as on screen, the workers' results arrive
// between frames) and written to DIR/frame-00001.ppm and on; out.ppm is the last frame. ffmpeg
// turns them into a film.
//
// Uses a surfaceless EGL context (EGL_MESA_platform_surfaceless) and a framebuffer object, so
// it never talks to the compositor and never opens a window: it is how rendering is checked
// without touching the user's screen.

#include <GLES3/gl3.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>
#include <xkbcommon/xkbcommon.h>

#include "nordend/core/config.hpp"
#include "nordend/core/event_loop.hpp"
#include "nordend/core/log.hpp"
#include "nordend/core/memory.hpp"
#include "nordend/core/settings_overlay.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/engines/engines.hpp"
#include "nordend/fs/directory_watcher.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/fs/places.hpp"
#include "nordend/isolate/helpers.hpp"
#include "nordend/platform/opener.hpp"
#include "nordend/preview/preview.hpp"
#include "nordend/theme/desktop.hpp"
#include "nordend/theme/gtk.hpp"
#include "nordend/theme/palette.hpp"
#include "nordend/theme/syntax.hpp"
#include "nordend/thumbs/cache.hpp"
#include "nordend/ui/clipboard.hpp"
#include "nordend/ui/color.hpp"
#include "nordend/ui/icons.hpp"
#include "nordend/ui/offscreen.hpp"
#include "nordend/ui/renderer.hpp"
#include "nordend/ui/seat.hpp"
#include "nordend/ui/text.hpp"
#include "nordend/ui/window.hpp"
#include "nordend/views/browser.hpp"
#include "nordend/views/title_bar.hpp"
#include "test_scene.hpp"

namespace {

namespace log = nordend::log;
namespace core = nordend::core;
namespace engines = nordend::engines;
namespace isolate = nordend::isolate;
namespace preview = nordend::preview;
namespace ui = nordend::ui;
namespace views = nordend::views;

void write_ppm(const std::string& path, std::int32_t width, std::int32_t height,
               std::span<const std::uint8_t> rgba) {
    std::ofstream out{path, std::ios::binary};
    out << "P6\n" << width << ' ' << height << "\n255\n";
    // GL rows go bottom-up; PPM rows go top-down. One write: --record writes 30 a second.
    const auto row_bytes = static_cast<std::size_t>(width) * 4;
    std::vector<char> rgb;
    rgb.reserve(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 3);
    for (std::int32_t y = height - 1; y >= 0; --y) {
        const auto row = rgba.subspan(static_cast<std::size_t>(y) * row_bytes, row_bytes);
        for (std::size_t x = 0; x < row_bytes; x += 4) {
            rgb.push_back(static_cast<char>(row[x]));
            rgb.push_back(static_cast<char>(row[x + 1]));
            rgb.push_back(static_cast<char>(row[x + 2]));
        }
    }
    out.write(rgb.data(), static_cast<std::streamsize>(rgb.size()));
    if (!out) {
        throw std::runtime_error{"cannot write " + path};
    }
}

// Runs the loop until done() holds or two seconds pass.
void run_until(core::EventLoop& loop, const std::function<bool()>& done) {
    const auto check =
        loop.add_timer(std::chrono::milliseconds{1}, std::chrono::milliseconds{1}, [&] {
            if (done()) {
                loop.quit(0);
            }
        });
    const auto limit = loop.add_timer(std::chrono::seconds{2}, std::chrono::milliseconds{0},
                                      [&] { loop.quit(1); });
    loop.run();
    loop.remove(check);
    loop.remove(limit);
}

// Presses on the entry called name in the view shown and moves past the drag threshold; where
// the drag image then is (nullopt: no such entry shown).
std::optional<std::pair<float, float>> drag_entry(views::Browser& browser, const std::string& name,
                                                  float width, float height) {
    const auto hit = [&browser](float x, float y) {
        switch (browser.mode()) {
            case views::Browser::Mode::grid:
                return browser.grid().hit(x, y);
            case views::Browser::Mode::details:
                return browser.details().hit(x, y);
            case views::Browser::Mode::columns:
                break;
        }
        return browser.columns().hit(x, y);
    };
    for (float y = 0.0F; y < height; y += 3.0F) {
        for (float x = 0.0F; x < width; x += 10.0F) {
            const std::optional<views::ViewHit> found = hit(x, y);
            if (!found || !found->entry || found->folder->entries()[*found->entry].name != name) {
                continue;
            }
            const float at_x = x + 30.0F;  // clear of the sidebar's edge
            const float at_y = y + 6.0F;
            using Kind = ui::PointerEvent::Kind;
            const auto now = views::Browser::Clock::now();
            browser.pointer({.kind = Kind::motion, .x = at_x, .y = at_y}, now);
            browser.pointer({.kind = Kind::press,
                             .x = at_x,
                             .y = at_y,
                             .button = ui::PointerButton::left,
                             .click_count = 1},
                            now);
            browser.pointer({.kind = Kind::motion, .x = at_x + 40.0F, .y = at_y + 20.0F}, now);
            if (!browser.dragging()) {
                log::warn("--drag {}: the press did not start a drag", name);
                return std::nullopt;
            }
            return std::pair{at_x + 48.0F, at_y + 28.0F};
        }
    }
    log::warn("--drag {}: no such entry shown", name);
    return std::nullopt;
}

// "Down,Shift+Down,Ctrl+a" -> key events.
std::vector<ui::KeyEvent> parse_keys(std::string_view keys) {
    std::vector<ui::KeyEvent> events;
    while (!keys.empty()) {
        const std::size_t comma = keys.find(',');
        std::string_view key = keys.substr(0, comma);
        keys = comma == std::string_view::npos ? std::string_view{} : keys.substr(comma + 1);
        ui::KeyEvent event;
        for (;;) {
            if (key.starts_with("Ctrl+")) {
                event.modifiers.ctrl = true;
                key.remove_prefix(5);
            } else if (key.starts_with("Shift+")) {
                event.modifiers.shift = true;
                key.remove_prefix(6);
            } else if (key.starts_with("Alt+")) {
                event.modifiers.alt = true;
                key.remove_prefix(4);
            } else {
                break;
            }
        }
        event.keysym = xkb_keysym_from_name(std::string{key}.c_str(), XKB_KEYSYM_NO_FLAGS);
        if (key.size() == 1 && !event.modifiers.ctrl && !event.modifiers.alt) {
            event.text = std::string{key};  // a letter types itself (a name being edited)
        }
        if (event.keysym == XKB_KEY_NoSymbol) {
            throw std::runtime_error{"unknown key: " + std::string{key}};
        }
        events.push_back(std::move(event));
    }
    return events;
}

}  // namespace

namespace {

void print_usage(std::FILE* to) {
    std::fputs(
        "usage: nordend-snapshot [--columns DIR [--reveal PATH] [--keys KEYS] [--thumbnails "
        "CACHE] [--sort FIELDS] [--info-expanded] [--info-width W] [--bench FRAMES] [--walk "
        "FRAMES] [--message TEXT] [--transfer TEXT] [--conflict NAME] [--drag NAME] "
        "[--drop-over X,Y] [--band X1,Y1,X2,Y2] [--pick FILTERS|folders|save:NAME[,FILTERS]] "
        "[--fake-disks] [--memory [--trim] [--default-malloc]] [--record SCRIPT --frames DIR]] "
        "[--actions CONFIG] [--settings CONFIG] [--font-size PX] [--csd STATE] [--desktop LOOK] "
        "[--gtk FILE] <out.ppm> "
        "[logical-width logical-height scale [colors.toml]]\n",
        to);
}

}  // namespace

int main(int argc, char** argv) {
    log::init_from_env();  // NORDEND_LOG=debug: Quick Look timings, among others
    std::span args{argv, static_cast<std::size_t>(argc)};
    // --columns DIR: the column view instead of the test scene; --reveal PATH: with the columns
    // opened down to PATH (inside DIR); --bench N: then scroll the last column (or the grid) over N
    // frames and report the time per frame.
    std::filesystem::path columns_dir;
    std::filesystem::path reveal;
    // --pick FILTERS: the file chooser's bar, with filters "Label=*.glob;type/x,…" (or "folders").
    std::string pick;
    std::string keys;
    std::filesystem::path thumbnails;
    std::string sort;
    int bench_frames = 0;
    int walk_frames = 0;  // --walk N: Down once per frame, N frames, workers' results between
    bool info_expanded = false;
    bool memory = false;
    bool fake_disks = false;
    float font_size = core::Config::Font::kUsualSize;  // --font-size PX: [font] size
    std::filesystem::path actions_config;              // --actions CONFIG: its [[action]]s
    std::filesystem::path settings_config;             // --settings CONFIG: the panel's files
    bool trim = false;
    bool default_malloc = false;
    float info_width = 0.0F;  // the info pane as if dragged to this width
    std::string message;
    std::string transfer;
    std::string conflict;
    std::string drag;
    std::optional<std::pair<float, float>> drop_over;
    std::vector<float> band;  // x1, y1, x2, y2
    std::optional<std::string> csd;
    std::optional<std::string> desktop;
    std::optional<std::string> gtk_css;
    std::string record;
    std::filesystem::path frames_dir;
    while (args.size() >= 2) {
        const std::string_view option{args[1]};
        if (option == "--help" || option == "-h") {
            print_usage(stdout);
            return 0;
        }
        if (option == "--info-expanded") {  // the info pane with "More details" open
            info_expanded = true;
            args = args.subspan(1);
            continue;
        }
        if (option == "--fake-disks") {
            fake_disks = true;
            args = args.subspan(1);
            continue;
        }
        if (option == "--memory") {
            memory = true;
            args = args.subspan(1);
            continue;
        }
        if (option == "--trim") {
            trim = true;
            args = args.subspan(1);
            continue;
        }
        if (option == "--default-malloc") {
            default_malloc = true;
            args = args.subspan(1);
            continue;
        }
        if (args.size() < 3) {
            break;
        }
        if (option == "--columns") {
            columns_dir = args[2];
        } else if (option == "--reveal") {
            reveal = args[2];
        } else if (option == "--keys") {
            keys = args[2];
        } else if (option == "--pick") {
            pick = args[2];
        } else if (option == "--thumbnails") {
            thumbnails = args[2];
        } else if (option == "--sort") {
            sort = args[2];
        } else if (option == "--info-width") {
            info_width = std::stof(args[2]);
        } else if (option == "--message") {
            message = args[2];
        } else if (option == "--transfer") {
            transfer = args[2];
        } else if (option == "--conflict") {
            conflict = args[2];
        } else if (option == "--drag") {
            drag = args[2];
        } else if (option == "--drop-over") {
            const std::string_view point{args[2]};
            const std::size_t comma = point.find(',');
            drop_over = std::pair{std::stof(std::string{point.substr(0, comma)}),
                                  std::stof(std::string{point.substr(comma + 1)})};
        } else if (option == "--band") {
            std::string_view rest{args[2]};
            while (!rest.empty()) {
                const std::size_t comma = rest.find(',');
                band.push_back(std::stof(std::string{rest.substr(0, comma)}));
                rest =
                    comma == std::string_view::npos ? std::string_view{} : rest.substr(comma + 1);
            }
            if (band.size() != 4) {
                log::error("--band takes X1,Y1,X2,Y2");
                return 2;
            }
        } else if (option == "--actions") {
            actions_config = args[2];
        } else if (option == "--settings") {
            settings_config = args[2];
        } else if (option == "--font-size") {
            font_size = std::stof(args[2]);
            if (!std::isfinite(font_size) || font_size < 8.0F || font_size > 32.0F) {
                log::error("--font-size takes 8 to 32");
                return 2;
            }
        } else if (option == "--csd") {
            csd = args[2];
        } else if (option == "--desktop") {
            desktop = args[2];
        } else if (option == "--gtk") {
            gtk_css = args[2];
        } else if (option == "--record") {
            record = args[2];
        } else if (option == "--frames") {
            frames_dir = args[2];
        } else if (option == "--walk") {
            walk_frames = std::stoi(args[2]);
        } else if (option == "--bench") {
            bench_frames = std::stoi(args[2]);
        } else {
            break;
        }
        args = args.subspan(2);
    }
    // An option this tool does not know is not the output file (it once wrote "--help").
    if ((args.size() != 2 && args.size() != 5 && args.size() != 6) ||
        std::string_view{args[1]}.starts_with('-')) {
        print_usage(stderr);
        return 2;
    }
    if (!default_malloc) {
        nordend::core::give_back_large_blocks();  // as the app does; before any thread starts
    }
    try {
        const std::string out{args[1]};
        const bool sized = args.size() >= 5;
        const float width = sized ? std::stof(args[2]) : 960.0F;
        const float height = sized ? std::stof(args[3]) : 640.0F;
        const float scale = sized ? std::stof(args[4]) : 1.0F;
        // The default palette unless a colors.toml is given: snapshots stay reproducible.
        nordend::theme::PaletteResult palette = args.size() == 6
                                                    ? nordend::theme::load_palette(args[5])
                                                    : nordend::theme::PaletteResult{};
        if (desktop) {
            const std::string_view look{*desktop};
            const std::size_t comma = look.find(',');
            nordend::theme::Desktop wanted{.dark = look.substr(0, comma) == "dark",
                                           .accent = std::nullopt};
            if (comma != std::string_view::npos) {
                const std::string hex{look.substr(comma + 1)};
                wanted.accent = nordend::ui::Color::rgb(static_cast<std::uint32_t>(
                    std::stoul(hex.substr(hex.starts_with('#') ? 1 : 0), nullptr, 16)));
            }
            palette.palette = nordend::theme::desktop_palette(wanted);
        }
        if (gtk_css) {
            const std::optional<nordend::theme::Palette> made = nordend::theme::gtk_palette(
                nordend::theme::load_gtk_colors({std::filesystem::path{*gtk_css}}), true);
            if (!made) {
                log::error("{}: no usable GTK colours", *gtk_css);
                return 1;
            }
            palette.palette = *made;
        }
        for (const std::string& problem : palette.problems) {
            log::warn("{}", problem);
        }
        nordend::theme::paint_code(palette.palette);  // as Theme does
        // "framed": the window's rounded corners and shadow (ui::WindowFrame), over a backdrop.
        const bool framed = csd && csd->find("framed") != std::string::npos;
        const float margin = framed ? static_cast<float>(ui::WindowFrame::kMargin) : 0.0F;
        const auto buffer_width =
            static_cast<std::int32_t>(std::lround((width + (2.0F * margin)) * scale));
        const auto buffer_height =
            static_cast<std::int32_t>(std::lround((height + (2.0F * margin)) * scale));

        const ui::Offscreen offscreen{buffer_width, buffer_height};
        std::vector<std::uint8_t> pixels(static_cast<std::size_t>(buffer_width) *
                                         static_cast<std::size_t>(buffer_height) * 4);
        {
            ui::FontSystem fonts;
            ui::Renderer renderer{fonts};
            ui::IconSet icons{fonts};
            core::EventLoop loop;
            core::WorkerPool pool{loop};
            // Pictures are made by the engines in their cages (ROADMAP 2b, 3a), never here.
            {
                auto registry = std::make_shared<const engines::Registry>(
                    engines::Registry::load(engines::default_directory(), engines::locate_program));
                isolate::use_engines(*registry);
                engines::set_installed(std::move(registry));
            }
            nordend::fs::DirectoryWatcher watcher{loop};
            std::unique_ptr<nordend::platform::Opener> opener;  // "Open With" lists, no launches
            std::unique_ptr<views::Browser> columns;
            // The content's pixels: the window zoomed by [font] size, as the app's window does.
            const float zoom = font_size / core::Config::Font::kUsualSize;
            const ui::Rect window_bounds{0.0F, 0.0F, width / zoom, height / zoom};
            views::TitleBar title_bar{{.move = [] {},
                                       .resize = [](ui::Edge /*edge*/) {},
                                       .minimize = [] {},
                                       .toggle_maximized = [] {},
                                       .window_menu = [](float /*x*/, float /*y*/) {},
                                       .close = [] {}},
                                      [] {},
                                      [](ui::CursorShape /*shape*/) {}};
            if (csd) {
                title_bar.set_integrated([&columns](float x, float y) {
                    return columns && columns->window_drag_at(x, y);
                });
                const auto has = [&](std::string_view word) {
                    return csd->find(word) != std::string::npos;
                };
                title_bar.set_state({.maximized = has("maximized"),
                                     .activated = !has("inactive"),
                                     .can_minimize = !has("no-minimize")});
                title_bar.layout(window_bounds);
                const float button_y = views::TitleBar::kIntegratedHeight / 2.0F;
                const float close_x = window_bounds.width - 8.0F - 12.0F;
                if (has("hover-close") || has("press-close")) {
                    title_bar.pointer(
                        {.kind = ui::PointerEvent::Kind::motion, .x = close_x, .y = button_y});
                }
                if (has("press-close")) {
                    title_bar.pointer({.kind = ui::PointerEvent::Kind::press,
                                       .x = close_x,
                                       .y = button_y,
                                       .button = ui::PointerButton::left});
                }
                if (has("hover-maximize")) {
                    title_bar.pointer({.kind = ui::PointerEvent::Kind::motion,
                                       .x = close_x - 30.0F,
                                       .y = button_y});
                }
            }
            const ui::Rect bounds = csd ? title_bar.content(window_bounds) : window_bounds;
            std::optional<std::pair<float, float>> drag_image;  // where the pointer drags
            const auto frame = [&] {
                renderer.begin_frame(buffer_width, buffer_height, scale, palette.palette.surface,
                                     margin);
                renderer.set_zoom(zoom);
                if (columns) {
                    columns->set_window_header(csd ? std::optional<float>{title_bar.buttons_width()}
                                                   : std::nullopt);
                    columns->draw(renderer, bounds, palette.palette, icons,
                                  views::Browser::Clock::now());
                    if (csd) {
                        title_bar.draw(renderer, window_bounds, palette.palette, icons, "Nordend");
                    }
                    if (drag_image) {
                        columns->draw_drag_icon(
                            renderer,
                            {drag_image->first, drag_image->second, views::Browser::kDragIconWidth,
                             views::Browser::kDragIconHeight},
                            palette.palette, icons);
                    }
                } else {
                    nordend::app::draw_test_scene(renderer, bounds, palette.palette);
                }
                if (framed) {
                    ui::WindowFrame::draw(
                        renderer, csd->find("inactive") == std::string::npos,
                        csd->find("square") == std::string::npos ? ui::WindowFrame::kRadius : 0.0F);
                }
                renderer.end_frame();
                if (const GLenum reset = offscreen.graphics_reset_status(); reset != GL_NO_ERROR) {
                    log::warn("snapshot: graphics reset status 0x{:04x}", reset);
                }
            };
            // What is loading, waited for with a frame whenever one is asked for, as a window
            // would draw it: thumbnails upload while drawing, a few each frame.
            bool redraw_asked = false;
            const auto settle = [&] {
                for (int i = 0; i < 1000; ++i) {
                    run_until(loop, [&] { return !columns->loading() || redraw_asked; });
                    if (!columns->loading()) {
                        return;
                    }
                    redraw_asked = false;
                    frame();
                }
            };
            if (!columns_dir.empty()) {
                const auto mime = nordend::fs::MimeDatabase::load();
                columns = std::make_unique<views::Browser>(
                    loop, pool, watcher, mime, [&redraw_asked] { redraw_asked = true; },
                    [](ui::CursorShape /*shape*/) {},
                    thumbnails.empty()
                        ? nullptr
                        : std::make_shared<nordend::thumbs::Cache>(thumbnails, "nordend-dev"));
                std::vector<nordend::fs::Place> places =
                    nordend::fs::load_places(nordend::fs::PlaceSources::from_environment());
                if (fake_disks) {
                    places.push_back(
                        {.section = nordend::fs::Place::Section::drives,
                         .label = "kinetic",
                         .path = {},
                         .icon = "usb",
                         .disk = {.volume = "sdb1", .mounted = false, .ejectable = true}});
                    places.push_back(
                        {.section = nordend::fs::Place::Section::drives,
                         .label = "SD card",
                         .path = columns_dir,
                         .icon = "usb",
                         .disk = {.volume = "sdc1", .mounted = true, .ejectable = true}});
                    places.push_back({.section = nordend::fs::Place::Section::drives,
                                      .label = "backup",
                                      .path = {},
                                      .icon = "lock",
                                      .disk = {.volume = "sdd1",
                                               .mounted = false,
                                               .ejectable = true,
                                               .locked = true}});
                    views::Devices devices;
                    devices.mount = [](const std::string& /*volume*/,
                                       const views::Devices::Mounted& done) { done({}, "in use"); };
                    devices.unlock =
                        [](const std::string& /*volume*/, std::string_view /*passphrase*/,
                           const views::Devices::Unlocked& done) { done({}, "wrong passphrase"); };
                    columns->set_devices(std::move(devices));
                }
                columns->set_places(std::move(places));
                opener = std::make_unique<nordend::platform::Opener>(
                    loop, pool, mime, nordend::platform::Environment::from_environment(),
                    [](const std::string& /*message*/, bool /*error*/) {});
                columns->set_open_with_handlers(
                    [&opener](const std::filesystem::path& directory, nordend::fs::Entry entry,
                              std::function<void(views::Browser::AppChoices)> done) {
                        opener->choices(
                            directory, std::move(entry),
                            [done = std::move(done)](nordend::platform::AppChoices found) {
                                views::Browser::AppChoices choices;
                                choices.mime = std::move(found.mime);
                                choices.apps.reserve(found.apps.size());
                                for (nordend::platform::AppChoice& app : found.apps) {
                                    choices.apps.push_back({.id = std::move(app.id),
                                                            .name = std::move(app.name),
                                                            .is_default = app.is_default});
                                }
                                done(std::move(choices));
                            });
                    },
                    [](const std::filesystem::path& /*directory*/,
                       const std::vector<nordend::fs::Entry>& /*files*/,
                       const std::string& /*app_id*/) {});
                columns->set_terminal_handler([](const std::filesystem::path& /*directory*/) {});
                if (!actions_config.empty()) {
                    const core::ConfigResult read = core::load_config(actions_config);
                    for (const std::string& problem : read.problems) {
                        log::warn("{}", problem);
                    }
                    columns->set_actions(
                        read.config.actions, [](const core::Config::Action& action,
                                                const std::vector<std::filesystem::path>& files,
                                                const std::filesystem::path& /*directory*/) {
                            log::info("action \"{}\" on {} file(s)", action.name, files.size());
                        });
                }
                if (!pick.empty()) {
                    views::Browser::Pick options;
                    options.folders = pick == "folders";
                    std::string_view rest{options.folders ? std::string_view{} : pick};
                    // "save:NAME" or "save:NAME,filters…": saving, NAME proposed.
                    if (rest.starts_with("save:")) {
                        options.save = true;
                        rest.remove_prefix(5);
                        options.name = std::string{rest.substr(0, rest.find(','))};
                        rest = options.name.size() == rest.size()
                                   ? std::string_view{}
                                   : rest.substr(options.name.size() + 1);
                        options.choices.push_back(
                            {.id = "encoding",
                             .label = "Encoding",
                             .options = {{"utf8", "UTF-8"}, {"latin1", "Latin-1"}},
                             .selected = "utf8"});
                        options.choices.push_back({.id = "bom",
                                                   .label = "Add a BOM",
                                                   .options = {},
                                                   .selected = "false"});
                    }
                    while (!rest.empty()) {
                        const std::string_view one = rest.substr(0, rest.find(','));
                        rest = one.size() == rest.size() ? std::string_view{}
                                                         : rest.substr(one.size() + 1);
                        nordend::fs::FileFilter filter;
                        const std::size_t equals = one.find('=');
                        filter.label = std::string{one.substr(0, equals)};
                        std::string_view rules =
                            equals == std::string_view::npos ? "" : one.substr(equals + 1);
                        while (!rules.empty()) {
                            const std::string_view rule = rules.substr(0, rules.find(';'));
                            rules = rule.size() == rules.size() ? std::string_view{}
                                                                : rules.substr(rule.size() + 1);
                            (rule.find('/') != std::string_view::npos ? filter.types : filter.globs)
                                .emplace_back(rule);
                        }
                        options.filters.push_back(std::move(filter));
                    }
                    columns->set_pick(
                        std::move(options), [](const views::Browser::Picked& /*picked*/) {}, [] {});
                }
                if (reveal.empty()) {
                    columns->open(columns_dir);
                } else {
                    columns->reveal(columns_dir, reveal);
                }
                run_until(loop, [&] { return !columns->loading(); });
                columns->info_pane().set_expanded(info_expanded);
                if (info_width > 0.0F) {
                    columns->info_pane().set_width(info_width);
                }
                if (!message.empty()) {
                    const bool error = message.starts_with('!');
                    columns->show_message(error ? message.substr(1) : message, error);
                }
                if (!transfer.empty()) {
                    columns->status_bar().set_transfer(
                        views::TransferStatus{.text = transfer, .fraction = 0.4F});
                }
                if (!conflict.empty()) {
                    // A folder's name there asks as two folders meeting (Merge).
                    const bool folder = std::filesystem::is_directory(columns_dir / conflict);
                    columns->conflict_dialog().open({.name = conflict,
                                                     .destination = columns_dir,
                                                     .directory = folder,
                                                     .target_directory = folder},
                                                    columns_dir.filename(),
                                                    [](nordend::fs::Resolution, bool) {});
                }
                if (!settings_config.empty()) {
                    columns->set_settings({
                        .config_file = settings_config,
                        .settings_file = core::settings_overlay_path(settings_config),
                        .load = [&] { return core::load_settings_snapshot(settings_config); },
                        .set =
                            [](core::ConfigKeyId id, const core::SettingValue& /*value*/) {
                                log::info("settings: set {}", static_cast<int>(id));
                            },
                        .unset =
                            [](core::ConfigKeyId id) {
                                log::info("settings: unset {}", static_cast<int>(id));
                            },
                        .reset_all = [] { log::info("settings: reset all"); },
                        .open_file = {},
                    });
                }
                frame();  // lays out: keys need the viewport
                // Each key finds what the one before loaded (Space, then Ctrl+A on the text).
                for (const ui::KeyEvent& event : parse_keys(keys)) {
                    columns->key(event, views::Browser::Clock::now());
                    settle();
                }
                std::string_view fields{sort};
                while (!fields.empty()) {
                    const std::size_t comma = std::min(fields.find(','), fields.size());
                    const std::string_view field = fields.substr(0, comma);
                    fields.remove_prefix(std::min(comma + 1, fields.size()));
                    using Field = views::DetailsView::Field;
                    Field chosen = Field::name;
                    if (field == "size") {
                        chosen = Field::size;
                    } else if (field == "modified") {
                        chosen = Field::modified;
                    } else if (field == "type") {
                        chosen = Field::type;
                    }
                    const auto start = std::chrono::steady_clock::now();
                    columns->details().sort_by(chosen);
                    log::info("sorted by {} in {:.2f} ms", field,
                              std::chrono::duration<double, std::milli>(
                                  std::chrono::steady_clock::now() - start)
                                  .count());
                }
                run_until(loop, [&] { return !columns->loading(); });
                // The first frame asks for the visible entries' types and, in the grid, their
                // thumbnails, made on workers; each frame uploads the ones that arrived.
                const auto start = std::chrono::steady_clock::now();
                frame();
                if (columns->loading()) {
                    settle();
                    log::info("thumbnails ready in {:.0f} ms",
                              std::chrono::duration<double, std::milli>(
                                  std::chrono::steady_clock::now() - start)
                                  .count());
                }
                run_until(loop, [] { return false; });  // let sniffed types arrive (2 s)
                // Let the horizontal glide end, so the snapshot shows where it settles.
                for (int i = 0; i < 200 && columns->animating(); ++i) {
                    frame();
                }
                if (!drag.empty() || drop_over) {
                    columns->set_drag_and_drop(
                        {.start = [](const std::vector<views::DragAndDrop::Format>& /*f*/) {},
                         .cancel = {},
                         .types = [] { return std::vector<std::string>{"text/uri-list"}; },
                         .source_actions = [] { return ui::kDndCopy; },
                         .action = {},
                         .accept = {},
                         .read = {},
                         .receive = {},
                         .finish = {},
                         .modifiers = {}});
                }
                if (!drag.empty()) {
                    drag_image =
                        drag_entry(*columns, drag, window_bounds.width, window_bounds.height);
                    frame();
                }
                if (band.size() == 4) {
                    using Kind = ui::PointerEvent::Kind;
                    const auto at = [&](Kind kind, float x, float y) {
                        columns->pointer({.kind = kind,
                                          .x = x,
                                          .y = y,
                                          .button = ui::PointerButton::left,
                                          .click_count = 1},
                                         std::chrono::steady_clock::now());
                    };
                    at(Kind::motion, band[0], band[1]);
                    at(Kind::press, band[0], band[1]);
                    frame();
                    at(Kind::motion, band[2], band[3]);
                    if (!columns->banding()) {
                        log::warn("--band: the press did not start a band");
                    }
                    frame();
                }
                if (drop_over) {
                    const auto [x, y] = *drop_over;
                    columns->drop_event({.kind = ui::DropEvent::Kind::enter, .x = x, .y = y});
                    columns->drop_event({.kind = ui::DropEvent::Kind::motion, .x = x, .y = y});
                    if (drag_image) {
                        drag_image = std::pair{x + 8.0F, y + 8.0F};
                    }
                }
            }
            if (columns && !record.empty()) {
                if (frames_dir.empty()) {
                    throw std::runtime_error{"--record needs --frames DIR"};
                }
                std::filesystem::create_directories(frames_dir);
                const std::chrono::microseconds frame_time{33'333};
                int written = 0;
                int late = 0;
                auto next = std::chrono::steady_clock::now();
                const auto shoot = [&] {
                    // The loop runs until this frame's time: workers' results arrive meanwhile.
                    run_until(loop, [&] { return std::chrono::steady_clock::now() >= next; });
                    if (std::chrono::steady_clock::now() > next + frame_time) {
                        ++late;
                    }
                    frame();
                    glReadPixels(0, 0, buffer_width, buffer_height, GL_RGBA, GL_UNSIGNED_BYTE,
                                 pixels.data());
                    ++written;
                    write_ppm((frames_dir / std::format("frame-{:05}.ppm", written)).string(),
                              buffer_width, buffer_height, pixels);
                    next += frame_time;
                };
                std::string_view steps{record};
                while (!steps.empty()) {
                    const std::size_t comma = std::min(steps.find(','), steps.size());
                    const std::string_view step = steps.substr(0, comma);
                    steps.remove_prefix(std::min(comma + 1, steps.size()));
                    if (step.starts_with("wait=")) {
                        const int ms = std::stoi(std::string{step.substr(5)});
                        for (int i = 0; i < (ms * 30 + 999) / 1000; ++i) {
                            shoot();
                        }
                        continue;
                    }
                    std::string letters;
                    if (step.starts_with("type=")) {
                        for (const char letter : step.substr(5)) {
                            letters += letters.empty() ? "" : ",";
                            letters += letter;
                        }
                    }
                    for (const ui::KeyEvent& event : parse_keys(letters.empty() ? step : letters)) {
                        columns->key(event, views::Browser::Clock::now());
                    }
                    shoot();
                }
                log::info("recorded {} frames into {} ({} late)", written, frames_dir.string(),
                          late);
            }
            // What --bench scrolls: Quick Look's text page, the last column, or the grid.
            ui::Scroller* bench_scroller = nullptr;
            std::size_t bench_entries = 0;
            float bench_extent = 0.0F;
            const preview::Content* const shown =
                columns ? columns->quick_look().content() : nullptr;
            const auto* const text = shown ? std::get_if<preview::Text>(shown) : nullptr;
            if (text != nullptr) {
                bench_scroller = &columns->quick_look().text_scroller();
                bench_entries = text->lines.size();
                bench_extent =
                    static_cast<float>(bench_entries) * views::QuickLook::kTextLineHeight;
            } else if (columns && columns->mode() == views::Browser::Mode::details) {
                views::DetailsView& details = columns->details();
                bench_scroller = &details.scroller();
                bench_entries = details.folder()->entries().size();
                bench_extent = static_cast<float>(bench_entries) * views::DetailsView::kRowHeight;
            } else if (columns && columns->mode() == views::Browser::Mode::grid) {
                views::GridView& grid = columns->grid();
                bench_scroller = &grid.scroller();
                bench_entries = grid.folder()->entries().size();
                const std::size_t rows = (bench_entries + grid.columns() - 1) / grid.columns();
                bench_extent = static_cast<float>(rows) * grid.cell_height();
            } else if (columns) {
                views::Column& column =
                    columns->columns().column(columns->columns().column_count() - 1);
                bench_scroller = &column.scroller();
                bench_entries = column.folder().entries().size();
                bench_extent = static_cast<float>(bench_entries) * views::Column::kRowHeight;
            }
            if (bench_scroller != nullptr && bench_frames > 0) {
                // Scroll from top to bottom at constant speed; every frame waits for the GPU.
                std::vector<double> times;
                times.reserve(static_cast<std::size_t>(bench_frames));
                for (int i = 0; i < bench_frames; ++i) {
                    bench_scroller->jump_to(bench_extent * static_cast<float>(i) /
                                            static_cast<float>(bench_frames));
                    const auto start = std::chrono::steady_clock::now();
                    frame();
                    glFinish();
                    times.push_back(std::chrono::duration<double, std::milli>(
                                        std::chrono::steady_clock::now() - start)
                                        .count());
                }
                std::ranges::sort(times);
                const auto at = [&](double q) {
                    return times[static_cast<std::size_t>(q *
                                                          static_cast<double>(times.size() - 1))];
                };
                std::printf(
                    "%zu entries, %d frames at %dx%d: median %.2f ms, p95 %.2f ms, "
                    "max %.2f ms per frame\n",
                    bench_entries, bench_frames, buffer_width, buffer_height, at(0.5), at(0.95),
                    times.back());
                bench_scroller->jump_to(0.0F);
            }
            if (columns && walk_frames > 0) {
                // The cursor walks down a frame at a time, as a held key would but faster; the
                // loop runs about 1 ms between frames so that workers' results arrive. Only the
                // frames are timed.
                std::vector<double> times;
                times.reserve(static_cast<std::size_t>(walk_frames));
                std::vector<double> damaged;  // share of the buffer the compositor is told about
                damaged.reserve(static_cast<std::size_t>(walk_frames));
                ui::KeyEvent down;
                down.keysym = XKB_KEY_Down;
                for (int i = 0; i < walk_frames; ++i) {
                    columns->key(down, views::Browser::Clock::now());
                    run_until(loop, [] { return true; });
                    const auto start = std::chrono::steady_clock::now();
                    frame();
                    glFinish();
                    times.push_back(std::chrono::duration<double, std::milli>(
                                        std::chrono::steady_clock::now() - start)
                                        .count());
                    double area = 0.0;
                    for (const ui::PixelRect& rect : renderer.damage()) {
                        area += static_cast<double>(rect.width) * rect.height;
                    }
                    damaged.push_back(
                        100.0 * area /
                        (static_cast<double>(buffer_width) * static_cast<double>(buffer_height)));
                }
                std::ranges::sort(times);
                std::ranges::sort(damaged);
                const auto at = [](const std::vector<double>& values, double q) {
                    return values[static_cast<std::size_t>(q *
                                                           static_cast<double>(values.size() - 1))];
                };
                std::printf(
                    "walked %d entries at %dx%d: median %.2f ms, p95 %.2f ms, max %.2f ms "
                    "per frame; damage median %.1f %% of the buffer, p95 %.1f %%\n",
                    walk_frames, buffer_width, buffer_height, at(times, 0.5), at(times, 0.95),
                    times.back(), at(damaged, 0.5), at(damaged, 0.95));
            }
            frame();
            glReadPixels(0, 0, buffer_width, buffer_height, GL_RGBA, GL_UNSIGNED_BYTE,
                         pixels.data());
            if (memory) {
                if (columns) {
                    settle();
                    frame();
                    glFinish();
                }
#ifdef __GLIBC__
                if (trim) {
                    const auto start = std::chrono::steady_clock::now();
                    nordend::core::give_back_free_memory();
                    std::printf("memory: malloc_trim(0) took %.2f ms\n",
                                std::chrono::duration<double, std::milli>(
                                    std::chrono::steady_clock::now() - start)
                                    .count());
                }
#else
                if (trim) {
                    std::printf("memory: no malloc_trim without glibc\n");
                }
#endif
                for (const std::string& line :
                     nordend::core::describe(nordend::core::read_memory_report())) {
                    std::printf("memory: %s\n", line.c_str());
                }
                for (const std::string& line :
                     columns ? columns->memory_lines() : std::vector<std::string>{}) {
                    std::printf("memory: %s\n", line.c_str());
                }
            }
        }
        if (framed) {
            // Premultiplied over a mid-grey backdrop, as a desktop would show it.
            static constexpr unsigned kBackdrop = 0x9C;
            for (std::size_t i = 0; i < pixels.size(); i += 4) {
                const unsigned rest = 255U - pixels[i + 3];
                for (std::size_t c = 0; c < 3; ++c) {
                    pixels[i + c] = static_cast<std::uint8_t>(
                        std::min(255U, pixels[i + c] + ((kBackdrop * rest + 127U) / 255U)));
                }
            }
        }
        write_ppm(out, buffer_width, buffer_height, pixels);
        log::info("wrote {} ({}x{} at scale {})", out, buffer_width, buffer_height, scale);
        return 0;
    } catch (const std::exception& e) {
        log::error("{}", e.what());
        return 1;
    }
}
