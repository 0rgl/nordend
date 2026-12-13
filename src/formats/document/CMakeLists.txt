# The document family (0.16.5): CSV/TSV tables, RTF, ODF (ODT/ODS/ODP), OOXML (DOCX/XLSX/PPTX)
# and EPUB, read through the descriptor they were opened as. Linked into the isolated helper
# (nordend-preview), tests and fuzzers, never into Nordend.
add_library(nordend_formats_document
    src/csv.cpp
    src/document.cpp
    src/output.cpp
    src/pdf.cpp
    src/rtf.cpp
    src/xml.cpp
    src/zip_doc.cpp)
add_library(nordend::formats::document ALIAS nordend_formats_document)
target_include_directories(nordend_formats_document PUBLIC include PRIVATE src)
target_link_libraries(nordend_formats_document
    PUBLIC nordend::text
    PRIVATE nordend::formats::archive nordend::archive PkgConfig::ZLIB nordend::warnings)
target_include_directories(nordend_formats_document PRIVATE ${PROJECT_SOURCE_DIR}/src/core/include)
