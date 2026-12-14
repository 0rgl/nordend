#include "nordend/views/thumbnails.hpp"

#include <algorithm>
#include <array>
#include <utility>
#include <vector>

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

}  // namespace

Thumbnails::Thumbnails(core::WorkerPool& pool, std::shared_ptr<const thumbs::Cache> cache,
                       std::function<void()> redraw, std::size_t upload_bytes_per_frame)
    : pool_{pool},
      cache_{std::move(cache)},
      redraw_{std::move(redraw)},
      upload_budget_{upload_bytes_per_frame} {}

Thumbnails::~Thumbnails() {
    *alive_ = false;
    for (auto& [key, slot] : slots_) {
        if (slot.job) {
            slot.job->cancel();
        }
    }
}

const ui::Texture* Thumbnails::get(const std::filesystem::path& file, std::int64_t modified_ns,
                                   thumbs::Size size) {
    const std::string key = slot_key(file, modified_ns, size);
    auto [it, added] = slots_.try_emplace(key);
    Slot& slot = it->second;
    slot.used = frame_;
    if (added) {
        struct Made {
            std::shared_ptr<picture::Image> pixels;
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
            [cache = cache_, file, size](const core::CancelToken& token) {
                thumbs::Thumbnail thumbnail =
                    cache->get(file, size, [&token] { return token.cancelled(); });
                auto pixels = std::make_shared<picture::Image>(std::move(thumbnail.image));
                picture::premultiply(*pixels);
                return Made{.pixels = std::move(pixels),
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
                } else {
                    found->second.pixels = std::move(made.pixels);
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
        // A frame uploads up to its budget (at least one): the rest waits for the next frame.
        if (uploaded_ > 0 && uploaded_ + slot.pixels->rgba.size() > upload_budget_) {
            redraw_();
            return nullptr;
        }
        uploaded_ += slot.pixels->rgba.size();
        slot.texture = std::make_unique<ui::Texture>(slot.pixels->width, slot.pixels->height,
                                                     slot.pixels->rgba);
        bytes_ += slot.texture->bytes();
        slot.pixels.reset();
        --waiting_;
    }
    return slot.texture.get();
}

std::optional<Thumbnails::Ready> Thumbnails::peek(const std::filesystem::path& file,
                                                  std::int64_t modified_ns) {
    static constexpr std::array<thumbs::Size, 4> kOrder{
        thumbs::Size::xx_large, thumbs::Size::x_large, thumbs::Size::large, thumbs::Size::normal};
    for (const thumbs::Size size : kOrder) {
        const auto it = slots_.find(slot_key(file, modified_ns, size));
        if (it != slots_.end() && it->second.texture) {
            it->second.used = frame_;
            return Ready{.texture = it->second.texture.get(),
                         .size = size,
                         .full_width = it->second.full_width,
                         .full_height = it->second.full_height,
                         .shown_width = it->second.shown_width,
                         .shown_height = it->second.shown_height};
        }
    }
    return std::nullopt;
}

void Thumbnails::end_frame() {
    // Not asked for this frame and still being made: no longer wanted.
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
    ++frame_;
    uploaded_ = 0;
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
