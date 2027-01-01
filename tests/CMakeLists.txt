add_executable(nordend-tests
    main.cpp
    about_test.cpp
    actions_test.cpp
    app_icon_test.cpp
    application_test.cpp
    archive_folder_test.cpp
    compress_test.cpp
    extract_test.cpp
    archive_test.cpp
    batch_rename_test.cpp
    breadcrumb_test.cpp
    checksum_test.cpp
    clipboard_test.cpp
    column_view_test.cpp
    command_palette_test.cpp
    config_test.cpp
    content_map_test.cpp
    desktop_palette_test.cpp
    context_menu_test.cpp
    dbus_clients_test.cpp
    dbus_export_test.cpp
    dbus_message_test.cpp
    dbus_transport_test.cpp
    details_view_test.cpp
    devices_test.cpp
    luks_test.cpp
    engines_test.cpp
    drag_drop_test.cpp
    directory_model_test.cpp
    directory_test.cpp
    disk_usage_test.cpp
    dng_test.cpp
    document_test.cpp
    event_loop_test.cpp
    file_watcher_test.cpp
    folder_view_test.cpp
    folder_tree_test.cpp
    gl_robustness_test.cpp
    gtk_colors_test.cpp
    gvfs_test.cpp
    header_test.cpp
    i18n_test.cpp
    keyboard_layout_test.cpp
    format_test.cpp
    icon_test.cpp
    helpers_test.cpp
    icc_test.cpp
    sandbox_test.cpp
    tiff_test.cpp
    image_test.cpp
    layered_test.cpp
    links_test.cpp
    long_operations_test.cpp
    layout_cache_test.cpp
    load_test.cpp
    markdown_test.cpp
    memory_test.cpp
    spawn_test.cpp
    mime_test.cpp
    navigation_test.cpp
    network_auth_card_test.cpp
    network_places_test.cpp
    operations_panel_test.cpp
    palette_test.cpp
    paste_test.cpp
    path_entry_test.cpp
    pdf_test.cpp
    pick_test.cpp
    places_test.cpp
    pointer_shapes_test.cpp
    probe_lanes_test.cpp
    tabs_test.cpp
    text_test.cpp
    text_selection_test.cpp
    platform_test.cpp
    portal_service_test.cpp
    portal_config_test.cpp
    preview_test.cpp
    quick_look_test.cpp
    quit_confirm_test.cpp
    rename_probe.cpp
    rename_test.cpp
    rename_panel_test.cpp
    renderer_runs_test.cpp
    replaced_test.cpp
    save_test.cpp
    scroll_bar_test.cpp
    search_folder_test.cpp
    settings_panel_test.cpp
    scroller_test.cpp
    shortcuts_test.cpp
    sidebar_menu_test.cpp
    scale_test.cpp
    scripts_test.cpp
    sort_test.cpp
    split_view_test.cpp
    syntax_test.cpp
    syntax_colors_test.cpp
    state_test.cpp
    thumbs_test.cpp
    thumbnails_test.cpp
    tools_test.cpp
    title_bar_test.cpp
    window_frame_test.cpp
    erase_test.cpp
    erase_view_test.cpp
    cut_listing_test.cpp
    delete_on_share_test.cpp
    measure_test.cpp
    file_manager_test.cpp
    permissions_test.cpp
    phone_read_only_test.cpp
    phones_test.cpp
    program_test.cpp
    file_finder_test.cpp
    transfer_test.cpp
    trash_test.cpp
    trash_view_test.cpp
    type_ahead_test.cpp
    undo_test.cpp
    utf8_test.cpp
    worker_pool_test.cpp
    xcursor_test.cpp)
