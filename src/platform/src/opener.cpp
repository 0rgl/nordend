#include "nordend/platform/opener.hpp"

#include <algorithm>
#include <array>
#include <expected>
#include <format>
#include <iterator>
#include <optional>
#include <string_view>
#include <utility>

#include "nordend/core/i18n.hpp"
#include "nordend/core/log.hpp"
#include "nordend/fs/permissions.hpp"
#include "nordend/platform/exec.hpp"
#include "nordend/platform/program.hpp"

namespace nordend::platform {
namespace {

// The files that go to one application.
struct Group {
    const DesktopEntry* app{nullptr};
    std::vector<std::filesystem::path> files;
};

void add_problem(std::vector<std::string>& problems, std::string problem) {
    if (std::ranges::find(problems, problem) == problems.end()) {
        problems.push_back(std::move(problem));
    }
}

// "Opening photo.orf with darktable…", "Opening 5 files with darktable…", "Starting tool…".
std::string opening_message(const OpenPlan& plan) {
    if (plan.launches.size() == 1 && plan.launches.front().program) {
        return core::trf("Starting {}…", plan.launches.front().app_name);
    }
    std::vector<std::string_view> apps;
    for (const OpenPlan::Launch& launch : plan.launches) {
        if (std::ranges::find(apps, launch.app_name) == apps.end()) {
            apps.push_back(launch.app_name);
        }
    }
    if (apps.size() > 1) {
        return core::trf("Opening {} files with {} applications…", plan.files, apps.size());
    }
    if (plan.files == 1) {
        return core::trf("Opening {} with {}…", plan.first_name, apps.front());
    }
    return core::trnf("Opening {} file with {}…", "Opening {} files with {}…", plan.files,
                      plan.files, apps.front());
}

// The types may_be_program takes, their kin (subclasses) included.
constexpr std::array<std::string_view, 2> kProgramTypes{"application/x-executable",
                                                        "application/x-sharedlib"};

// The launch that starts program by itself, in its folder.
OpenPlan::Launch program_launch(const std::filesystem::path& program) {
    return {.app_id = "program",
            .app_name = program.filename().string(),
            .argv = {program.string()},
            .directory = program.parent_path(),
            .files = 1,
            .program = true,
            .env = {}};
}

bool finish_line(std::vector<std::string>& line, const DesktopEntry& app,
                 const Environment& environment) {
    if (app.terminal) {
        std::optional<std::vector<std::string>> wrapped = in_terminal(line, environment);
        if (!wrapped) {
            return false;
        }
        line = std::move(*wrapped);
    } else if (!line.empty()) {
        if (const std::optional<std::filesystem::path> program =
                find_program(line.front(), environment.path)) {
            line.front() = program->string();  // the one find() checked, from the same PATH
        }
    }
    return true;
}

bool launch_fits(const std::vector<std::string>& argv, std::size_t budget) noexcept {
    const ArgvUsage usage = measure_spawn(argv);
    return !usage.oversized && usage.bytes <= budget && kActivationEnvBytes <= budget - usage.bytes;
}

// NOLINTNEXTLINE(misc-no-recursion): the list is halved each time
void split_launch(const DesktopEntry& app, const std::string& name,
                  const std::filesystem::path& directory,
                  std::span<const std::filesystem::path> files, const Environment& environment,
                  std::size_t budget, std::vector<OpenPlan::Launch>& launches) {
    const std::size_t mid = files.size() / 2;
    for (const std::span<const std::filesystem::path> half :
         {files.first(mid), files.subspan(mid)}) {
        std::vector<std::vector<std::string>> lines = expand_exec(app, half);
        if (lines.empty() || !finish_line(lines.front(), app, environment)) {
            continue;
        }
        if (half.size() > 1 && !launch_fits(lines.front(), budget)) {
            split_launch(app, name, directory, half, environment, budget, launches);
            continue;
        }
        launches.push_back({.app_id = app.id,
                            .app_name = name,
                            .argv = std::move(lines.front()),
                            .directory = directory,
                            .files = half.size(),
                            .env = {}});
    }
}

}  // namespace

bool may_be_program(const fs::MimeDatabase& database, fs::MimeId mime) {
    return std::ranges::any_of(kProgramTypes, [&](std::string_view type) {
        const fs::MimeId parent = database.find(type);
        return parent != fs::kUnknownMime && database.is_a(mime, parent);
    });
}

OpenPlan plan_open(std::span<const OpenFile> files, const Applications& apps,
                   const fs::MimeDatabase& database, const Environment& environment,
                   std::string_view app_id, std::size_t budget) {
    OpenPlan plan;
    std::vector<Group> groups;
    for (const OpenFile& file : files) {
        const DesktopEntry* const app =
            app_id.empty() ? apps.default_for(file.mime, database) : apps.find(app_id);
        if (app == nullptr) {
            add_problem(plan.problems, app_id.empty()
                                           ? core::trf("No application opens {}", file.mime)
                                           : core::trf("{} is not installed", app_id));
            continue;
        }
        auto group = std::ranges::find(groups, app, &Group::app);
        if (group == groups.end()) {
            group = groups.insert(groups.end(), Group{.app = app, .files = {}});
        }
        group->files.push_back(file.path);
    }

    for (const Group& group : groups) {
        const DesktopEntry& app = *group.app;
        const std::string name = app.name.empty() ? app.id : app.name;
        std::vector<std::vector<std::string>> lines = expand_exec(app, group.files);
        if (lines.empty()) {
            add_problem(plan.problems, core::trf("{} has an Exec line Nordend cannot read", name));
            continue;
        }
        const std::filesystem::path directory = app.working_directory.empty()
                                                    ? group.files.front().parent_path()
                                                    : app.working_directory;
        const std::size_t per_line = lines.size() == 1 ? group.files.size() : 1;
        bool started = false;
        for (std::vector<std::string>& line : lines) {
            if (!finish_line(line, app, environment)) {
                add_problem(
                    plan.problems,
                    core::trf("No terminal to run {} in: set terminal.program in config.toml",
                              name));
                break;
            }
            if (lines.size() == 1 && group.files.size() > 1 && !launch_fits(line, budget)) {
                split_launch(app, name, directory, group.files, environment, budget, plan.launches);
                started = true;
                break;
            }
            plan.launches.push_back({.app_id = app.id,
                                     .app_name = name,
                                     .argv = std::move(line),
                                     .directory = directory,
                                     .files = per_line,
                                     .env = {}});
            started = true;
        }
        if (started) {
            if (plan.files == 0) {
                plan.first_name = group.files.front().filename().string();
            }
            plan.files += group.files.size();
        }
    }
    return plan;
}

std::vector<AppChoice> choices_for(std::string_view mime, const Applications& apps,
                                   const fs::MimeDatabase& database) {
    std::vector<AppChoice> choices;
    const auto add = [&choices](const DesktopEntry& app, bool is_default) {
        if (std::ranges::find(choices, app.id, &AppChoice::id) == choices.end()) {
            choices.push_back({.id = app.id,
                               .name = app.name.empty() ? app.id : app.name,
                               .is_default = is_default});
        }
    };
    if (const DesktopEntry* const app = apps.default_for(mime, database)) {
        add(*app, true);
    }
    for (const DesktopEntry* const app : apps.all_for(mime, database)) {
        add(*app, false);
    }
    return choices;
}

Opener::Opener(core::EventLoop& loop, core::WorkerPool& pool,
               std::shared_ptr<const fs::MimeDatabase> database, Environment environment,
               Report report, TokenRequest token, fs::ProbeLanes* lanes)
    : pool_{pool},
      database_{std::move(database)},
      environment_{std::make_shared<const Environment>(std::move(environment))},
      report_{std::move(report)},
      token_{std::move(token)},
      owned_lanes_{lanes != nullptr ? nullptr : std::make_unique<fs::ProbeLanes>(loop)},
      lanes_{lanes != nullptr ? lanes : owned_lanes_.get()},
      launcher_{loop} {}

Opener::~Opener() { *alive_ = false; }

void Opener::open(const std::filesystem::path& directory, std::vector<fs::Entry> entries,
                  std::string app_id) {
    if (app_id.empty()) {  // folders open in the views, or with a chosen application
        std::erase_if(entries, [](const fs::Entry& entry) { return entry.is_directory(); });
    }
    if (entries.empty()) {
        return;
    }
    ++planning_;
    pool_.submit(
        core::Priority::visible,
        [directory, entries = std::move(entries), database = database_, environment = environment_,
         app_id = std::move(app_id), programs = programs_](const core::CancelToken& /*token*/) {
            std::vector<OpenFile> files;
            std::vector<OpenPlan::Launch> started;
            std::vector<std::filesystem::path> not_allowed;
            std::vector<std::string> problems;
            for (const fs::Entry& entry : entries) {
                const fs::MimeId found = entry.mime != fs::kUnknownMime
                                             ? entry.mime
                                             : database->detect(directory, entry);
                const std::filesystem::path path = directory / entry.name;
                if (programs && app_id.empty() && entry.kind == fs::EntryKind::file &&
                    may_be_program(*database, found)) {
                    const ProgramCheck check = check_program(path);
                    if (check.program) {
                        if (check.noexec) {
                            problems.push_back(
                                core::trf("“{}” is on a disk that does not let programs run",
                                          entry.file_name()));
                        } else if (check.executable && !check.asks) {
                            started.push_back(program_launch(path));
                        } else {
                            not_allowed.push_back(path);
                        }
                        continue;
                    }
                }
                const fs::MimeId mime = database->to_open(found, entry.file_name());
                files.push_back({.path = path, .mime = std::string{database->name(mime)}});
            }
            OpenPlan plan;
            if (!files.empty()) {
                const Applications apps = Applications::load(*environment, *database);
                plan = plan_open(files, apps, *database, *environment, app_id);
            }
            if (!started.empty() && plan.files == 0) {
                plan.first_name = started.front().app_name;
            }
            plan.files += started.size();
            plan.launches.insert(plan.launches.begin(), std::make_move_iterator(started.begin()),
                                 std::make_move_iterator(started.end()));
            plan.problems.insert(plan.problems.begin(), problems.begin(), problems.end());
            plan.not_allowed = std::move(not_allowed);
            return plan;
        },
        [this, alive = alive_](OpenPlan plan) {
            if (*alive) {
                --planning_;
                start(std::move(plan));
            }
        });
}

void Opener::choices(const std::filesystem::path& directory, fs::Entry entry,
                     std::function<void(AppChoices)> done) {
    pool_.submit(
        core::Priority::visible,
        [directory, entry = std::move(entry), database = database_,
         environment = environment_](const core::CancelToken& /*token*/) {
            const fs::MimeId mime = database->to_open(
                entry.mime != fs::kUnknownMime ? entry.mime : database->detect(directory, entry),
                entry.name);
            const std::string mime_name{database->name(mime)};
            const Applications apps = Applications::load(*environment, *database);
            return AppChoices{.mime = mime_name, .apps = choices_for(mime_name, apps, *database)};
        },
        [alive = alive_, done = std::move(done)](AppChoices choices) {
            if (*alive) {
                done(std::move(choices));
            }
        });
}

void Opener::set_default(std::string mime, std::string app_id) {
    default_queue_.push_back({.mime = std::move(mime), .app_id = std::move(app_id)});
    if (!setting_default_) {
        run_next_default();
    }
}

void Opener::run_next_default() {
    if (setting_default_ || default_queue_.empty()) {
        return;
    }

    struct DefaultOutcome {
        std::string message;
        bool error{false};
    };

    DefaultRequest request = std::move(default_queue_.front());
    default_queue_.pop_front();
    setting_default_ = true;
    ++planning_;
    pool_.submit(
        core::Priority::visible,
        [mime_name = std::move(request.mime), app_id = std::move(request.app_id),
         database = database_, environment = environment_](const core::CancelToken& /*token*/) {
            if (mime_name.empty()) {
                return DefaultOutcome{
                    .message = std::string{core::tr("Could not determine the file's type")},
                    .error = true};
            }
            // Reload so app_id is verified against currently installed desktop entries rather than
            // trusting any string passed from outside Applications.
            const Applications apps = Applications::load(*environment, *database);
            const DesktopEntry* const app = apps.find(app_id);
            if (app == nullptr) {
                return DefaultOutcome{.message = core::trf("{} is not installed", app_id),
                                      .error = true};
            }
            const std::string app_name = app->name.empty() ? app->id : app->name;
            if (const std::expected<void, std::string> saved =
                    set_default_application(*environment, mime_name, app->id, database.get());
                !saved) {
                return DefaultOutcome{
                    .message = core::trf("Could not set default application: {}", saved.error()),
                    .error = true};
            }
            // Re-read after saving: a higher-priority <desktop>-mimeapps.list in $XDG_CONFIG_HOME
            // is never modified, so tell the user if one still overrides the saved choice.
            const Applications reloaded = Applications::load(*environment, *database);
            if (const DesktopEntry* const effective = reloaded.default_for(mime_name, *database);
                effective != nullptr && effective->id != app->id) {
                const std::string effective_name =
                    effective->name.empty() ? effective->id : effective->name;
                const std::string over =
                    overriding_desktop_mimeapps(*environment, mime_name, reloaded, *database);
                return DefaultOutcome{
                    .message = over.empty()
                                   ? core::trf("Saved {} for {}, but {} is still the default",
                                               app_name, mime_name, effective_name)
                                   : core::trf("Saved {} for {}, but {} still sets {}", app_name,
                                               mime_name, over, effective_name),
                    .error = true};
            }
            return DefaultOutcome{
                .message = core::trf("Default application for {} set to {}", mime_name, app_name),
                .error = false};
        },
        [this, alive = alive_](DefaultOutcome outcome) {
            if (!*alive) {
                return;
            }
            --planning_;
            setting_default_ = false;
            if (outcome.error) {
                log::warn("default app: {}", outcome.message);
            } else {
                log::info("default app: {}", outcome.message);
            }
            report_(std::move(outcome.message), outcome.error);
            if (*alive) {
                run_next_default();
            }
        });
}

void Opener::allow_and_run(const std::filesystem::path& program) {
    ++planning_;
    pool_.submit(
        core::Priority::visible,
        [program](const core::CancelToken& /*token*/) {
            OpenPlan plan;
            const fs::ModeResult result = fs::set_running({program}, true);
            const ProgramCheck check = check_program(program);
            // What the file is now decides: a mark that could not be removed (someone else's
            // program) does not matter here, the user has just said yes.
            if (!check.program || !check.executable || check.noexec) {
                plan.problems.push_back(
                    result.errors.empty()
                        ? core::trf("“{}” still cannot run", program.filename().string())
                        : core::trf("Could not allow it to run: {}", result.errors.front()));
                return plan;
            }
            plan.launches.push_back(program_launch(program));
            plan.files = 1;
            plan.first_name = program.filename().string();
            return plan;
        },
        [this, alive = alive_](OpenPlan plan) {
            if (*alive) {
                --planning_;
                start(std::move(plan));
            }
        });
}

void Opener::set_terminal(std::vector<std::string> configured) {
    // A new copy: the workers planning now keep the one they took.
    auto fresh = std::make_shared<Environment>(*environment_);
    fresh->configured_terminal = std::move(configured);
    environment_ = std::move(fresh);
}

void Opener::open_terminal(const std::filesystem::path& directory) {
    ++planning_;
    pool_.submit(
        core::Priority::visible,
        [directory, environment = environment_](const core::CancelToken& /*token*/) {
            OpenPlan plan;
            std::optional<std::vector<std::string>> line = terminal_alone(*environment);
            if (!line) {
                plan.problems.emplace_back(
                    core::tr("No terminal found: set terminal.program in config.toml"));
                return plan;
            }
            const std::string name = std::filesystem::path{line->front()}.filename().string();
            plan.launches.push_back({.app_id = name,
                                     .app_name = name,
                                     .argv = std::move(*line),
                                     .directory = directory,
                                     .files = 1,
                                     .env = {}});
            plan.files = 1;
            plan.first_name =
                directory.has_filename() ? directory.filename().string() : directory.string();
            return plan;
        },
        [this, alive = alive_](OpenPlan plan) {
            if (*alive) {
                --planning_;
                start(std::move(plan));
            }
        });
}

void Opener::start(OpenPlan plan) {
    for (const std::string& problem : plan.problems) {
        log::info("open: {}", problem);
    }
    if (!plan.not_allowed.empty()) {
        // One question at a time: the first; the others are named.
        if (plan.not_allowed.size() > 1) {
            plan.problems.insert(
                plan.problems.begin(),
                core::trnf("{} more program is not allowed to run",
                           "{} more programs are not allowed to run", plan.not_allowed.size() - 1,
                           plan.not_allowed.size() - 1));
        }
        const std::filesystem::path first = plan.not_allowed.front();
        if (ask_) {
            ask_(first, [this, alive = alive_, first] {
                if (*alive) {
                    allow_and_run(first);
                }
            });
        } else {
            plan.problems.insert(plan.problems.begin(),
                                 core::trf("“{}” is a program but is not allowed to run",
                                           first.filename().string()));
        }
        if (plan.launches.empty() && plan.problems.empty()) {
            return;  // the question is the answer
        }
    }
    if (plan.launches.empty()) {
        report_(plan.problems.empty() ? std::string{core::tr("Nothing to open")}
                                      : plan.problems.front(),
                true);
        return;
    }
    // A problem matters more than what went well, which shows on screen anyway.
    if (plan.problems.empty()) {
        report_(opening_message(plan), false);
    } else {
        report_(plan.problems.front(), true);
    }
    launch(std::move(plan.launches));
}

void Opener::launch(std::vector<OpenPlan::Launch> launches) {
    for (OpenPlan::Launch& one : launches) {
        if (!token_) {
            start_one(one, {});
            continue;
        }
        ++planning_;
        token_([this, alive = alive_, one = std::move(one)](const std::string& token) {
            if (*alive) {
                --planning_;
                start_one(one, token);
            }
        });
    }
}

void Opener::run_action(const core::Config::Action& action,
                        std::vector<std::filesystem::path> files,
                        const std::filesystem::path& directory) {
    // Custom actions are never split across launches: splitting would change commands that
    // combine all selected files, such as creating one archive.
    std::vector<std::vector<std::string>> lines = expand_action(action, files, directory);
    if (lines.empty() || lines.front().empty()) {
        report_(core::trf("{}: no command to run", action.name), true);
        return;
    }

    struct ActionPlan {
        std::vector<OpenPlan::Launch> launches;
        std::string message;
        bool error{false};
    };

    const std::string first_program = lines.front().front();
    const std::size_t file_count = files.size();
    std::string first_file = files.empty() ? std::string{} : files.front().filename().string();
    auto work = [name = action.name, terminal = action.terminal, lines = std::move(lines),
                 directory, environment = environment_, file_count,
                 first_file = std::move(first_file)](const core::CancelToken& /*token*/) mutable {
        // The program from the same PATH as applications are; not there: said before anything runs.
        const std::optional<std::filesystem::path> program =
            find_program(lines.front().front(), environment->path);
        if (!program) {
            return ActionPlan{
                .launches = {},
                .message = core::trf("{}: {} was not found", name, lines.front().front()),
                .error = true,
            };
        }
        std::vector<OpenPlan::Launch> launches;
        for (std::vector<std::string>& line : lines) {
            line.front() = program->string();
            if (terminal) {
                std::optional<std::vector<std::string>> wrapped = in_terminal(line, *environment);
                if (!wrapped) {
                    return ActionPlan{
                        .launches = {},
                        .message = core::trf(
                            "No terminal to run {} in: set terminal.program in config.toml", name),
                        .error = true,
                    };
                }
                line = std::move(*wrapped);
            }
            launches.push_back({.app_id = std::format("action \"{}\"", name),
                                .app_name = name,
                                .argv = std::move(line),
                                .directory = directory,
                                .files = file_count,
                                .env = {}});
        }
        return ActionPlan{
            .launches = std::move(launches),
            .message = file_count == 1 ? std::format("{}: {}…", name, first_file)
                                       : core::trnf("{}: {} item…", "{}: {} items…", file_count,
                                                    name, file_count),
            .error = false,
        };
    };
    auto done = [this, alive = alive_](ActionPlan plan) {
        if (!*alive) {
            return;
        }
        --planning_;
        report_(std::move(plan.message), plan.error);
        if (!plan.error) {
            launch(std::move(plan.launches));
        }
    };
    ++planning_;
    if (first_program.find('/') != std::string::npos) {
        lanes_->submit(first_program, std::move(work), std::move(done));
    } else {
        pool_.submit(core::Priority::visible, std::move(work), std::move(done));
    }
}

void Opener::run_script(const fs::Script& script, std::vector<std::filesystem::path> files,
                        const std::filesystem::path& directory) {
    std::vector<std::string> argv{script.path.string()};
    std::vector<std::string> arguments = fs::script_arguments(files, directory);
    argv.insert(argv.end(), std::make_move_iterator(arguments.begin()),
                std::make_move_iterator(arguments.end()));
    const std::string name = script.path.filename().string();
    std::string said =
        core::trnf("{}: {} item…", "{}: {} items…", files.size(), name, files.size());
    if (files.empty()) {
        said = std::format("{}…", name);
    } else if (files.size() == 1) {
        said = std::format("{}: {}…", name, files.front().filename().string());
    }
    report_(said, false);
    launch({{.app_id = std::format("script \"{}\"", script.label),
             .app_name = name,
             .argv = std::move(argv),
             .directory = directory,
             .files = files.size(),
             .env = fs::script_environment(files, directory)}});
}

void Opener::start_one(const OpenPlan::Launch& launch, const std::string& token) {
    std::vector<std::string> env = launch.env;
    if (!token.empty()) {
        // XDG_ACTIVATION_TOKEN for Wayland apps; DESKTOP_STARTUP_ID for the ones that only know
        // startup notification (GLib sets both).
        env.push_back("XDG_ACTIVATION_TOKEN=" + token);
        env.push_back("DESKTOP_STARTUP_ID=" + token);
    }
    log::info("open: {} with {} ({} file(s))", launch.argv.front(), launch.app_id, launch.files);
    launcher_.spawn(
        *lanes_, launch.argv, launch.directory, env,
        [this, alive = alive_, name = launch.app_name](const std::error_code& error) {
            if (*alive && error) {
                report_(core::trf("Could not start {}: {}", name, error.message()), true);
            }
        },
        [this, alive = alive_, name = launch.app_name](const Launcher::Exit& exit) {
            if (!*alive || exit.lifetime >= kQuickExit || (exit.status == 0 && exit.signal == 0)) {
                return;
            }
            report_(exit.signal != 0
                        ? core::trf("{} was stopped by signal {}", name, exit.signal)
                        : core::trf("{} quit at once with status {}", name, exit.status),
                    true);
        });
}

bool wait_for_open(core::EventLoop& loop, Opener& opener, std::chrono::milliseconds quick_exit,
                   std::chrono::milliseconds start_timeout) {
    if (!opener.planning() && opener.launcher().running() == 0) {
        return true;
    }
    const auto started = Launcher::Clock::now();
    std::optional<Launcher::Clock::time_point> idle_since;
    bool timed_out = false;
    constexpr std::chrono::milliseconds poll{20};
    const core::EventLoop::SourceId timer = loop.add_timer(poll, poll, [&] {
        const auto now = Launcher::Clock::now();
        if (opener.planning()) {
            idle_since.reset();
            if (now - started >= start_timeout) {
                timed_out = true;
                opener.launcher().cancel_starting();
                loop.quit(0);
            }
            return;
        }
        if (!idle_since) {
            idle_since = now;
        }
        if (opener.launcher().running() == 0 || now - *idle_since >= quick_exit) {
            loop.quit(0);
        }
    });
    loop.run();
    loop.remove(timer);
    return !timed_out;
}

}  // namespace nordend::platform
