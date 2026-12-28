add_library(nordend_fs
    src/archive_folder.cpp
    src/batch_rename.cpp
    src/checksum.cpp
    src/compress.cpp
    src/directory.cpp
    src/directory_model.cpp
    src/directory_watcher.cpp
    src/disk_usage.cpp
    src/erase.cpp
    src/extract.cpp
    src/file_filter.cpp
    src/measure.cpp
    src/icon.cpp
    src/links.cpp
    src/mime.cpp
    src/operations.cpp
    src/origin.cpp
    src/parallel_walk.cpp
    src/permissions.cpp
    src/places.cpp
    src/probe_lanes.cpp
    src/replaced.cpp
    src/scripts.cpp
    src/search.cpp
    src/sort.cpp
    src/storage_kind.cpp
    src/transfer.cpp
    src/transfer_queue.cpp
    src/trash.cpp
    src/undo_batch.cpp
    src/walk.cpp)
add_library(nordend::fs ALIAS nordend_fs)

target_include_directories(nordend_fs PUBLIC include)
target_link_libraries(nordend_fs
    PUBLIC nordend::core nordend::archive
    PRIVATE nordend_wuffs PkgConfig::PCRE2 PkgConfig::ZLIB nordend::warnings)
