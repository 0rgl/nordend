cmake_minimum_required(VERSION 3.20)
project(nordend VERSION 0.22.2 LANGUAGES C CXX)

# ---------------------------------------------------------------------------
# Global settings
# ---------------------------------------------------------------------------
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# ---------------------------------------------------------------------------
# Warning flags — applied to our code only, never to system libraries.
# ---------------------------------------------------------------------------
add_library(nordend_warnings INTERFACE)
add_library(nordend::warnings ALIAS nordend_warnings)
# NORDEND_WERROR=OFF for package builds: a newer compiler's new warning must not break them.
option(NORDEND_WERROR "Turn warnings into errors" ON)
target_compile_options(nordend_warnings INTERFACE
    -Wall -Wextra -Wpedantic $<$<BOOL:${NORDEND_WERROR}>:-Werror>
    -Wshadow -Wnon-virtual-dtor -Wold-style-cast -Woverloaded-virtual
    -Wconversion -Wsign-conversion -Wdouble-promotion
    -Wnull-dereference -Wformat=2 -Wimplicit-fallthrough)

# ---------------------------------------------------------------------------
# Sanitizers for Debug builds in their own directory, e.g.
#   cmake -B build-asan -G Ninja -DCMAKE_BUILD_TYPE=Debug -DNORDEND_SANITIZER=address,undefined
# ---------------------------------------------------------------------------
set(NORDEND_SANITIZER "" CACHE STRING "Sanitizers to enable (e.g. address,undefined or thread)")
if(NORDEND_SANITIZER)
    target_compile_options(nordend_warnings INTERFACE
        -fsanitize=${NORDEND_SANITIZER} -fno-omit-frame-pointer)
    target_link_options(nordend_warnings INTERFACE -fsanitize=${NORDEND_SANITIZER})
endif()

# Fuzzing (ROADMAP 2c), development only, clang only, in its own directory:
#   CC=clang CXX=clang++ cmake -B build-fuzz -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
#       -DNORDEND_FUZZ=ON -DNORDEND_WERROR=OFF -DNORDEND_BUILD_TESTS=OFF
# Our code is instrumented for libFuzzer, AddressSanitizer and UBSan; tests/fuzz holds the targets.
option(NORDEND_FUZZ "Build the libFuzzer targets in tests/fuzz (clang only)" OFF)
if(NORDEND_FUZZ)
    if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
        message(FATAL_ERROR "NORDEND_FUZZ needs clang (CC=clang CXX=clang++)")
    endif()
    target_compile_options(nordend_warnings INTERFACE
        -fsanitize=fuzzer-no-link,address,undefined -fno-omit-frame-pointer)
    target_link_options(nordend_warnings INTERFACE -fsanitize=address,undefined)
endif()

# ---------------------------------------------------------------------------
# Hardening, for every target (wuffs too): the same on every system, not only where a distro's
# package build adds it. Measured free on 2026-11-12 (docs/benchmarks.md, "Hardening").
# ---------------------------------------------------------------------------
option(NORDEND_HARDENING "Build with the compiler's and linker's hardening flags" ON)
if(NORDEND_HARDENING)
    include(CheckCXXCompilerFlag)
    include(CheckPIESupported)
    check_pie_supported()
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)
    # _GLIBCXX_ASSERTIONS: the standard library checks indexes (vector, array, span, string) and
    # aborts on a bad one, instead of reading past the end. Hot loops check once a row instead
    # (dng/develop.cpp).
    add_compile_options(-fstack-protector-strong -fstack-clash-protection -D_GLIBCXX_ASSERTIONS)
    # Control-flow protection (CET) exists on x86 only.
    check_cxx_compiler_flag(-fcf-protection NORDEND_HAS_CF_PROTECTION)
    if(NORDEND_HAS_CF_PROTECTION)
        add_compile_options(-fcf-protection)
    endif()
    # Checked string and memory calls. Optimised builds only (glibc warns without optimisation,
    # an error under NORDEND_WERROR), and not with sanitizers (they replace the same calls).
    # -U first: a distro's package build may pass its own level already.
    if(NOT NORDEND_SANITIZER AND NOT NORDEND_FUZZ)
        add_compile_options("$<$<NOT:$<CONFIG:Debug>>:-U_FORTIFY_SOURCE;-D_FORTIFY_SOURCE=3>")
    endif()
    # Full RELRO: relocations resolved at start, then read-only.
    add_link_options(-Wl,-z,relro -Wl,-z,now)
