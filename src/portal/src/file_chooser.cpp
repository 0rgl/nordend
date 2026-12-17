#include "nordend/portal/file_chooser.hpp"

#include <algorithm>
#include <charconv>
#include <csignal>
#include <cstddef>
#include <map>
#include <span>
#include <system_error>
#include <unistd.h>
#include <utility>

#include "nordend/core/log.hpp"
#include "nordend/platform/dbus/names.hpp"
#include "nordend/platform/dbus/properties.hpp"
#include "nordend/platform/dbus/reader.hpp"

namespace nordend::portal {
namespace {

namespace dbus = platform::dbus;

constexpr std::string_view kErrorInvalidArgs = "org.freedesktop.DBus.Error.InvalidArgs";
constexpr std::string_view kErrorAccessDenied = "org.freedesktop.DBus.Error.AccessDenied";

// A NUL-ended byte string ("ay"), as GLib writes paths; empty when odd (interior NUL).
// Fails when the wire byte array exceeds kMaxPathBytes.
std::expected<std::string, dbus::Error> decode_path_bytes(std::span<const std::byte> raw) {
    if (raw.size() > kMaxPathBytes) {
        return std::unexpected(dbus::Error{"path option too long"});
    }
    std::string path;
    path.reserve(raw.size());
    for (const std::byte byte : raw) {
        path.push_back(static_cast<char>(byte));
    }
    while (!path.empty() && path.back() == '\0') {
        path.pop_back();
    }
    if (path.contains('\0')) {
        return std::string{};
    }
    return path;
}

// A name to save as: its last part, never "." or "..".
std::string file_name(std::string_view path) {
    const std::string_view name = path.substr(path.rfind('/') + 1);
    if (name == "." || name == "..") {
        return {};
    }
    return std::string{name};
}

std::expected<Filter, dbus::Error> read_filter(dbus::Reader& reader, std::size_t& total_rules) {
    if (const auto ok = reader.enter_struct(); !ok) {
        return std::unexpected(ok.error());
    }
    const auto label = reader.string();
    if (!label) {
        return std::unexpected(label.error());
    }
    if (label->size() > kMaxStringBytes) {
        return std::unexpected(dbus::Error{"filter label too long"});
    }
    Filter filter;
    filter.label.assign(*label);

    if (const auto ok = reader.enter_array(); !ok) {
        return std::unexpected(ok.error());
    }
    std::size_t rule_count = 0;
    while (!reader.at_end()) {
        if (rule_count >= kMaxFilterRules || total_rules >= kMaxTotalFilterRules) {
            return std::unexpected(dbus::Error{"too many filter rules"});
        }
        if (const auto ok = reader.enter_struct(); !ok) {
            return std::unexpected(ok.error());
        }
        const auto kind = reader.uint32();
        if (!kind) {
            return std::unexpected(kind.error());
        }
        const auto pattern = reader.string();
        if (!pattern) {
            return std::unexpected(pattern.error());
        }
        if (pattern->size() > kMaxStringBytes) {
            return std::unexpected(dbus::Error{"filter pattern too long"});
        }
        if (const auto ok = reader.leave(); !ok) {
            return std::unexpected(ok.error());
        }
        filter.rules.push_back(FilterRule{.type = *kind, .pattern = std::string{*pattern}});
        ++rule_count;
        ++total_rules;
    }
    if (const auto ok = reader.leave(); !ok) {
        return std::unexpected(ok.error());
    }
    if (const auto ok = reader.leave(); !ok) {
        return std::unexpected(ok.error());
    }
    return filter;
}

std::expected<Choice, dbus::Error> read_choice(dbus::Reader& reader, std::size_t& total_options) {
    if (const auto ok = reader.enter_struct(); !ok) {
        return std::unexpected(ok.error());
    }
    const auto id = reader.string();
    if (!id) {
        return std::unexpected(id.error());
    }
    if (id->size() > kMaxStringBytes) {
        return std::unexpected(dbus::Error{"choice id too long"});
    }
    const auto label = reader.string();
    if (!label) {
        return std::unexpected(label.error());
    }
    if (label->size() > kMaxStringBytes) {
        return std::unexpected(dbus::Error{"choice label too long"});
    }

    Choice choice;
    choice.id.assign(*id);
    choice.label.assign(*label);

    if (const auto ok = reader.enter_array(); !ok) {
        return std::unexpected(ok.error());
    }
    std::size_t option_count = 0;
    while (!reader.at_end()) {
        if (option_count >= kMaxChoiceOptions || total_options >= kMaxTotalChoiceOptions) {
            return std::unexpected(dbus::Error{"too many choice options"});
        }
        if (const auto ok = reader.enter_struct(); !ok) {
            return std::unexpected(ok.error());
        }
        const auto opt_id = reader.string();
        if (!opt_id) {
            return std::unexpected(opt_id.error());
        }
        if (opt_id->size() > kMaxStringBytes) {
            return std::unexpected(dbus::Error{"choice option id too long"});
        }
        const auto opt_label = reader.string();
        if (!opt_label) {
            return std::unexpected(opt_label.error());
        }
        if (opt_label->size() > kMaxStringBytes) {
            return std::unexpected(dbus::Error{"choice option label too long"});
        }
        if (const auto ok = reader.leave(); !ok) {
            return std::unexpected(ok.error());
        }
        choice.options.push_back(
            ChoiceOption{.id = std::string{*opt_id}, .label = std::string{*opt_label}});
        ++option_count;
        ++total_options;
    }
    if (const auto ok = reader.leave(); !ok) {
        return std::unexpected(ok.error());
    }

    const auto selected = reader.string();
    if (!selected) {
        return std::unexpected(selected.error());
    }
    if (selected->size() > kMaxStringBytes) {
        return std::unexpected(dbus::Error{"choice initial value too long"});
    }
    choice.selected.assign(*selected);

    if (const auto ok = reader.leave(); !ok) {
        return std::unexpected(ok.error());
    }
    return choice;
}

std::expected<void, dbus::Error> write_filter(dbus::Writer& writer, const Filter& filter) {
    if (const auto ok = writer.open_struct(); !ok) {
        return ok;
    }
    if (const auto ok = writer.string(filter.label); !ok) {
        return ok;
    }
    if (const auto ok = writer.open_array("(us)"); !ok) {
        return ok;
    }
    for (const FilterRule& rule : filter.rules) {
        if (const auto ok = writer.open_struct(); !ok) {
            return ok;
        }
        if (const auto ok = writer.uint32(rule.type); !ok) {
            return ok;
        }
        if (const auto ok = writer.string(rule.pattern); !ok) {
            return ok;
        }
        if (const auto ok = writer.close(); !ok) {
            return ok;
        }
    }
    if (const auto ok = writer.close(); !ok) {
        return ok;
    }
    return writer.close();
}

void send_other_response(dbus::MethodReply& reply) {
    dbus::Writer body;
    const PickResult other{};
    if (write_chooser_reply(body, other, {}, {})) {
        [[maybe_unused]] const auto sent = reply.reply(body);
    }
}

}  // namespace

fs::FileFilter file_filter(const Filter& filter) {
    fs::FileFilter out;
    out.label = filter.label;
    for (const FilterRule& rule : filter.rules) {
        if (rule.type == 0) {
            out.globs.push_back(rule.pattern);
        } else if (rule.type == 1) {
            out.types.push_back(rule.pattern);
        }
    }
    return out;
}

std::expected<ParsedChooserCall, dbus::Error> parse_chooser_call(ChooserMethod method,
                                                                 const dbus::MessageView& message,
                                                                 const dbus::Limits& limits) {
    if (message.header.signature != "osssa{sv}") {
        return std::unexpected(dbus::Error{"unexpected FileChooser call signature"});
    }
    dbus::Reader reader = message.reader(limits);

    const auto handle = reader.object_path();
    if (!handle) {
        return std::unexpected(handle.error());
    }
    if (handle->size() > kMaxPathBytes || !dbus::is_object_path(*handle) ||
        *handle == kObjectPath || *handle == "/") {
        return std::unexpected(dbus::Error{"invalid request handle object path"});
    }

    const auto app_id = reader.string();
    if (!app_id) {
        return std::unexpected(app_id.error());
    }
    if (app_id->size() > kMaxStringBytes) {
        return std::unexpected(dbus::Error{"app_id too long"});
    }

    const auto parent_window = reader.string();
    if (!parent_window) {
        return std::unexpected(parent_window.error());
    }
    if (parent_window->size() > kMaxStringBytes) {
        return std::unexpected(dbus::Error{"parent_window too long"});
    }

    const auto title = reader.string();
    if (!title) {
        return std::unexpected(title.error());
    }
    if (title->size() > kMaxStringBytes) {
        return std::unexpected(dbus::Error{"title too long"});
    }

    ParsedChooserCall parsed;
    parsed.handle.assign(*handle);
    parsed.app_id.assign(*app_id);
    parsed.request.title.assign(*title);
    if (parent_window->starts_with("wayland:")) {
        parsed.request.parent_window.assign(*parent_window);
    }

    bool has_current_filter = false;
    Filter current_filter;
    std::string current_name;
    std::string current_file;
    std::size_t option_count = 0;

    const auto opts = dbus::read_properties(
        reader,
        [&](std::string_view key, dbus::VariantReader& val) -> std::expected<void, dbus::Error> {
            ++option_count;
            if (option_count > kMaxOptions) {
                return std::unexpected(dbus::Error{"too many options"});
            }
            if (key.size() > kMaxStringBytes) {
                return std::unexpected(dbus::Error{"option key too long"});
            }

            if (key == "accept_label") {
                std::string label;
                const auto read = val.read_string(label);
                if (!read) {
                    return std::unexpected(read.error());
                }
                if (*read) {
                    if (label.size() > kMaxStringBytes) {
                        return std::unexpected(dbus::Error{"accept_label too long"});
                    }
                    parsed.request.accept_label = std::move(label);
                }
                return {};
            }
            if (key == "current_folder") {
                std::span<const std::byte> raw;
                const auto read = val.read_bytes(raw);
                if (!read) {
                    return std::unexpected(read.error());
                }
                if (*read) {
                    const auto folder = decode_path_bytes(raw);
                    if (!folder) {
                        return std::unexpected(folder.error());
                    }
                    if (folder->starts_with('/')) {
                        parsed.request.folder = *folder;
                    }
                }
                return {};
            }
            if (key == "filters") {
                const auto read = val.read_as(
                    "a(sa(us))", [&](dbus::Reader& r) -> std::expected<void, dbus::Error> {
                        if (const auto ok = r.enter_array(); !ok) {
                            return ok;
                        }
                        parsed.request.filters.clear();
                        std::size_t total_rules = 0;
                        while (!r.at_end()) {
                            if (parsed.request.filters.size() >= kMaxFilters) {
                                return std::unexpected(dbus::Error{"too many filters"});
                            }
                            auto filter = read_filter(r, total_rules);
                            if (!filter) {
                                return std::unexpected(filter.error());
                            }
                            parsed.request.filters.push_back(std::move(*filter));
                        }
                        return r.leave();
                    });
                if (!read) {
                    return std::unexpected(read.error());
                }
                return {};
            }
            if (key == "current_filter") {
                const auto read = val.read_as(
                    "(sa(us))", [&](dbus::Reader& r) -> std::expected<void, dbus::Error> {
                        std::size_t rules = 0;
                        auto filter = read_filter(r, rules);
                        if (!filter) {
                            return std::unexpected(filter.error());
                        }
                        current_filter = std::move(*filter);
                        has_current_filter = true;
                        return {};
                    });
                if (!read) {
                    return std::unexpected(read.error());
                }
                return {};
            }
            if (key == "choices") {
                const auto read = val.read_as(
                    "a(ssa(ss)s)", [&](dbus::Reader& r) -> std::expected<void, dbus::Error> {
                        if (const auto ok = r.enter_array(); !ok) {
                            return ok;
                        }
                        parsed.request.choices.clear();
                        std::size_t total_options = 0;
                        while (!r.at_end()) {
                            if (parsed.request.choices.size() >= kMaxChoices) {
                                return std::unexpected(dbus::Error{"too many choices"});
                            }
                            auto choice = read_choice(r, total_options);
                            if (!choice) {
                                return std::unexpected(choice.error());
                            }
                            parsed.request.choices.push_back(std::move(*choice));
                        }
                        return r.leave();
                    });
                if (!read) {
                    return std::unexpected(read.error());
                }
                return {};
            }

            if (method == ChooserMethod::open_file) {
                if (key == "multiple") {
                    const auto read = val.read_bool(parsed.request.multiple);
                    if (!read) {
                        return std::unexpected(read.error());
                    }
                } else if (key == "directory") {
                    const auto read = val.read_bool(parsed.request.directory);
                    if (!read) {
                        return std::unexpected(read.error());
                    }
                }
                return {};
            }

            if (method == ChooserMethod::save_file) {
                if (key == "current_name") {
                    std::string name;
                    const auto read = val.read_string(name);
                    if (!read) {
                        return std::unexpected(read.error());
                    }
                    if (*read) {
                        if (name.size() > kMaxStringBytes) {
                            return std::unexpected(dbus::Error{"current_name too long"});
                        }
                        current_name = std::move(name);
                    }
                } else if (key == "current_file") {
                    std::span<const std::byte> raw;
                    const auto read = val.read_bytes(raw);
                    if (!read) {
                        return std::unexpected(read.error());
                    }
                    if (*read) {
                        auto path = decode_path_bytes(raw);
                        if (!path) {
                            return std::unexpected(path.error());
                        }
                        current_file = std::move(*path);
                    }
                }
                return {};
            }

            if (method == ChooserMethod::save_files && key == "files") {
                const auto read =
                    val.read_as("aay", [&](dbus::Reader& r) -> std::expected<void, dbus::Error> {
                        if (const auto ok = r.enter_array(); !ok) {
                            return ok;
                        }
                        parsed.request.files.clear();
                        std::size_t file_count = 0;
                        while (!r.at_end()) {
                            if (file_count >= kMaxSaveFiles) {
                                return std::unexpected(dbus::Error{"too many files"});
                            }
                            const auto raw = r.bytes();
                            if (!raw) {
                                return std::unexpected(raw.error());
                            }
                            const auto path = decode_path_bytes(*raw);
                            if (!path) {
                                return std::unexpected(path.error());
                            }
                            ++file_count;
                            if (std::string name = file_name(*path); !name.empty()) {
                                parsed.request.files.push_back(std::move(name));
                            }
                        }
                        return r.leave();
                    });
                if (!read) {
                    return std::unexpected(read.error());
                }
            }
            return {};
        });
    if (!opts) {
        return std::unexpected(opts.error());
    }
    if (const auto ok = reader.finish(); !ok) {
        return std::unexpected(ok.error());
    }

    // The filter to start with: one of the list, or alone when there is no list.
    if (has_current_filter) {
        const auto same = std::ranges::find(parsed.request.filters, current_filter);
        if (same != parsed.request.filters.end()) {
            parsed.request.filter = static_cast<std::size_t>(same - parsed.request.filters.begin());
        } else if (parsed.request.filters.empty()) {
            parsed.request.filters.push_back(std::move(current_filter));
            parsed.request.filter = 0;
        }
    }

    if (method == ChooserMethod::save_file) {
        parsed.request.save = true;
        parsed.request.name = file_name(current_name);
        if (parsed.request.name.empty()) {
            parsed.request.name = file_name(current_file);
        }
        if (parsed.request.folder.empty() && current_file.starts_with('/')) {
            parsed.request.folder = std::filesystem::path{current_file}.parent_path();
        }
    } else if (method == ChooserMethod::save_files) {
        parsed.request.save = true;
    }

    std::size_t total_args_bytes = 0;
    for (const std::string& arg : picker_arguments(parsed.request)) {
        const std::size_t needed = arg.size() + 1;
        if (needed > kMaxTotalArgsBytes || total_args_bytes > kMaxTotalArgsBytes - needed) {
            return std::unexpected(dbus::Error{"picker arguments exceed size limit"});
        }
        total_args_bytes += needed;
    }

    return parsed;
}

std::expected<void, dbus::Error> write_chooser_reply(
    dbus::Writer& writer, const PickResult& result, const std::vector<Filter>& filters,
    const std::vector<std::string>& allowed_choices) {
    if (const auto ok = writer.uint32(result.response); !ok) {
        return ok;
    }
    if (const auto ok = writer.open_array("{sv}"); !ok) {
        return ok;
    }
    if (result.response == kResponseOk) {
        if (const auto ok = writer.open_dict_entry(); !ok) {
            return ok;
        }
        if (const auto ok = writer.string("uris"); !ok) {
            return ok;
        }
        if (const auto ok = writer.open_variant("as"); !ok) {
            return ok;
        }
        if (const auto ok = writer.open_array("s"); !ok) {
            return ok;
        }
        for (const std::string& uri : result.uris) {
            if (const auto ok = writer.string(uri); !ok) {
                return ok;
            }
        }
        if (const auto ok = writer.close(); !ok) {
            return ok;
        }
        if (const auto ok = writer.close(); !ok) {
            return ok;
        }
        if (const auto ok = writer.close(); !ok) {
            return ok;
        }

        if (result.filter && *result.filter < filters.size()) {
            if (const auto ok = writer.open_dict_entry(); !ok) {
                return ok;
            }
            if (const auto ok = writer.string("current_filter"); !ok) {
                return ok;
            }
            if (const auto ok = writer.open_variant("(sa(us))"); !ok) {
                return ok;
            }
            if (const auto ok = write_filter(writer, filters.at(*result.filter)); !ok) {
                return ok;
            }
            if (const auto ok = writer.close(); !ok) {
                return ok;
            }
            if (const auto ok = writer.close(); !ok) {
                return ok;
            }
        }

        std::vector<ChoiceOption> choices;
        choices.reserve(result.choices.size());
        for (const auto& [id, value] : result.choices) {
            if (std::ranges::find(allowed_choices, id) != allowed_choices.end()) {
                choices.push_back(ChoiceOption{.id = id, .label = value});
            }
        }
        if (!choices.empty()) {
            if (const auto ok = writer.open_dict_entry(); !ok) {
                return ok;
            }
            if (const auto ok = writer.string("choices"); !ok) {
                return ok;
            }
            if (const auto ok = writer.open_variant("a(ss)"); !ok) {
                return ok;
            }
            if (const auto ok = writer.open_array("(ss)"); !ok) {
                return ok;
            }
            for (const ChoiceOption& choice : choices) {
                if (const auto ok = writer.open_struct(); !ok) {
                    return ok;
                }
                if (const auto ok = writer.string(choice.id); !ok) {
                    return ok;
                }
                if (const auto ok = writer.string(choice.label); !ok) {
                    return ok;
                }
                if (const auto ok = writer.close(); !ok) {
                    return ok;
                }
            }
            if (const auto ok = writer.close(); !ok) {
                return ok;
            }
            if (const auto ok = writer.close(); !ok) {
                return ok;
            }
            if (const auto ok = writer.close(); !ok) {
                return ok;
            }
        }
    }
    if (const auto ok = writer.close(); !ok) {
        return ok;
    }
    return writer.finish();
}

std::vector<std::string> picker_arguments(const PickRequest& request) {
    std::vector<std::string> arguments{"--pick"};
    if (request.multiple) {
        arguments.emplace_back("--multiple");
    }
    if (request.directory) {
        arguments.emplace_back("--folders");
    }
    const auto with = [&arguments](const char* name, const std::string& value) {
        if (!value.empty()) {
            arguments.emplace_back(name);
            arguments.push_back(value);
        }
    };
    with("--title", request.title);
    with("--accept-label", request.accept_label);
    for (const Filter& filter : request.filters) {
        const fs::FileFilter ours = file_filter(filter);
        arguments.emplace_back("--filter");
        arguments.push_back(ours.label);
        for (const std::string& glob : ours.globs) {
            with("--glob", glob);
        }
        for (const std::string& type : ours.types) {
            with("--mime", type);
        }
    }
    if (request.filter) {
        with("--current-filter", std::to_string(*request.filter));
    }
    with("--parent", request.parent_window);
    if (request.save) {
        arguments.emplace_back("--save");
        with("--name", request.name);
        for (const std::string& file : request.files) {
            arguments.emplace_back("--file");
            arguments.push_back(file);
        }
    }
    for (const Choice& choice : request.choices) {
        arguments.insert(arguments.end(), {"--choice", choice.id, choice.label, choice.selected});
        for (const ChoiceOption& option : choice.options) {
            arguments.insert(arguments.end(), {"--option", option.id, option.label});
        }
    }
    if (!request.folder.empty()) {
        arguments.push_back(request.folder.string());
    }
    return arguments;
}

PickResult pick_result(std::string_view output, int wait_status) {
    PickResult result;
    while (!output.empty()) {
        const std::size_t end = output.find('\n');
        const std::string_view line = output.substr(0, end);
        if (line.starts_with("file://")) {
            result.uris.emplace_back(line);
        } else if (line.starts_with("filter:")) {
            std::size_t index = 0;
            const std::string_view number = line.substr(7);
            const auto [last, error] =
                std::from_chars(number.data(), number.data() + number.size(), index);
            if (error == std::errc{} && last == number.data() + number.size()) {
                result.filter = index;
            }
        } else if (line.starts_with("choice:") && line.contains('=')) {
            const std::string_view pair = line.substr(7);
            const std::size_t equals = pair.find('=');
            result.choices.emplace_back(pair.substr(0, equals), pair.substr(equals + 1));
        }
        output = end == std::string_view::npos ? std::string_view{} : output.substr(end + 1);
    }
    const bool exited = WIFEXITED(wait_status);
    const int code = exited ? WEXITSTATUS(wait_status) : -1;
    if (exited && code == 0 && !result.uris.empty()) {
        result.response = kResponseOk;
        return result;
    }
    result.uris.clear();
    result.filter.reset();
    result.choices.clear();
    const bool closed = WIFSIGNALED(wait_status) && WTERMSIG(wait_status) == SIGTERM;
    result.response = (exited && code == 0) || closed ? kResponseCancelled : kResponseOther;
    return result;
}

// ---------------------------------------------------------------------------------------------
// Picker

Picker::Picker(core::EventLoop& loop, Done done)
    : done_{std::move(done)}, program_{loop, [this](const std::string& output, int wait_status) {
                                           ended(output, wait_status);
                                       }} {}

void Picker::ended(const std::string& output, int wait_status) {
    // done may end this picker: nothing of it is touched after.
    const Done chosen = std::move(done_);
    chosen(pick_result(output, wait_status));
}

Picker::~Picker() = default;

bool Picker::start(const std::filesystem::path& program,
                   const std::vector<std::string>& arguments) {
    return program_.start(program, arguments);
}

void Picker::stop() { program_.stop(); }

// ---------------------------------------------------------------------------------------------
// FileChooser

struct FileChooser::Impl {
    struct Pending {
        dbus::MethodReply reply;
        std::string sender;  // caller unique name: only the owner may call Request.Close
        std::unique_ptr<Picker> picker;
        std::vector<Filter> filters;       // as asked: current_filter is answered with one of them
        std::vector<std::string> choices;  // their ids: only those are answered
    };