target_link_libraries(nordend-tests PRIVATE nordend::core nordend::theme nordend::fs nordend::views nordend::picture nordend::formats nordend::formats::image nordend::formats::text nordend::formats::archive nordend::formats::document nordend::archive nordend::text nordend::thumbs nordend::preview nordend::engines nordend::isolate nordend::platform nordend::platform::dbus nordend::portal nordend_cli nordend_network_shares doctest::doctest nordend::warnings)
# Match nordend's 8 MiB thread stack on musl for deep-tree tests.
target_link_options(nordend-tests PRIVATE -Wl,-z,stack-size=8388608)

# The helper protocol's private header, for its tests; the image family's private readers (TIFF,
# DNG, lossless JPEG), the document XML parser, MarkdownView, GlyphAtlas, and platform's
# ReconnectBackoff, for theirs.
target_include_directories(nordend-tests PRIVATE ${PROJECT_SOURCE_DIR}/src/isolate/src
                                                 ${PROJECT_SOURCE_DIR}/src/formats/image/src
                                                 ${PROJECT_SOURCE_DIR}/src/formats/document/src
                                                 ${PROJECT_SOURCE_DIR}/src/platform/src
                                                 ${PROJECT_SOURCE_DIR}/src/ui/src
                                                 ${PROJECT_SOURCE_DIR}/src/views/src)
# The archive tests deflate their own zips with zlib.
target_link_libraries(nordend-tests PRIVATE PkgConfig::ZLIB)

# LibRaw, when installed, as the reference for the DNG reader's values (tests only: never linked
# into Nordend or its helper).
pkg_check_modules(LIBRAW QUIET IMPORTED_TARGET libraw_r)
if(LIBRAW_FOUND)
    target_sources(nordend-tests PRIVATE dng_libraw_test.cpp)
    target_link_libraries(nordend-tests PRIVATE PkgConfig::LIBRAW)
endif()

# exiv2, when installed, as the reference for the metadata readers that replace it (ROADMAP 2e;
# tests only: never linked into Nordend or its helper).
pkg_check_modules(EXIV2_REFERENCE QUIET IMPORTED_TARGET exiv2)
if(EXIV2_REFERENCE_FOUND)
    target_sources(nordend-tests PRIVATE exiv2_reference.cpp exiv2_reference_test.cpp)
    target_link_libraries(nordend-tests PRIVATE PkgConfig::EXIV2_REFERENCE)
    # Nordend's reader against exiv2's, timed (tools, not tests).
    add_executable(nordend-bench-previews bench_previews.cpp exiv2_reference.cpp)
    target_include_directories(nordend-bench-previews PRIVATE ${PROJECT_SOURCE_DIR}/src/formats/image/src)
    target_link_libraries(nordend-bench-previews
        PRIVATE nordend::formats::image PkgConfig::EXIV2_REFERENCE nordend::warnings)
endif()

# The optional engine for HEIC and AVIF, when libheif is there to build it.
if(HEIF_FOUND)
    target_sources(nordend-tests PRIVATE heif_test.cpp)
    target_link_libraries(nordend-tests PRIVATE nordend::formats::heif PkgConfig::HEIF)
    target_compile_definitions(nordend-tests PRIVATE NORDEND_HEIF_HELPER="$<TARGET_FILE:nordend-heif>")
    add_dependencies(nordend-tests nordend-heif)
endif()

# A preview helper that misbehaves on purpose (crash, hang, nonsense), and the real one, for
# tests/helpers_test.cpp.
add_executable(nordend-fake-preview fake_preview_helper.cpp
                                    ${PROJECT_SOURCE_DIR}/src/isolate/src/protocol.cpp)
target_include_directories(nordend-fake-preview PRIVATE ${PROJECT_SOURCE_DIR}/src/isolate/src)
target_link_libraries(nordend-fake-preview PRIVATE nordend::picture nordend::text nordend::archive nordend::warnings)

# The sandbox probe: the preview helper's cage, then one forbidden (or allowed) thing.
add_executable(nordend-sandbox-probe sandbox_probe.cpp
                                     ${PROJECT_SOURCE_DIR}/src/isolate/src/sandbox.cpp)
