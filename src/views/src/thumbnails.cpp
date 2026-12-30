#include "nordend/views/thumbnails.hpp"

#include <algorithm>
#include <array>
#include <utility>
#include <vector>

#include "nordend/fs/measure.hpp"
#include "nordend/fs/places.hpp"
#include "nordend/picture/scale.hpp"

namespace nordend::views {
namespace {

std::string slot_key(const std::filesystem::path& file, std::int64_t modified_ns,
                     thumbs::Size size) {
    std::string key = file.string();
    key += '\n';
    key += thumbs::directory_name(size);
    key += '\n';
    key += std::to_string(modified_ns);
    return key;
}

std::int64_t mtime_seconds(std::int64_t modified_ns) noexcept {
    constexpr std::int64_t kNsPerSec = 1'000'000'000;
    std::int64_t sec = modified_ns / kNsPerSec;
    if (modified_ns < 0 && (modified_ns % kNsPerSec) != 0) {
        --sec;
    }
    return sec;
}

}  // namespace

Thumbnails::Thumbnails(core::WorkerPool& pool, std::shared_ptr<const thumbs::Cache> cache,
                       std::function<void()> redraw, std::size_t upload_bytes_per_frame,
                       std::size_t max_failed_slots)
    : pool_{pool},
      cache_{std::move(cache)},
      redraw_{std::move(redraw)},
      upload_budget_{upload_bytes_per_frame},
      max_failed_slots_{max_failed_slots} {}

Thumbnails::~Thumbnails() {
    *alive_ = false;
    for (auto& [key, slot] : slots_) {
        if (slot.job) {
            slot.job->cancel();
        }
    }
}

void Thumbnails::set_mountinfo(std::filesystem::path path) { mountinfo_ = std::move(path); }

const ui::Texture* Thumbnails::get(const std::filesystem::path& file, std::int64_t modified_ns,
                                   thumbs::Size size, std::string_view mime) {
    return fetch(file, modified_ns, size, false, mime);
}

const ui::Texture* Thumbnails::lookup(const std::filesystem::path& file, std::int64_t modified_ns,
                                      thumbs::Size size) {
    return fetch(file, modified_ns, size, true, {});
}

const ui::Texture* Thumbnails::fetch(const std::filesystem::path& file, std::int64_t modified_ns,
                                     thumbs::Size size, bool cache_only, std::string_view mime) {
    const std::string key = slot_key(file, modified_ns, size);
    auto [it, added] = slots_.try_emplace(key);
    Slot& slot = it->second;
    slot.used = frame_;
    // A cache-only miss does not block a later get() if the entry is later recognised as an image.
    const bool promote = !added && !cache_only && slot.cache_only && slot.failed;
    if (added || promote) {
        if (promote) {
            --failed_slots_;
        }
        slot.failed = false;
        slot.cache_only = cache_only;
        slot.actual_size = size;

        struct Made {
            std::shared_ptr<picture::Image> pixels;
            thumbs::Size size{thumbs::Size::normal};
            std::uint32_t full_width{0};
            std::uint32_t full_height{0};
            std::uint32_t shown_width{0};
            std::uint32_t shown_height{0};
        };

        ++in_flight_;
        slot.job = pool_.submit(
            core::Priority::visible,
            // A job no longer asked for (end_frame) stops even mid-picture: its helper is let go
            // of, and the visible ones get the workers.
            [cache = cache_, mountinfo = mountinfo_, file, modified_ns, size, cache_only,
             mime = std::string{mime}](const core::CancelToken& token) {
                const std::string mounts =
                    mountinfo.empty() ? std::string{} : fs::read_proc_file(mountinfo);
                const bool phone_mount = !mounts.empty() && fs::is_phone_path(mounts, file);
                const bool gvfs_mount =
                    !mounts.empty() && fs::mount_type_at(mounts, file) == "fuse.gvfsd-fuse";
                thumbs::Thumbnail thumbnail;
                if (phone_mount) {
                    // Thumbnails on phones and cameras are disabled.
                } else if (gvfs_mount) {
                    // Never touch files on gvfs mounts; reuse an already-cached thumbnail when
                    // available.
                    if (!token.cancelled() && modified_ns != 0) {
                        thumbnail = cache->lookup_cached(file, mtime_seconds(modified_ns), size);
                    }
                } else if (cache_only) {
                    if (!token.cancelled()) {
                        thumbnail = cache->lookup(file, size);
                    }
                } else {
                    thumbnail =
                        cache->get(file, size, [&token] { return token.cancelled(); }, mime);
                }
                auto pixels = std::make_shared<picture::Image>(std::move(thumbnail.image));
                const std::uint32_t max_tex = ui::Texture::max_size();
                if (max_tex > 0 && (pixels->width > max_tex || pixels->height > max_tex) &&
                    ui::Texture::valid_rgba_size(pixels->width, pixels->height,
                                                 pixels->rgba.size())) {
                    *pixels = picture::scale_to_fit(*pixels, max_tex, max_tex);
                }
                picture::premultiply(*pixels);
                return Made{.pixels = std::move(pixels),
                            .size = thumbnail.size,
                            .full_width = thumbnail.full_width,
                            .full_height = thumbnail.full_height,
                            .shown_width = thumbnail.shown_width,
                            .shown_height = thumbnail.shown_height};
            },
            [this, alive = alive_, key](Made made) {
                if (!*alive) {
                    return;
                }
                const auto found = slots_.find(key);
                if (found == slots_.end()) {
                    return;  // dropped meanwhile
                }
                --in_flight_;
                found->second.job.reset();
                if (made.pixels->empty()) {
                    found->second.failed = true;
                    ++failed_slots_;
                } else {
                    found->second.pixels = std::move(made.pixels);
                    found->second.actual_size = made.size;
                    found->second.full_width = made.full_width;
                    found->second.full_height = made.full_height;
                    found->second.shown_width = made.shown_width;
                    found->second.shown_height = made.shown_height;
                    ++waiting_;
                }
                redraw_();
            });
        return nullptr;
    }
    if (slot.pixels) {
        const std::size_t pixel_bytes = slot.pixels->rgba.size();
        // A frame uploads up to its budget (at least one): the rest waits for the next frame.
        if (uploaded_ > 0 && uploaded_ + pixel_bytes > upload_budget_) {
            redraw_();
            return nullptr;
        }
        slot.texture =
            ui::Texture::make(slot.pixels->width, slot.pixels->height, slot.pixels->rgba);
        slot.pixels.reset();
        --waiting_;
        if (slot.texture) {
            uploaded_ += pixel_bytes;
            bytes_ += slot.texture->bytes();
        } else if (!slot.failed) {
            slot.failed = true;
            ++failed_slots_;
        }
    }
    return slot.texture.get();
}

std::optional<Thumbnails::Ready> Thumbnails::peek(const std::filesystem::path& file,
                                                  std::int64_t modified_ns) {
    static constexpr std::array<thumbs::Size, 4> kOrder{
        thumbs::Size::xx_large, thumbs::Size::x_large, thumbs::Size::large, thumbs::Size::normal};
    Slot* best = nullptr;
    for (const thumbs::Size size : kOrder) {
        const auto it = slots_.find(slot_key(file, modified_ns, size));
        if (it != slots_.end() && it->second.texture &&
            (best == nullptr ||
             thumbs::pixels(it->second.actual_size) > thumbs::pixels(best->actual_size))) {
            best = &it->second;
        }
    }
    if (best == nullptr) {
        return std::nullopt;
    }
    best->used = frame_;
    return Ready{.texture = best->texture.get(),
                 .size = best->actual_size,
                 .full_width = best->full_width,
                 .full_height = best->full_height,
                 .shown_width = best->shown_width,
                 .shown_height = best->shown_height};
}

bool Thumbnails::pending(const std::filesystem::path& file, std::int64_t modified_ns,
                         thumbs::Size size) const {
    const auto it = slots_.find(slot_key(file, modified_ns, size));
    return it != slots_.end() && (it->second.job.has_value() || it->second.pixels != nullptr);
}

bool Thumbnails::making(const std::filesystem::path& file, std::int64_t modified_ns,
                        thumbs::Size size) const {
    const auto it = slots_.find(slot_key(file, modified_ns, size));
    return it != slots_.end() && it->second.job.has_value();
}

void Thumbnails::end_frame() {
    // Not asked for this frame and still being made: no longer wanted.
    if (in_flight_ > 0 || waiting_ > 0) {
        for (auto it = slots_.begin(); it != slots_.end();) {
            Slot& slot = it->second;
            if (slot.used != frame_ && (slot.job || slot.pixels)) {
                if (slot.job) {
                    slot.job->cancel();
                    --in_flight_;
                } else {
                    --waiting_;
                }
                it = slots_.erase(it);
            } else {
                ++it;
            }
        }
    }
    // Over budget: drop the textures drawn longest ago (never this frame's).
    if (bytes_ > kBudgetBytes) {
        std::vector<std::pair<std::uint64_t, std::string>> by_age;
        for (const auto& [key, slot] : slots_) {
            if (slot.texture && slot.used != frame_) {
                by_age.emplace_back(slot.used, key);
            }
        }
        std::ranges::sort(by_age);
        for (const auto& [used, key] : by_age) {
            if (bytes_ <= kBudgetBytes) {
                break;
            }
            const auto it = slots_.find(key);
            if (it != slots_.end() && it->second.texture) {
                bytes_ -= it->second.texture->bytes();
                slots_.erase(it);
            }
        }
    }
    // Over failed-slot cap: drop the oldest misses not asked for this frame.
    if (failed_slots_ > max_failed_slots_) {
        std::vector<std::pair<std::uint64_t, std::string>> by_age;
        by_age.reserve(failed_slots_);
        for (const auto& [key, slot] : slots_) {
            if (slot.failed && slot.used != frame_) {
                by_age.emplace_back(slot.used, key);
            }
        }
        std::ranges::sort(by_age);
        for (const auto& [used, key] : by_age) {
            if (failed_slots_ <= max_failed_slots_) {
                break;
            }
            const auto it = slots_.find(key);
            if (it != slots_.end() && it->second.failed) {
                --failed_slots_;
                slots_.erase(it);
            }
        }
    }
    ++frame_;
    uploaded_ = 0;
}

void Thumbnails::on_context_lost() {
    for (auto it = slots_.begin(); it != slots_.end();) {
        Slot& slot = it->second;
        if (slot.texture) {
            slot.texture->abandon();
        }
        if (slot.texture || slot.failed) {
            it = slots_.erase(it);
        } else {
            ++it;
        }
    }
    bytes_ = 0;
    failed_slots_ = 0;
}

Thumbnails::Usage Thumbnails::usage() const {
    Usage usage{.slots = slots_.size(), .textures = 0, .texture_bytes = bytes_, .pixel_bytes = 0};
    for (const auto& [key, slot] : slots_) {
        usage.textures += slot.texture ? 1U : 0U;
        usage.pixel_bytes += slot.pixels ? slot.pixels->rgba.size() : 0;
    }
    return usage;
}

}  // namespace nordend::views
