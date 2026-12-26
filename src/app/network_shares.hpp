#pragma once

#include "nordend/platform/gvfs.hpp"
#include "nordend/views/browser.hpp"

namespace nordend::app {

// The browser's network shares, connected through gvfs, which must outlive them.
[[nodiscard]] views::NetworkShares make_network_shares(platform::LazyGvfs& gvfs);

}  // namespace nordend::app