    core::EventLoop& loop;
    dbus::ObjectServer& server;
    std::filesystem::path picker;
    std::map<std::string, std::unique_ptr<Pending>> pending;
    std::vector<std::unique_ptr<Picker>> retired_pickers;
    std::chrono::milliseconds idle_after{0};
    std::function<void()> idle;
    core::EventLoop::SourceId idle_timer{0};
    std::shared_ptr<bool> alive{std::make_shared<bool>(true)};

    Impl(core::EventLoop& event_loop, dbus::ObjectServer& object_server,
         std::filesystem::path program)
        : loop{event_loop}, server{object_server}, picker{std::move(program)} {}

    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;
    Impl(Impl&&) = delete;
    Impl& operator=(Impl&&) = delete;

    ~Impl() {
        *alive = false;
        loop.remove(idle_timer);
        for (const auto& [key, entry] : pending) {
            static_cast<void>(entry);
            server.remove_interface(key, kRequest);
        }
        server.remove_interface(kObjectPath, kFileChooser);
        // Destroy pickers before EventLoop tears down so ~ProgramOutput() never runs in ~EventLoop.
        pending.clear();
        retired_pickers.clear();
    }

    void rest() {
        loop.remove(idle_timer);
        idle_timer = 0;
        if (pending.empty() && idle) {
            idle_timer = loop.add_timer(idle_after, std::chrono::milliseconds{0}, [this] {
                idle_timer = 0;
                if (idle) {
                    const std::function<void()> on_idle = idle;
                    on_idle();
                }
            });
        }
    }

