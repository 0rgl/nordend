# libFuzzer targets (ROADMAP 2c, 2d), built with NORDEND_FUZZ=ON (see the top CMakeLists.txt).
#   build-fuzz/tests/fuzz/nordend-fuzz-tiff CORPUS tests/data/image/tiff -max_total_time=3600
add_executable(nordend-fuzz-tiff fuzz_tiff.cpp)
target_include_directories(nordend-fuzz-tiff
    PRIVATE ${PROJECT_SOURCE_DIR}/src/formats/image/src)
target_link_libraries(nordend-fuzz-tiff PRIVATE nordend::formats::image nordend::warnings)
target_link_options(nordend-fuzz-tiff PRIVATE -fsanitize=fuzzer)

# Camera files' previews (ROADMAP 2e): seeds are the first bytes of raw files, kept locally.
add_executable(nordend-fuzz-camera fuzz_camera.cpp)
target_link_libraries(nordend-fuzz-camera PRIVATE nordend::formats::image nordend::warnings)
target_link_options(nordend-fuzz-camera PRIVATE -fsanitize=fuzzer)

add_executable(nordend-fuzz-font fuzz_font.cpp)
target_link_libraries(nordend-fuzz-font PRIVATE nordend::formats nordend::warnings)
target_link_options(nordend-fuzz-font PRIVATE -fsanitize=fuzzer)

add_executable(nordend-fuzz-picture fuzz_picture.cpp)
target_link_libraries(nordend-fuzz-picture PRIVATE nordend::formats nordend::warnings)
target_link_options(nordend-fuzz-picture PRIVATE -fsanitize=fuzzer)

# Layered .kra/.krz/.ora pictures: seeds from tests/fuzz/make_layered_seeds.py.
add_executable(nordend-fuzz-layered fuzz_layered.cpp)
target_link_libraries(nordend-fuzz-layered PRIVATE nordend::formats::image nordend::warnings)
target_link_options(nordend-fuzz-layered PRIVATE -fsanitize=fuzzer)

# HEIC and AVIF: seeds are tests/data/image/*.heic and *.avif.
if(HEIF_FOUND)
    add_executable(nordend-fuzz-heif fuzz_heif.cpp)
    target_link_libraries(nordend-fuzz-heif PRIVATE nordend::formats::heif nordend::warnings)
    target_link_options(nordend-fuzz-heif PRIVATE -fsanitize=fuzzer)
endif()

# DNG (ROADMAP 2d): seeds from tests/fuzz/make_dng_seeds.py and tests/data/image/dng.
foreach(target dng ljpeg)
    add_executable(nordend-fuzz-${target} fuzz_${target}.cpp)
    target_include_directories(nordend-fuzz-${target}
        PRIVATE ${PROJECT_SOURCE_DIR}/src/formats/image/src)
    target_link_libraries(nordend-fuzz-${target} PRIVATE nordend::formats::image nordend::warnings)
    target_link_options(nordend-fuzz-${target} PRIVATE -fsanitize=fuzzer)
endforeach()

# Text (ROADMAP 3b): seeds are a few text files in different encodings.
add_executable(nordend-fuzz-text fuzz_text.cpp)
target_link_libraries(nordend-fuzz-text PRIVATE nordend::formats::text nordend::warnings)
target_link_options(nordend-fuzz-text PRIVATE -fsanitize=fuzzer)

# Archives (0.9.0): seeds are tests/data/archive (zip, tar, tar.gz, .gz).
add_executable(nordend-fuzz-archive fuzz_archive.cpp)
target_link_libraries(nordend-fuzz-archive PRIVATE nordend::formats::archive nordend::warnings)
target_link_options(nordend-fuzz-archive PRIVATE -fsanitize=fuzzer)

# Batch renaming (#20): patterns, replacements and numbering against a folder's names.
add_executable(nordend-fuzz-rename fuzz_rename.cpp)
target_link_libraries(nordend-fuzz-rename PRIVATE nordend::fs nordend::warnings)
target_link_options(nordend-fuzz-rename PRIVATE -fsanitize=fuzzer)

# Documents (0.16.5): XML parser, CSV/TSV, RTF, ODF, OOXML and EPUB.
add_executable(nordend-fuzz-document fuzz_document.cpp)
target_include_directories(nordend-fuzz-document
    PRIVATE ${PROJECT_SOURCE_DIR}/src/formats/document/src)