endif()

# Only the shared libraries a program calls are loaded with it: CMake passes a static library's
# dependencies on to every program linked with it (nordend_fs's libpcre2-8 to nordend-portal).
add_link_options(-Wl,--as-needed)

option(NORDEND_CLANG_TIDY "Run clang-tidy while building the nordend targets" OFF)
if(NORDEND_CLANG_TIDY)
    find_program(NORDEND_CLANG_TIDY_EXE NAMES clang-tidy REQUIRED)
    set(CMAKE_CXX_CLANG_TIDY "${NORDEND_CLANG_TIDY_EXE}")
endif()

# ---------------------------------------------------------------------------
# System dependencies (pkg-config). Found here so a missing -devel package
# fails at configure time; targets link them as the code starts using them.
# wayland-scanner and wayland-protocols are looked up by src/ui.
# ---------------------------------------------------------------------------
find_package(PkgConfig REQUIRED)
pkg_check_modules(WAYLAND REQUIRED IMPORTED_TARGET wayland-client wayland-egl wayland-cursor)
pkg_check_modules(EGL REQUIRED IMPORTED_TARGET egl)
pkg_check_modules(GLESV2 REQUIRED IMPORTED_TARGET glesv2)
pkg_check_modules(XKBCOMMON REQUIRED IMPORTED_TARGET xkbcommon)
pkg_check_modules(HARFBUZZ REQUIRED IMPORTED_TARGET harfbuzz)
pkg_check_modules(FREETYPE REQUIRED IMPORTED_TARGET freetype2)
pkg_check_modules(FONTCONFIG REQUIRED IMPORTED_TARGET fontconfig)
pkg_check_modules(TOMLPLUSPLUS REQUIRED IMPORTED_TARGET tomlplusplus)
pkg_check_modules(WEBP REQUIRED IMPORTED_TARGET libwebp libwebpdemux)
pkg_check_modules(JXL REQUIRED IMPORTED_TARGET libjxl)
pkg_check_modules(PCRE2 REQUIRED IMPORTED_TARGET libpcre2-8)
pkg_check_modules(ZLIB REQUIRED IMPORTED_TARGET zlib)
# Optional: the engine for HEIC and AVIF (nordend-heif), built when it is there. 1.21 is the first
# that lets a program choose the decoders' threads.
pkg_check_modules(HEIF IMPORTED_TARGET libheif>=1.21)
pkg_check_modules(TURBOJPEG IMPORTED_TARGET libturbojpeg)  # optional for now: the benchmark
# gettext: in glibc itself, a library of its own (libintl) with musl.
find_package(Intl REQUIRED)

# The helpers (nordend-preview, nordend-portal) go to <libexecdir>/nordend: libexec unless a
# package asks for another (Arch: -DCMAKE_INSTALL_LIBEXECDIR=lib). The programs find each other
# through these paths, relative to their own.
include(GNUInstallDirs)
set(NORDEND_HELPER_DIR "${CMAKE_INSTALL_LIBEXECDIR}/nordend")
file(RELATIVE_PATH NORDEND_HELPERS_FROM_BIN "${CMAKE_INSTALL_PREFIX}/bin"
     "${CMAKE_INSTALL_FULL_LIBEXECDIR}/nordend")
file(RELATIVE_PATH NORDEND_BIN_FROM_HELPERS "${CMAKE_INSTALL_FULL_LIBEXECDIR}/nordend"
     "${CMAKE_INSTALL_PREFIX}/bin")
