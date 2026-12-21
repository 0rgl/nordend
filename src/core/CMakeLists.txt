add_library(nordend_core
    src/command_line.cpp
    src/config.cpp
    src/config_keys.cpp
    src/event_loop.cpp
    src/file.cpp
    src/file_watcher.cpp
    src/i18n.cpp
    src/log.cpp
    src/memory.cpp
    src/settings_overlay.cpp
    src/spawn.cpp
    src/worker_pool.cpp)
add_library(nordend::core ALIAS nordend_core)

target_include_directories(nordend_core PUBLIC include)
target_compile_definitions(nordend_core PRIVATE
    NORDEND_LOCALE_DIR="${CMAKE_INSTALL_FULL_LOCALEDIR}"
    NORDEND_LOCALE_FROM_BIN="${NORDEND_LOCALE_FROM_BIN}")
target_link_libraries(nordend_core PRIVATE PkgConfig::TOMLPLUSPLUS Intl::Intl nordend::warnings)
