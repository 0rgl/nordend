---
layout: default
title: Features
description: What Nordend does, area by area.
---

# Features

Nordend covers what you expect from a desktop file manager and adds a few things for people who work with photos and code. The complete list, area by area, is in [features.md]({{ site.repo }}/blob/main/docs/features.md).

<div class="grid">
  <div class="card">
    <h3>Browsing</h3>
    <ul>
      <li>Three views of the same folder: columns, a thumbnail grid and a details table. Switching keeps your place and selection.</li>
      <li>Tabs, each with its own folder and history, restored at the next start.</li>
      <li>Split view (<kbd>F3</kbd>) with two folders side by side, in every new tab if you like.</li>
      <li>Command palette (<kbd>Ctrl</kbd>+<kbd>K</kbd>) with every command, place and tab.</li>
      <li>Fuzzy file search (<kbd>Ctrl</kbd>+<kbd>F</kbd>) that ignores case in every alphabet, with first results in milliseconds even among 270 000 files.</li>
      <li>Search results as a folder (<kbd>Ctrl</kbd>+<kbd>Enter</kbd>): sort, select, rename, copy, move or compress files found in different folders.</li>
      <li>Sidebar with places, bookmarks, disks (mount, unmount, eject, unlock LUKS) and an optional folder tree.</li>
      <li>Network shares (Samba, SFTP, FTP, WebDAV, Nextcloud) through gvfs, opened from a bookmark or by typing the address.</li>
      <li>Phones and cameras plugged in over USB, to open their files and copy them to the computer.</li>
      <li>An info pane with a preview, dates, EXIF, folder sizes and the SHA-256 of a file.</li>
      <li>A disk usage view as a treemap or a sunburst chart.</li>
    </ul>
  </div>
  <div class="card">
    <h3>Photos and previews</h3>
    <ul>
      <li>Quick Look (<kbd>Space</kbd>): photos fill the window, the arrow keys walk the folder, and the photos you saw last come back at once.</li>
      <li>Raw files from most cameras (ORF, CR2, NEF, ARW, RAF, RW2, DNG and more), read by Nordend's own code.</li>
      <li>PNG, JPEG, GIF, WebP, JPEG XL, HEIC, AVIF, TIFF and more, with thumbnails in the shared freedesktop cache. HEIC needs a decoder that some distributions package separately.</li>
      <li>Photos with an ICC profile, such as Display P3 or Adobe RGB, in their own colours.</li>
      <li>TTF and OTF fonts, shown as a sample of their letters with the name, style and version.</li>
      <li>Text and code with syntax colours, ready to select and copy.</li>
      <li>Documents: Word, Writer, Excel, Calc, PowerPoint, Impress, EPUB, RTF, CSV tables, rendered Markdown and PDF details.</li>
      <li>darktable sidecars travel with their photo through every rename, copy and move.</li>
    </ul>
  </div>
  <div class="card">
    <h3>Working with files</h3>
    <ul>
      <li>Copy and move on eight threads, about twice as fast as <code>cp</code>, with pause, resume and a queue.</li>
      <li>Clear conflict questions: replace, skip, keep both or merge folders.</li>
      <li>Names that FAT, exFAT and NTFS refuse are changed as files are copied there, and undoing a move gives the old ones back.</li>
      <li>Undo and redo (<kbd>Ctrl</kbd>+<kbd>Z</kbd>), also for replaced files, and a real freedesktop trash with restore.</li>
      <li>A notification when a long operation ends in the background. Until then the computer does not go to sleep by itself. A click on the notification opens the folder with the result.</li>
      <li>Batch renaming with find and replace, regular expressions and numbering, all shown before anything moves.</li>
      <li>Archives (zip, tar, tar.gz, .gz) open like folders, and several can be extracted at once. Extracting can never write outside the folder you chose.</li>
      <li>Your own actions in the context menu, like Thunar's custom actions.</li>
      <li>Drag and drop with other applications. Files held over a folder or a tab for a second open it.</li>
    </ul>
  </div>
  <div class="card">
    <h3>On your desktop</h3>
    <ul>
      <li>The Open and Save dialog of other applications, through the desktop portal.</li>
      <li>"Show in Folder" from browsers and other apps opens Nordend with the file selected.</li>
      <li>Default applications and "Open With", resolved the way GLib does it.</li>
      <li>Theme colours that change as soon as your theme does, and fractional scaling.</li>
      <li>A settings panel (<kbd>Ctrl</kbd>+<kbd>,</kbd>) with a search, and one short <code>config.toml</code> it never rewrites.</li>
    </ul>
  </div>
</div>

## Speed, measured

Copying on eight threads compared with other tools (lower is better):

{% include themed.html light="chart-copy-light.svg" dark="chart-copy-dark.svg" alt="Copying 10 000 small files from the disk: Nordend 1.26 s, fcp 1.09, xcp 1.63, cp 2.04. A 4.3 GB tree already in the page cache: Nordend 3.49 s, fcp 3.40, xcp 4.00, cp 6.6." %}

Finding the embedded preview of a raw photo, Nordend's own reader against exiv2 (lower is better):

{% include themed.html light="chart-raw-light.svg" dark="chart-raw-dark.svg" alt="Finding a raw photo's thumbnail, exiv2 against Nordend: OM System ORF 3.45 against 0.03 ms, Nikon NEF 2.46 against 0.14, Sony ARW 3.31 against 0.21, Fujifilm RAF 3.56 against 0.38, Panasonic RW2 2.21 against 0.04, DJI DNG 1.87 against 0.03." %}
