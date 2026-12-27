#include "network_shares.hpp"

#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <fcntl.h>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <unistd.h>
#include <utility>

#include "nordend/core/secret.hpp"
#include "nordend/platform/dbus/unique_fd.hpp"

namespace nordend::app {
namespace {

views::NetworkShares::ErrorKind kind_of(platform::GvfsErrorKind kind) {
    using From = platform::GvfsErrorKind;
    using To = views::NetworkShares::ErrorKind;
    switch (kind) {
        case From::none:
            return To::none;
        case From::invalid_uri:
            return To::invalid_uri;
        case From::no_gvfs:
            return To::no_gvfs;
        case From::no_backend:
            return To::no_backend;
        case From::no_fuse:
            return To::no_fuse;
        case From::not_supported:
        case From::exists:
            return To::other;
        case From::timeout:
            return To::timeout;
        case From::auth_failed:
            return To::auth_failed;
        case From::cancelled:
            return To::cancelled;
        case From::busy:
            return To::busy;
        case From::other:
            return To::other;
    }
    return To::other;
}

views::NetworkShares::Error map_gvfs_error(const platform::GvfsError& error) {
    return {.kind = kind_of(error.kind), .message = error.message};
}

struct PushWait {
    std::mutex mutex;
    std::condition_variable cv;
    bool finished{false};
    fs::UploadResult result{};
    std::uint64_t latest_bytes{0};
    bool has_progress{false};
    bool push_started{false};
    bool cancel_requested{false};
    platform::Gvfs::PushId push_id{0};
};

platform::Gvfs::CleanupRunner make_cleanup_runner(core::WorkerPool* pool) {
    if (pool == nullptr) {
        return {};
    }
    return [pool](std::filesystem::path path, std::function<void()> done) {
        pool->submit(
            core::Priority::visible,
            [path = std::move(path)](const core::CancelToken& /*token*/) {
                ::unlink(path.c_str());
                return 0;
            },
            [done = std::move(done)](int /*unused*/) {
                if (done) {
                    done();
                }
            });
    };
}

fs::TransferCallbacks::Upload make_uploader(platform::LazyGvfs& gvfs, core::WorkerPool* pool) {
    core::EventLoop& loop = gvfs.loop();
    std::shared_ptr<bool> gvfs_alive = gvfs.alive_token();
    return [&gvfs, &loop, pool, gvfs_alive = std::move(gvfs_alive)](
               const fs::UploadRequest& req, const core::CancelToken& token,
               const std::function<void(std::uint64_t)>& progress_cb) -> fs::UploadResult {
        if (token.cancelled()) {
            return {
                .status = fs::UploadStatus::cancelled,
                .error = {},
                .background_cleanup = false,
            };
        }
        const int dup_raw = ::fcntl(req.source_fd, F_DUPFD_CLOEXEC, 0);
        if (dup_raw < 0) {
            return {
                .status = fs::UploadStatus::failed,
                .error = std::error_code{errno, std::generic_category()}.message(),
                .background_cleanup = false,
            };
        }
        auto dup_fd = std::make_shared<platform::dbus::UniqueFd>(dup_raw);
        auto wait = std::make_shared<PushWait>();

        loop.post([&gvfs, pool, gvfs_alive, wait, dup_fd = std::move(dup_fd),
                   mount_point = req.mount_point, remote_path = req.remote_path,
                   part_path = req.part_path, size = req.size] mutable {
            if (!*gvfs_alive) {
                const std::scoped_lock lock{wait->mutex};
                wait->result = {.status = fs::UploadStatus::not_applicable};
                wait->finished = true;
                wait->cv.notify_all();
                return;
            }
            {
                const std::scoped_lock lock{wait->mutex};
                if (wait->cancel_requested) {
                    wait->result = {
                        .status = fs::UploadStatus::cancelled,
                        .error = {},
                        .background_cleanup = false,
                    };
                    wait->finished = true;
                    wait->cv.notify_all();
                    return;
                }
                wait->push_started = true;
            }
            const std::filesystem::path cleanup_part = part_path;
            platform::Gvfs& client = gvfs.ensure();
            platform::Gvfs::PushRequest push_req{
                .mount_point = std::move(mount_point),
                .remote_path = std::move(remote_path),
                .part_path = std::move(part_path),
                .source_fd = std::move(*dup_fd),
                .size = size,
            };
            const platform::Gvfs::PushId id = client.push(
                std::move(push_req),
                [wait](std::uint64_t current, std::uint64_t /*total*/) {
                    const std::scoped_lock lock{wait->mutex};
                    if (current > wait->latest_bytes) {
                        wait->latest_bytes = current;
                        wait->has_progress = true;
                        wait->cv.notify_all();
                    }
                },
                [wait, pool, cleanup_part](const platform::GvfsError& error,
                                           bool background_cleanup) {
                    bool orphan_succeeded = false;
                    {
                        const std::scoped_lock lock{wait->mutex};
                        if (wait->finished) {
                            return;
                        }
                        if (wait->cancel_requested && !error) {
                            // Copier already returned cancelled before cancel_push ran, and Push
                            // finished in the race window: unlink the temporary file off-loop.
                            orphan_succeeded = true;
                        }
                        if (!error) {
                            wait->result = {.status = fs::UploadStatus::done};
                        } else if (error.kind == platform::GvfsErrorKind::not_supported) {
                            wait->result = {.status = fs::UploadStatus::not_applicable};
                        } else if (error.kind == platform::GvfsErrorKind::cancelled) {
                            wait->result = {
                                .status = fs::UploadStatus::cancelled,
                                .error = {},
                                .background_cleanup = background_cleanup,
                            };
                        } else {
                            const bool may_have_created =
                                error.kind != platform::GvfsErrorKind::exists &&
                                error.kind != platform::GvfsErrorKind::auth_failed;
                            wait->result = {
                                .status = fs::UploadStatus::failed,
                                .error = error.message,
                                .background_cleanup = background_cleanup,
                                .may_have_created = may_have_created,
                            };
                        }
                        wait->finished = true;
                        wait->cv.notify_all();
                    }
                    if (orphan_succeeded && pool != nullptr &&
                        cleanup_part.filename().string().starts_with(".nordend-part-")) {
                        pool->submit(
                            core::Priority::visible,
                            [path = cleanup_part](const core::CancelToken& /*token*/) {
                                ::unlink(path.c_str());
                                return 0;
                            },
                            [](int /*unused*/) {});
                    }
                });
            if (id != 0) {
                bool cancel_now = false;
                {
                    const std::scoped_lock lock{wait->mutex};
                    wait->push_id = id;
                    cancel_now = wait->cancel_requested && !wait->finished;
                }
                if (cancel_now) {
                    client.cancel_push(id);
                }
            }
        });

        std::unique_lock lock{wait->mutex};
        for (;;) {
            if (wait->has_progress) {
                const std::uint64_t bytes = wait->latest_bytes;
                wait->has_progress = false;
                lock.unlock();
                if (progress_cb) {
                    progress_cb(bytes);
                }
                lock.lock();
            }
            if (wait->finished) {
                return wait->result;
            }
            if (token.cancelled()) {
                const bool started = wait->push_started;
                const platform::Gvfs::PushId id = wait->push_id;
                wait->cancel_requested = true;
                lock.unlock();
                if (started) {
                    loop.post([&gvfs, gvfs_alive, wait, id] {
                        if (!*gvfs_alive) {
                            return;
                        }
                        platform::Gvfs::PushId target = id;
                        if (target == 0) {
                            const std::scoped_lock lk{wait->mutex};
                            target = wait->push_id;
                        }
                        if (target != 0 && gvfs.client() != nullptr) {
                            gvfs.client()->cancel_push(target);
                        }
                    });
                }
                return {
                    .status = fs::UploadStatus::cancelled,
                    .error = {},
                    .background_cleanup = started,
                };
            }
            wait->cv.wait_for(lock, std::chrono::milliseconds{100});
        }
    };
}

}  // namespace

views::NetworkShares make_network_shares(platform::LazyGvfs& gvfs, core::WorkerPool* pool,
                                         platform::ShareSession* session) {
    gvfs.set_cleanup_hooks(make_cleanup_runner(pool), {});
    return {
        .mount = [&gvfs, session](
                     std::string_view uri, const views::NetworkShares::MountCallbacks& callbacks,
                     views::NetworkShares::Mounted done) -> views::NetworkShares::MountId {
            platform::Gvfs::MountCallbacks gvfs_cb;
            gvfs_cb.on_password = [cb = callbacks.on_password](
                                      const platform::GvfsPasswordPrompt& prompt,
                                      platform::Gvfs::AnswerPassword answer) {
                if (!cb) {
                    answer({.aborted = true});
                    return;
                }
                views::NetworkAuthCard::PasswordRequest req{
                    .message = prompt.message,
                    .username = prompt.default_user,
                    .domain = prompt.default_domain,
                    .need_username = platform::has_flag(prompt.flags,
                                                        platform::GvfsPasswordFlags::need_username),
                    .need_domain =
                        platform::has_flag(prompt.flags, platform::GvfsPasswordFlags::need_domain),
                    .need_password = platform::has_flag(prompt.flags,
                                                        platform::GvfsPasswordFlags::need_password),
                    .allow_guest = platform::has_flag(
                        prompt.flags, platform::GvfsPasswordFlags::anonymous_supported),
                    .allow_remember = platform::has_flag(
                        prompt.flags, platform::GvfsPasswordFlags::saving_supported),
                };
                cb(req, [answer = std::move(answer)](
                            const views::NetworkAuthCard::PasswordReply& reply, bool aborted) {
                    if (aborted) {
                        return answer({.aborted = true});
                    }
                    core::Secret secret;
                    if (!reply.password.empty()) {
                        secret.append(reply.password);
                    }
                    return answer({
                        .aborted = false,
                        .anonymous = reply.anonymous,
                        .username = reply.username,
                        .domain = reply.domain,
                        .password = reply.password.empty() ? nullptr : &secret,
                        .password_save =
                            reply.save == views::NetworkAuthCard::PasswordSave::permanently
                                ? platform::GvfsPasswordSave::permanently
                                : platform::GvfsPasswordSave::never,
                    });
                });
            };
            gvfs_cb.on_question = [cb = callbacks.on_question](
                                      const platform::GvfsQuestionPrompt& prompt,
                                      platform::Gvfs::AnswerChoice answer) {
                if (!cb) {
                    answer({.aborted = true});
                    return;
                }
                cb({.message = prompt.message, .choices = prompt.choices},
                   [answer = std::move(answer)](std::size_t choice, bool aborted) {
                       if (aborted) {
                           return answer({.aborted = true});
                       }
                       return answer(
                           {.aborted = false, .choice = static_cast<std::uint32_t>(choice)});
                   });
            };
            return gvfs.mount(
                uri, std::move(gvfs_cb),
                [session, done = std::move(done)](const platform::GvfsMountResult& res,
                                                  const platform::GvfsError& err) {
                    if (!err && res.created && session != nullptr) {
                        session->record_mount(res.mount);
                    }
                    done(res.folder, map_gvfs_error(err));
                });
        },
        .cancel_mount = [&gvfs](views::NetworkShares::MountId id) { gvfs.cancel_mount(id); },
        .unmount =
            [&gvfs, session](const std::string& dbus_id, const std::string& obj_path,
                             views::NetworkShares::Done done) {
                gvfs.unmount(dbus_id, obj_path,
                             [session, dbus_id, obj_path,
                              done = std::move(done)](const platform::GvfsError& err) {
                                 if (!err && session != nullptr) {
                                     session->forget_mount(dbus_id, obj_path);
                                 }
                                 done(map_gvfs_error(err));
                             });
            },
        .refresh = {},
        .mounted_shares =
            [&gvfs] {
                std::vector<views::NetworkShares::MountedShare> out;
                if (const platform::Gvfs* const client = gvfs.client(); client != nullptr) {
                    for (const platform::GvfsMount& m : client->mounts()) {
                        if (!m.fuse_mountpoint.empty()) {
                            const std::string_view type = m.spec.type();
                            out.push_back({.mount_point = m.fuse_mountpoint,
                                           .label = m.display_name,
                                           .is_device = type == "mtp" || type == "gphoto2"});
                        }
                    }
                }
                return out;
            },
        .upload = make_uploader(gvfs, pool),
        .pending_cleanups = [&gvfs] { return gvfs.pending_cleanups(); },
        .abandon_cleanups =
            [&gvfs, session] {
                if (session != nullptr) {
                    for (const auto& [dbus_id, obj_path] : gvfs.pending_push_mounts()) {
                        session->keep_mount(dbus_id, obj_path);
                    }
                }
                gvfs.abandon_cleanups();
            },
        .set_cleanups_changed =
            [&gvfs, pool](std::function<void()> changed) {
                gvfs.set_cleanup_hooks(make_cleanup_runner(pool), std::move(changed));
            },
        .keep_paths =
            [session](std::span<const std::filesystem::path> paths) {
                if (session != nullptr) {
                    session->keep_for_paths(paths);
                }
            },
    };
}

}  // namespace nordend::app