# Translations (po/): <localedir>/<language>/LC_MESSAGES/nordend.mo, found from bin like the helpers.
file(RELATIVE_PATH NORDEND_LOCALE_FROM_BIN "${CMAKE_INSTALL_PREFIX}/bin"
     "${CMAKE_INSTALL_FULL_LOCALEDIR}")

# ---------------------------------------------------------------------------
# Modules
# ---------------------------------------------------------------------------
add_subdirectory(src/core)      # logging, event loop, worker pool, config
add_subdirectory(src/ui)        # Wayland connection, windows, rendering
add_subdirectory(src/theme)     # Noctalia palette, hot reload
add_subdirectory(src/fs)        # directory loading and sorting
add_subdirectory(src/engines)   # engines' manifests: who shows which type (3a)
add_subdirectory(src/text)      # text files: the Text type, the loader (3b)
add_subdirectory(src/archive)   # archives: their entries as plain data (0.9.0)
add_subdirectory(src/picture)   # pictures: Image, turning, scaling, the cache's PNG, the loader
add_subdirectory(src/formats)   # the families of files read in the helper (image today)
add_subdirectory(src/thumbs)    # freedesktop thumbnail cache
add_subdirectory(src/preview)   # Quick Look providers: images, text, information
add_subdirectory(src/isolate)   # preview helpers: the parsers in separate processes (2b)
add_subdirectory(src/platform)  # default applications (freedesktop), launching processes
add_subdirectory(src/portal)    # the desktop's file chooser: nordend-portal (ROADMAP 4)
add_subdirectory(src/views)     # column view and grid

# Renderer test scene (ROADMAP 1.4), shared by the app and nordend-snapshot.
add_library(nordend_test_scene STATIC src/app/test_scene.cpp)
target_include_directories(nordend_test_scene PUBLIC src/app)
target_link_libraries(nordend_test_scene PUBLIC nordend::ui nordend::theme PRIVATE nordend::warnings)

# Command-line parser, shared by the app and nordend-tests.
add_library(nordend_cli STATIC src/app/cli.cpp)
target_include_directories(nordend_cli PUBLIC src/app)
target_link_libraries(nordend_cli PUBLIC nordend::views PRIVATE nordend::warnings)

# The browser's network shares over gvfs, shared by the app and nordend-tests.
add_library(nordend_network_shares STATIC src/app/network_shares.cpp)
target_include_directories(nordend_network_shares PUBLIC src/app)
target_link_libraries(nordend_network_shares PUBLIC nordend::views nordend::platform
                      PRIVATE nordend::warnings)

# The commit Nordend is built from, for "About" (ROADMAP 7.5d): read when CMake configures, which
# it does again after every commit (it watches .git/logs/HEAD). Empty outside a git checkout.
set(NORDEND_COMMIT "")
find_package(Git QUIET)
if(GIT_FOUND AND EXISTS "${PROJECT_SOURCE_DIR}/.git")
    execute_process(COMMAND "${GIT_EXECUTABLE}" rev-parse --short=7 HEAD
                    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
                    OUTPUT_VARIABLE NORDEND_COMMIT OUTPUT_STRIP_TRAILING_WHITESPACE
                    ERROR_QUIET)
    if(EXISTS "${PROJECT_SOURCE_DIR}/.git/logs/HEAD")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
                     "${PROJECT_SOURCE_DIR}/.git/logs/HEAD")
    endif()
endif()

add_executable(nordend src/app/main.cpp)
target_compile_definitions(nordend PRIVATE NORDEND_VERSION="${PROJECT_VERSION}"
                                           NORDEND_COMMIT="${NORDEND_COMMIT}")
target_link_libraries(nordend
    PRIVATE nordend::core nordend::ui nordend::theme nordend::views nordend::platform
            nordend::isolate nordend_test_scene nordend_cli nordend_network_shares
            nordend::warnings)
