# The D-Bus message format and transport (0.17.0): signatures, names, marshalling, header framing,
# addresses, SASL authentication, match rules, and the non-blocking Unix-socket Connection. No link
# dependency on nordend::core (uses only its header-only secret.hpp and utf8.hpp) or any external
# D-Bus library, so its tests and fuzzers link it alone.
add_library(nordend_platform_dbus
    src/address.cpp
    src/auth.cpp
    src/connection.cpp
    src/match.cpp
    src/message.cpp
    src/names.cpp
    src/object_server.cpp
    src/properties.cpp
    src/reader.cpp
    src/run_until.cpp
    src/signature.cpp
    src/wire.cpp
    src/writer.cpp)
add_library(nordend::platform::dbus ALIAS nordend_platform_dbus)

target_include_directories(nordend_platform_dbus
    PUBLIC include ${PROJECT_SOURCE_DIR}/src/core/include)
target_link_libraries(nordend_platform_dbus PRIVATE nordend::warnings)
