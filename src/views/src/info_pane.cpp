#include "nordend/views/info_pane.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "archive_text.hpp"
#include "draw_helpers.hpp"
#include "nordend/archive/archive.hpp"
#include "nordend/core/i18n.hpp"
#include "nordend/engines/engines.hpp"
#include "nordend/fs/icon.hpp"
#include "nordend/views/breadcrumb.hpp"
#include "nordend/views/format.hpp"

namespace nordend::views {
namespace {

constexpr float kPadding = 20.0F;     // either side of the content
constexpr float kMaxColumn = 360.0F;  // the content is at most this wide, centered
constexpr float kTop = 24.0F;
constexpr float kIconSize = 64.0F;
constexpr float kMaxPreview = 0.5F;  // of the pane's height, for a thumbnail
constexpr float kRadius = 6.0F;
constexpr float kRowHeight = 22.0F;
constexpr float kTextSize = 13.0F;
constexpr float kSmallSize = 12.0F;
constexpr float kSectionSize = 11.0F;
constexpr float kLineSize = 11.0F;  // a text file's lines
constexpr float kLineHeight = 15.0F;
constexpr float kPagePadding = 8.0F;
constexpr std::size_t kPageLines = 14;  // at most, under the name

constexpr std::chrono::milliseconds kSumProgress{100};

std::uint64_t sum_percent(std::uint64_t read, std::uint64_t size) {
    return size == 0 ? 100 : std::min<std::uint64_t>(read / ((size / 100) + 1), 100);
}

std::string items_of(std::size_t count) { return core::trnf("{} item", "{} items", count, count); }

std::string folders_of(std::size_t count) {
    return core::trnf("{} folder", "{} folders", count, count);
}

std::string files_of(std::size_t count) { return core::trnf("{} file", "{} files", count, count); }

// "1/2000 s · F5.6 · ISO 200", leaving out what is missing.
std::string exposure_of(const picture::PhotoInfo& photo) {
    std::string out;
    const auto add = [&](const std::string& part) {
        if (!part.empty()) {
            out += (out.empty() ? "" : " · ") + part;
        }
    };
    add(photo.exposure_time);
    add(photo.aperture);
    add(photo.iso.empty() ? photo.iso : "ISO " + photo.iso);
    return out;
}

std::string rating_of(int rating) {
    if (rating < 0) {
        return core::tr("Rejected");
    }
    std::string stars;
    for (int i = 0; i < 5; ++i) {
        stars += i < rating ? "★" : "☆";
    }
    return stars;
}

}  // namespace

// Lays the pane out top to bottom: one column of centered content.
struct InfoPane::Writer {
public:
    Writer(ui::Renderer& renderer, const ui::Rect& bounds, const theme::Palette& palette)
        : renderer_{renderer},
          palette_{palette},
          width_{std::min(bounds.width - (2.0F * kPadding), kMaxColumn)},
          left_{bounds.x + ((bounds.width - width_) / 2.0F)},
          y_{bounds.y + kTop} {}

    [[nodiscard]] float left() const { return left_; }

    [[nodiscard]] float width() const { return width_; }

    [[nodiscard]] float y() const { return y_; }

    void skip(float height) { y_ += height; }

    void centered(std::string_view text, float size, ui::Color color, float advance) {
        const float w = std::min(text_width(renderer_, text, size), width_);
        renderer_.draw_text(text, left_ + ((width_ - w) / 2.0F), y_, size, color, width_,
                            ui::Ellipsis::middle);
        y_ += advance;
    }

    // A section: a thin line, then its title.
    void section(std::string_view title) {
        y_ += 10.0F;
        renderer_.fill_rect({left_, y_, width_, 1.0F / renderer_.scale()},
                            palette_.outline_variant);
        y_ += 12.0F;
        renderer_.draw_text(title, left_, y_, kSectionSize, palette_.on_surface_variant);
        y_ += 20.0F;
    }

