---
layout: default
title: Status
description: Where Nordend is now and what comes next.
---

# Status

Nordend is young software. It is built with safety in mind, but it may still have bugs, so please [report them]({{ site.repo }}/issues).

The latest release is **[{{ site.data.release.version }}]({{ site.repo }}/releases/tag/{{ site.data.release.tag }})**, from {{ site.data.release.date }}. Everything each release brought is on the [changelog]({{ '/changelog/' | relative_url }}) page.

## In progress: 0.22.0

- In large folders, the sizes and dates of the files on screen are read first.
- Font previews: a sample of a TTF or OTF font in Quick Look.

## Next

Roughly in this order:

- Grouping by type or date, more columns in the details view, and input methods in every text field.
- Less memory on integrated GPUs: Nordend lets go of thumbnails and folder listings nobody has looked at for a while.
- More previews, one family at a time: SVG, AVIF, audio tags, and more archive formats (7z, xz, zstd).
- Colour labels and star ratings, not tied to any raw editor.
- A Quick Look for photographers: 100 % zoom, EXIF, histogram and comparison.
- More languages, and plugins in Luau, each one caged.

The day-by-day notes are in the [devlog]({{ site.repo }}/blob/main/docs/devlog.md).
