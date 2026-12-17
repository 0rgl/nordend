---
layout: default
title: Status
description: Where Nordend is now and what comes next.
---

# Status

Nordend is young software. It is built with safety in mind, but it may still have bugs, so please [report them]({{ site.repo }}/issues).

The latest release is **[{{ site.data.release.version }}]({{ site.repo }}/releases/tag/{{ site.data.release.tag }})**, from {{ site.data.release.date }}. Everything each release brought is on the [changelog]({{ '/changelog/' | relative_url }}) page.

## In progress: 0.18.0

- Unlocking LUKS-encrypted disks from the sidebar.
- Network shares in the sidebar: Samba, SFTP, FTP and WebDAV.
- Safer use of the GPU: every texture checked before it reaches the driver, recovery from a GPU reset where the driver allows it, and a software rendering mode for machines without a working GPU.
- Video thumbnails that other file managers have already made, read from the shared thumbnail cache.
- Set Default Application at the end of Open With.

## Next

Roughly in this order:

- Search results shown as a normal folder view, to sort, select, rename and move them.
- Grouping by type or date, more columns in the details view, and input methods in every text field.
- More previews, one family at a time: SVG, AVIF, fonts, audio tags, and more archive formats (7z, xz, zstd).
- Colour labels and star ratings, not tied to any raw editor.
- A Quick Look for photographers: 100 % zoom, EXIF, histogram and comparison.
- More languages, and plugins in Luau, each one caged.

The day-by-day notes are in the [devlog]({{ site.repo }}/blob/main/docs/devlog.md).