    // A label at the left, its value at the right (cut in the middle when long); nothing when the
    // value is empty.
    void row(std::string_view label, const std::string& value,
             ui::Typeface typeface = ui::Typeface::proportional) {
        if (value.empty()) {
            return;
        }
        const float label_width =
            renderer_.draw_text(label, left_, y_, kTextSize, palette_.on_surface_variant);
        const float room = std::max(1.0F, width_ - label_width - 12.0F);
        const float full =
            renderer_.fonts()
                .layout(value, kTextSize, renderer_.scale(), 0.0F, ui::Ellipsis::end, typeface)
                .width /
            renderer_.scale();
        const float shown = std::min(full, room);
        renderer_.draw_text(value, left_ + width_ - shown, y_, kTextSize, palette_.on_surface, room,
                            ui::Ellipsis::middle, typeface);
        y_ += kRowHeight;
    }

    // The same row with text to click at the right; where that was drawn.
    ui::Rect link_row(std::string_view label, std::string_view text) {
        renderer_.draw_text(label, left_, y_, kTextSize, palette_.on_surface_variant);
        const float w = text_width(renderer_, text, kTextSize);
        const float x = left_ + width_ - w;
        renderer_.draw_text(text, x, y_, kTextSize, palette_.primary);
        const ui::Rect link{x - 8.0F, y_ - 4.0F, w + 16.0F, kRowHeight};
        y_ += kRowHeight;
        return link;
    }

