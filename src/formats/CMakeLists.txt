# The families of files Nordend reads (ROADMAP 2), one module each, and the registry that asks
# them in order. Linked into the isolated helper (nordend-preview), never into Nordend.
add_subdirectory(image)     # photos and images
add_subdirectory(text)      # text files (3b)
add_subdirectory(archive)   # zip, tar, gzip (0.9.0)
add_subdirectory(document)  # CSV/TSV, RTF, ODF, OOXML, EPUB (0.16.5)
if(HEIF_FOUND)
    add_subdirectory(heif)  # HEIC and AVIF, linked into nordend-heif only
endif()

add_library(nordend_formats src/registry.cpp src/font.cpp)
add_library(nordend::formats ALIAS nordend_formats)
target_include_directories(nordend_formats PUBLIC include PRIVATE ${PROJECT_SOURCE_DIR}/src/core/include)
target_link_libraries(nordend_formats
    PUBLIC nordend::picture
    PRIVATE PkgConfig::FREETYPE nordend::formats::image nordend::warnings)