# musl defaults thread stacks to 128 KiB, too small for deep folder trees; PT_GNU_STACK raises
# it to 8 MiB without affecting glibc. Helpers stay out because RLIMIT_AS counts thread stacks.
target_link_options(nordend PRIVATE -Wl,-z,stack-size=8388608)

# Development tool: offscreen render of the test scene or a folder list to a PPM file, and the
# list scrolling benchmark. Not installed.
add_executable(nordend-snapshot src/tools/snapshot.cpp)
target_link_libraries(nordend-snapshot
    PRIVATE nordend::core nordend::ui nordend::theme nordend::views nordend::platform
            nordend::isolate nordend_test_scene nordend::warnings)

# Development tool: directory loading benchmark (ROADMAP 3.1). Not installed.
add_executable(nordend-bench-dir src/tools/bench_dir.cpp)
target_link_libraries(nordend-bench-dir PRIVATE nordend::core nordend::fs nordend::warnings)

# Development tool: finding files benchmark (ROADMAP 8b). Not installed.
add_executable(nordend-bench-find src/tools/bench_find.cpp)
target_link_libraries(nordend-bench-find PRIVATE nordend::core nordend::fs nordend::views
                                                 nordend::warnings)

# Development tool: renaming plans benchmark (F2 on several, the batch rename card). Not installed.
add_executable(nordend-bench-rename src/tools/bench_rename.cpp)
target_link_libraries(nordend-bench-rename PRIVATE nordend::fs nordend::warnings)

# Development tool: a folder's size benchmark (the info pane). Not installed.
add_executable(nordend-bench-size src/tools/bench_size.cpp)
target_link_libraries(nordend-bench-size PRIVATE nordend::core nordend::fs nordend::warnings)

# Development tool: start-up benchmark, runs nordend and times each step of its start
# (ROADMAP 7.6). Not installed.
add_executable(nordend-bench-start src/tools/bench_start.cpp)
target_link_libraries(nordend-bench-start PRIVATE nordend::warnings)

# Development tool: MIME detection check against GLib (ROADMAP 3.2). Not installed.
add_executable(nordend-mime src/tools/mime.cpp)
target_link_libraries(nordend-mime PRIVATE nordend::core nordend::fs nordend::warnings)

# Development tool: live directory model, prints changes (ROADMAP 3.3). Not installed.
add_executable(nordend-watch src/tools/watch.cpp)
target_link_libraries(nordend-watch PRIVATE nordend::core nordend::fs nordend::warnings)

# Development tool: decodes images, prints sizes and timings (ROADMAP 5.1). Not installed.
add_executable(nordend-decode src/tools/decode.cpp)
target_link_libraries(nordend-decode PRIVATE nordend::core nordend::formats::image nordend::warnings)
target_include_directories(nordend-decode PRIVATE ${PROJECT_SOURCE_DIR}/src/formats/image/src)

# Development tool: thumbnails through the freedesktop cache (ROADMAP 5.2). Not installed.
add_executable(nordend-thumb src/tools/thumb.cpp)
target_link_libraries(nordend-thumb PRIVATE nordend::thumbs nordend::formats::image nordend::warnings)

# Development tool: which application opens a file or a type, and how (ROADMAP 6.1). Not
# installed.
add_executable(nordend-open src/tools/open.cpp)
target_link_libraries(nordend-open PRIVATE nordend::core nordend::fs nordend::platform nordend::warnings)

# Development tool: the copy and move engine from the command line, timed (ROADMAP 6.3). Not
# installed.
add_executable(nordend-transfer src/tools/transfer.cpp)
target_link_libraries(nordend-transfer
    PRIVATE nordend::core nordend::fs nordend::engines nordend::isolate nordend::warnings)

