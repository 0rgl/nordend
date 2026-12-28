add_subdirectory(dbus)

add_library(nordend_platform
    src/about.cpp
    src/application.cpp
    src/applications.cpp
    src/dbus_loop.cpp
    src/desktop_entry.cpp
    src/exec.cpp
    src/file_manager_config.cpp
    src/gvfs.cpp
    src/launcher.cpp
    src/notifier.cpp
    src/opener.cpp
    src/portal.cpp
    src/portal_config.cpp
    src/program.cpp
    src/program_output.cpp
    src/share_session.cpp
    src/sleep_inhibitor.cpp
    src/systemd_mounts.cpp
    src/udisks.cpp
    src/usb_devices.cpp
    src/volumes.cpp)
add_library(nordend::platform ALIAS nordend_platform)

target_include_directories(nordend_platform PUBLIC include)
target_compile_definitions(nordend_platform PRIVATE
    NORDEND_HELPERS_FROM_BIN="${NORDEND_HELPERS_FROM_BIN}")
# thumbs: file_uri(), the file:// URIs %u and %U take, escaped as GLib does.
target_link_libraries(nordend_platform
    PUBLIC nordend::core nordend::fs nordend::platform::dbus
    PRIVATE nordend::thumbs nordend::warnings)
