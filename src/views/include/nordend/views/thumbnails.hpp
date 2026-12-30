#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>

#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/mime.hpp"
#include "nordend/picture/image.hpp"
#include "nordend/thumbs/cache.hpp"
#include "nordend/ui/texture.hpp"

namespace nordend::views {

// True when mime is a video/* type eligible for read-only lookup in the shared freedesktop
// thumbnail cache.
[[nodiscard]] inline bool is_video_mime(const fs::MimeDatabase& database, fs::MimeId mime) {
    return database.name(mime).starts_with("video/");
}

// Thumbnails for the views, as GPU textures. A view asks for the files it draws, every frame;
// the ones not ready are made on workers through the freedesktop cache (visible priority), the
// ones no longer asked for are cancelled, and the textures beyond a memory budget are dropped,
// least recently drawn first.
//
// Loop thread only. Textures are created inside get(), so call it while drawing (GL current).
class Thumbnails {
public:
    static constexpr std::size_t kBudgetBytes = std::size_t{256} << 20;
    // Pixels uploaded per frame: two large thumbnails, or 32 normal ones.
    static constexpr std::size_t kUploadBytesPerFrame = std::size_t{8} << 20;
    // Failed / cache-miss slots remembered across frames before evicting the least recently used.
    static constexpr std::size_t kMaxFailedSlots = 4096;

    Thumbnails(core::WorkerPool& pool, std::shared_ptr<const thumbs::Cache> cache,
               std::function<void()> redraw,
               std::size_t upload_bytes_per_frame = kUploadBytesPerFrame,
               std::size_t max_failed_slots = kMaxFailedSlots);
    ~Thumbnails();

    Thumbnails(const Thumbnails&) = delete;
    Thumbnails& operator=(const Thumbnails&) = delete;
    Thumbnails(Thumbnails&&) = delete;
    Thumbnails& operator=(Thumbnails&&) = delete;

    // An already-uploaded GPU texture held by Thumbnails, for read-only reuse (Quick Look).
    struct Ready {
        const ui::Texture* texture{nullptr};
        thumbs::Size size{thumbs::Size::normal};
        std::uint32_t full_width{0};
        std::uint32_t full_height{0};
        std::uint32_t shown_width{0};
        std::uint32_t shown_height{0};
    };

    // The thumbnail of file (absolute) as it was at modified_ns, at size; nullptr while it is
    // being made (now asked for) or when it cannot be made. mime: as for thumbs::Cache::get.
    [[nodiscard]] const ui::Texture* get(const std::filesystem::path& file,
                                         std::int64_t modified_ns, thumbs::Size size,
                                         std::string_view mime = {});

    // Like get(), but only reads an already cached thumbnail (thumbs::Cache::lookup) and never
    // generates one or writes to the cache. A miss is remembered for (file, modified_ns, size).
    [[nodiscard]] const ui::Texture* lookup(const std::filesystem::path& file,
                                            std::int64_t modified_ns, thumbs::Size size);

    // The largest already-uploaded texture of file at modified_ns (xx-large down to normal), or
    // nullopt. Starts no jobs and uploads no pixels; marks the slot used this frame.
    [[nodiscard]] std::optional<Ready> peek(const std::filesystem::path& file,
                                            std::int64_t modified_ns);

    // True while (file, modified_ns, size) is being made on a worker or waiting to upload.
    [[nodiscard]] bool pending(const std::filesystem::path& file, std::int64_t modified_ns,
                               thumbs::Size size) const;

    // True while (file, modified_ns, size) is being made on a worker.
    [[nodiscard]] bool making(const std::filesystem::path& file, std::int64_t modified_ns,
                              thumbs::Size size) const;

    // Mount table path checked on workers to skip reading files on fuse.gvfsd-fuse (defaults to
    // /proc/self/mountinfo; overridable in tests).
    void set_mountinfo(std::filesystem::path path);

    // After each frame: cancels what this frame did not ask for, keeps to the budget.
    void end_frame();

    // After a GL context reset: forgets all GPU textures without glDeleteTextures and drops
    // uploaded/failed slots so visible thumbnails are reloaded on the next draw.
    void on_context_lost();

    // Thumbnails are being made or wait for their upload (snapshots, tests).
    [[nodiscard]] bool loading() const noexcept { return in_flight_ > 0 || waiting_ > 0; }

    [[nodiscard]] std::size_t texture_bytes() const noexcept { return bytes_; }

    // What it holds (the memory report).
    struct Usage {
        std::size_t slots{0};
        std::size_t textures{0};
        std::size_t texture_bytes{0};
        std::size_t pixel_bytes{0};  // made, not uploaded yet
    };

    [[nodiscard]] Usage usage() const;

private:
    struct Slot {
        std::optional<core::CancelToken> job;    // being made
        std::shared_ptr<picture::Image> pixels;  // made, not uploaded yet
        std::unique_ptr<ui::Texture> texture;
        thumbs::Size actual_size{thumbs::Size::normal};
        std::uint32_t full_width{0};
        std::uint32_t full_height{0};
        std::uint32_t shown_width{0};
        std::uint32_t shown_height{0};
        bool failed{false};
        bool cache_only{false};
        std::uint64_t used{0};  // the frame that last asked for it
    };

    [[nodiscard]] const ui::Texture* fetch(const std::filesystem::path& file,
                                           std::int64_t modified_ns, thumbs::Size size,
                                           bool cache_only, std::string_view mime);

    core::WorkerPool& pool_;
    std::shared_ptr<const thumbs::Cache> cache_;
    std::function<void()> redraw_;
    std::filesystem::path mountinfo_{"/proc/self/mountinfo"};
    std::size_t upload_budget_;
    std::size_t max_failed_slots_;
    std::unordered_map<std::string, Slot> slots_;  // by file, size and mtime
    std::uint64_t frame_{1};
    std::size_t bytes_{0};
    std::size_t in_flight_{0};
    std::size_t waiting_{0};       // made, not uploaded yet
    std::size_t failed_slots_{0};  // remembered misses / failures
    std::size_t uploaded_{0};      // pixel bytes this frame
    // False once destroyed: results still on their way find out here.
    std::shared_ptr<bool> alive_{std::make_shared<bool>(true)};
};

}  // namespace nordend::views