    void busy() {
        loop.remove(idle_timer);
        idle_timer = 0;
    }

    void handle_call(ChooserMethod kind, const char* method, const dbus::ReceivedMessage& message,
                     dbus::MethodReply reply) {
        auto parsed = parse_chooser_call(kind, message.view);
        if (!parsed) {
            log::warn("portal: {} rejected ({})", method, parsed.error().reason);
            [[maybe_unused]] const auto sent =
                reply.error(kErrorInvalidArgs, parsed.error().reason);
            return;
        }
        start(std::move(reply), std::string{message.header().sender}, parsed->handle,
              parsed->app_id, method, parsed->request);
    }

    void start(dbus::MethodReply reply, std::string sender, const std::string& handle,
               const std::string& app_id, const char* method, const PickRequest& request) {
        log::info("portal: {} for \"{}\"{}{}, {} filter(s), {} choice(s){}", method,
                  app_id.empty() ? "?" : app_id, request.multiple ? ", several" : "",
                  request.directory ? ", folders" : "", request.filters.size(),
                  request.choices.size(), request.parent_window.empty() ? "" : ", a parent");
        if (pending.contains(handle)) {
            send_other_response(reply);
            return;
        }
        if (pending.size() >= kMaxPendingRequests) {
            log::warn("portal: too many concurrent requests ({})", pending.size());
            send_other_response(reply);
            return;
        }
        busy();

        auto entry = std::make_unique<Pending>();
        entry->reply = std::move(reply);
        entry->sender = std::move(sender);
        entry->filters = request.filters;
        entry->choices.reserve(request.choices.size());
        for (const Choice& choice : request.choices) {
            entry->choices.push_back(choice.id);
        }

        const std::string& key = handle;
        dbus::InterfaceSpec request_iface{
            .name = std::string{kRequest},
            .methods =
                {
                    dbus::MethodSpec{
                        .name = "Close",
                        .in_args = {},
                        .out_args = {},
                        .handler =
                            [this, key](const dbus::ReceivedMessage& msg,
                                        dbus::MethodReply close_reply) {
                                const std::string_view caller = msg.header().sender;
                                const auto it = pending.find(key);
                                if (it != pending.end() && !it->second->sender.empty() &&
                                    !caller.empty() && caller != it->second->sender) {
                                    log::warn("portal: ignoring Request.Close from {} (owner {})",
                                              caller, it->second->sender);
                                    [[maybe_unused]] const auto err = close_reply.error(
                                        kErrorAccessDenied,
                                        "only the original caller may close this request");
                                    return;
                                }
                                [[maybe_unused]] const auto sent = close_reply.reply();
                                close(key);
                            },
                    },
                },
        };
        if (const auto added = server.add_interface(key, std::move(request_iface)); !added) {
            log::warn("portal: request {}: {}", key, added.error().reason);
            send_other_response(entry->reply);
            rest();
            return;
        }

        entry->picker = std::make_unique<Picker>(
            loop, [this, key](PickResult result) { answer(key, std::move(result), true); });
        Picker& started = *entry->picker;
        pending.emplace(key, std::move(entry));
        if (!started.start(picker, picker_arguments(request))) {
            answer(key, {}, false);
        }
    }

