---
layout: default
title: Status
description: Where Nordend is now and what comes next.
---

# Status

Nordend is young software. It is built with safety in mind, but it may still have bugs, so please [report them]({{ site.repo }}/issues).

The latest release is **[{{ site.data.release.version }}]({{ site.repo }}/releases/tag/{{ site.data.release.tag }})**, from {{ site.data.release.date }}. Everything each release brought is on the [changelog]({{ '/changelog/' | relative_url }}) page.

## In progress: 0.17.0

- Copying onto rclone mounts without overwriting a file or uploading anything twice. (Done.)
- Nordend's own D-Bus client in place of sdbus-c++. It removes a dependency, and the code that reads messages from the bus is fuzzed.
- An option to bring the open window to the front instead of opening a new one.
- Network mounts from systemd handled like those from `/etc/fstab`, so a dead share cannot hang Nordend.

## Next

Roughly in this order:

- Network shares in the sidebar: Samba, SFTP, FTP and WebDAV.
- Search results shown as a normal folder view, to sort, select, rename and move them.
- More previews, one family at a time: SVG, AVIF, fonts, audio tags, and more archive formats (7z, xz, zstd).
- Colour labels and star ratings, not tied to any raw editor.
- A Quick Look for photographers: 100 % zoom, EXIF, histogram and comparison.
- More languages, and plugins in Luau, each one caged.

The day-by-day notes are in the [devlog]({{ site.repo }}/blob/main/docs/devlog.md).
