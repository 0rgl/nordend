#pragma once

#include <functional>

#include "nordend/platform/dbus/connection.hpp"

namespace nordend::platform::dbus {

// Drives `connection` synchronously with poll() until `done()` returns true, `deadline` elapses,
// or the connection is lost. Returns true if `done()` became true.
//
// Only for startup and one-shot CLI calls (portal startup, bus_name_owner); never call from an
// event loop.
[[nodiscard]] bool run_until(Connection& connection, const std::function<bool()>& done,
                             Connection::TimePoint deadline);

}  // namespace nordend::platform::dbus
