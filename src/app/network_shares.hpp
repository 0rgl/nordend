#pragma once

#include "nordend/core/worker_pool.hpp"
#include "nordend/platform/gvfs.hpp"
#include "nordend/views/browser.hpp"

namespace nordend::app {

// The browser's network shares, connected through gvfs, which must outlive them.
// When pool is non-null, cancelled or timed-out WebDAV uploads are unlinked off the loop thread.
[[nodiscard]] views::NetworkShares make_network_shares(platform::LazyGvfs& gvfs,
                                                       core::WorkerPool* pool = nullptr);

}  // namespace nordend::app