    void close(const std::string& key) {
        log::info("portal: request closed by the application");
        if (const auto it = pending.find(key); it != pending.end()) {
            it->second->picker->stop();
        }
    }

    void answer(const std::string& key, PickResult result, bool defer_picker_destroy) {
        const auto it = pending.find(key);
        if (it == pending.end()) {
            return;
        }
        // Out of the map first: the picker calling this ends with it, after this returns.
        std::unique_ptr<Pending> done = std::move(it->second);
        pending.erase(it);
        server.remove_interface(key, kRequest);

        log::info("portal: {} file(s), response {}", result.uris.size(), result.response);
        dbus::Writer body;
        if (const auto built = write_chooser_reply(body, result, done->filters, done->choices);
            !built) {
            log::warn("portal: cannot marshal answer ({})", built.error().reason);
            send_other_response(done->reply);
        } else if (const auto sent = done->reply.reply(body); !sent) {
            log::warn("portal: answer: {}", sent.error().reason);
        }
        if (defer_picker_destroy && done->picker) {
            // The picker is still on the stack that called this: retire it on the next loop turn,
            // and own it in Impl so ~Impl() destroys it before EventLoop tears down.
            retired_pickers.push_back(std::move(done->picker));
            const std::shared_ptr<bool> guard = alive;
            loop.post([this, guard] {
                if (*guard) {
                    retired_pickers.clear();
                }
            });
        }
        rest();
    }
};

FileChooser::FileChooser(core::EventLoop& loop, dbus::ObjectServer& server,
                         std::filesystem::path picker)
    : impl_{std::make_unique<Impl>(loop, server, std::move(picker))} {
    Impl& impl = *impl_;
    const auto make_method = [&impl](const char* name, ChooserMethod kind) {
        return dbus::MethodSpec{
            .name = name,
            .in_args =
                {
                    {.name = "handle", .signature = "o"},
                    {.name = "app_id", .signature = "s"},
                    {.name = "parent_window", .signature = "s"},
                    {.name = "title", .signature = "s"},
                    {.name = "options", .signature = "a{sv}"},
                },
            .out_args =
                {
                    {.name = "response", .signature = "u"},
                    {.name = "results", .signature = "a{sv}"},
                },
            .handler =
                [&impl, name, kind](const dbus::ReceivedMessage& message, dbus::MethodReply reply) {
                    impl.handle_call(kind, name, message, std::move(reply));
                },
        };
    };

    dbus::InterfaceSpec iface{
        .name = std::string{kFileChooser},
        .methods =
            {
                make_method("OpenFile", ChooserMethod::open_file),
                make_method("SaveFile", ChooserMethod::save_file),
                make_method("SaveFiles", ChooserMethod::save_files),
            },
    };
    if (const auto added = server.add_interface(kObjectPath, std::move(iface)); !added) {
        log::error("portal: cannot export {}: {}", kFileChooser, added.error().reason);
    }
}

FileChooser::~FileChooser() = default;

void FileChooser::set_idle_handler(std::chrono::milliseconds after, std::function<void()> idle) {
    impl_->idle_after = after;
    impl_->idle = std::move(idle);
    impl_->rest();
}

std::size_t FileChooser::pending() const noexcept { return impl_->pending.size(); }

std::filesystem::path default_picker() {
    std::error_code error;
    const std::filesystem::path self = std::filesystem::read_symlink("/proc/self/exe", error);
    if (error) {
        return "nordend";
    }
    std::filesystem::path installed =
        (self.parent_path() / NORDEND_BIN_FROM_HELPERS / "nordend").lexically_normal();
    if (self.parent_path().filename() == "nordend" && std::filesystem::exists(installed, error)) {
        return installed;
    }
    return self.parent_path() / "nordend";  // the build tree
}

}  // namespace nordend::portal