target_include_directories(nordend-sandbox-probe PRIVATE ${PROJECT_SOURCE_DIR}/src/isolate/src)
target_link_libraries(nordend-sandbox-probe PRIVATE nordend::warnings)
add_dependencies(nordend-tests nordend nordend-preview nordend-fake-preview nordend-sandbox-probe
                 nordend-snapshot nordend-decode)
# i18n_test's catalog, compiled without --check: one of its translations is broken on purpose.
# Without msgfmt (NORDEND_TRANSLATIONS=OFF on a system without gettext) its test skips.
find_program(NORDEND_MSGFMT msgfmt)
set(NORDEND_TEST_LOCALE "${CMAKE_CURRENT_BINARY_DIR}/locale")
if(NORDEND_MSGFMT)
    add_custom_command(OUTPUT "${NORDEND_TEST_LOCALE}/xx/LC_MESSAGES/nordend.mo"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${NORDEND_TEST_LOCALE}/xx/LC_MESSAGES"
        COMMAND "${NORDEND_MSGFMT}" -o "${NORDEND_TEST_LOCALE}/xx/LC_MESSAGES/nordend.mo"
                "${CMAKE_CURRENT_SOURCE_DIR}/data/i18n/xx.po"
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/data/i18n/xx.po" VERBATIM)
    add_custom_target(nordend-test-catalog
        DEPENDS "${NORDEND_TEST_LOCALE}/xx/LC_MESSAGES/nordend.mo")
    add_dependencies(nordend-tests nordend-test-catalog)
else()
    message(STATUS "msgfmt not found: the translation catalog test is skipped")
endif()
# The MIME database the tests read: shared-mime-info as pkg-config finds it at build time, not
# whatever $XDG_DATA_DIRS says when they run (NixOS keeps it outside /usr/share, Flatpak adds
# its own). tests/main.cpp points $XDG_DATA_DIRS at it.
pkg_get_variable(NORDEND_MIME_PREFIX shared-mime-info prefix)
if(NOT NORDEND_MIME_PREFIX OR NOT EXISTS "${NORDEND_MIME_PREFIX}/share/mime/globs2")
    message(FATAL_ERROR "The tests need shared-mime-info (its pkg-config file and "
                        "share/mime/globs2); install it, or configure with "
                        "-DNORDEND_BUILD_TESTS=OFF")
endif()
# The shipped example config must parse clean and match the built-in defaults.
target_compile_definitions(nordend-tests
    PRIVATE NORDEND_EXAMPLE_CONFIG="${PROJECT_SOURCE_DIR}/docs/config.example.toml"
            NORDEND_TEST_DATA="${PROJECT_SOURCE_DIR}/tests/data"
            NORDEND_APP_ICON="${PROJECT_SOURCE_DIR}/data/nordend.svg"
            NORDEND_ENGINES="${PROJECT_SOURCE_DIR}/data/engines"
            NORDEND_APP="$<TARGET_FILE:nordend>"
            NORDEND_COMPLETIONS="${PROJECT_SOURCE_DIR}/data/completions"
            NORDEND_MIME_DATA="${NORDEND_MIME_PREFIX}/share"
            NORDEND_PREVIEW_HELPER="$<TARGET_FILE:nordend-preview>"
            NORDEND_FAKE_HELPER="$<TARGET_FILE:nordend-fake-preview>"
            NORDEND_SANDBOX_PROBE="$<TARGET_FILE:nordend-sandbox-probe>"
            NORDEND_SNAPSHOT_TOOL="$<TARGET_FILE:nordend-snapshot>"
            NORDEND_DECODE_TOOL="$<TARGET_FILE:nordend-decode>"
            NORDEND_TEST_LOCALE="${NORDEND_TEST_LOCALE}")
if(NORDEND_SANITIZER)
    target_sources(nordend-tests PRIVATE ${PROJECT_SOURCE_DIR}/src/core/src/lsan_suppressions.cpp)
endif()

add_test(NAME nordend-tests COMMAND nordend-tests)