    // A SHA-256 in full, in lines of 32 or 16 digits; where they were drawn.
    ui::Rect digits(std::string_view sum, bool selected) {
        const auto width_of = [&](std::size_t count) {
            return renderer_.fonts()
                       .layout(sum.substr(0, count), kSmallSize, renderer_.scale(), 0.0F,
                               ui::Ellipsis::end, ui::Typeface::monospace)
                       .width /
                   renderer_.scale();
        };
        const std::size_t per_line = width_of(32) <= width_ ? 32 : 16;
        const float w = width_of(per_line);
        const ui::Rect area{left_ + width_ - w, y_, w,
                            kLineHeight * static_cast<float>(sum.size() / per_line)};
        if (selected) {
            renderer_.fill_rect(area, palette_.primary.with_alpha(0.3F));
        }
        for (std::size_t at = 0; at < sum.size(); at += per_line) {
            renderer_.draw_text(sum.substr(at, per_line), area.x, y_, kSmallSize,
                                palette_.on_surface, 0.0F, ui::Ellipsis::end,
                                ui::Typeface::monospace);
            y_ += kLineHeight;
        }
        y_ += kRowHeight - kLineHeight;
        return area;
    }

private:
    ui::Renderer& renderer_;
    const theme::Palette& palette_;
    float width_;
    float left_;
    float y_;
};

InfoPane::InfoPane(core::EventLoop& loop, core::WorkerPool& pool, Thumbnails* thumbnails,
                   std::function<void()> redraw)
    : loop_{loop}, pool_{pool}, thumbnails_{thumbnails}, redraw_{std::move(redraw)} {}

InfoPane::~InfoPane() {
    *alive_ = false;
    forget_sum();
    if (job_) {
        job_->cancel();
    }
    if (size_job_) {
        size_job_->cancel();
    }
    if (size_timer_ != 0) {
        loop_.remove(size_timer_);
    }
}

void InfoPane::set_width(float width) {
    width_ = std::clamp(width, kMinWidth, kMaxWidth);
    redraw_();
}

float InfoPane::width_in(float view_width) const {
    const float width = std::min(width_, view_width - kMinContent);
    return width >= kMinWidth ? width : 0.0F;
}

void InfoPane::set_expanded(bool expanded) {
    expanded_ = expanded;
    redraw_();
}

bool InfoPane::scroll(const ui::PointerEvent& event, Clock::time_point now) {
    if (event.x < bounds_.x || event.x >= bounds_.right() || event.y < bounds_.y ||
        event.y >= bounds_.bottom()) {
        return false;
    }
    if (event.wheel_y != 0.0F) {
        scroller_.wheel(event.wheel_y, now);
    } else if (event.scroll_y != 0.0F) {
        scroller_.finger(event.scroll_y, now);
    }
    if (event.scroll_finger && event.scroll_stop) {
        scroller_.release(now);
    }
    redraw_();
    return true;
}

bool InfoPane::click(float x, float y) {
    if (sum_link_.contains(x, y)) {
        if (sum_ && sum_->running) {
            forget_sum();
        } else if (sum_ && !sum_->result.sha256.empty()) {
            if (copy_sum_) {
                copy_sum_(sum_->result.sha256);
            }
        } else {
            start_sum(sum_path_, sum_entry_);
        }
        redraw_();
        return true;
    }
    if (sum_text_.contains(x, y) && sum_) {
        sum_->selected = true;
        redraw_();
        return true;
    }
    if (toggle_.width <= 0.0F || x < toggle_.x || x >= toggle_.right() || y < toggle_.y ||
        y >= toggle_.bottom()) {
        return false;
    }
    set_expanded(!expanded_);
    return true;
}

void InfoPane::request(const std::filesystem::path& path, std::int64_t modified_ns,
                       std::string mime, preview::Kind kind,
                       std::shared_ptr<const fs::MimeDatabase> types) {
    std::string key = std::format("{}\n{}\n{}", path.string(), modified_ns, static_cast<int>(kind));
    if (key == key_) {
        return;
    }
    key_ = std::move(key);
    summary_.reset();
    scroller_.jump_to(0.0F);  // another entry starts at the top
    if (job_) {
        job_->cancel();
    }
    job_ = pool_.submit(
        core::Priority::visible,
        [path, mime = std::move(mime), kind,
         types = std::move(types)](const core::CancelToken& token) {
            return std::make_shared<const preview::Summary>(
                preview::summarize(path, mime, kind, types, token));
        },
        [this, alive = alive_, key = key_](std::shared_ptr<const preview::Summary> summary) {
            if (!*alive || key != key_) {
                return;
            }
            job_.reset();
            summary_ = std::move(summary);
            redraw_();
        });
}

void InfoPane::end_frame() {
    if (!sum_shown_) {
        forget_sum();
    }
}

bool InfoPane::can_sum(const Folder& folder) {
    const fs::Entry* const single = folder.single_selection();
    return single != nullptr && single->kind == fs::EntryKind::file && !folder.is_archive();
}

void InfoPane::start_sum(const Folder& folder) {
    if (can_sum(folder)) {
        const fs::Entry& entry = *folder.single_selection();
        start_sum(folder.path_of(entry), entry);
    }
}

void InfoPane::start_sum(std::filesystem::path path, const fs::Entry& entry) {
    if (sum_ && sum_->path == path && (sum_->running || !sum_->result.sha256.empty())) {
        return;
    }
    forget_sum();
    Sum& sum = sum_.emplace();
    sum.path = std::move(path);
    sum.size = entry.size;
    sum.modified_ns = entry.modified_ns;
    sum.read = std::make_shared<std::atomic<std::uint64_t>>(0);
    sum_thread_ = std::make_unique<fs::ProbeLanes>(loop_, "/proc/self/mountinfo",
                                                   std::chrono::milliseconds{0});
    sum.token = sum_thread_->submit(
        sum.path,
        [path = sum.path, read = sum.read](const core::CancelToken& token) {
            return fs::sha256_of(path, token, *read);
        },
        [this, alive = alive_](fs::Checksum result) {
            if (*alive) {
                sum_done(std::move(result));
            }
        });
    sum.timer = loop_.add_timer(kSumProgress, kSumProgress, [this] {
        if (sum_ && sum_percent(*sum_->read, sum_->size) != sum_->percent) {
            redraw_();
        }
    });
    redraw_();
}

void InfoPane::sum_done(fs::Checksum result) {
    if (!sum_ || !sum_->running) {
        return;
    }
    sum_->running = false;
    sum_->result = std::move(result);
    sum_->token.cancel();
    loop_.remove(sum_->timer);
    sum_thread_.reset();
    redraw_();
}

void InfoPane::forget_sum() {
    if (!sum_) {
        return;
    }
    sum_->token.cancel();
    if (sum_->running) {
        loop_.remove(sum_->timer);
    }
    sum_thread_.reset();
    sum_.reset();
}

bool InfoPane::forget_sum_in(const std::filesystem::path& mount_point) {
    if (!sum_) {
        return false;
    }
    const std::filesystem::path inside = sum_->path.lexically_relative(mount_point);
    if (inside.empty() || *inside.begin() == "..") {
        return false;
    }
    const bool was_read = sum_->running;
    forget_sum();
    return was_read;
}

void InfoPane::deselect_sum() {
    if (sum_ && sum_->selected) {
        sum_->selected = false;
        redraw_();
    }
}

void InfoPane::draw_sum(Writer& out, const theme::Palette& palette,
                        const std::filesystem::path& path, const fs::Entry& entry) {
    if (sum_ && sum_->path != path) {
        forget_sum();
    }
    if (sum_ && (sum_->size != entry.size || sum_->modified_ns != entry.modified_ns)) {
        if (sum_->running) {
            sum_done({.sha256 = {}, .problem = fs::ChecksumProblem::changed, .error = {}});
        } else if (!sum_->result.sha256.empty()) {
            forget_sum();  // of what the file was
        }
    }
    sum_shown_ = true;
    sum_path_ = path;
    sum_entry_ = entry;
    constexpr std::string_view label = "SHA-256";
    if (!sum_) {
        sum_link_ = out.link_row(label, core::tr("Calculate"));
        return;
    }
    if (sum_->running) {
        sum_->percent = sum_percent(*sum_->read, sum_->size);
        sum_link_ =
            out.link_row(label, std::format("{}%  ·  {}", sum_->percent, core::tr("Cancel")));
        return;
    }
    if (!sum_->result.sha256.empty()) {
        sum_link_ = out.link_row(label, core::tr("Copy"));
        sum_text_ = out.digits(sum_->result.sha256, sum_->selected);
        return;
    }
    sum_link_ = out.link_row(label, core::tr("Try Again"));
    out.centered(sum_->result.problem == fs::ChecksumProblem::changed
                     ? std::string{core::tr("The file changed while it was read")}
                     : core::trf("The file cannot be read: {}", sum_->result.error.message()),
                 kSmallSize, palette.error, 20.0F);
}

void InfoPane::forget_summary() {
    forget_sum();
    key_.clear();
    summary_.reset();
    if (job_) {
        job_->cancel();
        job_.reset();
    }
}

void InfoPane::measure(std::vector<std::filesystem::path> roots, std::string key) {
    if (key == size_key_) {
        return;
    }
    size_key_ = std::move(key);
    size_.reset();
    size_done_ = false;
    if (size_timer_ != 0) {
        loop_.remove(size_timer_);
        size_timer_ = 0;
    }
    if (size_job_) {
        size_job_->cancel();
        size_job_.reset();
    }
    if (roots.empty()) {
        return;
    }
    size_timer_ = loop_.add_timer(
        kMeasureDelay, std::chrono::milliseconds{0}, [this, roots = std::move(roots)] {
            size_timer_ = 0;
            size_ = fs::Tally{};  // "Counting…"
            redraw_();
            size_job_ = pool_.submit_streaming(
                core::Priority::nearby,
                [roots](const core::CancelToken& token, auto emit) {
                    // One measurer for all: a file hard-linked from two of them counts once.
                    fs::Measurer measurer{
                        {}, token, [&emit](const fs::Tally& tally) { emit(tally); }};
                    for (const std::filesystem::path& root : roots) {
                        measurer.add(root);
                    }
                    return measurer.tally();
                },
                [this, alive = alive_](const fs::Tally& tally) {
                    if (*alive) {
                        size_ = tally;
                        redraw_();
                    }
                },
                [this, alive = alive_](const fs::Tally& tally) {
                    if (*alive) {
                        size_job_.reset();
                        size_ = tally;
                        size_done_ = true;
                        redraw_();
                    }
                });
        });
}

std::string InfoPane::size_text() const {
    if (!size_) {
        return {};
    }
    if (size_->remote && size_->entries() == 0) {
        return "—";  // not walked on a network file system
    }
    if (!size_done_) {
        return size_->bytes == 0 ? std::string{core::tr("Counting…")}
                                 : core::trf("Counting… {}", format_size(size_->bytes));
    }
    return size_->complete() ? format_size(size_->bytes)
                             : core::trf("at least {}", format_size(size_->bytes));
}

void InfoPane::draw(ui::Renderer& renderer, const ui::Rect& bounds, const theme::Palette& palette,
                    ui::IconSet& icons, const Folder& folder, Clock::time_point now) {
    toggle_ = sum_link_ = sum_text_ = {};
    shown_name_.clear();
    shown_icon_.clear();
    bounds_ = bounds;
    // Scrolls when the content (as tall as at the last draw) does not fit.
    scroller_.set_extent(content_height_, bounds.height);
    scroller_.advance(now);
    const float offset = scroller_.offset();
    renderer.push_clip(bounds);
    Writer out{renderer, {bounds.x, bounds.y - offset, bounds.width, bounds.height}, palette};
    const auto finish = [&] {
        content_height_ = out.y() - (bounds.y - offset) + kTop;
        renderer.pop_clip();
    };
    const auto icon = [&](std::string_view name, ui::Color color) {
        shown_icon_.assign(name);
        icons.draw(renderer, name, out.left() + ((out.width() - kIconSize) / 2.0F), out.y(),
                   kIconSize, color);
        out.skip(kIconSize + 18.0F);
    };

    const fs::Entry* const single = folder.single_selection();
    if (single == nullptr && folder.selected_count() > 1) {
        // Several entries: how many, of which kind, and how big (with folders, added up on a
        // worker as for one; inside an archive nothing is measured on disk).
        const SelectionSummary& selection = folder.summary();
        const bool in_archive = folder.is_archive();
        if (selection.folders > 0 && !in_archive) {
            std::vector<std::filesystem::path> roots;
            std::string key = folder.path().string();
            const std::vector<std::string> names = folder.selected_names();
            const std::unordered_set<std::string_view> selected{names.begin(), names.end()};
            // Search results may hold a folder and what is in it: counted once.
            const auto counted = [&selected](std::string_view name) {
                for (std::size_t slash = name.rfind('/'); slash != std::string_view::npos;
                     slash = name.rfind('/')) {
                    name = name.substr(0, slash);
                    if (selected.contains(name)) {
                        return true;
                    }
                }
                return false;
            };
            for (const fs::Entry& entry : folder.entries()) {
                if (!selected.contains(entry.name)) {
                    continue;
                }
                const std::filesystem::path entry_path = folder.path_of(entry);
                if (!counted(entry.name)) {
                    roots.push_back(entry_path);
                }
                key += '\0';
                key += entry_path.string();
            }
            measure(std::move(roots), std::move(key));
        } else {
            measure({}, {});
        }
        icon("files", palette.on_surface_variant);
        out.centered(items_of(selection.folders + selection.files), 15.0F, palette.on_surface,
                     22.0F);
        std::string kinds;
        if (selection.folders > 0) {
            kinds = folders_of(selection.folders);
        }
        if (selection.files > 0) {
            kinds += (kinds.empty() ? "" : ", ") + files_of(selection.files);
        }
        out.centered(kinds, kSmallSize, palette.on_surface_variant, 20.0F);
        if (selection.folders > 0 && !in_archive) {
            out.section(core::tr("INFORMATION"));
            out.row(core::tr("Size"), size_text());
        } else if (selection.folders == 0 && selection.files > 0) {
            out.section(core::tr("INFORMATION"));
            out.row(core::tr("Size"), format_size(selection.bytes));
        }
        finish();
        return;
    }

    const fs::MimeDatabase& mime = folder.mime();
    const std::filesystem::path path = single == nullptr ? folder.base() : folder.path_of(*single);
    fs::Entry typed;
    preview::Kind kind = preview::Kind::info;
    const engines::Family* family = nullptr;
    if (single != nullptr) {
        typed = *single;
        typed.mime = folder.mime_of(*single);
        kind = preview::provider_for(mime, typed.mime).kind();
        if (!single->is_directory()) {
            family = engines::installed()->find(mime, typed.mime);
        }
    }
    // Inside an archive (0.9.0) nothing is on disk: no size walked, no summary read; what the
    // archive says is below.
    const bool in_archive = folder.is_archive();
    const bool on_phone = folder.is_phone();
    if (single != nullptr && single->is_directory() && !in_archive && !on_phone) {
        measure({path}, std::format("{}\n{}", path.string(), single->modified_ns));
    } else {
        measure({}, {});
    }
    // For search results and the trash folder as a whole the pane shows only the count.
    const bool results = single == nullptr && folder.is_search();
    const bool trash = single == nullptr && folder.is_trash();
    if (in_archive || results || trash) {
        forget_summary();
    } else {
        request(path, single == nullptr ? 0 : single->modified_ns,
                single == nullptr ? std::string{} : std::string{mime.name(typed.mime)}, kind,
                folder.shared_mime());
    }
    const preview::Summary* const summary = summary_.get();
    const preview::Info* const info = summary == nullptr ? nullptr : &summary->info;
    const picture::PhotoInfo* const photo =
        summary == nullptr || !summary->photo ? nullptr : &*summary->photo;
    const preview::Archive* const held =
        summary == nullptr || !summary->archive ? nullptr : &*summary->archive;
    const preview::Pdf* const pdf = summary == nullptr || !summary->pdf ? nullptr : &*summary->pdf;

    // The preview takes the pane's whole width (a wider pane, a larger photo); the rows keep to
    // the column.
    const float preview_width = bounds.width - (2.0F * kPadding);
    const float preview_left = bounds.x + kPadding;
    const float box = std::min(preview_width, bounds.height * kMaxPreview);
    const auto preview_size = [&] {
        return thumbs::size_for(
            static_cast<std::uint32_t>(std::lround(std::max(1.0F, box * renderer.scale()))));
    };
    const auto draw_thumbnail = [&](const ui::Texture& thumbnail) {
        const float fit = box / static_cast<float>(std::max(thumbnail.width(), thumbnail.height()));
        const float w = static_cast<float>(thumbnail.width()) * fit;
        const float h = static_cast<float>(thumbnail.height()) * fit;
        const ui::Rect rect{preview_left + ((preview_width - w) / 2.0F),
                            out.y() + ((box - h) / 2.0F), w, h};
        renderer.draw_shadow({rect.x, rect.y + 4.0F, rect.width, rect.height},
                             ui::Corners::all(kRadius), 12.0F, palette.shadow.with_alpha(0.5F));
        renderer.draw_image(thumbnail, rect, ui::Corners::all(kRadius));
    };
    const ui::Texture* video_thumbnail = nullptr;
    if (single != nullptr && !single->is_directory() && kind == preview::Kind::info &&
        thumbnails_ != nullptr && !in_archive && !on_phone && is_video_mime(mime, typed.mime)) {
        video_thumbnail = thumbnails_->lookup(path, single->modified_ns, preview_size());
    }
    if (single == nullptr) {
        icon(results ? "files" : (trash ? "trash" : "folder"), palette.primary);
    } else if (kind == preview::Kind::image && family != nullptr && family->thumbnails) {
        // A square as wide as the pane (at most half its height), always reserved: nothing
        // moves when the thumbnail arrives.
        const ui::Texture* thumbnail = nullptr;
        if (thumbnails_ != nullptr && !in_archive && !on_phone) {
            thumbnail =
                thumbnails_->get(path, single->modified_ns, preview_size(), mime.name(typed.mime));
        }
        if (thumbnail != nullptr) {
            draw_thumbnail(*thumbnail);
        } else {
            icons.draw(renderer, fs::icon_name(mime, typed),
                       out.left() + ((out.width() - kIconSize) / 2.0F),
                       out.y() + ((box - kIconSize) / 2.0F), kIconSize, palette.on_surface_variant);
        }
        out.skip(box + 18.0F);
    } else if (video_thumbnail != nullptr) {
        draw_thumbnail(*video_thumbnail);
        out.skip(box + 18.0F);
    } else if (summary != nullptr && summary->text && !summary->text->lines.empty()) {
        // The first lines on a small page.
        const std::vector<std::string>& lines = summary->text->lines;
        const std::vector<std::vector<text::Span>>& spans = summary->text->spans;
        const theme::SyntaxColors& colours = palette.syntax;
        const std::size_t count = std::min(lines.size(), kPageLines);
        const float height = (static_cast<float>(count) * kLineHeight) + (2.0F * kPagePadding);
        const ui::Rect page{preview_left, out.y(), preview_width, height};
        renderer.draw_box(page,
                          {.fill = palette.code_background, .radius = ui::Corners::all(kRadius)});
        for (std::size_t i = 0; i < count; ++i) {
            const std::vector<ui::ColorRun> runs = i < spans.size()
                                                       ? colour_runs(spans[i], colours, 1.0F)
                                                       : std::vector<ui::ColorRun>{};
            renderer.draw_text_runs(lines[i], page.x + kPagePadding,
                                    page.y + kPagePadding + (static_cast<float>(i) * kLineHeight),
                                    kLineSize, palette.code_muted, runs,
                                    page.width - (2.0F * kPagePadding), ui::Ellipsis::end,
                                    ui::Typeface::monospace);
        }
        out.skip(height + 18.0F);
    } else {
        icon(fs::icon_name(mime, typed),
             single->is_directory() ? palette.primary : palette.on_surface_variant);
    }

    // Name and type.
    std::string name =
        single == nullptr ? path.filename().string() : std::string{single->file_name()};
    if (name.empty()) {
        name = path.string();  // the root
    }
    if (results) {
        name = results_title(folder.model().search().query);
    } else if (trash) {
        name = core::tr("Trash");
    }
    shown_name_ = name;
    out.centered(name, 15.0F, palette.on_surface, 22.0F);
    std::string type = core::tr("Folder");
    if (single != nullptr) {
        type =
            typed.mime == fs::kUnknownMime ? std::string{"…"} : std::string{mime.name(typed.mime)};
    }
    if (!results && !trash) {
        out.centered(type, kSmallSize, palette.on_surface_variant, 20.0F);
    }

    // What it is.
    out.section(core::tr("INFORMATION"));
    if (single == nullptr) {
        out.row(core::tr("Items"), std::format("{}", folder.entries().size()));
    } else if (single->is_directory()) {
        // As many as the folder will show when opened.
        out.row(core::tr("Items"),
                info != nullptr && info->items
                    ? std::format("{}", folder.shows_hidden() ? *info->items
                                                              : *info->items - info->hidden_items)
                    : std::string{});
        out.row(core::tr("Size"), size_text());
        if (size_done_ && size_ && !size_->remote && size_->folders > 0) {
            // What is inside: the folder itself left out.
            out.row(core::tr("Contains"),
                    std::format("{}, {}", files_of(size_->files), folders_of(size_->folders - 1)));
        }
    } else {
        out.row(core::tr("Size"), format_size(single->size));
        if (const archive::Entry* const packed = folder.model().archive_entry(single->name);
            packed != nullptr && packed->packed != packed->size) {
            out.row(core::tr("Compressed"), format_size(packed->packed));
        }
        // An archive: what it holds, once listed.
        if (held != nullptr) {
            const ArchiveRows rows = archive_rows(*held);
            out.row(core::tr("Contains"), rows.contains);
            out.row(core::tr("Unpacked"), rows.unpacked);
            out.row(core::tr("Encrypted"), rows.encrypted);
            out.row(core::tr("Not readable yet"), rows.unsupported);
        }
        // The dot on the icon, in words (issue #17): for a file of a type that runs.
        if (!folder.is_trash() && folder.type_runs(*single)) {
            out.row(core::tr("Runs as program"),
                    folder.runs_as_program(*single) ? core::tr("Yes") : core::tr("No"));
        }
    }
    if (photo != nullptr && photo->width > 0) {
        out.row(core::tr("Dimensions"), std::format("{} × {}", photo->width, photo->height));
    }
    if (info != nullptr && info->created_ns) {
        out.row(core::tr("Created"), format_time(*info->created_ns));
    }
    if (single != nullptr) {
        out.row(core::tr("Modified"), format_time(single->modified_ns));
        // In the trash: where it was, and when it went.
        if (const fs::TrashedItem* const item = folder.model().trashed(single->name)) {
            out.row(core::tr("Original location"),
                    item->info.outside
                        ? core::trf("{} (off its disk)", item->info.original.parent_path().string())
                        : item->info.original.parent_path().string());
            std::string deleted = item->info.deleted;
            std::ranges::replace(deleted, 'T', ' ');
            out.row(core::tr("Deleted"), deleted);
        }
    }
    if (can_sum(folder)) {
        draw_sum(out, palette, path, *single);
    }

    // The shot.
    const std::string exposure = photo == nullptr ? std::string{} : exposure_of(*photo);
    if (photo != nullptr && (!photo->camera.empty() || !exposure.empty() || photo->rating)) {
        out.section(core::tr("PHOTO"));
        out.row(core::tr("Camera"), photo->camera);
        out.row(core::tr("Lens"), photo->lens);
        out.row(core::tr("Exposure"), exposure);
        out.row(core::tr("Focal length"), photo->focal_length);
        out.row(core::tr("Taken"), photo->taken);
        out.row(core::tr("Rating"), photo->rating ? rating_of(*photo->rating) : std::string{});
    }

    // A PDF document's metadata.
    if (pdf != nullptr &&
        (pdf->has_pages || !pdf->title.empty() || !pdf->author.empty() || pdf->encrypted)) {
        out.section(core::tr("DOCUMENT"));
        if (pdf->has_pages) {
            out.row(core::tr("Pages"), std::format("{}", pdf->pages));
        }
        out.row(core::tr("Title"), pdf->title);
        out.row(core::tr("Author"), pdf->author);
        if (pdf->encrypted) {
            out.row(core::tr("Encrypted"), core::tr("Yes"));
        }
    }

    // The rest, on request.
    if (info != nullptr) {
        out.skip(8.0F);
        const std::string_view label =
            expanded_ ? core::tr("Fewer details") : core::tr("More details");
        const float label_width = text_width(renderer, label, kTextSize);
        const float total = label_width + 6.0F + 12.0F;
        const float x = out.left() + ((out.width() - total) / 2.0F);
        renderer.draw_text(label, x, out.y(), kTextSize, palette.primary);
        icons.draw(renderer, expanded_ ? "chevron-up" : "chevron-down", x + label_width + 6.0F,
                   out.y() + 2.0F, 12.0F, palette.primary);
        toggle_ = {x - 8.0F, out.y() - 4.0F, total + 16.0F, kRowHeight};
        out.skip(kRowHeight);
        if (expanded_) {
            out.section(core::tr("MORE"));
            out.row(core::tr("Permissions"), info->permissions, ui::Typeface::monospace);
            if (!info->owner.empty()) {
                out.row(core::tr("Owner"), info->owner + " · " + info->group);
            }
            out.row(core::tr("Location"), path.parent_path().string());
            out.row(core::tr("Link to"), info->link_target);
            if (photo != nullptr) {
                out.row(core::tr("Program"), translated(photo->program));
                out.row(core::tr("Compensation"), photo->exposure_bias);
                out.row(core::tr("Metering"), translated(photo->metering));
                out.row(core::tr("White balance"), translated(photo->white_balance));
                out.row(core::tr("Flash"), translated(photo->flash));
                out.row(core::tr("Software"), photo->software);
            }
            if (pdf != nullptr) {
                out.row(core::tr("Subject"), pdf->subject);
                out.row(core::tr("Creator"), pdf->creator);
                out.row(core::tr("Producer"), pdf->producer);
                if (!pdf->version.empty()) {
                    out.row(core::tr("Version"), "PDF " + pdf->version);
                }
            }
        }
        if (!info->error.empty()) {
            out.skip(6.0F);
            out.centered(translated(info->error), kSmallSize, palette.error, 20.0F);
        } else if (const std::string problem =
                       held == nullptr ? std::string{} : archive_problem(*held);
                   !problem.empty()) {
            out.skip(6.0F);
            out.centered(problem, kSmallSize, palette.error, 20.0F);
        } else if (pdf != nullptr && !pdf->problem.empty()) {
            out.skip(6.0F);
            out.centered(translated(pdf->problem), kSmallSize, palette.error, 20.0F);
        }
    }
    finish();
}

}  // namespace nordend::views
