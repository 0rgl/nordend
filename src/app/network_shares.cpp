#include "network_shares.hpp"

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>

#include "nordend/core/secret.hpp"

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

}  // namespace

views::NetworkShares make_network_shares(platform::LazyGvfs& gvfs) {
    return {
        .mount = [&gvfs](std::string_view uri,
                         const views::NetworkShares::MountCallbacks& callbacks,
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
            return gvfs.mount(uri, std::move(gvfs_cb),
                              [done = std::move(done)](const platform::GvfsMountResult& res,
                                                       const platform::GvfsError& err) {
                                  done(res.folder, map_gvfs_error(err));
                              });
        },
        .cancel_mount = [&gvfs](views::NetworkShares::MountId id) { gvfs.cancel_mount(id); },
        .unmount =
            [&gvfs](const std::string& dbus_id, const std::string& obj_path,
                    views::NetworkShares::Done done) {
                gvfs.unmount(dbus_id, obj_path,
                             [done = std::move(done)](const platform::GvfsError& err) {
                                 done(map_gvfs_error(err));
                             });
            },
    };
}

}  // namespace nordend::app