# Development tool: JPEG decoding, wuffs against TurboJPEG scaling (ROADMAP 5.2). Not installed;
# built only when libjpeg-turbo-devel is there.
if(TURBOJPEG_FOUND)
    add_executable(nordend-bench-jpeg src/tools/bench_jpeg.cpp)
    target_link_libraries(nordend-bench-jpeg
        PRIVATE nordend::formats::image PkgConfig::TURBOJPEG nordend::warnings)
endif()

# ---------------------------------------------------------------------------
# Translations: each language in po/LINGUAS checked (placeholders, plural forms) and compiled into
# the build tree's locale/, beside nordend, where init_translations() looks first; the desktop
# entry gets their Name, GenericName, Comment and Keywords. scripts/update-po refreshes po/.
# ---------------------------------------------------------------------------
option(NORDEND_TRANSLATIONS "Build and install the translations (needs gettext's msgfmt)" ON)
set(NORDEND_DESKTOP_FILE "${PROJECT_SOURCE_DIR}/data/nordend.desktop")
if(NORDEND_TRANSLATIONS)
    find_program(NORDEND_MSGFMT msgfmt REQUIRED)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${PROJECT_SOURCE_DIR}/po/LINGUAS")
    file(STRINGS "${PROJECT_SOURCE_DIR}/po/LINGUAS" lines REGEX "^[^#]")
    string(REGEX REPLACE "[ \t]+" ";" NORDEND_LANGUAGES "${lines}")
    list(REMOVE_ITEM NORDEND_LANGUAGES "")
    set(catalogs)
    foreach(language IN LISTS NORDEND_LANGUAGES)
        set(po "${PROJECT_SOURCE_DIR}/po/${language}.po")
        set(mo "${PROJECT_BINARY_DIR}/locale/${language}/LC_MESSAGES/nordend.mo")
        add_custom_command(OUTPUT "${mo}"
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${PROJECT_BINARY_DIR}/locale/${language}/LC_MESSAGES"
            COMMAND "${NORDEND_MSGFMT}" --check -o "${mo}" "${po}"
            DEPENDS "${po}" VERBATIM)
        list(APPEND catalogs "${mo}")
        install(FILES "${mo}" DESTINATION "${CMAKE_INSTALL_LOCALEDIR}/${language}/LC_MESSAGES")
    endforeach()
    set(NORDEND_DESKTOP_FILE "${PROJECT_BINARY_DIR}/nordend.desktop")
    list(TRANSFORM NORDEND_LANGUAGES PREPEND "${PROJECT_SOURCE_DIR}/po/" OUTPUT_VARIABLE po_files)
    list(TRANSFORM po_files APPEND ".po")
    add_custom_command(OUTPUT "${NORDEND_DESKTOP_FILE}"
        COMMAND "${NORDEND_MSGFMT}" --desktop --template "${PROJECT_SOURCE_DIR}/data/nordend.desktop"
                -d "${PROJECT_SOURCE_DIR}/po" -o "${NORDEND_DESKTOP_FILE}"
        DEPENDS "${PROJECT_SOURCE_DIR}/data/nordend.desktop" "${PROJECT_SOURCE_DIR}/po/LINGUAS"
                ${po_files}
        VERBATIM)
    add_custom_target(nordend-translations ALL DEPENDS ${catalogs} "${NORDEND_DESKTOP_FILE}")
    # Built with nordend, so a package that builds only the programs it installs has them too.
    add_dependencies(nordend nordend-translations)
endif()

# ---------------------------------------------------------------------------
# Tests (doctest, system package). Skipped with a notice when doctest is missing.
# ---------------------------------------------------------------------------
option(NORDEND_BUILD_TESTS "Build the unit tests" ON)
if(NORDEND_BUILD_TESTS)
    find_package(doctest CONFIG QUIET)
    if(doctest_FOUND)
        enable_testing()
        add_subdirectory(tests)
    else()
        message(STATUS "doctest not found: unit tests disabled (xbps-install doctest-devel)")
    endif()
endif()

if(NORDEND_FUZZ)
    add_subdirectory(tests/fuzz)