target_link_libraries(nordend-fuzz-document PRIVATE nordend::formats::document nordend::warnings)
target_link_options(nordend-fuzz-document PRIVATE -fsanitize=fuzzer)

# Markdown (0.16.5): own Markdown block/inline parser and its IPC payload decoder.
add_executable(nordend-fuzz-markdown fuzz_markdown.cpp)
target_include_directories(nordend-fuzz-markdown
    PRIVATE ${PROJECT_SOURCE_DIR}/src/isolate/src)
target_link_libraries(nordend-fuzz-markdown
    PRIVATE nordend::formats::text nordend::isolate nordend::warnings)
target_link_options(nordend-fuzz-markdown PRIVATE -fsanitize=fuzzer)

# PDF metadata (0.16.5): own bounded PDF reader and its IPC payload decoder.
add_executable(nordend-fuzz-pdf fuzz_pdf.cpp)
target_include_directories(nordend-fuzz-pdf
    PRIVATE ${PROJECT_SOURCE_DIR}/src/isolate/src)
target_link_libraries(nordend-fuzz-pdf
    PRIVATE nordend::formats::document nordend::isolate nordend::warnings)
target_link_options(nordend-fuzz-pdf PRIVATE -fsanitize=fuzzer)

# D-Bus message format (0.17.0): signatures, names, header, marshalling and round-trip.
add_executable(nordend-fuzz-dbus fuzz_dbus.cpp)
target_include_directories(nordend-fuzz-dbus
    PRIVATE ${PROJECT_SOURCE_DIR}/src/platform/dbus/src)
target_link_libraries(nordend-fuzz-dbus PRIVATE nordend::platform::dbus nordend::warnings)
target_link_options(nordend-fuzz-dbus PRIVATE -fsanitize=fuzzer)

# D-Bus transport parsers (0.17.0): server addresses, SASL auth state machine, and match rules.
add_executable(nordend-fuzz-dbus-auth fuzz_dbus_auth.cpp)
target_link_libraries(nordend-fuzz-dbus-auth PRIVATE nordend::platform::dbus nordend::warnings)
target_link_options(nordend-fuzz-dbus-auth PRIVATE -fsanitize=fuzzer)

# D-Bus client parsers (0.17.0): udisks2 GetManagedObjects and portal ReadAll / SettingChanged.
add_executable(nordend-fuzz-dbus-clients fuzz_dbus_clients.cpp)
target_link_libraries(nordend-fuzz-dbus-clients
    PRIVATE nordend::platform nordend::platform::dbus nordend::warnings)
target_link_options(nordend-fuzz-dbus-clients PRIVATE -fsanitize=fuzzer)

# gvfs client parsers (0.20.0): URIs, mount lists/signals, and MountOperation prompts.
add_executable(nordend-fuzz-gvfs fuzz_gvfs.cpp)
target_link_libraries(nordend-fuzz-gvfs
    PRIVATE nordend::platform nordend::platform::dbus nordend::warnings)
target_link_options(nordend-fuzz-gvfs PRIVATE -fsanitize=fuzzer)

# D-Bus object server and portal call parsers (0.17.0): FileChooser, Request, FileManager1.
add_executable(nordend-fuzz-dbus-export fuzz_dbus_export.cpp)
target_link_libraries(nordend-fuzz-dbus-export
    PRIVATE nordend::portal nordend::platform::dbus nordend::warnings)
target_link_options(nordend-fuzz-dbus-export PRIVATE -fsanitize=fuzzer)

# UTF-8 validator (0.18.0): core::valid_utf8 against an independent reference and C.UTF-8 mbrtowc.
add_executable(nordend-fuzz-utf8 fuzz_utf8.cpp)
target_include_directories(nordend-fuzz-utf8 PRIVATE ${PROJECT_SOURCE_DIR}/src/core/include)
target_link_libraries(nordend-fuzz-utf8 PRIVATE nordend::warnings)
target_link_options(nordend-fuzz-utf8 PRIVATE -fsanitize=fuzzer)

# Settings overlay (0.18.0): parse overlay onto a base Config, serialize and re-parse.
add_executable(nordend-fuzz-settings fuzz_settings.cpp)
target_link_libraries(nordend-fuzz-settings PRIVATE nordend::core nordend::warnings)
target_link_options(nordend-fuzz-settings PRIVATE -fsanitize=fuzzer)
