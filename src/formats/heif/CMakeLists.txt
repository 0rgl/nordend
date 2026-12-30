# The HEIF family: HEIC and AVIF photos, read with libheif. Linked into nordend-heif (and tests and
# fuzzers), never into Nordend or nordend-preview.
add_library(nordend_formats_heif src/heif.cpp)
add_library(nordend::formats::heif ALIAS nordend_formats_heif)
target_include_directories(nordend_formats_heif
    PUBLIC include
    PRIVATE ${PROJECT_SOURCE_DIR}/src/formats/image/src)
target_link_libraries(nordend_formats_heif
    PUBLIC nordend::picture
    PRIVATE nordend::formats::image PkgConfig::HEIF nordend::warnings)
