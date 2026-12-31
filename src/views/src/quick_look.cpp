#include "nordend/views/quick_look.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <format>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>
#include <xkbcommon/xkbcommon-keysyms.h>

#include "archive_text.hpp"
#include "draw_helpers.hpp"
#include "markdown_view.hpp"
#include "nordend/archive/archive.hpp"
#include "nordend/core/i18n.hpp"
#include "nordend/core/log.hpp"
#include "nordend/fs/icon.hpp"
#include "nordend/picture/image.hpp"
#include "nordend/picture/scale.hpp"
#include "nordend/views/format.hpp"

namespace nordend::views {
namespace {

// An entry inside an archive (0.9.0), as Quick Look reads it: the archive, and the entry
// (nullopt for a folder the archive only names).
struct ArchiveSource {
    std::filesystem::path archive;
    archive::Format format{archive::Format::unknown};
    std::optional<archive::Entry> entry;
    bool directory{false};
};

// The most of an archive's entry Quick Look reads into memory.
constexpr std::uint64_t kMaxArchiveEntryBytes = std::uint64_t{256} * 1024 * 1024;

// An archive's entry as a provider shows it: read by the engine into a memfd, which the provider
// opens as /proc/self/fd/N; folders and types without a picture or text get the information
// card from what the archive says. Nothing is written to disk.
preview::Content load_from_archive(const preview::Provider& provider, preview::Request request,
                                   const ArchiveSource& source, const core::CancelToken& cancel) {
    const bool readable = source.entry && (source.entry->type == archive::Type::file) &&
                          source.entry->unreadable == archive::Unreadable::none;
    // An archive inside an archive is not opened: the card, as for a file of no known kind.
    if (provider.kind() == preview::Kind::info || provider.kind() == preview::Kind::archive ||
        !readable) {
        preview::Info info;
        std::uint32_t mode = source.entry ? source.entry->mode : 0755U;
        if (source.directory) {
            mode |= S_IFDIR;
        } else if (source.entry && source.entry->type == archive::Type::symlink) {
            mode |= S_IFLNK;
            info.link_target = source.entry->link;
        } else {
            mode |= S_IFREG;
        }
        info.permissions = preview::permissions_text(mode);
        if (source.entry && source.entry->unreadable == archive::Unreadable::encrypted) {
            info.error = core::translatable("it is encrypted");
        } else if (source.entry && source.entry->unreadable == archive::Unreadable::method) {
            info.error = core::translatable("its compression is not read yet");
        }
        return info;
    }
    const int fd = ::memfd_create("nordend-quick-look", MFD_CLOEXEC);
    if (fd < 0) {
        return preview::Info{.permissions = {},
                             .owner = {},
                             .group = {},
                             .link_target = {},
                             .items = std::nullopt,
                             .hidden_items = 0,
                             .created_ns = std::nullopt,
                             .error = core::translatable("out of memory")};
    }
    const archive::Read read = archive::read_archive_entry(
        source.archive, source.format, *source.entry, fd, kMaxArchiveEntryBytes);
    if (read.failure != archive::Failure::none) {
        ::close(fd);
        preview::Info info;
        info.error = read.failure == archive::Failure::too_large
                         ? core::translatable("too large to show from inside the archive")
                         : read.detail;
        return info;
    }
    request.path = "/proc/self/fd/" + std::to_string(fd);
    preview::Content content = provider.load(request, cancel);
    ::close(fd);
    return content;
}

// Milliseconds from then to now.
double since(QuickLook::Clock::time_point then) {
    return std::chrono::duration<double, std::milli>(QuickLook::Clock::now() - then).count();
}

// Downscales an oversized image on a worker before premultiplying so GPU upload never refuses it.
void prepare_for_gpu(picture::Image& image, std::uint32_t max_texture_size) {
    if (max_texture_size > 0 &&
        (image.width > max_texture_size || image.height > max_texture_size) &&
        ui::Texture::valid_rgba_size(image.width, image.height, image.rgba.size())) {
        image = picture::scale_to_fit(image, max_texture_size, max_texture_size);
    }
    picture::premultiply(image);
}

constexpr float kMargin = 32.0F;         // around the image
constexpr float kCaptionHeight = 44.0F;  // under it
constexpr float kRadius = 6.0F;
constexpr float kCardWidth = 340.0F;
constexpr float kCardIcon = 96.0F;
constexpr float kRowHeight = 24.0F;
constexpr float kArchiveCardWidth = 420.0F;
constexpr float kArchiveIcon = 64.0F;
constexpr float kEntryHeight = 24.0F;  // an archive's entry, under its summary
constexpr float kEntryIcon = 16.0F;
constexpr auto kFade = std::chrono::milliseconds{140};

// The text page.
constexpr float kTextSize = 13.0F;
constexpr float kLineHeight = QuickLook::kTextLineHeight;
constexpr float kPagePadding = 16.0F;
constexpr float kGutterGap = 16.0F;     // between the line numbers and the text
constexpr float kPageColumns = 120.0F;  // characters a page is wide, at most
// Selecting past the lines' top or bottom scrolls: this many logical pixels a second for each
// pixel beyond, at most kAutoscrollMax.
constexpr float kAutoscrollPerPixel = 12.0F;
constexpr float kAutoscrollMax = 4000.0F;
constexpr float kPageRadius = 10.0F;
constexpr float kMdPadX = 28.0F;
constexpr float kMdPadY = 22.0F;
constexpr float kMdMaxWidth = 780.0F;
constexpr float kMdTableMaxWidth = 860.0F;

// Where a shadow falls: a little below what casts it.
ui::Rect shifted_down(ui::Rect rect) {
    rect.y += 6.0F;
    return rect;
}

float fade_at(QuickLook::Clock::time_point opened, QuickLook::Clock::time_point now) {
    const auto elapsed = std::chrono::duration<float>(now - opened).count();
    return std::clamp(elapsed / std::chrono::duration<float>(kFade).count(), 0.0F, 1.0F);
}

// A label at the card's left, its value at its right (long values, a link target, cut in the
// middle, keeping their end).
void draw_row(ui::Renderer& renderer, const ui::Rect& card, float y, std::string_view label,
              const std::string& value, ui::Typeface typeface, const theme::Palette& palette,
              float fade) {
    const float label_width = renderer.draw_text(label, card.x + 20.0F, y, 13.0F,
                                                 palette.on_surface_variant.with_alpha(fade));
    const float room = card.width - 40.0F - label_width - 16.0F;
    const float full =
        renderer.fonts()
            .layout(value, 13.0F, renderer.scale(), 0.0F, ui::Ellipsis::end, typeface)
            .width /
        renderer.scale();
    const float width = std::min(full, room);
    renderer.draw_text(value, card.right() - 20.0F - width, y, 13.0F,
                       palette.on_surface.with_alpha(fade), room, ui::Ellipsis::middle, typeface);
}

// A caption in a pill under area.
void draw_caption(ui::Renderer& renderer, const ui::Rect& area, const theme::Palette& palette,
                  const std::string& caption, float fade) {
    const float text_width_px = std::min(text_width(renderer, caption, 13.0F), area.width - 32.0F);
    const ui::Rect pill{area.x + ((area.width - text_width_px) / 2.0F) - 14.0F,
                        area.bottom() + 12.0F, text_width_px + 28.0F, 26.0F};
    renderer.draw_box(pill, {.fill = palette.surface_container_high.with_alpha(0.92F * fade),
                             .radius = ui::Corners::all(13.0F)});
    renderer.draw_text(caption, pill.x + 14.0F, pill.y + 5.0F, 13.0F,
                       palette.on_surface.with_alpha(fade), text_width_px, ui::Ellipsis::middle);
}

// A texture with Quick Look's rounded frame and drop shadow.
void draw_framed(ui::Renderer& renderer, const ui::Texture& texture, const ui::Rect& rect,
                 const theme::Palette& palette, float fade) {
    if (!rect.empty()) {
        renderer.draw_shadow(shifted_down(rect), ui::Corners::all(kRadius), 18.0F,
                             palette.shadow.with_alpha(0.6F * fade));
        renderer.draw_image(texture, rect, ui::Corners::all(kRadius), fade);
    }
}

ui::Rect fitted_image_rect(const ui::Rect& area, std::uint32_t image_width,
                           std::uint32_t image_height, float scale,
                           float max_physical_scale) noexcept {
    if (area.empty() || image_width == 0 || image_height == 0 || scale <= 0.0F) {
        return {};
    }
    const auto width = static_cast<float>(image_width);
    const auto height = static_cast<float>(image_height);
    const float fit =
        std::min({area.width / width, area.height / height, max_physical_scale / scale});
    const float shown_width = width * fit;
    const float shown_height = height * fit;
    return {area.x + ((area.width - shown_width) / 2.0F),
            area.y + ((area.height - shown_height) / 2.0F), shown_width, shown_height};
}

}  // namespace

QuickLook::QuickLook(core::EventLoop& loop, core::WorkerPool& pool,
                     std::shared_ptr<const fs::MimeDatabase> mime,
                     std::shared_ptr<const thumbs::Cache> thumbnails, std::function<void()> redraw,
                     Thumbnails* prepared)
    : loop_{loop},
      pool_{pool},
      mime_{std::move(mime)},
      thumbnails_{std::move(thumbnails)},
      prepared_{prepared},
      redraw_{std::move(redraw)} {
    const char* neighbours = std::getenv(  // NOLINT(concurrency-mt-unsafe): at startup
        "NORDEND_QUICK_LOOK_NEIGHBOURS");
    neighbours_ = neighbours == nullptr || std::string_view{neighbours} != "0";
}

QuickLook::~QuickLook() {
    *alive_ = false;
    loop_.remove(notice_timer_);
    loop_.remove(resize_timer_);
    cancel_settle_timer();
    release_held();
    for (auto& [key, slot] : slots_) {
        drop(key, slot);
    }
}

void QuickLook::set_resize_debounce(std::chrono::milliseconds delay) noexcept {
    resize_debounce_ = std::max(delay, std::chrono::milliseconds{1});
}

void QuickLook::set_resize_clock(NowFn now) {
    resize_now_ = now ? std::move(now) : NowFn{[] { return Clock::now(); }};
}

const preview::Provider& QuickLook::provider_of(const fs::Entry& entry) const {
    return preview::provider_for(*mime_, folder_->mime_of(entry));
}

bool QuickLook::is_cached_video(const fs::Entry& entry) const {
    return !entry.is_directory() && !folder_->is_archive() &&
           provider_of(entry).kind() == preview::Kind::info &&
           is_video_mime(*mime_, folder_->mime_of(entry));
}

// The provider (and cached-video eligibility) is part of the key: an entry whose type becomes
// known (sniffed) gets a new slot.
std::string QuickLook::key_of(const fs::Entry& entry) const {
    return std::format("{}\n{}\n{}\n{}\n{}", folder_->path_of(entry).string(), entry.modified_ns,
                       entry.size, static_cast<int>(provider_of(entry).kind()),
                       is_cached_video(entry) ? 1 : 0);
}

const ui::Texture* QuickLook::held_texture() const {
    if (held_.texture) {
        return held_.texture.get();
    }
    if (held_.slot_key.empty()) {
        return nullptr;
    }
    const auto it = slots_.find(held_.slot_key);
    if (it == slots_.end()) {
        return nullptr;
    }
    const Slot& slot = it->second;
    return held_.thumbnail ? slot.thumbnail_texture.get() : slot.image_texture.get();
}

Thumbnails::Ready QuickLook::peek_thumbnail(const fs::Entry& entry) const {
    if (prepared_ == nullptr || !folder_ || folder_->is_archive() ||
        preview::is_font(mime_->name(folder_->mime_of(entry)))) {
        return {};
    }
    const Thumbnails::Ready ready =
        prepared_->peek(folder_->path_of(entry), entry.modified_ns).value_or(Thumbnails::Ready{});
    if (ready.texture == nullptr) {
        return {};
    }
    const bool has_dims = (ready.full_width > 0 && ready.full_height > 0) ||
                          (ready.shown_width > 0 && ready.shown_height > 0);
    if (ready.size == thumbs::Size::normal && !has_dims) {
        return {};
    }
    return ready;
}

void QuickLook::arm_hold_timer(std::chrono::milliseconds delay) {
    if (hold_timer_ != 0) {
        loop_.remove(hold_timer_);
    }
    hold_timer_ = loop_.add_timer(delay, std::chrono::milliseconds{0}, [this] {
        hold_timer_ = 0;
        if (held_.holding || held_.texture) {
            release_held();
        }
        redraw_();
    });
}

void QuickLook::release_held() {
    if (hold_timer_ != 0) {
        loop_.remove(hold_timer_);
        hold_timer_ = 0;
    }
    if (held_.texture) {
        retired_.push_back(std::move(held_.texture));
    }
    held_ = {};
}

void QuickLook::arm_settle_timer(std::string key) {
    cancel_settle_timer();
    settle_key_ = std::move(key);
    settle_timer_ = loop_.add_timer(kSettleDelay, std::chrono::milliseconds{0}, [this] {
        const std::string target = std::move(settle_key_);
        settle_timer_ = 0;
        settle_key_.clear();
        if (!is_open() || target != shown_key_) {
            return;
        }
        const fs::Entry* const entry = folder_->cursor_entry();
        const auto it = slots_.find(shown_key_);
        if (entry == nullptr || it == slots_.end() || key_of(*entry) != shown_key_) {
            return;
        }
        if (!it->second.content && !it->second.content_job) {
            submit_content(shown_key_, it->second, *entry, true, false);
        }
    });
}

void QuickLook::cancel_settle_timer() {
    if (settle_timer_ != 0) {
        loop_.remove(settle_timer_);
        settle_timer_ = 0;
    }
    settle_key_.clear();
}

void QuickLook::drop(std::string_view key, Slot& slot) {
    for (std::optional<core::CancelToken>* job : {&slot.thumbnail_job, &slot.content_job}) {
        if (*job) {
            (*job)->cancel();
            job->reset();
        }
    }
    slot.resize_job_active = false;
    slot.replace_image_texture = false;
    if (!held_.slot_key.empty() && held_.slot_key == key) {
        if (held_.holding && !held_.texture) {
            held_.texture =
                std::move(held_.thumbnail ? slot.thumbnail_texture : slot.image_texture);
            if (!held_.texture) {
                release_held();
            } else {
                held_.slot_key.clear();
            }
        } else {
            held_.slot_key.clear();
        }
    }
    for (std::unique_ptr<ui::Texture>* texture : {&slot.thumbnail_texture, &slot.image_texture}) {
        if (*texture) {
            retired_.push_back(std::move(*texture));
        }
    }
}

void QuickLook::clear_slots() {
    for (auto& [key, slot] : slots_) {
        drop(key, slot);
    }
    slots_.clear();
    shown_order_ = 0;
}

void QuickLook::open(std::shared_ptr<Folder> folder, Clock::time_point now) {
    clear_notice();
    release_held();
    opened_ = now;
    shown_since_ = now;
    follow(std::move(folder), now);
}

void QuickLook::close() {
    const bool was_open = is_open();
    clear_notice();
    cancel_resize_timer();
    cancel_settle_timer();
    release_held();
    text_bar_.reset();
    sideways_bar_.reset();
    clear_slots();
    folder_.reset();
    shown_name_.clear();
    shown_key_.clear();
    selection_.clear();
    selecting_ = false;
    layout_ = {};
    bottom_for_.clear();
    markdown_source_ = false;
    preview_btn_ = {};
    source_btn_ = {};
    hovered_toggle_ = 0;
    markdown_view_.reset();
    redraw_();
    if (was_open && on_close_) {
        on_close_();
    }
}

void QuickLook::on_context_lost() {
    cancel_resize_timer();
    cancel_settle_timer();
    release_held();
    clear_slots();
    for (std::unique_ptr<ui::Texture>& texture : retired_) {
        if (texture) {
            texture->abandon();
        }
    }
    retired_.clear();
    if (folder_) {
        follow(folder_, Clock::now());
    }
}

void QuickLook::show_notice(std::string text, bool error, std::chrono::milliseconds time) {
    if (!is_open() || text.empty()) {
        return;
    }
    if (notice_timer_ != 0) {
        loop_.remove(notice_timer_);
    }
    notice_ = std::move(text);
    notice_error_ = error;
    notice_timer_ = loop_.add_timer(time, std::chrono::milliseconds{0}, [this] {
        notice_timer_ = 0;
        notice_.clear();
        notice_error_ = false;
        redraw_();
    });
    redraw_();
}

void QuickLook::clear_notice() {
    if (notice_timer_ != 0) {
        loop_.remove(notice_timer_);
        notice_timer_ = 0;
    }
    notice_.clear();
    notice_error_ = false;
}

void QuickLook::submit_content(const std::string& key, Slot& slot, const fs::Entry& entry,
                               bool current, bool keep_existing) {
    if (slot.content_job) {
        slot.content_job->cancel();
        slot.content_job.reset();
    }
    const std::uint64_t generation = ++slot.content_generation;
    const preview::Provider& provider = provider_of(entry);
    std::optional<ArchiveSource> source;
    if (folder_->is_archive()) {
        const fs::DirectoryModel& model = folder_->model();
        source = ArchiveSource{.archive = model.archive_location().archive,
                               .format = model.archive_format(),
                               .entry = std::nullopt,
                               .directory = entry.is_directory()};
        if (const archive::Entry* found = model.archive_entry(entry.name)) {
            source->entry = *found;
        }
    }
    slot.requested = Clock::now();
    slot.in_advance = !current;

    struct Made {
        std::shared_ptr<preview::Content> content;
        Clock::time_point started;
        Clock::time_point made;
    };

    const std::uint32_t max_tex = ui::Texture::max_size();
    const std::uint32_t req_width = max_tex > 0 ? std::min(target_width_, max_tex) : target_width_;
    const std::uint32_t req_height =
        max_tex > 0 ? std::min(target_height_, max_tex) : target_height_;
    slot.requested_width = req_width;
    slot.requested_height = req_height;
    slot.resize_job_active = keep_existing;
    slot.content_job = pool_.submit(
        current ? core::Priority::visible : core::Priority::nearby,
        [&provider, source = std::move(source),
         request = preview::Request{.path = slot.path,
                                    .mime = std::string{mime_->name(folder_->mime_of(entry))},
                                    .width = req_width,
                                    .height = req_height,
                                    .types = mime_,
                                    .shown = current}](const core::CancelToken& token) {
            const Clock::time_point started = Clock::now();
            auto content = std::make_shared<preview::Content>(
                source ? load_from_archive(provider, request, *source, token)
                       : provider.load(request, token));
            if (auto* loaded = std::get_if<picture::Loaded>(content.get())) {
                prepare_for_gpu(loaded->image, ui::Texture::max_size());
            }
            return Made{.content = std::move(content), .started = started, .made = Clock::now()};
        },
        [this, alive = alive_, key, generation, keep_existing](Made made) {
            if (!*alive) {
                return;
            }
            const auto it = slots_.find(key);
            if (it == slots_.end()) {
                return;
            }
            Slot& arrived = it->second;
            if (arrived.content_generation != generation) {
                return;  // superseded by a newer request (e.g. another shrink)
            }
            arrived.content_job.reset();
            arrived.resize_job_active = false;
            if (keep_existing && arrived.image_texture) {
                const auto* const fresh =
                    made.content ? std::get_if<picture::Loaded>(made.content.get()) : nullptr;
                if (fresh == nullptr || fresh->image.empty() || fresh->image.rgba.empty()) {
                    return;  // keep the existing sharp image if the resize reload failed
                }
                arrived.content = std::move(made.content);
                arrived.replace_image_texture = true;
            } else {
                arrived.content = std::move(made.content);
                arrived.image_upload_failed = false;
                arrived.replace_image_texture = false;
            }
            if (arrived.thumbnail_job && arrived.kind == preview::Kind::image) {
                arrived.thumbnail_job->cancel();
                arrived.thumbnail_job.reset();
            }
            arrived.started = made.started;
            arrived.made = made.made;
            arrived.delivered = Clock::now();
            trim_retained(active_keys());
            if (key == shown_key_) {
                ensure_neighbours();
            }
            redraw_();
        });
}

void QuickLook::ensure_neighbours() {
    if (!is_open() || !neighbours_) {
        return;
    }
    const std::optional<std::size_t> cursor = folder_->cursor();
    if (!cursor) {
        return;
    }
    const std::vector<fs::Entry>& entries = folder_->entries();
    const std::size_t index = *cursor;
    if (index >= entries.size() || key_of(entries[index]) != shown_key_) {
        return;
    }
    const auto it = slots_.find(shown_key_);
    if (it == slots_.end() || it->second.content_job || settling()) {
        return;
    }
    for (const std::size_t neighbour : {index - 1, index + 1}) {
        if (neighbour < entries.size()) {
            ensure(entries[neighbour], false);
        }
    }
}

bool QuickLook::has_ready_sharp_image(const Slot& slot) noexcept {
    if (slot.kind != preview::Kind::image || slot.content_job || slot.replace_image_texture ||
        slot.image_upload_failed) {
        return false;
    }
    if (slot.image_texture) {
        return true;
    }
    const auto* const loaded =
        slot.content ? std::get_if<picture::Loaded>(slot.content.get()) : nullptr;
    return loaded != nullptr && !loaded->image.empty() && !loaded->image.rgba.empty();
}

std::size_t QuickLook::slot_bytes(const Slot& slot) noexcept {
    std::size_t bytes = 0;
    if (slot.thumbnail_texture) {
        bytes += slot.thumbnail_texture->bytes();
    }
    if (slot.image_texture) {
        bytes += slot.image_texture->bytes();
    }
    if (slot.thumbnail_pixels) {
        bytes += slot.thumbnail_pixels->rgba.size();
    }
    if (slot.content) {
        if (const auto* loaded = std::get_if<picture::Loaded>(slot.content.get())) {
            bytes += loaded->image.rgba.size();
        }
    }
    return bytes;
}

std::unordered_set<std::string> QuickLook::active_keys() const {
    std::unordered_set<std::string> keep;
    if (!folder_) {
        return keep;
    }
    if (!shown_key_.empty()) {
        keep.insert(shown_key_);
    }
    if (neighbours_) {
        if (const std::optional<std::size_t> cursor = folder_->cursor()) {
            const std::vector<fs::Entry>& entries = folder_->entries();
            const std::size_t index = *cursor;
            for (const std::size_t neighbour : {index - 1, index + 1}) {
                if (neighbour < entries.size()) {
                    keep.insert(key_of(entries[neighbour]));
                }
            }
        }
    }
    return keep;
}

void QuickLook::trim_retained(const std::unordered_set<std::string>& keep) {
    std::size_t total_bytes = 0;
    std::size_t retained = 0;
    for (auto it = slots_.begin(); it != slots_.end();) {
        if (keep.contains(it->first)) {
            total_bytes += slot_bytes(it->second);
            ++it;
        } else if (it->second.last_shown > 0 && has_ready_sharp_image(it->second)) {
            total_bytes += slot_bytes(it->second);
            ++retained;
            ++it;
        } else {
            drop(it->first, it->second);
            it = slots_.erase(it);
        }
    }
    while (retained > kMaxRetainedPhotos || (retained > 0 && total_bytes > retained_budget_)) {
        auto oldest = slots_.end();
        for (auto it = slots_.begin(); it != slots_.end(); ++it) {
            if (!keep.contains(it->first) &&
                (oldest == slots_.end() || it->second.last_shown < oldest->second.last_shown)) {
                oldest = it;
            }
        }
        if (oldest == slots_.end()) {
            break;
        }
        total_bytes -= std::min(total_bytes, slot_bytes(oldest->second));
        drop(oldest->first, oldest->second);
        slots_.erase(oldest);
        --retained;
    }
}

bool QuickLook::can_reload_for_resize(const Slot& slot, const ui::Rect& area,
                                      float scale) const noexcept {
    if (slot.kind != preview::Kind::image || !slot.image_texture) {
        return false;
    }
    if (!needs_downscale_reload(area, slot.image_texture->width(), slot.image_texture->height(),
                                scale)) {
        return false;
    }
    const std::uint32_t max_tex = ui::Texture::max_size();
    const std::uint32_t req_width = max_tex > 0 ? std::min(target_width_, max_tex) : target_width_;
    const std::uint32_t req_height =
        max_tex > 0 ? std::min(target_height_, max_tex) : target_height_;
    // Do not re-request when the current target is not smaller than the last request: prevents
    // loops if a loader returns a larger image and skips window growth.
    return slot.requested_width == 0 || slot.requested_height == 0 ||
           req_width < slot.requested_width || req_height < slot.requested_height;
}

void QuickLook::note_resize(const ui::Rect& area, float scale, Slot& slot) {
    if (slot.resize_job_active && slot.image_texture &&
        !needs_downscale_reload(area, slot.image_texture->width(), slot.image_texture->height(),
                                scale)) {
        // Window grew back while a shrink reload was in flight: cancel it and keep the sharper
        // texture so a smaller replacement cannot downgrade the larger view.
        if (slot.content_job) {
            slot.content_job->cancel();
            slot.content_job.reset();
        }
        ++slot.content_generation;
        slot.resize_job_active = false;
        slot.requested_width = slot.image_texture->width();
        slot.requested_height = slot.image_texture->height();
    }
    if (!can_reload_for_resize(slot, area, scale)) {
        if (resize_pending_) {
            cancel_resize_timer();
        }
        return;
    }
    const bool changed = !resize_pending_ || resize_key_ != shown_key_ ||
                         resize_target_width_ != target_width_ ||
                         resize_target_height_ != target_height_;
    resize_area_ = area;
    resize_scale_ = scale;
    if (!changed) {
        return;  // redraw at the same size (fade, notice, hover) must not extend the debounce
    }
    resize_key_ = shown_key_;
    resize_target_width_ = target_width_;
    resize_target_height_ = target_height_;
    resize_last_ = resize_now_();
    resize_pending_ = true;
    if (resize_timer_ == 0) {
        arm_resize_timer(resize_debounce_);
    }
}

void QuickLook::arm_resize_timer(std::chrono::milliseconds wait) {
    try {
        resize_timer_ =
            loop_.add_timer(wait, std::chrono::milliseconds{0}, [this] { on_resize_timer(); });
    } catch (const std::runtime_error& error) {
        resize_timer_ = 0;
        resize_pending_ = false;
        log::warn("quick look: resize timer failed: {}", error.what());
    }
}

void QuickLook::cancel_resize_timer() {
    if (resize_timer_ != 0) {
        loop_.remove(resize_timer_);
        resize_timer_ = 0;
    }
    resize_pending_ = false;
    resize_key_.clear();
    resize_target_width_ = 0;
    resize_target_height_ = 0;
}

void QuickLook::on_resize_timer() {
    resize_timer_ = 0;
    if (!resize_pending_ || !is_open()) {
        cancel_resize_timer();
        return;
    }
    const Clock::time_point current = resize_now_();
    const Clock::time_point due = resize_last_ + resize_debounce_;
    if (current < due) {
        const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(due - current);
        arm_resize_timer(std::clamp(remaining, std::chrono::milliseconds{1}, resize_debounce_));
        return;
    }
    const std::string key = resize_key_;
    const ui::Rect area = resize_area_;
    const float scale = resize_scale_;
    cancel_resize_timer();
    if (key != shown_key_) {
        return;
    }
    const fs::Entry* const entry = folder_->cursor_entry();
    const auto it = slots_.find(shown_key_);
    if (entry == nullptr || it == slots_.end()) {
        return;
    }
    Slot& slot = it->second;
    if (!can_reload_for_resize(slot, area, scale)) {
        return;
    }
    submit_content(shown_key_, slot, *entry, true, true);
}

QuickLook::Slot& QuickLook::ensure(const fs::Entry& entry, bool current, bool skip_thumbnail,
                                   bool defer_content) {
    const preview::Provider& provider = provider_of(entry);
    const std::string key = key_of(entry);
    Slot& slot = slots_[key];
    slot.path = folder_->path_of(entry);
    slot.kind = provider.kind();
    slot.cached_video = is_cached_video(entry);
    if (!slot.content && !slot.content_job && !defer_content) {
        submit_content(key, slot, entry, current, false);
    }

    struct ReadyThumb {
        std::shared_ptr<picture::Image> pixels;
        thumbs::Size size{thumbs::Size::large};
        std::uint32_t full_width{0};
        std::uint32_t full_height{0};
        std::uint32_t shown_width{0};
        std::uint32_t shown_height{0};
    };

    // The first stage of an image, while the sharp one is made: the thumbnail, usually cached
    // already. During fast stepping (defer_content), read only cached thumbnails without decoding.
    if (current && slot.kind == preview::Kind::image && thumbnails_ && !folder_->is_archive() &&
        !preview::is_font(mime_->name(folder_->mime_of(entry))) && !slot.content &&
        !slot.thumbnail_job && !slot.thumbnail_done && !slot.thumbnail_pixels &&
        !slot.thumbnail_texture) {
        if (skip_thumbnail) {
            slot.thumbnail_done = true;
        } else {
            slot.thumbnail_job = pool_.submit(
                core::Priority::visible,
                [cache = thumbnails_, path = slot.path,
                 mime = std::string{mime_->name(folder_->mime_of(entry))},
                 cache_only = defer_content](const core::CancelToken& token) {
                    if (token.cancelled()) {
                        return ReadyThumb{};
                    }
                    thumbs::Thumbnail thumb =
                        cache_only ? cache->lookup(path, thumbs::Size::large)
                                   : cache->get(
                                         path, thumbs::Size::large,
                                         [&token] { return token.cancelled(); }, mime);
                    auto pixels = std::make_shared<picture::Image>(std::move(thumb.image));
                    prepare_for_gpu(*pixels, ui::Texture::max_size());
                    return ReadyThumb{.pixels = std::move(pixels),
                                      .size = thumb.size,
                                      .full_width = thumb.full_width,
                                      .full_height = thumb.full_height,
                                      .shown_width = thumb.shown_width,
                                      .shown_height = thumb.shown_height};
                },
                [this, alive = alive_, key](ReadyThumb ready) {
                    if (!*alive) {
                        return;
                    }
                    const auto it = slots_.find(key);
                    if (it == slots_.end()) {
                        return;
                    }
                    Slot& arrived = it->second;
                    arrived.thumbnail_job.reset();
                    arrived.thumbnail_done = true;
                    if (!arrived.content && ready.pixels && !ready.pixels->empty()) {
                        arrived.thumbnail_pixels = std::move(ready.pixels);
                        arrived.thumbnail_size = ready.size;
                        arrived.thumbnail_full_width = ready.full_width;
                        arrived.thumbnail_full_height = ready.full_height;
                        arrived.thumbnail_shown_width = ready.shown_width;
                        arrived.thumbnail_shown_height = ready.shown_height;
                    }
                    redraw_();  // none: the icon, if the image failed meanwhile
                });
        }
    }
    // Videos: read an existing freedesktop thumbnail (large preferred) without generating one.
    if (slot.cached_video && !slot.thumbnail_job && !slot.thumbnail_done &&
        !slot.thumbnail_pixels && !slot.thumbnail_texture) {
        if (!thumbnails_ || folder_->is_archive()) {
            slot.thumbnail_done = true;
        } else {
            slot.thumbnail_job = pool_.submit(
                current ? core::Priority::visible : core::Priority::nearby,
                [cache = thumbnails_, path = slot.path](const core::CancelToken& token) {
                    if (token.cancelled()) {
                        return ReadyThumb{};
                    }
                    thumbs::Thumbnail thumb = cache->lookup(path, thumbs::Size::large);
                    auto pixels = std::make_shared<picture::Image>(std::move(thumb.image));
                    prepare_for_gpu(*pixels, ui::Texture::max_size());
                    return ReadyThumb{.pixels = std::move(pixels),
                                      .size = thumb.size,
                                      .full_width = thumb.full_width,
                                      .full_height = thumb.full_height,
                                      .shown_width = thumb.shown_width,
                                      .shown_height = thumb.shown_height};
                },
                [this, alive = alive_, key](ReadyThumb ready) {
                    if (!*alive) {
                        return;
                    }
                    const auto it = slots_.find(key);
                    if (it == slots_.end()) {
                        return;
                    }
                    Slot& arrived = it->second;
                    arrived.thumbnail_job.reset();
                    arrived.thumbnail_done = true;
                    if (ready.pixels && !ready.pixels->empty()) {
                        arrived.thumbnail_pixels = std::move(ready.pixels);
                        arrived.thumbnail_size = ready.size;
                        arrived.thumbnail_full_width = ready.full_width;
                        arrived.thumbnail_full_height = ready.full_height;
                        arrived.thumbnail_shown_width = ready.shown_width;
                        arrived.thumbnail_shown_height = ready.shown_height;
                    }
                    redraw_();
                });
        }
    }
    return slot;
}

void QuickLook::follow(std::shared_ptr<Folder> folder, Clock::time_point now) {
    if (!folder) {
        close();
        return;
    }
    folder_ = std::move(folder);
    const fs::Entry* const entry = folder_->cursor_entry();
    const std::optional<std::size_t> cursor = folder_->cursor();
    if (entry == nullptr || !cursor) {
        close();
        return;
    }
    // Checked again on every call (each frame while open): an entry's type may only be known
    // once its content has been sniffed, and the key changes then.
    const std::string key = key_of(*entry);
    const bool moved = key != shown_key_;
    bool prev_image_busy = false;
    if (moved && !shown_key_.empty()) {
        if (const auto prev = slots_.find(shown_key_);
            prev != slots_.end() && prev->second.kind == preview::Kind::image) {
            prev_image_busy = prev->second.content_job.has_value() || settling();
        }
    }
    shown_name_ = entry->name;
    shown_key_ = key;
    const std::vector<fs::Entry>& entries = folder_->entries();
    const std::size_t index = *cursor;
    if (moved) {
        cancel_resize_timer();
        shown_since_ = now;
        folder_->sniff(index == 0 ? 0 : index - 1, index + 2);
        text_scroller_.jump_to(0.0F);
        text_sideways_.jump_to(0.0F);
        selection_.clear();
        selecting_ = false;
        layout_ = {};
        markdown_source_ = false;
        preview_btn_ = {};
        source_btn_ = {};
        hovered_toggle_ = 0;
        if (markdown_view_) {
            markdown_view_->clear();
        }
        // Discard a retained photo decoded for a smaller window so it loads fresh at the current
        // target size.
        const std::uint32_t max_tex = ui::Texture::max_size();
        const std::uint32_t req_w = max_tex > 0 ? std::min(target_width_, max_tex) : target_width_;
        const std::uint32_t req_h =
            max_tex > 0 ? std::min(target_height_, max_tex) : target_height_;
        if (const auto it = slots_.find(key);
            it != slots_.end() && it->second.kind == preview::Kind::image &&
            it->second.requested_width > 0 &&
            (it->second.requested_width < req_w || it->second.requested_height < req_h)) {
            drop(it->first, it->second);
            slots_.erase(it);
        }
    }
    std::unordered_set<std::string> keep{key};
    const Thumbnails::Ready peek = moved && provider_of(*entry).kind() == preview::Kind::image
                                       ? peek_thumbnail(*entry)
                                       : Thumbnails::Ready{};
    const bool peek_certain =
        peek.texture != nullptr &&
        thumbnail_size_known(peek.texture->width(), peek.texture->height(), peek.full_width,
                             peek.full_height, peek.shown_width, peek.shown_height,
                             thumbs::pixels(peek.size));
    const bool has_large_peek =
        peek.texture != nullptr && thumbs::pixels(peek.size) >= thumbs::pixels(thumbs::Size::large);
    const bool defer_content =
        provider_of(*entry).kind() == preview::Kind::image && (prev_image_busy || settling());
    Slot& current = ensure(*entry, true, has_large_peek, defer_content);
    if (moved || current.last_shown == 0) {
        current.last_shown = ++shown_order_;
    }
    if (defer_content && !current.content && !current.content_job) {
        if (moved) {
            arm_settle_timer(key);
        }
    } else if (moved) {
        cancel_settle_timer();
    }
    if (moved) {
        if (held_.holding && now - held_.since >= kHoldLimit) {
            release_held();
        }
        const bool slot_thumb_certain =
            current.thumbnail_texture != nullptr &&
            thumbnail_size_known(current.thumbnail_texture->width(),
                                 current.thumbnail_texture->height(), current.thumbnail_full_width,
                                 current.thumbnail_full_height, current.thumbnail_shown_width,
                                 current.thumbnail_shown_height,
                                 thumbs::pixels(thumbs::Size::large));
        const bool has_certain_own = current.image_texture != nullptr || slot_thumb_certain;
        const bool coming = settling() || current.content_job.has_value() ||
                            (current.thumbnail_job.has_value() && !current.content);
        const auto* const loaded =
            current.content ? std::get_if<picture::Loaded>(current.content.get()) : nullptr;
        const bool thumb_pixels_certain =
            current.thumbnail_pixels != nullptr &&
            thumbnail_size_known(current.thumbnail_pixels->width, current.thumbnail_pixels->height,
                                 current.thumbnail_full_width, current.thumbnail_full_height,
                                 current.thumbnail_shown_width, current.thumbnail_shown_height,
                                 thumbs::pixels(thumbs::Size::large));
        const bool has_certain_pixels =
            thumb_pixels_certain ||
            (!current.image_upload_failed && loaded != nullptr && !loaded->image.empty());
        const bool video_coming =
            current.cached_video && !current.thumbnail_done && current.thumbnail_job.has_value();
        if (((current.kind == preview::Kind::image && !has_certain_own && !peek_certain && coming &&
              !has_certain_pixels) ||
             video_coming) &&
            held_texture() != nullptr) {
            if (!held_.holding) {
                held_.holding = true;
                held_.since = now;
                arm_hold_timer();
            }
        } else {
            release_held();
        }
    }
    // Keep neighbour slots in the active set, but start making them only once the current entry
    // is ready so neighbours never compete with the photo on screen.
    const bool ready_now = !current.content_job && !settling();
    for (const std::size_t neighbour : {index - 1, index + 1}) {
        if (neighbours_ && neighbour < entries.size()) {
            const std::string neighbour_key = key_of(entries[neighbour]);
            keep.insert(neighbour_key);
            if (!ready_now) {
                if (const auto it = slots_.find(neighbour_key); it != slots_.end()) {
                    if (it->second.content_job) {
                        it->second.content_job->cancel();
                        it->second.content_job.reset();
                        ++it->second.content_generation;
                        it->second.resize_job_active = false;
                    }
                    if (it->second.kind == preview::Kind::image && it->second.thumbnail_job) {
                        it->second.thumbnail_job->cancel();
                        it->second.thumbnail_job.reset();
                    }
                }
            }
        }
    }
    trim_retained(keep);
    if (ready_now) {
        ensure_neighbours();
    }
    if (moved) {
        redraw_();
    }
}

void QuickLook::frame_shown(Clock::time_point now) {
    if (!log::enabled(log::Level::debug)) {
        return;
    }
    const auto ms = [](Clock::time_point from, Clock::time_point to) {
        return std::chrono::duration<double, std::milli>(to - from).count();
    };
    for (auto& [key, slot] : slots_) {
        if (slot.shown_logged || key != shown_key_) {
            continue;  // a neighbour's image is not on screen until the arrow moves to it
        }
        slot.shown_logged = true;
        if (slot.in_advance) {
            // Made before the arrow reached it: its wait is the user's, not Nordend's.
            log::debug(
                "quick look: {} on screen at once, made in advance as a neighbour (made in "
                "{:.1f} ms, uploaded in {:.1f})",
                slot.path.filename().string(), ms(slot.started, slot.made), slot.upload_ms);
            continue;
        }
        log::debug(
            "quick look: {} on screen {:.1f} ms after it was asked for: queued {:.1f}, "
            "made {:.1f}, delivered {:.1f}, waited to be drawn {:.1f}, uploaded {:.1f}, "
            "shown {:.1f}",
            slot.path.filename().string(), ms(slot.requested, now),
            ms(slot.requested, slot.started), ms(slot.started, slot.made),
            ms(slot.made, slot.delivered), ms(slot.delivered, slot.drawn) - slot.upload_ms,
            slot.upload_ms, ms(slot.drawn, now));
    }
}

const preview::Text* QuickLook::shown_text() const {
    const preview::Content* const shown = content();
    return shown == nullptr ? nullptr : std::get_if<preview::Text>(shown);
}

bool QuickLook::has_markdown() const {
    const preview::Text* const text = shown_text();
    return text != nullptr && text->markdown.has_value();
}

bool QuickLook::showing_markdown_preview() const { return has_markdown() && !markdown_source_; }

bool QuickLook::toggle_markdown_source() {
    if (!has_markdown()) {
        return false;
    }
    set_markdown_source(!markdown_source_);
    return true;
}

void QuickLook::set_markdown_source(bool source) {
    if (!has_markdown() || markdown_source_ == source) {
        return;
    }
    markdown_source_ = source;
    text_scroller_.jump_to(0.0F);
    text_sideways_.jump_to(0.0F);
    text_bar_.reset();
    sideways_bar_.reset();
    selection_.clear();
    selecting_ = false;
    layout_ = {};
    redraw_();
}

void QuickLook::update_toggle_hover(float x, float y) {
    std::uint8_t next = 0;
    if (has_markdown() && !selecting_) {
        if (preview_btn_.contains(x, y)) {
            next = 1;
        } else if (source_btn_.contains(x, y)) {
            next = 2;
        }
    }
    if (next != hovered_toggle_) {
        hovered_toggle_ = next;
        redraw_();
    }
}

bool QuickLook::pointer(const ui::PointerEvent& event, Clock::time_point now) {
    const preview::Text* const text = shown_text();
    if (text == nullptr) {
        return false;
    }
    using Kind = ui::PointerEvent::Kind;
    if (has_markdown() && event.kind == Kind::press && event.button == ui::PointerButton::left) {
        if (preview_btn_.contains(event.x, event.y)) {
            set_markdown_source(false);
            return true;
        }
        if (source_btn_.contains(event.x, event.y)) {
            set_markdown_source(true);
            return true;
        }
    }
    if (showing_markdown_preview()) {
        switch (event.kind) {
            case Kind::scroll:
                if (event.wheel_y != 0.0F) {
                    text_scroller_.wheel(event.wheel_y, now);
                } else if (event.scroll_y != 0.0F) {
                    text_scroller_.finger(event.scroll_y, now);
                }
                if (event.scroll_finger && event.scroll_stop) {
                    text_scroller_.release(now);
                }
                redraw_();
                return false;
            case Kind::press:
                if (event.button != ui::PointerButton::left || !layout_.valid ||
                    !layout_.page.contains(event.x, event.y)) {
                    return false;
                }
                if (text_bar_.press(event.x, event.y, text_scroller_, now)) {
                    redraw_();
                }
                return true;
            case Kind::motion:
                if (text_bar_.drag(event.x, event.y, text_scroller_)) {
                    redraw_();
                    return false;
                }
                update_toggle_hover(event.x, event.y);
                hover_bars(event.x, event.y);
                return false;
            case Kind::release:
                if (event.button == ui::PointerButton::left && text_bar_.release()) {
                    hover_bars(event.x, event.y);
                    redraw_();
                }
                return false;
            case Kind::enter:
                update_toggle_hover(event.x, event.y);
                hover_bars(event.x, event.y);
                return false;
            case Kind::leave:
                text_bar_.release();
                update_toggle_hover(-1.0F, -1.0F);
                hover_bars(-1.0F, -1.0F);
                return false;
        }
        return false;
    }
    switch (event.kind) {
        case Kind::scroll:
            // Shift turns the wheel sideways; a touchpad and a tilting wheel go both ways.
            if (event.modifiers.shift && event.wheel_y != 0.0F) {
                text_sideways_.wheel(event.wheel_y, now);
            } else {
                if (event.wheel_y != 0.0F) {
                    text_scroller_.wheel(event.wheel_y, now);
                } else if (event.scroll_y != 0.0F) {
                    text_scroller_.finger(event.scroll_y, now);
                }
                if (event.wheel_x != 0.0F) {
                    text_sideways_.wheel(event.wheel_x, now);
                } else if (event.scroll_x != 0.0F) {
                    text_sideways_.finger(event.scroll_x, now);
                }
            }
            if (event.scroll_finger && event.scroll_stop) {
                text_scroller_.release(now);
                text_sideways_.release(now);
            }
            if (selecting_) {
                selection_.drag(point_at(pointer_x_, pointer_y_, *text), text->lines);
            }
            redraw_();
            return false;
        case Kind::press:
            if (event.button != ui::PointerButton::left || !layout_.valid ||
                !layout_.page.contains(event.x, event.y)) {
                return false;
            }
            if (sideways_bar_.press(event.x, event.y, text_sideways_, now) ||
                text_bar_.press(event.x, event.y, text_scroller_, now)) {
                redraw_();
                return true;  // a scrollbar's, not the selection's
            }
            selection_.press(point_at(event.x, event.y, *text), event.click_count,
                             event.modifiers.shift, text->lines);
            selecting_ = true;
            pointer_x_ = event.x;
            pointer_y_ = event.y;
            autoscrolled_ = now;
            redraw_();
            return true;
        case Kind::motion:
            if (sideways_bar_.drag(event.x, event.y, text_sideways_) ||
                text_bar_.drag(event.x, event.y, text_scroller_)) {
                redraw_();
                return false;
            }
            update_toggle_hover(event.x, event.y);
            hover_bars(event.x, event.y);
            if (selecting_) {
                pointer_x_ = event.x;
                pointer_y_ = event.y;
                selection_.drag(point_at(event.x, event.y, *text), text->lines);
                autoscrolled_ = now;
                redraw_();
            }
            return false;
        case Kind::release:
            if (event.button == ui::PointerButton::left) {
                selecting_ = false;
                if (sideways_bar_.release() || text_bar_.release()) {
                    hover_bars(event.x, event.y);
                    redraw_();
                }
            }
            return false;
        case Kind::enter:
            update_toggle_hover(event.x, event.y);
            hover_bars(event.x, event.y);
            return false;
        case Kind::leave:
            sideways_bar_.release();
            text_bar_.release();
            update_toggle_hover(-1.0F, -1.0F);
            hover_bars(-1.0F, -1.0F);  // nowhere
            return false;
    }
    return false;
}

void QuickLook::hover_bars(float x, float y) {
    // Not while selecting: the bars stay as they are under a passing selection.
    const bool sideways = !selecting_ && sideways_bar_.claims(x, y);
    const bool down = !selecting_ && !sideways && text_bar_.claims(x, y);
    bool changed = sideways_bar_.set_hovered(sideways_bar_.dragging() || sideways);
    changed = text_bar_.set_hovered(text_bar_.dragging() || down) || changed;
    if (changed) {
        redraw_();
    }
}

TextPoint QuickLook::point_at(float x, float y, const preview::Text& text) const {
    if (text.lines.empty() || layout_.char_width <= 0.0F) {
        return {};
    }
    // Above the lines: the first line's start; below: the last line's end.
    const float from_top = y - layout_.lines.y + text_scroller_.offset();
    if (from_top < 0.0F) {
        return {};
    }
    const auto line = static_cast<std::size_t>(from_top / kLineHeight);
    if (line >= text.lines.size()) {
        return {text.lines.size() - 1, text.lines.back().size()};
    }
    // The nearer edge of the character under the pointer: half way through one is after it.
    const float columns =
        std::max(0.0F, (x - layout_.text_x + text_sideways_.offset()) / layout_.char_width);
    const auto column = static_cast<std::size_t>(std::lround(columns));
    return {line, byte_at_column(text.lines[line], column)};
}

bool QuickLook::autoscrolling() const {
    if (!selecting_ || !layout_.valid) {
        return false;
    }
    const bool above_below = pointer_y_ < layout_.lines.y || pointer_y_ > layout_.lines.bottom();
    const bool beside =
        text_sideways_.max_offset() > 0.0F &&
        (pointer_x_ < layout_.text_x || pointer_x_ > layout_.text_x + layout_.text_room);
    return above_below || beside;
}

bool QuickLook::text_key(const ui::KeyEvent& event, Clock::time_point now) {
    if (shown_text() == nullptr || !layout_.valid || event.modifiers != ui::Modifiers{}) {
        return false;
    }
    // A page: what is shown less a line, so that one stays in sight.
    const float page = std::max(kLineHeight, layout_.lines.height - kLineHeight);
    const float from = text_scroller_.destination();
    switch (event.keysym) {
        case XKB_KEY_Home:
            text_scroller_.glide_to(0.0F, now);
            break;
        case XKB_KEY_End:
            text_scroller_.glide_to(text_scroller_.max_offset(), now);
            break;
        case XKB_KEY_Page_Up:
            text_scroller_.glide_to(from - page, now);
            break;
        case XKB_KEY_Page_Down:
            text_scroller_.glide_to(from + page, now);
            break;
        default:
            return false;
    }
    redraw_();
    return true;
}

void QuickLook::select_all_text() {
    if (showing_markdown_preview()) {
        return;
    }
    if (const preview::Text* const text = shown_text()) {
        selection_.select_all(text->lines);
        redraw_();
    }
}

std::string QuickLook::selected_text() const {
    if (showing_markdown_preview()) {
        return {};
    }
    const preview::Text* const text = shown_text();
    return text == nullptr ? std::string{} : selection_.text(text->lines);
}

bool QuickLook::animating(Clock::time_point now) const {
    return is_open() && (fade_at(opened_, now) < 1.0F || text_scroller_.animating() ||
                         text_sideways_.animating() || autoscrolling());
}

bool QuickLook::loading() const {
    const auto it = slots_.find(shown_key_);
    if (it == slots_.end()) {
        return false;
    }
    return settling() || it->second.content_job.has_value() ||
           (it->second.cached_video && it->second.thumbnail_job.has_value());
}

const preview::Content* QuickLook::content() const {
    const auto it = slots_.find(shown_key_);
    return it == slots_.end() ? nullptr : it->second.content.get();
}

std::optional<std::pair<std::uint32_t, std::uint32_t>> QuickLook::image_size() const {
    const preview::Content* const shown = content();
    const auto* const loaded = shown == nullptr ? nullptr : std::get_if<picture::Loaded>(shown);
    if (loaded == nullptr || loaded->image.empty()) {
        return std::nullopt;
    }
    return std::pair{loaded->image.width, loaded->image.height};
}

const ui::Texture* QuickLook::image_texture() const noexcept {
    const auto it = slots_.find(shown_key_);
    return it == slots_.end() ? nullptr : it->second.image_texture.get();
}

const ui::Texture* QuickLook::thumbnail_texture() const noexcept {
    const auto it = slots_.find(shown_key_);
    return it == slots_.end() ? nullptr : it->second.thumbnail_texture.get();
}

void QuickLook::draw(ui::Renderer& renderer, const ui::Rect& bounds, const theme::Palette& palette,
                     ui::IconSet& icons, Clock::time_point now) {
    retired_.clear();
    if (!is_open()) {
        return;
    }
    const fs::Entry* const entry = folder_->cursor_entry();
    const auto it = slots_.find(shown_key_);
    if (entry == nullptr || it == slots_.end()) {
        cancel_resize_timer();
        release_held();
        retired_.clear();
        return;
    }
    Slot& slot = it->second;
    const float fade = fade_at(opened_, now);
    renderer.fill_rect(bounds, palette.scrim.with_alpha(0.78F * fade));
    const ui::Rect area{bounds.x + kMargin, bounds.y + kMargin, bounds.width - (2.0F * kMargin),
                        bounds.height - (2.0F * kMargin) - kCaptionHeight};
    // Images are made for this area, in physical pixels (from the next one on), capped to the
    // GPU texture limit.
    target_width_ = static_cast<std::uint32_t>(std::max(1.0F, area.width * renderer.scale()));
    target_height_ = static_cast<std::uint32_t>(std::max(1.0F, area.height * renderer.scale()));
    if (const std::uint32_t max_tex = renderer.max_texture_size(); max_tex > 0) {
        target_width_ = std::min(target_width_, max_tex);
        target_height_ = std::min(target_height_, max_tex);
    }
    if (slot.cached_video && slot.thumbnail_pixels && !slot.thumbnail_texture) {
        slot.thumbnail_texture =
            ui::Texture::make(slot.thumbnail_pixels->width, slot.thumbnail_pixels->height,
                              slot.thumbnail_pixels->rgba, renderer.max_texture_size());
        slot.thumbnail_pixels.reset();
    }
    if (slot.kind == preview::Kind::image) {
        preview_btn_ = {};
        source_btn_ = {};
        draw_image(renderer, area, palette, icons, *entry, slot, fade, now);
        note_resize(area, renderer.scale(), slot);
    } else if (slot.cached_video && (slot.thumbnail_texture || !slot.thumbnail_done)) {
        cancel_resize_timer();
        preview_btn_ = {};
        source_btn_ = {};
        draw_video_thumbnail(renderer, area, palette, *entry, slot, fade, now);
    } else {
        cancel_resize_timer();
        release_held();
        const preview::Content* const shown = slot.content.get();
        if (const auto* text = shown == nullptr ? nullptr : std::get_if<preview::Text>(shown)) {
            if (text->markdown && !markdown_source_) {
                draw_markdown(renderer, area, palette, *entry, *text, fade, now);
            } else {
                draw_text(renderer, area, palette, *entry, *text, fade, now);
            }
        } else if (const auto* held =
                       shown == nullptr ? nullptr : std::get_if<preview::Archive>(shown)) {
            preview_btn_ = {};
            source_btn_ = {};
            draw_archive(renderer, area, palette, icons, *entry, *held, fade);
        } else if (const auto* pdf =
                       shown == nullptr ? nullptr : std::get_if<preview::Pdf>(shown)) {
            preview_btn_ = {};
            source_btn_ = {};
            draw_pdf(renderer, area, palette, icons, *entry, *pdf, fade);
        } else if ((slot.kind != preview::Kind::text && slot.kind != preview::Kind::archive &&
                    slot.kind != preview::Kind::pdf) ||
                   shown != nullptr) {
            preview_btn_ = {};
            source_btn_ = {};
            const auto* const info = shown == nullptr ? nullptr : std::get_if<preview::Info>(shown);
            draw_card(renderer, area, palette, icons, *entry, info, fade);
        }
    }
    if (!notice_.empty()) {
        draw_notice(renderer, bounds, palette, fade);
    }
    retired_.clear();
}

void QuickLook::draw_notice(ui::Renderer& renderer, const ui::Rect& bounds,
                            const theme::Palette& palette, float fade) const {
    const float max_text = bounds.width - (2.0F * kMargin) - 28.0F;
    if (max_text <= 1.0F) {
        return;
    }
    const float text_w = std::min(text_width(renderer, notice_, 13.0F), max_text);
    const ui::Rect pill{bounds.x + ((bounds.width - text_w) / 2.0F) - 14.0F, bounds.y + 16.0F,
                        text_w + 28.0F, 28.0F};
    renderer.draw_shadow({pill.x, pill.y + 4.0F, pill.width, pill.height}, ui::Corners::all(14.0F),
                         14.0F, palette.shadow.with_alpha(0.5F * fade));
    renderer.draw_box(pill, {.fill = palette.surface_container_highest.with_alpha(0.96F * fade),
                             .radius = ui::Corners::all(14.0F),
                             .border_width = 1.0F / renderer.scale(),
                             .border = palette.outline_variant.with_alpha(fade)});
    const ui::Color color = notice_error_ ? palette.error : palette.on_surface;
    renderer.draw_text(notice_, pill.x + 14.0F, pill.y + 6.0F, 13.0F, color.with_alpha(fade),
                       text_w, ui::Ellipsis::middle);
}

ui::Rect QuickLook::sharp_image_rect(const ui::Rect& area, std::uint32_t image_width,
                                     std::uint32_t image_height, float scale) noexcept {
    return fitted_image_rect(area, image_width, image_height, scale, 1.0F);
}

bool QuickLook::needs_downscale_reload(const ui::Rect& area, std::uint32_t image_width,
                                       std::uint32_t image_height, float scale) noexcept {
    if (area.empty() || image_width == 0 || image_height == 0 || scale <= 0.0F) {
        return false;
    }
    const ui::Rect rect = sharp_image_rect(area, image_width, image_height, scale);
    if (rect.empty()) {
        return false;
    }
    const float scale_x = (rect.width * scale) / static_cast<float>(image_width);
    const float scale_y = (rect.height * scale) / static_cast<float>(image_height);
    return scale_x < kDownscaleReloadThreshold || scale_y < kDownscaleReloadThreshold;
}

ui::Rect QuickLook::video_thumbnail_rect(const ui::Rect& area, std::uint32_t thumb_width,
                                         std::uint32_t thumb_height, float scale) noexcept {
    return fitted_image_rect(area, thumb_width, thumb_height, scale, 2.0F);
}

ui::Rect QuickLook::thumbnail_image_rect(const ui::Rect& area, std::uint32_t thumb_width,
                                         std::uint32_t thumb_height, std::uint32_t full_width,
                                         std::uint32_t full_height, float scale,
                                         std::uint32_t thumb_side, std::uint32_t shown_width,
                                         std::uint32_t shown_height) noexcept {
    if (area.empty() || thumb_width == 0 || thumb_height == 0 || scale <= 0.0F) {
        return {};
    }
    const auto tw = static_cast<float>(thumb_width);
    const auto th = static_cast<float>(thumb_height);
    const bool has_shown = shown_width > 0 && shown_height > 0;
    const bool has_full = full_width > 0 && full_height > 0;
    if (has_shown || has_full) {
        std::uint32_t orig_w = has_shown ? shown_width : full_width;
        std::uint32_t orig_h = has_shown ? shown_height : full_height;
        if ((thumb_height > thumb_width && orig_w > orig_h) ||
            (thumb_width > thumb_height && orig_h > orig_w)) {
            std::swap(orig_w, orig_h);
        }
        const auto ow = static_cast<float>(orig_w);
        const auto oh = static_cast<float>(orig_h);
        const float orig_fit = std::min({area.width / ow, area.height / oh, 1.0F / scale});
        const float target_w = ow * orig_fit;
        const float target_h = oh * orig_fit;
        const float thumb_fit = std::min(target_w / tw, target_h / th);
        const float draw_width = tw * thumb_fit;
        const float draw_height = th * thumb_fit;
        return {area.x + ((area.width - draw_width) / 2.0F),
                area.y + ((area.height - draw_height) / 2.0F), draw_width, draw_height};
    }
    if (thumb_width < thumb_side && thumb_height < thumb_side) {
        return sharp_image_rect(area, thumb_width, thumb_height, scale);
    }
    const float fit = std::min(area.width / tw, area.height / th);
    const float draw_width = tw * fit;
    const float draw_height = th * fit;
    return {area.x + ((area.width - draw_width) / 2.0F),
            area.y + ((area.height - draw_height) / 2.0F), draw_width, draw_height};
}

bool QuickLook::thumbnail_size_known(std::uint32_t thumb_width, std::uint32_t thumb_height,
                                     std::uint32_t full_width, std::uint32_t full_height,
                                     std::uint32_t shown_width, std::uint32_t shown_height,
                                     std::uint32_t thumb_side) noexcept {
    if ((shown_width > 0 && shown_height > 0) || (full_width > 0 && full_height > 0)) {
        return true;
    }
    return thumb_width < thumb_side && thumb_height < thumb_side;
}

QuickLook::ImageStage QuickLook::image_stage(bool has_own_texture, bool has_peek, bool coming,
                                             bool has_held, Clock::duration held_for,
                                             bool has_uncertain_own, bool has_uncertain_peek,
                                             Clock::duration shown_for) noexcept {
    if (has_own_texture) {
        return ImageStage::own;
    }
    if (!coming) {
        return has_uncertain_own ? ImageStage::own : ImageStage::fallback;
    }
    if (has_peek) {
        return ImageStage::peek;
    }
    if (has_held && held_for >= Clock::duration::zero() && held_for < kHoldLimit) {
        return ImageStage::held;
    }
    if (shown_for >= kHoldLimit) {
        if (has_uncertain_own) {
            return ImageStage::own;
        }
        if (has_uncertain_peek) {
            return ImageStage::peek;
        }
    }
    return ImageStage::blank;
}

ui::Rect QuickLook::held_rect(const ui::Rect& area, const ui::Texture& texture,
                              float scale) const noexcept {
    if (held_.video) {
        return video_thumbnail_rect(area, texture.width(), texture.height(), scale);
    }
    if (held_.thumbnail) {
        return thumbnail_image_rect(area, texture.width(), texture.height(), held_.full_width,
                                    held_.full_height, scale, thumbs::pixels(held_.thumbnail_size),
                                    held_.shown_width, held_.shown_height);
    }
    return sharp_image_rect(area, texture.width(), texture.height(), scale);
}

QuickLook::ImageStage QuickLook::draw_picture_stage(ui::Renderer& renderer, const ui::Rect& area,
                                                    const theme::Palette& palette,
                                                    const fs::Entry& entry,
                                                    const PictureStageInput& input, float fade,
                                                    Clock::time_point now) {
    // While one is on its way, keep the last picture for up to kHoldLimit: neither the icon nor
    // a blank frame flashes before the thumbnail or sharp image arrives. Uncertain thumbnails
    // (full-size without dimension keys) wait until kHoldLimit has passed since the file changed.
    const Thumbnails::Ready peek =
        !input.has_certain_own && input.coming ? peek_thumbnail(entry) : Thumbnails::Ready{};
    const bool peek_certain =
        peek.texture != nullptr &&
        (input.video || thumbnail_size_known(peek.texture->width(), peek.texture->height(),
                                             peek.full_width, peek.full_height, peek.shown_width,
                                             peek.shown_height, thumbs::pixels(peek.size)));
    const bool has_uncertain_peek = peek.texture != nullptr && !peek_certain;
    const ui::Texture* const previous = held_.holding ? held_texture() : nullptr;
    const Clock::duration held_for = held_.holding ? (now - held_.since) : Clock::duration::zero();
    const Clock::duration shown_for = now - shown_since_;
    const ImageStage stage =
        image_stage(input.has_certain_own, peek_certain, input.coming, previous != nullptr,
                    held_for, input.has_uncertain_own, has_uncertain_peek, shown_for);
    switch (stage) {
        case ImageStage::own: {
            if (held_.holding || held_.texture || hold_timer_ != 0) {
                release_held();
            }
            ui::Rect rect;
            if (input.video) {
                rect = video_thumbnail_rect(area, input.own->width(), input.own->height(),
                                            renderer.scale());
            } else if (input.own_is_thumbnail) {
                rect = thumbnail_image_rect(area, input.own->width(), input.own->height(),
                                            input.full_width, input.full_height, renderer.scale(),
                                            thumbs::pixels(input.thumbnail_size), input.shown_width,
                                            input.shown_height);
            } else {
                rect = sharp_image_rect(area, input.own->width(), input.own->height(),
                                        renderer.scale());
            }
            if (!rect.empty()) {
                draw_framed(renderer, *input.own, rect, palette, fade);
                const std::uint32_t full_w = input.own_is_thumbnail ? input.full_width : 0;
                const std::uint32_t full_h = input.own_is_thumbnail ? input.full_height : 0;
                const std::uint32_t shown_w = input.own_is_thumbnail ? input.shown_width : 0;
                const std::uint32_t shown_h = input.own_is_thumbnail ? input.shown_height : 0;
                const thumbs::Size thumb_size =
                    input.own_is_thumbnail ? input.thumbnail_size : thumbs::Size::large;
                if (held_.slot_key != shown_key_) {
                    held_.slot_key = shown_key_;
                }
                if (held_.thumbnail != input.own_is_thumbnail || held_.video != input.video ||
                    held_.thumbnail_size != thumb_size || held_.full_width != full_w ||
                    held_.full_height != full_h || held_.shown_width != shown_w ||
                    held_.shown_height != shown_h) {
                    held_.thumbnail = input.own_is_thumbnail;
                    held_.video = input.video;
                    held_.thumbnail_size = thumb_size;
                    held_.full_width = full_w;
                    held_.full_height = full_h;
                    held_.shown_width = shown_w;
                    held_.shown_height = shown_h;
                }
            } else if (!held_.slot_key.empty()) {
                release_held();
            }
            break;
        }
        case ImageStage::peek: {
            if (held_.holding || held_.texture || hold_timer_ != 0 || !held_.slot_key.empty()) {
                release_held();
            }
            if (peek.texture != nullptr) {
                const ui::Rect rect =
                    input.video
                        ? video_thumbnail_rect(area, peek.texture->width(), peek.texture->height(),
                                               renderer.scale())
                        : thumbnail_image_rect(area, peek.texture->width(), peek.texture->height(),
                                               peek.full_width, peek.full_height, renderer.scale(),
                                               thumbs::pixels(peek.size), peek.shown_width,
                                               peek.shown_height);
                draw_framed(renderer, *peek.texture, rect, palette, fade);
            }
            break;
        }
        case ImageStage::held: {
            if (previous != nullptr) {
                draw_framed(renderer, *previous, held_rect(area, *previous, renderer.scale()),
                            palette, fade);
            }
            break;
        }
        case ImageStage::blank:
            if (held_.holding || held_.texture) {
                release_held();
            }
            if ((input.has_uncertain_own || has_uncertain_peek) && shown_for < kHoldLimit) {
                if (hold_timer_ == 0) {
                    const auto elapsed = std::max(Clock::duration::zero(), shown_for);
                    const auto wait =
                        std::chrono::ceil<std::chrono::milliseconds>(kHoldLimit - elapsed);
                    arm_hold_timer(std::max(std::chrono::milliseconds{1}, wait));
                }
            } else if (hold_timer_ != 0) {
                release_held();
            }
            break;
        case ImageStage::fallback:
            release_held();
            break;
    }
    return stage;
}

void QuickLook::draw_image(ui::Renderer& renderer, const ui::Rect& area,
                           const theme::Palette& palette, ui::IconSet& icons,
                           const fs::Entry& entry, Slot& slot, float fade, Clock::time_point now) {
    auto* const loaded = slot.content ? std::get_if<picture::Loaded>(slot.content.get()) : nullptr;
    if (slot.replace_image_texture && slot.image_texture &&
        !needs_downscale_reload(area, slot.image_texture->width(), slot.image_texture->height(),
                                renderer.scale())) {
        // Window grew back before a completed shrink reload was uploaded: drop the smaller pixels
        // and restore requested bounds so a later shrink can trigger again.
        if (loaded != nullptr) {
            std::vector<std::uint8_t>{}.swap(loaded->image.rgba);
            loaded->image.width = slot.image_texture->width();
            loaded->image.height = slot.image_texture->height();
        }
        slot.replace_image_texture = false;
        slot.requested_width = slot.image_texture->width();
        slot.requested_height = slot.image_texture->height();
    }
    // Upload what arrived: the sharp image replaces the thumbnail (or an older oversized sharp
    // image after a window shrink). The pixels are on the GPU now: they go (the size stays, for
    // the caption).
    const bool upload_sharp =
        loaded != nullptr && !loaded->image.empty() && !loaded->image.rgba.empty() &&
        ((!slot.image_texture && !slot.image_upload_failed) || slot.replace_image_texture);
    if (upload_sharp) {
        const bool replacing = slot.image_texture != nullptr;
        const Clock::time_point uploading = Clock::now();
        // Sharp Quick Look images are requested at the preview area's physical size and drawn at
        // most 1:1, so mipmaps would cost ~1/3 extra GPU memory without being sampled.
        std::unique_ptr<ui::Texture> uploaded =
            ui::Texture::make(loaded->image.width, loaded->image.height, loaded->image.rgba,
                              renderer.max_texture_size(), ui::Mipmaps::no);
        std::vector<std::uint8_t>{}.swap(loaded->image.rgba);
        slot.replace_image_texture = false;
        slot.resize_job_active = false;
        if (uploaded) {
            if (slot.image_texture) {
                retired_.push_back(std::move(slot.image_texture));
            }
            slot.image_texture = std::move(uploaded);
            slot.image_upload_failed = false;
            slot.upload_ms = since(uploading);
            slot.drawn = Clock::now();
            slot.shown_logged = false;  // written by frame_shown(), with the whole path
            log::debug("quick look: {} {}x{} drawn {:.1f} ms after it was asked for{}", entry.name,
                       loaded->image.width, loaded->image.height, since(slot.requested),
                       slot.in_advance ? " (made in advance, as a neighbour)" : "");
            if (slot.thumbnail_texture) {
                retired_.push_back(std::move(slot.thumbnail_texture));
            }
            slot.thumbnail_pixels.reset();
            slot.thumbnail_full_width = 0;
            slot.thumbnail_full_height = 0;
            slot.thumbnail_shown_width = 0;
            slot.thumbnail_shown_height = 0;
        } else if (!replacing) {
            slot.image_upload_failed = true;
        }
    }
    if (slot.thumbnail_pixels && !slot.image_texture) {
        slot.thumbnail_texture =
            ui::Texture::make(slot.thumbnail_pixels->width, slot.thumbnail_pixels->height,
                              slot.thumbnail_pixels->rgba, renderer.max_texture_size());
        slot.thumbnail_pixels.reset();
        if (slot.thumbnail_texture && !slot.thumbnail_logged) {
            slot.thumbnail_logged = true;
            log::debug("quick look: {} thumbnail on screen {:.1f} ms after the image was asked for",
                       entry.name, since(slot.requested));
        }
    }
    const ui::Texture* const texture =
        slot.image_texture ? slot.image_texture.get() : slot.thumbnail_texture.get();

    std::string caption{entry.file_name()};
    if (loaded != nullptr && !loaded->specimen_caption.empty()) {
        caption = loaded->specimen_caption + "   " + caption;
    }
    if (loaded != nullptr && loaded->full_width > 0) {
        caption += std::format("   {} × {}", loaded->full_width, loaded->full_height);
    }
    caption += "   " + format_size(entry.size);
    const bool has_sharp = slot.image_texture != nullptr;
    const bool has_slot_thumb = !has_sharp && slot.thumbnail_texture != nullptr;
    const bool slot_thumb_certain =
        has_slot_thumb &&
        thumbnail_size_known(slot.thumbnail_texture->width(), slot.thumbnail_texture->height(),
                             slot.thumbnail_full_width, slot.thumbnail_full_height,
                             slot.thumbnail_shown_width, slot.thumbnail_shown_height,
                             thumbs::pixels(slot.thumbnail_size));
    const bool has_certain_own = has_sharp || slot_thumb_certain;
    const bool has_uncertain_own = has_slot_thumb && !slot_thumb_certain;
    const bool coming = settling() || slot.content_job.has_value() ||
                        (slot.thumbnail_job.has_value() && !slot.content);

    const ImageStage stage =
        draw_picture_stage(renderer, area, palette, entry,
                           {.own = texture,
                            .own_is_thumbnail = texture != slot.image_texture.get(),
                            .video = false,
                            .has_certain_own = has_certain_own,
                            .has_uncertain_own = has_uncertain_own,
                            .coming = coming,
                            .thumbnail_size = slot.thumbnail_size,
                            .full_width = slot.thumbnail_full_width,
                            .full_height = slot.thumbnail_full_height,
                            .shown_width = slot.thumbnail_shown_width,
                            .shown_height = slot.thumbnail_shown_height},
                           fade, now);
    if (stage == ImageStage::fallback) {
        // Nothing came (or it failed): the file's icon, and why when there is a reason.
        fs::Entry typed = entry;
        typed.mime = folder_->mime_of(entry);
        const float x = area.x + ((area.width - kCardIcon) / 2.0F);
        const float y = area.y + ((area.height - kCardIcon) / 2.0F);
        icons.draw(renderer, fs::icon_name(*mime_, typed), x, y, kCardIcon,
                   palette.on_surface_variant.with_alpha(fade));
        if (loaded != nullptr && !loaded->error().empty()) {
            const auto type = mime_->name(typed.mime);
            const auto message =
                preview::is_font(type) && loaded->failure != picture::Failure::unavailable
                    ? (loaded->failure == picture::Failure::too_large
                           ? core::tr("This font file is too large to show")
                           : core::tr("Could not read this font"))
                    : translated(loaded->error());
            draw_centered(renderer, message, area, y + kCardIcon + 16.0F, 13.0F,
                          palette.error.with_alpha(fade));
        }
    }
    draw_caption(renderer, area, palette, caption, fade);
}

void QuickLook::draw_video_thumbnail(ui::Renderer& renderer, const ui::Rect& area,
                                     const theme::Palette& palette, const fs::Entry& entry,
                                     Slot& slot, float fade, Clock::time_point now) {
    const bool has_own = slot.thumbnail_texture != nullptr;
    const ImageStage stage =
        draw_picture_stage(renderer, area, palette, entry,
                           {.own = slot.thumbnail_texture.get(),
                            .own_is_thumbnail = true,
                            .video = true,
                            .has_certain_own = has_own,
                            .has_uncertain_own = false,
                            .coming = !slot.thumbnail_done && slot.thumbnail_job.has_value(),
                            .thumbnail_size = slot.thumbnail_size,
                            .full_width = slot.thumbnail_full_width,
                            .full_height = slot.thumbnail_full_height,
                            .shown_width = slot.thumbnail_shown_width,
                            .shown_height = slot.thumbnail_shown_height},
                           fade, now);
    if (stage != ImageStage::blank && stage != ImageStage::fallback) {
        std::string caption{entry.file_name()};
        if (slot.thumbnail_full_width > 0 && slot.thumbnail_full_height > 0) {
            caption +=
                std::format("   {} × {}", slot.thumbnail_full_width, slot.thumbnail_full_height);
        }
        caption += "   " + format_size(entry.size);
        draw_caption(renderer, area, palette, caption, fade);
    }
}

void QuickLook::draw_text(ui::Renderer& renderer, const ui::Rect& area,
                          const theme::Palette& palette, const fs::Entry& entry,
                          const preview::Text& text, float fade, Clock::time_point now) {
    constexpr auto mono = ui::Typeface::monospace;
    const float scale = renderer.scale();
    // Monospace: every character (and digit) is this wide.
    const float char_width =
        renderer.fonts().layout("0", kTextSize, scale, 0.0F, ui::Ellipsis::end, mono).width / scale;
    const std::size_t count = text.lines.size();
    const std::string last_number = std::to_string(std::max<std::size_t>(count, 1));
    // A log's end and extracted documents/tables have no source line numbers.
    const bool numbered = !text.tail && !text.extracted;
    const float gutter = numbered ? static_cast<float>(last_number.size()) * char_width : 0.0F;
    const float gutter_gap = numbered ? kGutterGap : 0.0F;
    const float content = static_cast<float>(count) * kLineHeight;
    const float page_width = std::min(
        area.width, (2.0F * kPagePadding) + gutter + gutter_gap + (kPageColumns * char_width));
    const float page_height =
        std::min(area.height, std::max(content, kLineHeight) + (2.0F * kPagePadding));
    const ui::Rect page{area.x + ((area.width - page_width) / 2.0F),
                        area.y + ((area.height - page_height) / 2.0F), page_width, page_height};
    renderer.draw_shadow(shifted_down(page), ui::Corners::all(kPageRadius), 18.0F,
                         palette.shadow.with_alpha(0.6F * fade));
    renderer.draw_box(page, {.fill = palette.code_background.with_alpha(fade),
                             .radius = ui::Corners::all(kPageRadius)});

    const ui::Rect inner{page.x, page.y + kPagePadding, page.width,
                         page.height - (2.0F * kPagePadding)};
    text_scroller_.set_extent(content, inner.height);
    // A log opens on its newest lines, at the bottom.
    if (text.tail && bottom_for_ != shown_key_) {
        text_scroller_.jump_to(content);
        bottom_for_ = shown_key_;
    }
    text_scroller_.advance(now);
    const float numbers_right = page.x + kPagePadding + gutter;
    const float text_x = numbers_right + gutter_gap;
    const float text_room = page.right() - kPagePadding - text_x;
    // Long lines scroll sideways, to the widest one's end and a character more.
    if (widest_for_ != &text) {
        widest_for_ = &text;
        widest_ = 0;
        for (const std::string& line : text.lines) {
            widest_ = std::max(widest_, column_at_byte(line, line.size()));
        }
    }
    text_sideways_.set_extent(static_cast<float>(widest_ + 1) * char_width, text_room);
    text_sideways_.advance(now);
    layout_ = {.page = page,
               .lines = inner,
               .text_x = text_x,
               .text_room = text_room,
               .char_width = char_width,
               .valid = true};
    // Selecting with the pointer beyond the lines (above, below, beside): the page scrolls that
    // way, faster the farther it is, and the selection follows.
    if (autoscrolling()) {
        const float seconds =
            std::min(std::chrono::duration<float>(now - autoscrolled_).count(), 0.1F);
        const auto step = [&](float beyond) {
            return std::clamp(beyond * kAutoscrollPerPixel, -kAutoscrollMax, kAutoscrollMax) *
                   seconds;
        };
        if (pointer_y_ < inner.y || pointer_y_ > inner.bottom()) {
            const float beyond =
                pointer_y_ < inner.y ? pointer_y_ - inner.y : pointer_y_ - inner.bottom();
            text_scroller_.drag_by(step(beyond));
        }
        if (pointer_x_ < text_x || pointer_x_ > text_x + text_room) {
            const float beyond =
                pointer_x_ < text_x ? pointer_x_ - text_x : pointer_x_ - (text_x + text_room);
            text_sideways_.drag_by(step(beyond));
        }
        autoscrolled_ = now;
        selection_.drag(point_at(pointer_x_, pointer_y_, text), text.lines);
    }
    const float offset = text_scroller_.offset();
    const float sideways = text_sideways_.offset();
    const ui::Rect text_area{text_x, inner.y, text_room, inner.height};
    // The line box is about 1.2 times the font size: centered in the line height.
    const float baseline_shift = (kLineHeight - (kTextSize * 1.2F)) / 2.0F;
    const theme::SyntaxColors& colours = palette.syntax;
    const auto first = static_cast<std::size_t>(std::max(0.0F, offset / kLineHeight));
    const auto last = std::min(
        count, static_cast<std::size_t>(std::ceil((offset + inner.height) / kLineHeight)) + 1);
    // The line numbers stay put; the text beside them scrolls both ways.
    renderer.push_clip(inner);
    for (std::size_t i = first; numbered && i < last; ++i) {
        const float y = inner.y + (static_cast<float>(i) * kLineHeight) - offset + baseline_shift;
        const std::string number = std::to_string(i + 1);
        renderer.draw_text(number, numbers_right - (static_cast<float>(number.size()) * char_width),
                           y, kTextSize, palette.code_muted.with_alpha(0.7F * fade), 0.0F,
                           ui::Ellipsis::end, mono);
    }
    renderer.pop_clip();
    renderer.push_clip(text_area);
    // The selection behind the text: each line's selected characters, and a character's room
    // for its line break when that is selected too.
    if (!selection_.empty()) {
        const auto [from, to] = selection_.range();
        for (std::size_t i = std::max(first, from.line); i < last && i <= to.line; ++i) {
            const std::string_view line = text.lines[i];
            const std::size_t start = i == from.line ? column_at_byte(line, from.byte) : 0;
            const std::size_t end = i == to.line ? column_at_byte(line, to.byte)
                                                 : column_at_byte(line, line.size()) + 1;
            if (end <= start) {
                continue;
            }
            const float x = text_x - sideways + (static_cast<float>(start) * char_width);
            const float width = static_cast<float>(end - start) * char_width;
            renderer.fill_rect(
                {x, inner.y + (static_cast<float>(i) * kLineHeight) - offset, width, kLineHeight},
                palette.secondary_container.with_alpha(fade));
        }
    }
    for (std::size_t i = first; i < last; ++i) {
        if (text.lines[i].empty()) {
            continue;
        }
        const float y = inner.y + (static_cast<float>(i) * kLineHeight) - offset + baseline_shift;
        const std::vector<ui::ColorRun> runs = i < text.spans.size()
                                                   ? colour_runs(text.spans[i], colours, fade)
                                                   : std::vector<ui::ColorRun>{};
        // Whole: the clip cuts it at the page's edge, and it scrolls into sight.
        renderer.draw_text_runs(text.lines[i], text_x - sideways, y, kTextSize,
                                palette.code_text.with_alpha(fade), runs, 0.0F, ui::Ellipsis::end,
                                mono);
    }
    renderer.pop_clip();
    sideways_bar_.place({text_x, page.y, text_room, page.height}, text_sideways_, now);
    sideways_bar_.draw(renderer, palette, fade);
    text_bar_.place({page.x, inner.y, page.width, inner.height}, text_scroller_, now);
    text_bar_.draw(renderer, palette, fade);

    // name   C++   UTF-8   CRLF   3449 lines   120 kB
    std::string caption{entry.file_name()};
    if (!text.language.empty()) {
        caption += "   " + translated(text.language);
        if (!text.extracted && text::looks_minified(text)) {
            // TRANSLATORS: after a language name in a caption ("JavaScript (minified)"); keep the
            // space in front
            caption += core::tr(" (minified)");
        }
    }
    if (!text.extracted) {
        caption += "   ";
        caption += text::encoding_name(text.encoding);
        if (text.crlf) {
            caption += "   CRLF";
        }
    }
    caption += "   ";
    if (text.tail) {
        caption += core::trnf("last {} line", "last {} lines", count, count);
    } else if (text.truncated) {
        caption += core::trnf("first {} line", "first {} lines", count, count);
    } else {
        caption += core::trnf("{} line", "{} lines", count, count);
    }
    caption += "   " + format_size(entry.size);
    if (text.markdown) {
        draw_markdown_bar(renderer, area, palette, caption, fade);
    } else {
        preview_btn_ = {};
        source_btn_ = {};
        draw_caption(renderer, area, palette, caption, fade);
    }
}

void QuickLook::draw_markdown_bar(ui::Renderer& renderer, const ui::Rect& area,
                                  const theme::Palette& palette, const std::string& caption,
                                  float fade) {
    const std::string preview_label = core::tr("Preview");
    const std::string source_label = core::tr("Source");
    const float prev_text_w = text_width(renderer, preview_label, 12.5F);
    const float src_text_w = text_width(renderer, source_label, 12.5F);
    const float seg_pad = 11.0F;
    const float prev_w = prev_text_w + (2.0F * seg_pad);
    const float src_w = src_text_w + (2.0F * seg_pad);
    const float toggle_pad = 2.0F;
    const float toggle_w = (2.0F * toggle_pad) + prev_w + 2.0F + src_w;
    const float gap = 8.0F;
    const float bar_y = area.bottom() + 12.0F;
    const float bar_h = 26.0F;

    const float avail_caption = area.width - toggle_w - gap - 28.0F;
    const bool show_caption = avail_caption >= 32.0F;
    float toggle_x = area.x + std::max(0.0F, (area.width - toggle_w) / 2.0F);
    if (show_caption) {
        const float caption_text_w = std::min(text_width(renderer, caption, 13.0F), avail_caption);
        const float caption_pill_w = caption_text_w + 28.0F;
        const float total_w = caption_pill_w + gap + toggle_w;
        const float start_x = area.x + std::max(0.0F, (area.width - total_w) / 2.0F);
        const ui::Rect pill{start_x, bar_y, caption_pill_w, bar_h};
        renderer.draw_box(pill, {.fill = palette.surface_container_high.with_alpha(0.92F * fade),
                                 .radius = ui::Corners::all(13.0F)});
        renderer.draw_text(caption, pill.x + 14.0F, pill.y + 5.0F, 13.0F,
                           palette.on_surface.with_alpha(fade), caption_text_w,
                           ui::Ellipsis::middle);
        toggle_x = pill.right() + gap;
    }

    const ui::Rect toggle{toggle_x, bar_y, toggle_w, bar_h};
    renderer.draw_box(toggle, {.fill = palette.surface_container_high.with_alpha(0.92F * fade),
                               .radius = ui::Corners::all(13.0F)});
    preview_btn_ = {toggle.x + toggle_pad, toggle.y + toggle_pad, prev_w,
                    bar_h - (2.0F * toggle_pad)};
    source_btn_ = {preview_btn_.right() + 2.0F, toggle.y + toggle_pad, src_w,
                   bar_h - (2.0F * toggle_pad)};

    const auto draw_seg = [&](const ui::Rect& rect, std::string_view label, float label_w,
                              bool active, bool hovered) {
        if (active) {
            renderer.draw_box(rect, {.fill = palette.surface_container_highest.with_alpha(fade),
                                     .radius = ui::Corners::all(11.0F)});
        } else if (hovered) {
            renderer.draw_box(rect, {.fill = palette.surface_bright.with_alpha(0.75F * fade),
                                     .radius = ui::Corners::all(11.0F)});
        }
        ui::Color color = palette.on_surface_variant;
        if (active) {
            color = palette.primary;
        } else if (hovered) {
            color = palette.on_surface;
        }
        renderer.draw_text(label, rect.x + ((rect.width - label_w) / 2.0F), rect.y + 3.5F, 12.5F,
                           color.with_alpha(fade));
    };
    draw_seg(preview_btn_, preview_label, prev_text_w, !markdown_source_, hovered_toggle_ == 1);
    draw_seg(source_btn_, source_label, src_text_w, markdown_source_, hovered_toggle_ == 2);
}

void QuickLook::draw_markdown(ui::Renderer& renderer, const ui::Rect& area,
                              const theme::Palette& palette, const fs::Entry& entry,
                              const preview::Text& text, float fade, Clock::time_point now) {
    if (!text.markdown) {
        draw_text(renderer, area, palette, entry, text, fade, now);
        return;
    }
    const text::MarkdownDocument& doc = *text.markdown;
    const bool has_table = std::ranges::any_of(
        doc.blocks, [](const text::MarkdownBlock& b) { return b.kind == text::BlockKind::table; });
    const float page_width = std::min(area.width, has_table ? kMdTableMaxWidth : kMdMaxWidth);
    const float inner_width = std::max(80.0F, page_width - (2.0F * kMdPadX));
    if (!markdown_view_) {
        markdown_view_ = std::make_unique<MarkdownView>();
    }
    const float content_h = markdown_view_->ensure_layout(renderer, doc, inner_width);
    const float page_height =
        std::min(area.height, std::max(content_h, kLineHeight) + (2.0F * kMdPadY));
    const ui::Rect page{area.x + ((area.width - page_width) / 2.0F),
                        area.y + ((area.height - page_height) / 2.0F), page_width, page_height};
    renderer.draw_shadow(shifted_down(page), ui::Corners::all(kPageRadius), 18.0F,
                         palette.shadow.with_alpha(0.6F * fade));
    renderer.draw_box(page, {.fill = palette.surface_container.with_alpha(fade),
                             .radius = ui::Corners::all(kPageRadius)});

    const ui::Rect inner{page.x + kMdPadX, page.y + kMdPadY, page.width - (2.0F * kMdPadX),
                         page.height - (2.0F * kMdPadY)};
    text_scroller_.set_extent(content_h, inner.height);
    text_scroller_.advance(now);
    layout_ = {.page = page,
               .lines = inner,
               .text_x = inner.x,
               .text_room = inner.width,
               .char_width = 0.0F,
               .valid = true};

    renderer.push_clip(inner);
    markdown_view_->draw(renderer, inner, text_scroller_.offset(), doc, palette, fade);
    renderer.pop_clip();

    text_bar_.place({page.x, inner.y, page.width, inner.height}, text_scroller_, now);
    text_bar_.draw(renderer, palette, fade);

    const std::size_t count = text.lines.size();
    std::string caption =
        std::string{entry.file_name()} + "   " + translated(text.language) + "   ";
    if (text.truncated || doc.truncated) {
        caption += core::trnf("first {} line", "first {} lines", count, count);
    } else {
        caption += core::trnf("{} line", "{} lines", count, count);
    }
    caption += "   " + format_size(entry.size);
    draw_markdown_bar(renderer, area, palette, caption, fade);
}

void QuickLook::draw_card(ui::Renderer& renderer, const ui::Rect& area,
                          const theme::Palette& palette, ui::IconSet& icons, const fs::Entry& entry,
                          const preview::Info* info, float fade) {
    fs::Entry typed = entry;
    typed.mime = folder_->mime_of(entry);
    const std::string_view type =
        typed.mime == fs::kUnknownMime ? std::string_view{"…"} : mime_->name(typed.mime);

    // The rows: what the directory entry says at once, the rest when read.
    struct Row {
        std::string_view label;
        std::string value;
        ui::Typeface typeface{ui::Typeface::proportional};
    };

    std::vector<Row> rows;
    if (!entry.is_directory()) {
        rows.push_back({.label = core::tr("Size"), .value = format_size(entry.size)});
    } else if (info != nullptr && info->items) {
        rows.push_back({.label = core::tr("Items"), .value = std::format("{}", *info->items)});
    }
    rows.push_back({.label = core::tr("Modified"), .value = format_time(entry.modified_ns)});
    if (info != nullptr && !info->permissions.empty()) {
        rows.push_back({.label = core::tr("Permissions"),
                        .value = info->permissions,
                        .typeface = ui::Typeface::monospace});
        rows.push_back({.label = core::tr("Owner"), .value = info->owner + " · " + info->group});
    }
    if (info != nullptr && !info->link_target.empty()) {
        rows.push_back({.label = core::tr("Link to"), .value = info->link_target});
    }
    const bool error = info != nullptr && !info->error.empty();
    const float height = 32.0F + kCardIcon + 20.0F + 24.0F + 20.0F + 4.0F +
                         (static_cast<float>(rows.size() + (error ? 1 : 0)) * kRowHeight) + 20.0F;
    const ui::Rect card{area.x + ((area.width - kCardWidth) / 2.0F),
                        area.y + ((area.height - height) / 2.0F), kCardWidth, height};
    renderer.draw_shadow(shifted_down(card), ui::Corners::all(14.0F), 18.0F,
                         palette.shadow.with_alpha(0.6F * fade));
    renderer.draw_box(card, {.fill = palette.surface_container_high.with_alpha(fade),
                             .radius = ui::Corners::all(14.0F)});
    float y = card.y + 32.0F;
    icons.draw(
        renderer, fs::icon_name(*mime_, typed), card.x + ((kCardWidth - kCardIcon) / 2.0F), y,
        kCardIcon,
        (entry.is_directory() ? palette.primary : palette.on_surface_variant).with_alpha(fade));
    y += kCardIcon + 20.0F;
    draw_centered(renderer, entry.file_name(), card, y, 15.0F, palette.on_surface.with_alpha(fade));
    y += 24.0F;
    draw_centered(renderer, type, card, y, 12.0F, palette.on_surface_variant.with_alpha(fade));
    y += 20.0F + 4.0F;
    for (const Row& row : rows) {
        draw_row(renderer, card, y, row.label, row.value, row.typeface, palette, fade);
        y += kRowHeight;
    }
    if (error) {
        draw_centered(renderer, translated(info->error), card, y, 13.0F,
                      palette.error.with_alpha(fade));
    }
}

void QuickLook::draw_archive(ui::Renderer& renderer, const ui::Rect& area,
                             const theme::Palette& palette, ui::IconSet& icons,
                             const fs::Entry& entry, const preview::Archive& archive, float fade) {
    fs::Entry typed = entry;
    typed.mime = folder_->mime_of(entry);
    const std::string_view type =
        typed.mime == fs::kUnknownMime ? std::string_view{"…"} : mime_->name(typed.mime);

    // The summary: the file's own size, then what it holds.
    const ArchiveRows held = archive_rows(archive);
    std::vector<std::pair<std::string_view, std::string>> rows;
    const auto add = [&](std::string_view label, std::string value) {
        if (!value.empty()) {
            rows.emplace_back(label, std::move(value));
        }
    };
    add(core::tr("Size"), format_size(entry.size));
    add(core::tr("Contains"), held.contains);
    add(core::tr("Unpacked"), held.unpacked);
    add(core::tr("Encrypted"), held.encrypted);
    add(core::tr("Not readable yet"), held.unsupported);
    add(core::tr("Modified"), format_time(entry.modified_ns));
    const std::string problem = archive_problem(archive);

    // Its first entries, as many as there is room for, then how many more.
    const float width = std::min(kArchiveCardWidth, area.width);
    const float head = 28.0F + kArchiveIcon + 16.0F + 24.0F + 20.0F + 4.0F +
                       (static_cast<float>(rows.size()) * kRowHeight) +
                       (problem.empty() ? 0.0F : kRowHeight) + 20.0F;
    const float list_top = archive.top.empty() ? 0.0F : 4.0F + 1.0F + 12.0F;
    const float more = kRowHeight;
    const float room = std::max(0.0F, area.height - head - list_top - more);
    const std::size_t shown =
        std::min(archive.top.size(), static_cast<std::size_t>(room / kEntryHeight));
    const std::uint64_t left = archive.top_count - shown;
    const float height = head + (archive.top.empty() ? 0.0F : list_top) +
                         (static_cast<float>(shown) * kEntryHeight) +
                         (left > 0 && archive.top_count > 0 ? more : 0.0F);
    const ui::Rect card{area.x + ((area.width - width) / 2.0F),
                        area.y + std::max(0.0F, (area.height - height) / 2.0F), width, height};
    renderer.draw_shadow(shifted_down(card), ui::Corners::all(14.0F), 18.0F,
                         palette.shadow.with_alpha(0.6F * fade));
    renderer.draw_box(card, {.fill = palette.surface_container_high.with_alpha(fade),
                             .radius = ui::Corners::all(14.0F)});

    float y = card.y + 28.0F;
    icons.draw(renderer, fs::icon_name(*mime_, typed), card.x + ((width - kArchiveIcon) / 2.0F), y,
               kArchiveIcon, palette.on_surface_variant.with_alpha(fade));
    y += kArchiveIcon + 16.0F;
    draw_centered(renderer, entry.file_name(), card, y, 15.0F, palette.on_surface.with_alpha(fade));
    y += 24.0F;
    draw_centered(renderer, type, card, y, 12.0F, palette.on_surface_variant.with_alpha(fade));
    y += 20.0F + 4.0F;
    for (const auto& [label, value] : rows) {
        draw_row(renderer, card, y, label, value, ui::Typeface::proportional, palette, fade);
        y += kRowHeight;
    }
    if (!problem.empty()) {
        draw_centered(renderer, problem, card, y, 13.0F, palette.error.with_alpha(fade));
        y += kRowHeight;
    }
    if (archive.top.empty()) {
        return;
    }
    y += 4.0F;
    renderer.fill_rect({card.x + 20.0F, y, width - 40.0F, 1.0F / renderer.scale()},
                       palette.outline_variant.with_alpha(fade));
    y += 1.0F + 12.0F;
    const float name_left = card.x + 20.0F + kEntryIcon + 10.0F;
    for (std::size_t i = 0; i < shown; ++i) {
        const fs::Entry& item = archive.top[i];
        icons.draw(
            renderer, fs::icon_name(*mime_, item), card.x + 20.0F,
            y + ((kEntryHeight - kEntryIcon) / 2.0F) - 3.0F, kEntryIcon,
            (item.is_directory() ? palette.primary : palette.on_surface_variant).with_alpha(fade));
        float name_room = card.right() - 20.0F - name_left;
        if (!item.is_directory() && !item.is_link) {
            const std::string size = format_size(item.size);
            const float size_width = text_width(renderer, size, 12.0F);
            renderer.draw_text(size, card.right() - 20.0F - size_width, y + 1.0F, 12.0F,
                               palette.on_surface_variant.with_alpha(fade));
            name_room -= size_width + 16.0F;
        }
        renderer.draw_text(item.name, name_left, y, 13.0F, palette.on_surface.with_alpha(fade),
                           std::max(1.0F, name_room), ui::Ellipsis::middle);
        y += kEntryHeight;
    }
    if (left > 0) {
        draw_centered(renderer, core::trf("and {} more", left), card, y + 2.0F, 12.0F,
                      palette.on_surface_variant.with_alpha(fade));
    }
}

void QuickLook::draw_pdf(ui::Renderer& renderer, const ui::Rect& area,
                         const theme::Palette& palette, ui::IconSet& icons, const fs::Entry& entry,
                         const preview::Pdf& pdf, float fade) {
    fs::Entry typed = entry;
    typed.mime = folder_->mime_of(entry);
    const std::string_view type =
        typed.mime == fs::kUnknownMime ? std::string_view{"…"} : mime_->name(typed.mime);

    std::vector<std::pair<std::string_view, std::string>> rows;
    rows.reserve(11);
    const auto add = [&](std::string_view label, std::string value) {
        if (!value.empty()) {
            rows.emplace_back(label, std::move(value));
        }
    };
    if (pdf.has_pages) {
        add(core::tr("Pages"), std::format("{}", pdf.pages));
    }
    add(core::tr("Title"), pdf.title);
    add(core::tr("Author"), pdf.author);
    add(core::tr("Subject"), pdf.subject);
    add(core::tr("Creator"), pdf.creator);
    add(core::tr("Producer"), pdf.producer);
    add(core::tr("Created"), pdf.created);
    add(core::tr("Modified"), pdf.modified);
    if (!pdf.version.empty()) {
        add(core::tr("Version"), "PDF " + pdf.version);
    }
    if (pdf.problem.empty() || pdf.encrypted) {
        add(core::tr("Encrypted"), pdf.encrypted ? core::tr("Yes") : core::tr("No"));
    }
    add(core::tr("Size"), format_size(entry.size));

    const bool has_problem = !pdf.problem.empty();
    const float width = std::min(kArchiveCardWidth, area.width);
    const float chrome = 28.0F + kArchiveIcon + 16.0F + 24.0F + 20.0F + 4.0F +
                         (has_problem ? kRowHeight : 0.0F) + 20.0F;
    const float room = std::max(0.0F, area.height - chrome);
    const std::size_t shown = std::min(rows.size(), static_cast<std::size_t>(room / kRowHeight));
    const float height = std::min(area.height, chrome + (static_cast<float>(shown) * kRowHeight));
    const ui::Rect card{area.x + ((area.width - width) / 2.0F),
                        area.y + std::max(0.0F, (area.height - height) / 2.0F), width, height};
    renderer.draw_shadow(shifted_down(card), ui::Corners::all(14.0F), 18.0F,
                         palette.shadow.with_alpha(0.6F * fade));
    renderer.draw_box(card, {.fill = palette.surface_container_high.with_alpha(fade),
                             .radius = ui::Corners::all(14.0F)});

    float y = card.y + 28.0F;
    icons.draw(renderer, fs::icon_name(*mime_, typed), card.x + ((width - kArchiveIcon) / 2.0F), y,
               kArchiveIcon, palette.on_surface_variant.with_alpha(fade));
    y += kArchiveIcon + 16.0F;
    draw_centered(renderer, entry.file_name(), card, y, 15.0F, palette.on_surface.with_alpha(fade));
    y += 24.0F;
    draw_centered(renderer, type, card, y, 12.0F, palette.on_surface_variant.with_alpha(fade));
    y += 20.0F + 4.0F;
    for (std::size_t i = 0; i < shown; ++i) {
        draw_row(renderer, card, y, rows[i].first, rows[i].second, ui::Typeface::proportional,
                 palette, fade);
        y += kRowHeight;
    }
    if (has_problem) {
        draw_centered(renderer, translated(pdf.problem), card, y, 13.0F,
                      palette.error.with_alpha(fade));
    }
}

QuickLook::Usage QuickLook::usage() const {
    Usage usage{.slots = slots_.size(), .texture_bytes = 0, .pixel_bytes = 0};
    for (const auto& [key, slot] : slots_) {
        for (const auto* texture : {slot.thumbnail_texture.get(), slot.image_texture.get()}) {
            usage.texture_bytes += texture != nullptr ? texture->bytes() : 0;
        }
        usage.pixel_bytes += slot.thumbnail_pixels ? slot.thumbnail_pixels->rgba.size() : 0;
        if (slot.content) {
            if (const auto* loaded = std::get_if<picture::Loaded>(slot.content.get())) {
                usage.pixel_bytes += loaded->image.rgba.size();
            }
        }
    }
    if (held_.texture) {
        usage.texture_bytes += held_.texture->bytes();
    }
    return usage;
}

}  // namespace nordend::views
