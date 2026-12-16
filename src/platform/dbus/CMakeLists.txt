# The D-Bus message format (0.17.0): signatures, names, marshalling and the header, read from and
# written to bytes. No sockets and no other library, so its tests and nordend-fuzz-dbus link it
# alone.
add_library(nordend_platform_dbus
    src/message.cpp
    src/names.cpp
    src/reader.cpp
    src/signature.cpp
    src/wire.cpp
    src/writer.cpp)
add_library(nordend::platform::dbus ALIAS nordend_platform_dbus)

target_include_directories(nordend_platform_dbus PUBLIC include)
target_link_libraries(nordend_platform_dbus PRIVATE nordend::warnings)