endif()

# Known third-party leak suppressions, compiled into every executable of a sanitizer build.
if(NORDEND_SANITIZER)
    foreach(executable nordend nordend-preview nordend-portal nordend-snapshot nordend-bench-dir nordend-mime
            nordend-watch nordend-decode nordend-thumb nordend-open nordend-transfer)
        target_sources(${executable} PRIVATE src/core/src/lsan_suppressions.cpp)
    endforeach()
    if(HEIF_FOUND)
        target_sources(nordend-heif PRIVATE src/core/src/lsan_suppressions.cpp)
    endif()
endif()

install(TARGETS nordend RUNTIME DESTINATION bin)
# The preview helper (ROADMAP 2b), found by nordend in <libexecdir>/nordend.
install(TARGETS nordend-preview RUNTIME DESTINATION "${NORDEND_HELPER_DIR}")
if(HEIF_FOUND)
    install(TARGETS nordend-heif RUNTIME DESTINATION "${NORDEND_HELPER_DIR}")
endif()
# The desktop entry (app id "nordend"): menus, and the default for folders (inode/directory).
install(FILES "${NORDEND_DESKTOP_FILE}" DESTINATION share/applications)
# Its icon, named after the app id (the desktop entry's Icon=nordend).
install(FILES data/nordend.svg DESTINATION share/icons/hicolor/scalable/apps)
# The file chooser (ROADMAP 4): the service beside the preview helper, started by the session bus for
# xdg-desktop-portal, which finds it by nordend.portal. A desktop uses it once its portals.conf
# names it: org.freedesktop.impl.portal.FileChooser=nordend.
install(TARGETS nordend-portal RUNTIME DESTINATION "${NORDEND_HELPER_DIR}")
install(FILES data/nordend.portal DESTINATION share/xdg-desktop-portal/portals)
# The bus's service file names the service by its full path: written when installing, so it
# follows `cmake --install --prefix` (and lands under DESTDIR for packages).
install(CODE "set(nordend_helper_dir \"${NORDEND_HELPER_DIR}\")")
install(CODE [[
    cmake_path(ABSOLUTE_PATH nordend_helper_dir BASE_DIRECTORY "${CMAKE_INSTALL_PREFIX}")
    set(service "org.freedesktop.impl.portal.desktop.nordend.service")
    set(target "$ENV{DESTDIR}${CMAKE_INSTALL_PREFIX}/share/dbus-1/services/${service}")
    message(STATUS "Installing: ${target}")
    file(WRITE "${target}" "[D-BUS Service]\nName=org.freedesktop.impl.portal.desktop.nordend\n"
                           "Exec=${nordend_helper_dir}/nordend-portal\n")
    # In install_manifest.txt with the other files, as file(INSTALL) would list it.
    list(APPEND CMAKE_INSTALL_MANIFEST_FILES "${target}")
]])
# nordend-setup (ROADMAP 4¼) beside nordend, for the installs it makes: off for packages, whose
# package manager updates and removes Nordend.
option(NORDEND_INSTALL_SETUP "Install the nordend-setup script beside nordend" OFF)
if(NORDEND_INSTALL_SETUP)
    install(PROGRAMS scripts/nordend-setup DESTINATION bin)
endif()
# The shell completions of nordend's own options, where bash-completion, fish and zsh look under
# the prefix. Relative paths, so they follow `cmake --install --prefix` and DESTDIR (pkg-config
# would answer /usr/share whatever the prefix).
option(NORDEND_INSTALL_COMPLETIONS "Install the bash, zsh and fish completions" ON)
if(NORDEND_INSTALL_COMPLETIONS)
    install(FILES data/completions/nordend.bash DESTINATION share/bash-completion/completions)
    install(FILES data/completions/nordend.fish DESTINATION share/fish/vendor_completions.d)
    install(FILES data/completions/_nordend DESTINATION share/zsh/site-functions)
endif()
