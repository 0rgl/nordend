# Nordend: every feature

Everything Nordend does today, by area. Numbers are measurements from
[benchmarks.md](benchmarks.md), taken on a Ryzen 7 5700G with an RX 6650 XT; how each feature came
to be is in the [devlog](devlog.md), and what comes next is in the
README's [What's next](../README.md#whats-next).

## What it is

- A file manager written from scratch in C++23 for Wayland: its own OpenGL ES renderer for
  boxes, text, icons and images, using a robust EGL context (`LOSE_CONTEXT_ON_RESET`) when the
  driver supports it so a GPU reset rebuilds the context, shaders, glyph atlases and cached
  textures instead of leaving a broken window (closing cleanly if resets repeat within seconds).
  On machines without a working GPU or with driver trouble, `nordend --software` or `[render]
  software = true` switches drawing to Mesa's CPU renderer (`llvmpipe`).
  **No GTK, no Qt, no GLib.**
- Its own project, at home on any Wayland desktop. It follows the desktop's theme by itself (GTK
  colours, the portal, Noctalia's palette), with Tabler's line icons in its colours. Its window
  has one header of its own everywhere, as a modern file manager (`[window] title_bar` keeps the
  compositor's title bar instead).
- One window thread, a pool of workers for everything that touches the disk, and **zero CPU when
  nothing moves**: no frame is drawn unless something changed (0 ticks in 30 s, measured).
- The folder Nordend starts in is read while the window is still being made, so the first frame
  already shows files. Folders on network shares, phones and removable disks are read once the window
  is up.

## Three views of the same folder

- **Columns** (Ctrl+1), as in Finder: each folder you pick opens in the next column, and the last
  column shows the selected file. Left from the first column climbs to the parent. Columns are
  resized by dragging their edge (a double click on the edge resets it), and the row slides
  sideways by itself to keep the focused column in sight.
- **Grid** (Ctrl+2): large icons and thumbnails. Ctrl+plus, Ctrl+minus or Ctrl+wheel resize the
  cells from 48 to 512 px, and Ctrl+0 goes back to the usual size. The largest sizes fit the
  available width when the window is narrow; Ctrl+I hides the information pane for more room.
  Folder and fallback file icons stay at most 256 px, centred in the thumbnail space.
- **Details** (Ctrl+3): a table of name, size, date and type. Click a title to sort by it and
  click again to reverse; drag a column's edge to widen it. By size, folders keep their name
  order; by type, unknown types come last. The order you choose is used in the other views too.
  `[view] alternate_rows` tints every other row, live; the selected and hovered rows keep their
  own colour (off by default; by didntchooseaname, #282).
- **Zoom in the lists** too: Ctrl+plus, Ctrl+minus or Ctrl+wheel make the rows of the columns and
  the details larger or smaller (five sizes: row, icon and text grow together, the details' other
  columns with them), Ctrl+0 the usual size; the cursor's row stays where it is on screen. The
  lists share one size, the grid keeps its own. Each tab has its own zoom (a new tab starts with
  the one it comes from), remembered with the tabs.
- **Sort By** in the context menu (on a file or on empty space), in every view: name, size,
  modified or type, ascending or descending, a dot on the order in use. One order for the whole
  window: every folder in every view is sorted so, and it comes back at the next start. Names
  sort as people read them: numbers by value (`IMG_2` before `IMG_10`) and letters in the
  alphabet of your language (`LC_COLLATE`), so in Polish `Łódź` comes after `Lublin` and in
  French `Émile` sorts with the e's.
- **Tabs** (Ctrl+T): each with its own folder, view and back/forward history. The bar above the
  path shows them when there are two or more: a click shows a tab, its × or a middle click
  closes it, + opens one. Ctrl+Tab and Ctrl+Shift+Tab go round them, Alt+1…9 picks one, Ctrl+W
  closes the one shown (never the last), and Ctrl+Shift+T brings back the one closed last, where
  it was, with its view, zoom and history (the last ten; 0rgl's issue #38). When the tabs do not
  fit, the bar scrolls with the wheel or the touchpad and brings the tab shown into view; the +
  stays at the right, beside a button with the number of tabs that lists them all. A window
  opens at most 32 tabs; a saved session with more comes back whole. Each tab keeps its own zoom too. A middle click on a folder, or the context menu's Open in
  New Tab (Tabs, for several folders), opens it in a tab behind the one shown; a middle click on
  a selected folder opens every selected folder. The order, hidden files, the sidebar and the info pane
  are the window's, the same in every tab.
- **Split view** (F3): two folders side by side in the same tab, each with its own view, zoom and
  back/forward history, as in Dolphin and Thunar (disabled in `--pick`). Pressing F3 opens a second
  pane on the current folder and focuses it; pressing F3 again closes the inactive pane. Tab
  switches between panes, a click or scroll over the inactive pane activates it, dragging the
  divider resizes the split (double click resets it to 50/50) and a thin accent line marks the
  active pane. The breadcrumb, status bar, info pane (drawn once to the right of both panes when
  there is room), Quick Look, file operations, undo/redo and Ctrl+L follow the active pane; files
  drag and drop directly between panes. A button in the status bar beside the view buttons toggles
  split view (hidden in `--pick`), Ctrl+K lists Split View / Close Split View, Switch Pane,
  Swap Panes and Open Same Folder in Other Pane (the shortcuts card lists F3 and Tab), and folder
  context menus add Open in Split View / Open in Other Pane. Copy to Other Pane and Move to Other
  Pane, in the context menu and Ctrl+K, send the selection to the folder in the other pane, like a
  drop there, and the active pane stays active. They are hidden when that folder cannot take the
  files; from an archive or a phone only the copy is offered. Split tabs show `left | right` in the
  tab bar and are saved in `state.toml` and restored by Ctrl+Shift+T with both histories.
  `[view] split_view = true` (off by default) opens every new tab and window with two panes on the
  same folder, the left one active. F3 still closes a pane, and the tabs of the last session come
  back as they were left.
- **One folder, three ways of looking at it.** Switching views keeps the cursor, the selection and
  the file types already detected. The status bar has a button for each view, a split-view toggle
  and the shortcuts button, each with a hover tooltip showing its shortcut.
- **A view for each folder**, off by default, as Thunar's "Remember view settings for each
  folder" and Dolphin's "Remember display style for each folder": with `[view] per_folder =
  true`, the view (Ctrl+1, 2, 3) and the order (Sort By, a click on a title of the details)
  chosen in a folder are remembered for it and come back whenever it is opened, in any tab.
  Other folders take the view and order chosen last. Walking through the columns leaves them
  columns; a folder remembered as grid or details opens that way when a tab opens it, or when
  you go there with Ctrl+L, a place, a bookmark, Back or Forward. "Forget This Folder's View",
  in Sort By and Ctrl+K, puts a folder back to the others' views. The last 500 folders are kept
  in `state.toml`, the oldest forgotten first; zoom stays the tab's.

## Moving and selecting

- **Natural scrolling.** On a touchpad the list follows the fingers 1:1, keeps gliding when they
  lift, slows down smoothly and stops softly at the ends. A mouse wheel glides instead of jumping,
  and quick turns add up. The arrows and Page Up/Down glide; Home and End jump.
- **Scrollbars you can take:** a thin bar shows where you are in every list, in the columns'
  strip and on a text page; near it the pointer finds it from 14 px away and it widens. Drag it
  and the list follows, held where you took it; a click beside it on the track brings it there.
  A press on a bar never selects or drags a file. The bars show while you scroll, while
  the pointer is at their edge and while dragged, and fade out a second after, as GTK's overlay
  scrollbars do; opening a folder or resizing the window leaves them hidden, and the pointer
  finds a faded one where it was. `[view] scrollbar_always_visible`
  keeps them in sight.
- **Keyboard first:** arrows, Page Up/Down, Home and End; Enter, Right or Alt+Down to go in;
  Backspace, Left or Alt+Up to go back. The cursor lands on the folder you came from.
- **Type a name to go to it:** letters and digits typed in any view move the cursor to the first
  entry, in the order shown, whose name starts with them, case aside ("ras" finds
  `raspberry.jpg`, then "raz" goes on to `razor.txt`), as in Thunar and Dolphin. The text shows
  in the status bar, red when nothing matches; after a second's pause the next key starts again.
  Backspace takes a character off and Escape drops the text; Space still opens Quick Look. In
  the columns it works in the column with the cursor, and hidden files count only while shown.
- **History:** Alt+Left and Alt+Right, or the mouse's back and forward buttons, go through the
  folders opened (the last 100), each with the cursor where it was left. Opening a folder after
  going back drops the ones ahead; a folder deleted meanwhile is skipped, with a message.
- **Hidden files out of the way:** dotfiles (and a root-owned `lost+found` at a mount root) are
  hidden at start; Ctrl+H shows them (dimmed) in every view and hides them again. Hidden, they are
  never selected, so Ctrl+A and Delete touch only what you see, and the status bar says how many
  there are ("12 items, 3 hidden"). A hidden folder you open (from a bookmark, say) stays in sight
  on the way to it.
- **Selection as you expect it:** click, Ctrl+click and Shift+click; Shift+arrows for a range,
  Ctrl+arrows and Ctrl+Space to pick here and there, Ctrl+A for all, Ctrl+Shift+I for the others
  (the selection inverted, hidden files left out; 0rgl's issue #36), Escape for one again.
- **Rubber band:** a drag from empty space (below the entries, a row away from its icon and name,
  a cell away from them in the grid) draws a rectangle that selects what it touches; with Ctrl it
  adds to the selection. Let go, it leaves the cursor on the corner it ended at, nearest the
  pointer, and Shift+click goes on from the corner it started at. Past the top or bottom of the
  list it scrolls, faster the farther the pointer; in the column view it stays in its column. A
  drag from an icon or a name still moves the files, and a click anywhere on a row still selects
  it.
- **The selection follows its files:** cursor and selection are kept by name, so they stay on a
  file that another program renames or that moves in the order.
- **Every shortcut on one card:** F1 or "?" lists them all, from the same table the code runs on,
  and a test checks that the card and the behaviour agree. In a window too low for them all, the
  groups scroll under the title (wheel, touchpad, arrows, Page Up/Down, Home/End, its scrollbar).
- **Shortcuts on any keyboard layout:** with a Cyrillic, Greek or other non-Latin layout active,
  Ctrl, Alt and Super shortcuts work by the keys' place on the Latin layout of the keymap (Ctrl+С
  is Ctrl+C), as in GTK and Qt applications; letters typed without them stay the layout's own.
  Where the number row gives digits only with Shift (French, Belgian, Czech, Slovak), Ctrl+1 and
  Alt+1 work without it. Without Num Lock the keypad's arrows, Home, End, Page Up, Page Down,
  Insert and Delete work like the plain keys.

## Photos first

- **Thumbnails in a fraction of a second.** Nordend reads the previews that cameras already store
  inside their raw files instead of developing the raw. A screenful of photos is ready in
  0.15-0.4 s the first time and in 12-22 ms from the cache. One thumbnail takes 12 ms from an
  OM-1 JPEG and 36 ms from an ORF. A thumbnail that scrolls out of view stops being made, even
  mid-picture, so the ones on screen get the workers.
- **Raw files from many cameras:** OM System and Olympus ORF (including the maker-note preview),
  Canon CR2, Nikon NEF and TIFF, Sony ARW, Fujifilm RAF, Panasonic RW2 (cropped to the shot's
  aspect ratio), Samsung SRW, Epson ERF, Hasselblad 3FR and DNG (including previews stored as a
  JPEG inside a TIFF: full size in a Samsung GX20's DNG). A DNG whose previews are too small for
  where it is shown (more than 4/3 stretched: Leica M240 and M8, DJI drones, files from Adobe's
  converter) is developed by Nordend's own reader instead: lossless JPEG or uncompressed sensor
  data (8-16 bit, strips or tiles, linear raw too), black and white levels, the camera's white
  balance with highlights kept white, the file's colour matrices for the shot's light, its
  baseline exposure and tone curve (else a light curve of Nordend's), the default crop, the
  file's corrections (gain maps for vignetting and colour shading, the lens warp: a DJI drone's
  corners no longer dark; a correction Nordend does not apply keeps the preview), at half
  size or smaller, straight to the size shown; in Quick Look in about 105 ms (Canon) to 260 ms
  (M240 at 2560x1440). Each is shown upright, in the shape it
  was shot, without the black bars some cameras put on their thumbnails; a preview the camera
  stored broken is passed over for the next one. Formats with no preview Nordend can read (Sigma
  X3F, old Panasonic RAW) say so in Quick Look.
- **Images:** PNG, JPEG and GIF (wuffs), WebP (libwebp), JPEG XL (libjxl), binary PGM and PPM
  (8 and 16 bits), and **TIFF** with Nordend's own reader (BigTIFF too; uncompressed, LZW,
  Deflate, PackBits, JPEG; 1 to 16-bit and floating-point samples; grey, RGB, YCbCr, palette,
  CMYK, alpha; strips and tiles), with EXIF orientation. The format is told by the file's bytes, not its name
  (a PNG called `.jpg` still shows), and only camera files, HEIC and AVIF are searched for stored
  previews.
- **HEIC and AVIF:** read with libheif by `nordend-heif`, an engine of its own, built when libheif
  1.21 or newer is there. It works in the same cage as `nordend-preview`, on at most four photos at a
  time (or half the number of processor threads when that is less), because a 48 MP photo takes
  about 400 MB to decode. Thumbnails use the small picture stored in the file when it is large
  enough and looks like the photo. Otherwise the whole photo is decoded: a HEIC shown in Quick Look
  on up to four threads, the others on one. Files over 512 MiB are refused. HEIC
  needs libheif's HEVC decoder, libde265 (on Fedora `libheif-freeworld` from RPM Fusion). Without it
  AVIF still works, and Quick Look says what to install. With libheif older than 1.22 (Ubuntu 26.04)
  AVIF needs libheif's aom decoder, which takes about three times the memory of dav1d. Photos are
  turned the way the file says, and the info pane shows their EXIF. HDR photos are only cut down to
  8 bits. A 200 MP photo without a stored picture large enough can take longer than the 3 s a
  preview gets, and then it has none. On Fedora, openSUSE, Debian and Ubuntu it is a package of its
  own, `nordend-heif`, which `nordend` recommends, so you can remove it.
- **Layered pictures:** for `.kra`, `.krz` and `.ora` files Nordend shows the finished PNG stored
  inside and does not read the layers. Thumbnails use the small picture in the file when it is large
  enough, Quick Look the full one. When the full one is missing, broken or larger than 128 MiB
  unpacked, the small one is shown. A file saved without either has no preview.
- **Colours:** a photo with an ICC profile, such as Display P3 from a phone or Adobe RGB from a
  camera, is shown in its own colours, converted to sRGB. This works for JPEG, PNG, WebP, JPEG XL,
  TIFF, HEIC and AVIF. Nordend's own code reads the profile in the cage, and only profiles made of
  three primaries and tone curves. Photos with other profiles (CMYK, grey, tables) and HDR photos in
  HEIC and AVIF (PQ, HLG) stay as they are, and so do files that give their colours only as `nclx`
  (AVIF) or `cICP` (PNG) numbers. The conversion runs after scaling and takes about 0.7 ms for a
  thumbnail. Thumbnails already in the cache keep their old colours until the photo changes.
- **Pictures made apart:** the code that reads photos (libwebp, libjxl, wuffs, and Nordend's own
  TIFF, DNG and camera-file readers) run in small `nordend-preview` processes (HEIC and AVIF in
  `nordend-heif`), not in Nordend: a
  file that crashes or hangs one costs only its preview ("Preview unavailable"), and Nordend
  carries on. Each one lives in a cage of Nordend's own (seccomp and landlock, no library): it
  cannot open a file, reach the network, start a program or signal another one, or make memory
  executable (issue #70), has at most 4 GiB of memory (`nordend-heif` may start threads, but only
  inside the process that reads the photo), and marks itself non-dumpable
  (`PR_SET_DUMPABLE`) so crashes skip core dumps and same-user processes cannot inspect it
  through `ptrace` or `/proc`. Before uploading pixels to OpenGL, Nordend checks dimensions and
  buffer length against `GL_MAX_TEXTURE_SIZE`, scales oversized images down on a worker thread,
  and treats rejected uploads or GPU out-of-memory as a missing preview without retrying every
  frame. Every file is read by a process of its own, forked from a helper that reads none and
  ended after its one answer: a file that takes over its reader cannot see another file or fake
  its preview. The helpers start when a picture is first needed (at most one per worker), and
  Nordend closes them after 30 s without work.
- **Engines described by manifests:** each reader program (an *engine*; `nordend-preview` is the
  base engine, for images and text) comes with a small TOML manifest in `share/nordend/engines/`
  saying which types it shows and what it gives back. Text files too are read in its cage, never
  by Nordend. Nordend reads them at start-up (about 0.05 ms) and asks them
  who shows a file; a broken manifest or a missing program is skipped with a warning, and the
  files it would show get the information card. A picture goes to the engine whose manifest lists
  its type, or to the first engine that shows pictures when none does, so another engine can add
  formats beside the base one. A manifest may also set how many of the engine's processes run at
  once (`helpers`). `nordend --about` lists the engines found.
- **Plain reasons:** a file that cannot be shown says why in one sentence, the same in Quick Look
  and everywhere else: not a kind Nordend shows, no readable preview in a raw file, too large,
  damaged, or unreadable.
- **Shared freedesktop thumbnail cache:** thumbnails go where GNOME, KDE and other apps look for
  them, byte-compatible (including `Thumb::Image::Width` and `Thumb::Image::Height`, plus
  `X-Nordend::Image::Width` and `X-Nordend::Image::Height` for raw files whose largest embedded
  preview is smaller than the sensor, and `X-Nordend::Thumb::Version` so pre-0.16.6 Nordend
  thumbnails without dimension keys are refreshed once at `large` and larger sizes while leaving
  grid (`normal`), 0.16.6 and other apps' thumbnails untouched), so they are made once for all of
  them. A smaller thumbnail is made from a larger one that is already there and up to date. Files
  that fail are remembered. For `video/*` files, Nordend also shows valid thumbnails
  that other applications already put in the shared cache, in the grid, info pane and Quick Look,
  falling back across cache sizes without ever making video thumbnails or writing failure markers.
  When a file goes to the trash, is deleted, renamed or moved, its thumbnails at its old place are
  removed from the cache, at every size and whichever app made them (KDE's too), and a folder's
  go with those of everything it held; they are made again when the file is shown.
- **Folders kept out of the cache** (`[thumbnails] skip` in `config.toml`, read live): their files
  still show thumbnails, made each time and kept in memory only, and nothing of them is written
  to the shared cache, failures included (those made before stay until their files go). Disks
  mounted under `/run/media` and `/media` (USB
  drives, SD cards, unlocked LUKS disks, VeraCrypt volumes) are kept out the same way unless
  `skip_removable = false`.
- **Quick Look** (Space): the photo fills the window, raw files included. Sharp images are sized to
  the preview area without extra mipmap memory; shrinking the window to less than half the current
  image's size reloads the shown picture cleanly at the new size once the resize settles, keeping
  the previous sharp image on screen until the replacement arrives. An ORF's sharp picture is on
  screen about 100 ms after Space (its thumbnail at once, sized to the sharp picture's final
  dimensions when known, using the largest embedded preview's size for raw files, so small images
  and small raw previews do not flash stretched; full-size thumbnails without dimension keys wait
  150 ms before appearing so small images never flash stretched even on legacy foreign caches). The
  arrows walk the folder without closing it, and the next photo is loaded once the shown one is
  ready. The last eight photos shown, up to 256 MiB, are kept until Quick Look closes, so going back
  to one decodes nothing. When photos pass quickly, only their thumbnails show, and the full photo
  is decoded 120 ms after the last key press. If the grid or
  info pane already holds its thumbnail on the GPU, Quick Look draws that texture on the very first
  frame when its display size is known (skipping a second cache read when it is already large
  enough, and skipping legacy `normal` thumbnails without dimension keys), and otherwise keeps the
  previous picture on screen for up to 150 ms until a thumbnail or sharp picture arrives, avoiding a
  blank flash between images. Text files open on a page you can scroll, in your monospace font
  (darktable sidecars included), read in UTF-8, UTF-16 (with its byte order mark) or Latin-1
  (Windows-1252, for files from old editors: "caffè 3€" shows as written), with **syntax
  colours** for C, C++, Rust, Python, JavaScript, TypeScript, Lua, Luau, shell scripts (heredocs
  included), fish, CMake, Makefiles, JSON (with JSONC's and JSON5's comments), TOML, YAML
  (block scalars, anchors and tags included) and INI files (desktop entries, systemd units,
  `.conf`, `.cfg`, `.gitconfig`, `.editorconfig`), keys set apart from their values, and `.gitignore` (and
  `.dockerignore`, `.ignore`, `.npmignore`...) and `.gitattributes`, wildcards and negations
  standing out, Markdown (highlighted, not rendered: its code blocks in their own language, a
  YAML or TOML front matter) and diffs and patches (added and removed lines, hunks, headers), the
  language found from the file's type, its name (`PKGBUILD`,
  Void's `template`, `CMakeLists.txt`, `Cargo.lock`, `.clang-format`, `.gitignore`), its extension or its `#!` line, made from your theme's colours and readable
  on its page, or your own in `[syntax]` (each colour and the page's background, read live); the
  info pane's first lines are coloured too; any other file shows what it is.
  On a text page you **select and copy**: drag (the page scrolls when you go past its top or
  bottom), double click a word, triple click a line, Shift+click to extend, Ctrl+A for the whole
  file, Ctrl+C copies the selected text. Without a text selection (and on images, archives or info
  cards), **Ctrl+C** copies the shown file and **Ctrl+O** or **Enter** opens it in its default
  application without closing Quick Look, showing a brief confirmation pill at the top (on folders
  and archives they step inside, in `--pick` they accept the shown file, and in the trash they
  explain that the file must be restored first); a click beside the page still closes Quick Look.
  While Quick Look is open, file commands (keys, context menu, command palette) act only on the
  shown file; if the cursor has moved away from it, they do nothing.
  Long lines scroll sideways
  (Shift+wheel, or the touchpad), the line numbers staying put; Home and End reach the text's top
  and bottom, Page Up and Page Down a page (the arrows still walk the folder). The caption says
  the language, the encoding, CRLF when the file has it, the lines and the size. A minified file
  (lines over 500 bytes on average) is shown plain, its caption saying so. A log (`.log`) larger
  than what is read shows its newest lines: its last 256 KiB, opened at the bottom, "last N lines"
  in the caption. **Documents and tables** also open in Quick Look and the info pane, parsed
  exclusively inside the caged `nordend-preview` helper (zero external document libraries): CSV and
  TSV files are shown as aligned monospace tables (auto-detecting `,` vs `;`, RFC 4180 quotes),
  RTF files as extracted text (with `\ansicpg` Windows-1250, Windows-1251 and Windows-1252
  codepages), ODF (`.odt`, `.ods`, `.odp`), OOXML (`.docx`, `.xlsx`, `.pptx`) and
  EPUB (`.epub`) via the caged ZIP reader and a restricted streaming XML parser (capped depth, no
  DTD/external entity expansion, zip-bomb ratio and size guards); an unnamed slide or sheet
  gets a heading ("Slide 2", "Sheet 1") worded and translated by the main process. **Markdown** (`.md`, `.markdown`,
  `.mkd`, `.mdown`) opens in Quick Look as a rendered preview by default — headings, bold and
  italic (loaded lazily by the font system), bullet, numbered, nested and task lists, blockquotes,
  syntax-highlighted fenced code blocks, inline code, horizontal rules, GFM tables, links shown as
  text without opening, and images shown as alt text only (never fetched from the network or read
  from disk) — parsed by Nordend's own linear-time parser inside `nordend-preview`, with a
  **Preview / Source** toggle pill beside the caption and `Ctrl+U` to switch to highlighted source
  at any time (the info pane keeps its lightweight highlighted first lines). **PDF files** open as
  a metadata card (pages, title, author, subject, creator, producer, creation/modification dates,
  PDF version, encryption state and size) read by Nordend's own bounded PDF reader inside the caged
  `nordend-preview` helper (zero external PDF libraries, no page rendering; encrypted files are
  flagged without attempting decryption, and damaged or non-PDF files state the reason plainly).
  **Fonts** (`.ttf`, `.otf`) open as a specimen: the alphabet, the digits and a large sample, with
  the font's name, style and version in the caption. A font without Latin letters shows its first
  glyphs. `nordend-preview` reads them with FreeType inside its cage, up to 16 MiB; Nordend itself
  gets only the picture and the caption.
- **The info pane** beside every view shows the preview and what the file is: size, pixel size,
  dates (including the birth time), type, for photos the shot itself (camera, lens, exposure,
  aperture, ISO, focal length, when), and for PDF files a **DOCUMENT** section (pages, title,
  author, encrypted flag; subject, creator, producer and PDF version under "More details"). "More
  details" also adds permissions, owner and group, link target and item count. In the grid and the
  details Ctrl+I hides it, and its edge can be dragged from 240 to 720 px. When another file is
  selected, the pane shows the previous one until the next is ready, for a tenth of a second at
  most, so it does not flash.
- **A folder's size** in the info pane: once the cursor rests on a folder for a quarter of a
  second, a parallel `getdents64` + `fstatat` walk adds up everything inside ("Counting… 1.2 GB" as
  it grows), then "Size" and "Contains" (files and folders). Several entries selected with folders
  among them: their whole size, added up the same way (a file hard-linked from two of them once).
  Moving on cancels it, and nothing is read on the main thread.
  Sizes are the files' own (as their rows show; hidden files included); a hard link counts once;
  links inside are never followed. Disks mounted inside and btrfs subvolumes are not entered
  (as `du -x`), nor folders deeper than 64 levels: the size then says "at least". Folders on a
  network or FUSE file system (NFS, SMB, sshfs, rclone, davfs2, kio-fuse, s3fs…) are not counted at
  all ("—"), so a stuck server never holds a worker; NTFS and exFAT disks (`fuseblk`) are.
- **A file's SHA-256** in the info pane, only when you ask for it: "Calculate" on its row, or
  "Calculate SHA-256" in Ctrl+K when the window has room for the pane. The row shows the progress
  and a "Cancel", then the sum with a "Copy"; a click on the sum selects it for Ctrl+C. Selecting
  something else, hiding the pane or unmounting the disk stops it. If the file changes while it is
  read, the pane says so and shows no sum. A sum already shown goes away when its file changes. The
  file is read on a thread of its own, so a share that stops answering holds up nothing else, and a
  large file leaves nothing in the page cache that was not there before. Not for files inside
  archives.
- **Disk Usage analyzer** ("Disk Usage…" in a folder's menu, the empty space menu, a sidebar place
  or mounted disk's menu, or `Ctrl+K`): scans any local folder on parallel threads tuned to its
  storage kind (SSD/NVMe vs spinning disk), counting real allocated disk blocks (`st_blocks * 512`),
  staying on one file system and assigning hard-linked files deterministically to their first path.
  Shows a ranked list beside a switchable **Treemap** or GPU-rendered SDF **Sunburst** ring chart;
  click or press Enter/Right to drill down, Backspace/Left/hub-click to go up, F5 to rescan, Open
  Folder to jump there in Nordend, and Delete / Move to Trash to free space and rescan.
- **darktable-aware:** sidecars get their own icon and follow their photo when it is renamed,
  copied, moved or trashed. Their ratings are not read: Nordend's own ratings come later.

## Working with files

- **Opens in the right app.** Enter or a double click opens a file in its default application,
  chosen exactly as GTK apps choose it: 0 differences from `gio` on all 1 232 file types and
  aliases. Nordend implements the freedesktop specs itself, without `xdg-open`:
  - several files for the same app start one instance (five photos, one darktable), or a few when
    their paths do not fit in one command line;
  - terminal apps such as Helix open in a terminal (`$TERMINAL`, `xdg-terminal-exec`, foot,
    kitty, ghostty, alacritty, wezterm...);
  - the new window comes up in front, through an xdg-activation token;
  - apps run detached: no zombies, and closing Nordend leaves them open;
  - **a program starts itself** (issue #17): an ELF executable or an AppImage (its runtime, a
    static PIE without an interpreter, known by the AppImage magic: Evergaster's issue #23),
    named as one (Nordend's type, by name then content: a program called `invoice.pdf` is a
    PDF), that may
    already run, starts in its folder like any app. One that may not run yet asks first, on the
    card ("Allow “Tool.AppImage” to run?", **Allow and Run** gives it `u+x` and starts it).
    So does one that came out of an archive, or from a browser that marks its downloads, even
    with its execute bit set: it carries `user.xdg.origin.url`, and Allow and Run removes that
    (issue #65).
    Safety first: scripts never start this way (a downloaded `.sh` looks like a document: it
    opens as text), nothing ever runs by itself (a stick plugged in, a folder opened, Quick
    Look), a disk mounted `noexec` stays so (said in the status bar), and `[open] programs =
    false` in `config.toml` turns it off: Enter then opens a program in the default application
    for its type, if there is one. A program runs with your permissions, as from a terminal:
    Nordend's cage is for its own preview helper, not for other people's programs;
  - the status bar says what happened ("Opening 5 files with Darktable…"), in red when there is
    no app for a type or the app fails at once.
- **Open in a terminal.** F4 opens a terminal in the folder under the cursor, else in the folder
  shown (also from the context menu, "Open in Terminal"); the same terminal as for terminal apps:
  `[terminal] program` (and `args`) in `config.toml` when set, read live, then `$TERMINAL`,
  `xdg-terminal-exec`, foot... A known terminal runs a command its own way, any other with `-e`;
  a configured program that is not installed is reported in the log and the order goes on.
- **Rename in place** (F2): the name becomes a field where it is, in all three views, with the
  name selected but not its extension. Typing works with accents and compose. Enter keeps the
  name, Escape gives up, and a click elsewhere keeps it. A change of case alone ("a.JPG" to
  "a.jpg") works on FAT and exFAT too. `.tar.gz`, `.tar.xz`, `.tar.zst`, `.tar.bz2` and the other
  compressed tars count as one extension, here and wherever Nordend numbers a name ("backup
  2.tar.gz" for keep both, a new link or an archive). The usual editing keys work, including
  words with Ctrl+arrows and selection with Shift; Ctrl+C and Ctrl+X copy and cut the selected
  text, Ctrl+V pastes the clipboard's text (its first line); Ctrl+Z undoes and Ctrl+Shift+Z redoes
  (a word typed, characters deleted one after another, a cut or a paste is one step; up to 100).
  With the pointer, a drag or Shift+click selects and a double click selects the whole name. The
  same goes for every text field: a bookmark's label, Ctrl+K and the file chooser's name. F2
  edits the selected entry, wherever the cursor is.
- **One name for several** (F2 or "Rename…" with several selected), as Windows Explorer does it:
  the field opens on the topmost selected entry with its name, without the extension, all
  selected. The name typed goes to all of them, each keeping its extension. Only entries sharing
  an extension get numbers, in the view's order ("Trip 1.jpg", "Trip 2.jpg", "Trip.png"; `.JPG`
  and `.jpg` count as one), and a number some other entry already has is skipped. Enter on the
  name unchanged gives it to the others: the first keeps it, those sharing its extension become
  "IMG_1 2.jpg", "IMG_1 3.jpg". darktable sidecars follow, nothing is ever replaced, and one
  Ctrl+Z undoes it all.
- **Batch renaming** (Shift+F2, "Batch Rename…" in the menu and Ctrl+K, for one entry or several),
  as in Thunar and Dolphin: a card with the rules and every old name beside its new one, made
  again as you type. Find and replace, as plain text or a regular expression (PCRE2, `$1` and
  `${name}` in the replacement; Alt+R), with or without case (Alt+C), in the name, the extension
  or both (Alt+N, Alt+E, Alt+B); then numbering through a template, `{n}` the number and `{name}`
  the name so far (Before, After and Only fill it in), with a start, a step and the digits. The
  items are numbered in the view's order, so sorting by date first numbers them by date. A name
  that cannot be, one another entry has, two items getting the same one, or a pattern that takes
  too long on a name is said under its row, and Rename stays off until nothing is in the way. Then
  it is all or nothing: darktable sidecars follow their photo, swaps and chains work, nothing is
  ever replaced, a failure puts everything back, and one Ctrl+Z undoes the whole batch. Tab goes
  from field to field, Enter renames, Escape closes; the rules stay for the next time.
- **New folder** (Ctrl+Shift+N): "New Folder" (or "New Folder 2"...), ready to be named.
- **New Folder with Selection** (context menu and Ctrl+K): makes "New Folder" in the folder shown
  and moves the selection into it, darktable sidecars included, then the folder is ready to be
  named. One Ctrl+Z brings the files back and removes the folder, unless something else was put in
  it; Ctrl+Shift+Z does it again under the name you gave. When you select something else before the
  move is done, the name field does not open.
- **New empty file** (Ctrl+Alt+N): "New File" (or "New File 2"...), ready to be named; Ctrl+Z
  undoes it.
- **Symbolic links** ("Create Link" in the menu and in Ctrl+K): a link to each selected item next
  to it, "Link to P1.ORF" ("Link to P1 2.ORF" when taken; a folder or a name starting with a dot
  takes its number at the end: "Link to Trip.2023 2"), pointing to the item's absolute path and
  selected when it appears, ready to rename or drag away. Every link is made relative to the
  folder Nordend opened, never over anything (a name taken meanwhile takes the next number); the
  items are never opened or followed, their sidecars left alone. Ctrl+Z moves the new links to the
  trash, never what they lead to (0rgl's issue #32 and pull request).
- **Go to Link Target** (in the menu of a symbolic link and in Ctrl+K): opens the folder that
  holds what the link leads to, with the cursor on it. The link is read on a worker and followed
  one step as the kernel reads it, staying on the path being browsed; a link that leads nowhere,
  or behind a folder that cannot be entered, says where it points instead. Only with the cursor on one link,
  never in the trash or an archive, and dropped when another folder was opened meanwhile
  (issue #61).
- **Never overwrites:** renames use `RENAME_NOREPLACE`, so an existing file is never replaced,
  even one that appears in the meantime. A taken or invalid name is refused with a message and
  the field stays open for another try.
- **Photo-safe renames:** renaming `P1.ORF` also renames `P1.ORF.xmp` and the duplicates
  `P1_01.ORF.xmp`, `P1_02.ORF.xmp`… If any of their new names is taken, nothing moves.
- **Copy and move** (Ctrl+C or Ctrl+X, then Ctrl+V), in any of the three views:
  - a move on one disk is a rename: instant, whatever the size;
  - a copy runs as fast as `cp` (3.1 GB of photos in 1.39 s, warm cache, against 1.39 s), by
    the kernel's `copy_file_range`, on a thread of its own, so the window never waits;
  - the status bar shows "Copying 163 files · 2.1 GB of 3.4 GB · 180 MB/s · 8 s left", a
    progress line, a pause/resume button and an × to stop (or Shift+Escape, in Quick Look too);
    pausing dims the progress bar and puts transfer threads to sleep without using CPU (when
    extracting an archive, the sandboxed helper finishes the current entry and pauses between
    entries; when copying to a WebDAV share, the current file is sent to the end first and the bar
    says "Pausing after current file"), and is also in Ctrl+K ("Pause/Resume the Transfer");
    clicking the transfer text in
    the status bar or choosing "Operations Queue" in Ctrl+K opens the operations card with the
    running transfer (progress bar, Pause/Resume, Cancel), queued transfers (each with its own
    Cancel button, leaving the running one and later jobs alone) and up to 10 recent operations
    from the session (with Clear); Space or P pauses/resumes while the card is open and Escape
    closes it; what arrived is selected afterwards, unless something else was selected meanwhile;
  - a recent operation that left files behind has "Retry N Files" in that card, and Ctrl+K has
    "Retry Failed Files" for the latest one: only what did not arrive is copied or moved again, and
    a name taken in the meantime is asked about; there is no retry after a cancel, after New Folder
    with Selection or when more than 10,000 items failed; Ctrl+Z undoes the operation together with
    its retry, if nothing else was done in between, but a new folder that arrived with errors stays
    and only the retried files in it go back;
  - quitting while any transfer is running, paused or queued (Ctrl+Q, Quit in Ctrl+K, the window's
    × button, or a compositor close) asks for confirmation above any open card or conflict dialog,
    showing the same live summary as the status bar; both Enter and Escape cancel and leave the
    transfers running, only clicking "Stop and Quit" cancels them and exits, and if the transfers
    finish on their own while the prompt is open Nordend quits automatically;
  - the computer does not go to sleep in the middle of a transfer: after two seconds of work
    Nordend takes a sleep lock from logind, and gives it back when the work is done or stopped, or
    when a pause or a question has stopped the last file being copied. Closing the lid still suspends, unless logind is set up to
    respect sleep locks there too. Without logind nothing changes;
  - when operations took 10 seconds or more and the window is not the active one, a desktop
    notification says that they finished, and whether something needs a look (an error or a
    warning). It names no files, folders or servers, because it may be seen on the lock screen,
    and nothing is shown after a cancel. A click on it raises the window and shows the folder where
    things arrived, with them selected; after a move to the trash or a delete it only raises the
    window.
    Several operations in the queue get one notification, after the last. `[notifications]
    long_operations = false` (read live, and in Settings as "When a long operation ends") turns
    it off;
  - nothing half-copied ever carries a real name: each file is written under a hidden temporary
    name and renamed when complete, and a folder is built whole the same way. Stopping leaves
    nothing behind. A folder moved to another disk is removed from the old place only once it is
    whole in the new one, and a file changed in the meantime stays. Where the disk refuses a rename that never replaces (NTFS-3G and other FUSE
    file systems), the finished copy takes its name through a hard link, which fails instead of
    replacing a file that appeared meanwhile;
  - onto an rclone mount, where a rename is a move on the server that some remotes refuse, each
    file and folder is written under its own name at once, never renamed, replaced or deleted:
    a stopped or failed copy stays there and the message says where ("incomplete, left on the
    rclone mount at …"). Moving into it and Replace are refused (copy, Skip, Keep both and Merge
    work), and Ctrl+Z does not undo such a copy. With rclone's VFS cache, rclone may still be
    uploading after the bar ends;
  - a phone or camera (MTP, PTP, or iPhone/AFC, mounted through a standalone FUSE filesystem,
    gvfs or kio-fuse) is read-only: copying from the device and opening files work, one file at a
    time, while writing, moving, renaming, linking, deleting, extracting, compressing onto it,
    changing permissions, and saving from the file chooser are hidden from the menus and refused
    before anything changes. A copy shorter or longer than the size the device gave never replaces
    a file; otherwise it is kept, with a warning to check it before deleting the original, and
    files reported as 0 B or 4 294 967 295 B always warn with their name;
  - on network shares opened through gvfs or kio-fuse (`smb-share`, `sftp`, `ftp`, `dav`), files
    are only copied: moving to or from there and Replace are refused, since a failed write may
    look like a finished one and a file's size may be wrong. Dragging copies there too. Skip, Keep
    both, Merge and renaming in place work, and Ctrl+Z does not undo a copy made there. Files
    copied to a WebDAV share (`dav`, `davs`, Nextcloud) are read from the disk as they are sent
    and are not held in memory. Cancelling ends the transfer at once, but the server still
    receives the current file; Nordend then removes it, and quitting before that asks first.
    Regular files copied or archived from gvfs WebDAV, Samba and FTP shares lose the execute bits
    that `gvfsd-fuse` adds when a share reports no permissions;
  - when an SFTP server stops responding while it sends a folder's list, `gvfsd-fuse` waits 60 s and
    gives the files that came as the whole folder, without an error. A list from a gvfs network
    share that took 55 s or longer counts as cut short. The view keeps the files that came and the
    status bar says that some may be missing; copying, merging, compressing, deleting and renaming
    end with an error that names the folder. F5 reads it again. A healthy folder whose list needs
    that long gets the warning too;
  - copying to FAT, exFAT or NTFS, or moving there from another disk, replaces each
    `\ : * ? " < > |` and control character in a name with `_`, and does the same with a dot or
    space at the end ("02:11" becomes "02_11"), for files inside folders too. If another file in
    the source folder has the new name, a number is added ("02_11 2"). Of names that differ only
    in case, the first stays and the others get a number ("a 2.txt" next to "A.txt"). darktable
    sidecars are renamed with their photo. The status bar says how many names changed;
  - on FAT "PROGRA~1.TXT" can be the short name of "Program Notes.txt". An item with such a name
    never replaces that file and is not merged into that folder: it gets a number
    ("PROGRA~1 2.TXT"). The save window refuses the name;
  - moving off another disk (an SD card, a USB drive) deletes the original only after its copy is
    flushed to disk, and only if the file has not changed in the meantime;
  - a file is never moved onto itself, even if its folder is reached by two paths (a share mounted
    twice);
  - a copy is done when its disk has it: files are written out as the copy goes, at most 128 MiB
    behind, so the progress on a USB stick follows the stick, a cancel stops within seconds,
    and the stick can be pulled out when the bar ends (a USB or SD disk, and FAT, exFAT or NTFS,
    is synced whole at the end; an internal disk never waits for other programs' writes);
  - a move between disks never carries off what another disk has mounted in a folder: such an
    item is refused before anything moves ("“Trip” cannot be moved to another disk: a disk is
    mounted in it (…). Unmount it first."), and a mount made meanwhile is left where it is. A
    copy takes what is there, as `cp` does; a move on one disk takes the mount along;
  - nothing goes into a folder where `/etc/fstab` or a systemd network `.mount` unit mounts a share
    or a disk that is not mounted
    (one that failed at boot with `nofail`, a `noauto` one, an automount whose mount failed):
    a copy, a move, a drop or an extraction there is refused ("//nas/photos is not mounted at
    /mnt/nas: nothing was written there"), as anything written would land on the disk beneath;
    the folder, and any folder under it, shows "Nothing is mounted at /mnt/nas: //nas/photos is
    not mounted" instead of what is on the disk beneath, and nothing is made, pasted, dropped
    or saved from another application's file chooser into it; New Folder and New File ask
    again on the worker, for a share unmounted while its folder is shown;
  - dates (to the nanosecond), permissions and symbolic links are kept, and darktable sidecars
    travel with their photo, even under a new name;
  - cut files fade until pasted (Escape keeps them where they are);
  - a taken name asks on a card: Replace (the new file is written to disk first, so the
    old one stays if that fails, and the old one goes to the trash of its disk, whatever its
    size), Skip, Keep both ("P1 2.ORF", sidecars included), for this one or
    for the rest; a taken darktable sidecar name is asked about by that name and counts as replaced
    for undo; a folder with that name is never replaced; for two
    folders Merge: their files put together, each file whose name is taken there asked on the
    same card (a photo with its sidecars, folders inside merged without a question; a Merge for
    the rest never answers for the files); pasting into the same folder keeps both by itself;
  - the card waits while a name or another text is being typed, or another question is open, and
    the status bar says so. For 0.7 s after it opens it takes no clicks or letters, and it ignores
    letters typed quickly one after another;
  - Replace trades the two files in one step, so the name is never missing (on exFAT and NTFS,
    for a moment). Where a disk has no trash (network mounts, a nested btrfs subvolume, a disk
    where none can be made) the card says that Replace deletes the old one for good; when the
    trash is there but does not take the file, nothing is replaced and the status bar says why;
  - refused before anything moves: a folder into itself, or more than the free space.
- **Undo** (Ctrl+Z, in any view and in Quick Look) the last operation on files, and redo it
  (Ctrl+Shift+Z):
  - a rename gets its old name back, darktable sidecars included, and a batch of renames all
    of their names in one step; if a name was taken meanwhile nothing moves, and the status bar
    says which; a move goes back where it came from, across disks too; a Delete is restored; a
    restore goes back to the trash;
  - a move to FAT, exFAT or NTFS also gets back the names it changed, inside folders too, a
    photo and its darktable sidecars together. A name that was taken meanwhile is not given back,
    nor are those past the first 10 000, and the status bar says how many ("2 names inside folders stay changed");
  - copies and new folders or files go to the trash, never deleted, so even an undo can be
    undone; a new folder only while it is empty, a new file only while it is as it was made;
  - after a merge only what the copy or move put there that was not there goes (a move's files
    go back, their folder made again if the move took it away);
  - a darktable sidecar follows its photo, also one written since; one that was in the folder before
    the photo came stays there, on redo too;
  - a replaced file comes back from the trash and the new one takes its place there, or goes back
    where a move took it from ("1 replaced file is back"); redo replaces it again. A file changed
    since is asked about, and the question says when it would go to the trash with nothing in its
    place. If the new file is gone, the old one still comes back. If its disk is not
    mounted, the undo says so and can be tried again. One no longer in the trash, or replaced on a
    disk without one, cannot come back: the new file stays, and the undo says how many
    ("1 replaced file cannot be brought back");
  - an undo or redo that was cancelled, skipped a question or met an error leaves the rest for the next
    Ctrl+Z or Ctrl+Shift+Z, which does not touch what is done; the part that went back can be redone
    at once. Escape on a question, or cancelling, stops all that is left. An older file of the same
    name waits until the newer one is back. What is gone for good is not tried again;
  - a permanent delete cannot be undone, and the status bar says so; what changed meanwhile
    (a file another program moved) is skipped and said;
  - an operation done while an undo or redo is on its way is what Ctrl+Z undoes next, as any
    new one;
  - the status bar says what happened: "Undone: “Lake.ORF” is “P1.ORF” again", "Undone: 3
    items moved to the trash", "Redone: “P1.ORF” back in album".
- **Drag and drop:** a press on an entry's icon or name moved a few pixels drags it (the whole selection when it
  is in it), with its icon and name under the pointer. It drops onto a folder in any view (marked),
  the empty part of a column or view (that folder), a step of the path above or a place in the
  sidebar; the Trash trashes. On the same disk it moves, onto another it copies; Ctrl copies,
  Shift moves. Alt asks in a small menu: Move Here, Copy Here or Link Here (a relative link, which
  Ctrl+Z moves to the trash); where the files already are it asks nothing. It goes through the
  same engine as a paste: sidecars, questions, progress, Ctrl+Z.
  A folder never goes into itself, and dropping where the files already are does nothing. Other
  programs receive the files as file URIs and paths (Firefox, terminals), only to copy: Nordend
  never deletes its files because another program says it took them. Files dragged from another
  program are copied, or moved if you ask for it. Nordend never tells that program the move is
  finished, so it does not delete its files when a transfer fails. The bookmarks accept a copy
  only. A picture dragged from a browser is saved as
  "Dropped image" with its format's extension (read from its bytes: PNG, JPEG, GIF, WebP, AVIF,
  JPEG XL, TIFF), a web address or selected text as "Dropped text.txt"; files win when a drag
  offers both, a taken name gets a number, Ctrl+Z trashes the new file, and Nordend never fetches
  an address. Up to 64 MiB, not into the trash. Near the top or bottom of a list the drag scrolls
  it.
- **Folders open while dragging:** files held still for a second over a folder, a tab, a place or a
  drive in the sidebar, or a step of the path open it, so they can be dropped deeper in. This also
  works for files dragged from other programs. A drop just after that goes into the folder that
  opened, never into something that appeared under the pointer: folders inside take a drop once the
  view has loaded, stood still for 0.4 s and the pointer has moved. After a tab opened this way,
  nothing takes a drop until then. The highlighted folder is always the one that gets the files,
  also when the list changes under the pointer. Escape or a drop elsewhere goes back to the folder,
  selection, scroll position and history from before. The Trash, archives, disks and shares that are
  not mounted, automounts not yet used and the dragged folder itself do not open. A share that does
  not answer does not open and holds nothing up. `[view] open_on_drag` and Settings turn it off,
  live.
- **The system clipboard**, with other programs:
  - files copied or cut in Nordend paste in other programs: a file manager, Firefox (an upload, a
    message), a terminal or an editor (their paths); Nordend offers them as
    `x-special/gnome-copied-files`, `text/uri-list` (each file URI as GLib writes it) and text,
    and says "cut" the GNOME and the KDE way;
  - files copied or cut in another program or another Nordend window paste with Ctrl+V or the
    menu's Paste: copied, or moved when the other program cut them, through the same engine
    (sidecars, conflicts, progress); only files on this computer are taken;
  - a picture or text copied in another program pastes as a new file, "Pasted image" with its
    format's extension or "Pasted text.txt", under the same rules as a drop: up to 64 MiB, a taken
    name gets a number, Ctrl+Z trashes it. Files win when both are offered. Text a password manager
    marks as secret is never saved;
  - read and written through pipes the window's loop watches: a program that does not answer
    never freezes Nordend (it is given up after 3 s);
  - when another program copies something, the files Nordend cut stop fading: Ctrl+V pastes what
    is on the clipboard now. A cut pasted once empties the clipboard.
  - Ctrl+Shift+C (or "Copy Path" on a folder's empty space, or the command palette) copies the
    path of the folder shown as text, whatever is selected, and the status bar says which; the
    entries' own paths come with Ctrl+C. Text on the clipboard replaces the files Nordend took.
- **The Trash** in the sidebar (its icon full or empty):
  - every trash as one folder: the home's, each disk's (`.Trash-1000` on a data disk) and any
    nested btrfs subvolume trash remembered in `state.toml`, by original name; the same name
    trashed twice shows as "a.txt" and "a.2.txt". When one of them goes, the others are numbered
    again, and the cursor and the selection stay on the same files;
  - the info pane adds where it came from and when it was deleted; previews, thumbnails and
    Quick Look work as anywhere else; it follows what other programs trash or restore, live;
  - Restore (right click) puts things back where they were, makes their folder again if it is
    gone, asks on the card when the name is taken (a folder is never merged), and brings a
    photo's darktable sidecars back with it; a file replaced by a restore takes its place in the
    trash, and Ctrl+Z trades them back. Never to another disk, and no folder is made for a
    restore that cannot happen: an entry whose relative path climbs off its disk with `..`,
    which the Trash Specification does not allow, is listed, marked "off its disk" in the info
    pane, and can be deleted but not restored (issue #66);
  - Delete (or "Delete Permanently…" in the menu) deletes the selection for good, a photo with
    its trashed darktable sidecars; "Empty Trash…" (on the trash's empty space, or a right click
    on Trash in the sidebar) empties every trash at once, orphaned `.trashinfo` files and
    `directorysizes` included; both after the confirmation card. What is trashed while the card is
    open stays;
  - nothing is made, renamed or pasted there, and files are not opened from the trash.
- **Context menu**: a right click (or a two-finger tap on the touchpad) in any of the three views
  or on the info pane, the Menu key or Shift+F10:
  - on files and folders: Open, Open With, Copy, Cut, Paste, Create Link, Go to Link Target (one
    symbolic link), Rename (one entry), Move to Trash, Delete Permanently; on a folder also Open
    in Terminal and Add to Sidebar;
    **Allow Running as Program** on files of a type that runs (programs, AppImages, scripts, or
    a type not known yet), or **Stop Running as Program** when every selected file may run
    already (any file with an execute bit, such as photos from a FAT stick): `u+x` only to
    allow, every `x` away to stop; never with a folder among them, in the trash or the file
    chooser; in the command palette too, and undone with Ctrl+Z (issue #17); a file that may
    run as a program wears **a small dot** at its icon's bottom right, in every view (the
    theme's accent; the icon's colour on a selected row), said in words in the info pane ("Runs
    as program: Yes/No"): a dot or none, never red against green, so it reads without colours;
    only on files of a type that runs, so photos from a FAT stick (all 0777) get none;
    on a folder's empty space: New Folder, New File, Paste, Add to Sidebar, Open in Terminal,
    Copy Path; what cannot be done now is dimmed,
    and each item shows its shortcut;
  - a right click on an entry selects it first, unless it is part of the selection already;
  - Open With lists the applications for the file's type exactly as GTK apps do (0 differences
    from `gio mime` on all 1 232 types and aliases), the default one first, and opens every
    selected file with the one chosen (on a folder: the applications for folders, such as an
    editor, and the selected folders);
  - **Set Default Application…** at the end of Open With and in the command palette lists the
    same applications for the file's type (with the current default marked) and updates the
    canonical MIME key under `[Default Applications]` in `$XDG_CONFIG_HOME/mimeapps.list`,
    keeping other sections, key order, comments, blank lines, line endings, permissions and
    symbolic links intact; hidden for folders, mixed-type selections, the trash, archives and
    `--pick`;
  - **actions of your own** (`[[action]]` in `config.toml`, like Thunar's custom actions): a name
    and a command run on the selected files (Exec's quoting and field codes, `%d` for the folder
    shown, or a list of words where a code counts only as a whole word), shown after Open With
    only when every selected entry fits: files and/or folders, globs on the whole name (case left
    aside) or types with their subtypes, how many may be selected; grouped in submenus; on the
    empty space too (`background`), in a terminal (`terminal`); started detached in the folder
    shown, a quick failing exit reported; never in the trash or the file chooser; followed live,
    a broken action left out and reported by `--check-config` (0rgl's issue #14);
  - **scripts of your own**, as in Nautilus (HOkket's issue #26): every program in
    `~/.local/share/nordend/scripts` shows under "Scripts", on the selection and on the empty
    space, a subfolder's as "Photos › crop"; it runs in the folder shown with the selected files
    as its arguments (relative to the folder) and `NAUTILUS_SCRIPT_SELECTED_FILE_PATHS`,
    `NAUTILUS_SCRIPT_SELECTED_URIS` and `NAUTILUS_SCRIPT_CURRENT_URI` set (any variable that would
    exceed Linux's 128 KiB per-variable limit is omitted while positional arguments remain), so
    Nautilus's scripts
    work as they are (link Nautilus's folder there; the window's geometry variable is gone from
    Nautilus too). Safety first: only your own executables that nobody else may write to, in
    folders nobody else may write to; a link only to what passes the same checks; hidden names,
    a third level of folders and anything past 200 scripts left out, said in the log and by
    `--check-config`. Read on a worker and followed live; never in the trash or the file chooser;
  - New File makes an empty file (Ctrl+Alt+N), or a copy of one of your templates
    (`XDG_TEMPLATES_DIR`), never over an existing file, with the name ready to edit;
  - drawn by Nordend in your theme's colors, it stays whole near the window's edges, and the
    keyboard works in it: arrows, Enter, → into a submenu, ← and Escape back.
- **Empty files open as their name says**: a new, empty `notes.txt` opens in your text editor
  (GLib calls any empty file `application/x-zerosize`, which no application opens).
- **Trash** (Delete), the freedesktop Trash specification 1.0, in any of the three views and in
  Quick Look:
  - files on the home's disk go to `~/.local/share/Trash`, files on other disks to that disk's
    own trash (`.Trash-1000` at its top, or `.Trash/1000`): a rename, never a copy, so trashing
    is instant (1 001 items in 25 ms, `gio trash` 70 ms); where no trash can be made, the files
    stay and the status bar says why. Network shares opened through gvfs have no trash: Delete
    there asks first, and Enter or the red Delete then deletes from the server for good;
  - other trash programs (`trash-list`, `trash-restore`, gio, file managers) see what Nordend
    trashed and restore it to its place: the `.trashinfo` files are the same as GLib's, odd
    names included;
  - darktable sidecars go with their photo, each restorable on its own;
  - the cursor moves on to the next entry; the status bar says what went ("“P2.ORF” with 1
    darktable sidecar moved to the trash") or what could not;
  - trashed folders are listed in `directorysizes` with their size, so trash tools need not
    measure them again.
- **Delete permanently** (Shift+Delete, in any view and in Quick Look; Delete in the Trash):
  - first a card says what goes: "Delete “P1.ORF” permanently?", "With its darktable sidecar ·
    21.0 MB", and for folders how many files and folders they hold in all; the size is added up
    on a worker, the card is there at once; Enter (or the red Delete) deletes, Escape (or Cancel)
    keeps everything;
  - on the transfer thread, with progress in the status bar and its × to stop; links are never
    followed, read-only folders of yours are opened up to be emptied; darktable sidecars go with
    their photo, and a photo that stays keeps them;
  - never another disk's files: a folder with a disk, a share or a bind mount mounted in it is
    refused whole ("“Trip” cannot be deleted: a disk is mounted in it (/home/u/Trip/usb). Unmount
    it first."), as `rm --one-file-system` would stop there; Empty Trash leaves such an item in
    the trash and empties the rest; and a mount made after the card was confirmed is never
    entered either;
  - 10 101 files and folders in 0.20 s on ext4 (`rm -rf` 0.17 s: the difference is the first
    pass that counts them for the progress bar).
- **Clear errors:** a read-only folder, permission denied or a missing file shows a message in the
  status bar, never a crash.

## Finding your way

- **Command palette** (Ctrl+K): a card at the top of the window; type a few letters of anything
  Nordend can do and Enter runs it. Every command is there, the ones with a shortcut (shown at the
  right) and the ones only in menus (Sort by…, Open With…, Empty Trash, Eject, Zoom, Select All,
  Quit); only what can be used at that moment is offered ("Paste" with something to paste,
  "Rename…" with one entry). The sidebar's places are there as "Go to …" and the other tabs as
  "Tab 2: …". The letters are matched in order anywhere (fzy, as Noctalia's launcher): "nf" finds
  New Folder, "gdo" Go to Downloads; spaces split what you type into terms, all needed, in any
  order ("pa co" finds Copy Path); the matched letters show in the accent. With nothing typed, the
  ten most recently used come first, remembered in `state.toml`. ↑ ↓ and Page Up/Down move, Enter
  runs, Escape or Ctrl+K again closes; the mouse works too. Each item goes the same way as its key
  or menu item, so they never differ. "Open With…" and "Set Default Application…" list the
  applications in the palette itself.
- **Find files** (Ctrl+F): the same card, on every file and folder under the folder you are in,
  at any depth. They are listed once, nearest first, on a worker (273 000 entries in under half a
  second), and what you type is matched against their paths on all the workers, a new letter
  cancelling the search before: the first results show in about 8 ms. Names come first: one that
  is what you typed, then one that starts with it, then one that holds it as typed, then one with
  its letters scattered, and last a match that needs the folders ("vinc17" still finds
  `Piramide Vincent/_7230017.ORF`); within each, the shallower path first (stradus64's issue #25).
  Spaces split what you type into terms, all needed, in any order ("monte rosa" finds `Monte
  Rosa` and `MonteRosa`). A term with `*` or `?` (`*.xlsx`, `img_??.jpg`, `[ab]*`) matches the
  whole name as a glob, ignoring Unicode case with `?` matching a full UTF-8 character, and mixes
  with fuzzy terms (`faktura *.pdf`); brackets
  without `*` or `?` (like `[2024]`) stay fuzzy. A name too long for its row keeps its match in
  sight, lit. Enter shows the file in the view (the columns unfold down to it), Shift+Enter opens
  it in its application. While you type, Space inserts a space; once ↑ ↓ (or Page Up/Down) have
  moved into the list, Space opens the highlighted file in Quick Look, and typing again goes back
  to the field (Shift+Space is always a space; the caret fades while you are in the list). Hidden
  files are left out unless Ctrl+H shows them; links are not followed and
  other disks mounted inside are not entered; the search stops at 300 000 entries and says so. The
  memory the paths took (about 85 bytes each) goes back to the system when the card closes.
- **Find Files results as a folder:** Ctrl+Enter in the card, or a click on Show All Results at its
  bottom, opens what matches in the current tab, and Back returns. Only names count here: every
  word you typed has to be in the name, or match it as a glob (`*.orf`). Up to 10 000 files and
  folders are listed, nearest folders first, and the status bar says when there are more. They
  sort, select and open as in any folder, in all three views, with thumbnails and Quick Look. The
  list has a Folder column, the grid a second line with the folder, and the column view shows them
  as one column. Show in Folder in the menu goes to where a file is, and Ctrl+Shift+C copies the
  paths of the selected files. What Nordend itself changes shows at once; F5 searches again for the
  rest. Their tab is not saved for the next start.
- **Operations on the results:** copy, cut, Move to Trash, Delete Permanently, F2, Shift+F2,
  Compress and dragging out work on the files you select, whichever folders they are in. One Ctrl+Z
  undoes the whole operation, except a permanent delete. Files with the same name from different
  folders are all kept, the later ones with a number, and a file that was in the destination before
  is never replaced without a question. F2 and Shift+F2 change the names and leave each file in its
  folder. A selected folder takes the selected files inside it along, and darktable sidecars go with
  their photos. The archive goes into the deepest folder that holds everything selected, and the
  status bar names it. A click on the Folder title sorts by folder. Nothing can be pasted, dropped
  or made in the results.
- **Sidebar:** Places (your home and its folders: Downloads, Pictures… in your language, from
  `user-dirs.dirs`, and the Trash), your GTK bookmarks, Network shares (shown between Bookmarks
  and Drives when there are network bookmarks or a share opened from an address) and Drives: the
  file system first, then the disks. A disk appears as soon as it is mounted and disappears when it
  is unmounted.
  Ctrl+B hides the sidebar, and F6 moves the keyboard into it and back.
  **Order and hiding** (`places_order`, `places_hidden`, `drives_order`, `drives_hidden` under
  `[sidebar]` in `config.toml`, read live; `devices_order` and `devices_hidden`, their names
  before 0.14.2, still work): the places by name (home, downloads, trash…), the drives by mount
  point or by their file system's UUID, and the file system as "filesystem"; the others follow in
  their usual order.
  Ctrl+K still offers a hidden place, and `nordend --check-config` reports a name it does not know.
  From the sidebar itself, as bookmarks already could: a place's or a disk's right click has
  **Move Up**, **Move Down** (Alt+↑ and Alt+↓ with the keyboard in the sidebar) and **Hide from
  Sidebar**, kept in `state.toml` and never written into `config.toml`. They go over its keys:
  the first move keeps the section's whole order as shown, and a place hidden this way stays
  hidden even if `config.toml`'s order names it. Ctrl+K has **Show in Sidebar: …** for each
  place hidden from the menu, and **Reset Sidebar Order** to go back to `config.toml`'s order.
  **Folder tree** (`[sidebar] tree = true` in `config.toml`, off by default, read live): each
  folder place gets a chevron that shows its subfolders, indented, one level at a time; a click
  on a name opens the folder. With the keyboard in the sidebar, → unfolds and goes into the first
  subfolder, ← folds or goes back to the parent, Enter opens, and F6 lands on the deepest row
  holding the folder shown. Each level is read on a worker in one pass (the file system's types;
  only links and unknown types looked at), at most 2048 names with a quiet "12 more folders" row
  past them, and follows changes on disk while unfolded; hidden folders only with Ctrl+H. A link
  back to a folder above it, or a folder that cannot be read, loses its chevron and says why.
  Levels on a disk are let go before it is unmounted (0rgl's issue #33 and pull request).
- **Network shares:** bookmarks of `smb`, `sftp`, `ssh`, `ftp`, `ftps`, `ftpis`, `dav` and `davs`
  addresses have a **NETWORK** section, shown when there are network bookmarks or a share opened
  from an address. A click connects a share
  through gvfs and opens it; the icon on its row cancels or disconnects. Its menu copies the address
  (never a password), renames, moves and removes the bookmark. The password is asked for in the
  window and can be pasted; "Remember password" is off until you tick it. An unencrypted connection
  says so first, and Enter never accepts an unknown certificate or SSH key. Thumbnails already made
  are shown there, but no file is read to make one. Without such bookmarks gvfs is not contacted.
  A share is also opened by typing its address in Ctrl+L or through **Connect to Server…** in
  Ctrl+K (`smb://server/share`, `sftp://user@server/folder`, `davs://…`, or
  `nextcloud://user@server`, with its install folder after the server if it has one). The share is
  listed in NETWORK while connected; "Add to Sidebar" or Ctrl+D bookmarks it. Ctrl+K offers
  **Go to …**, **Disconnect …** and **Remove … from Sidebar** (bookmark only), with the protocol
  and server shown and searchable. Delete ("Delete from Server…" in the menu) asks first,
  because the share has no trash Nordend can use.
  Closing the last Nordend window disconnects shares that Nordend connected (`[network]
  disconnect_on_quit = true`, read live and in Settings as "Disconnect shares on quit"). Shares
  mounted elsewhere, phones and cameras, shares used from the file chooser, shares with unfinished
  upload cleanups, shares with files opened in or dragged to another program, and shares with files
  on the clipboard stay connected; busy shares are left connected silently.
- **Phones and cameras:** a phone (MTP) or camera (PTP) plugged in over USB appears in **DRIVES**,
  dimmed until you click it. The click connects it through gvfs and opens it; the icon on its row
  cancels or disconnects. You can open files there and copy them to the computer, but not write,
  rename or delete. If a phone looks empty, unlock it, allow file transfer and press F5. A file
  whose size the device does not know is named after copying, so that you can check the copy.
  When a phone or camera is unplugged (even if the kernel does not report the disconnect), its row
  leaves **DRIVES**, Nordend unmounts it in the background and closes any split pane or tab showing
  it, moving the last view to the home folder. Thumbnails and folder sizes are off there. The gvfs
  packages are below.

  | | Fedora | Arch | Debian, Ubuntu | openSUSE |
  |---|---|---|---|---|
  | opening as folders | `gvfs-fuse` | `gvfs` | `gvfs-fuse` | `gvfs-fuse` |
  | SFTP, FTP | `gvfs` | `gvfs` | `gvfs-backends` | `gvfs-backends` |
  | WebDAV, Nextcloud | `gvfs` | `gvfs-dnssd` | `gvfs-backends` | `gvfs-backends` |
  | Samba | `gvfs-smb` | `gvfs-smb` | `gvfs-backends` | `gvfs-backend-samba` |
  | phones | `gvfs-mtp` | `gvfs-mtp` | `gvfs-backends` | `gvfs-backends` |
  | cameras | `gvfs-gphoto2` | `gvfs-gphoto2` | `gvfs-backends` | `gvfs-backend-gphoto` |

- **Disks:** through udisks2, a disk plugged in appears among the drives, quieter, without
  mounting itself; a click mounts it and opens it, and a disk that
  mounts read-only says why (an NTFS disk not closed properly) and what fixes it. Mounted local
  disks show a thin used-space bar under their label (red at ≥90% used), measured asynchronously on
  a worker; bind mounts are skipped (btrfs subvolumes kept) and `/etc/fstab` `x-gvfs-show`,
  `x-gvfs-hide` and `x-gvfs-name` options are honored. The eject icon of
  an external disk unmounts every partition on it and powers it off, taking the view home first if
  it shows that disk; LUKS volumes on it are locked in between. Unmount, Lock and Eject are refused,
  and the tabs stay open, while a running, paused or queued file operation uses the disk (for
  Eject, any partition of the drive). Operations also keep their folders open, so an external
  `umount` is refused until they end. "In use" says to close what is
  open there, and when udisks2 still will not power it off (a file system Nordend does not list)
  its reason is said (0rgl's issue #41). The right click mounts, unmounts and ejects. The list follows disks coming and going; nothing waits on udisks2. If the system bus
  or udisks2 restarts, Nordend reconnects automatically and refreshes the list.
- **Encrypted disks:** a locked LUKS1 or LUKS2 volume is listed with a padlock. A click asks for its
  passphrase, then udisks2 unlocks it, and it is mounted and opened like any other disk. After a
  wrong passphrase the card stays open for another try. If the disk is unplugged while you type, the
  card stays open too and ignores the rest of the typing. "Lock" in the menu (or `Ctrl+K`) unmounts
  the volume and locks it. If you press Escape while udisks2 is still unlocking it, or if it cannot
  be mounted, Nordend locks it again. Quitting while a disk is being unlocked, locked or ejected
  asks first, and Nordend stays open if the disk cannot be locked. An unlocked volume with no file
  system to open, such as LVM or swap, stays listed so that it can be locked. Internal encrypted
  partitions stay hidden until they are mounted, as other internal ones do; BitLocker and VeraCrypt
  volumes are not offered. The passphrase is drawn as dots and cannot be copied or pasted. Nordend
  does not save or log it, and clears its own copies from memory after use: the field, the key
  events and the D-Bus message.
- **Archives:** Enter (or a double click) on a zip, tar, tar.gz or .gz opens it like a folder, read
  by Nordend's own code in the sandboxed engine; folders inside open the same way, and Quick Look
  shows photos and texts from inside it without writing anything to disk. Nothing inside can be
  changed; encrypted entries and compressions not read yet are listed and said; names that would
  lead outside the archive are left out, and the status bar says how many. Inside one, the path
  bar shows the archive's step with an archive icon and a quiet "read-only" after the last step,
  and the status bar says "zip archive · read-only · 3 items". From outside, Quick Look shows what
  an archive holds (files and folders, size unpacked, encrypted entries) and its first entries,
  folders first; the info pane shows the same counts, short. The info pane does
  not list archives on a network share, nor a tar.gz over 3 GiB, by itself, because that can take
  minutes; Quick Look and opening it do, and stop as soon as you close them.
  Extracting: Ctrl+C inside an archive and Ctrl+V anywhere (or a drag into Nordend) extracts,
  "Extract Here" in the menu of one or more selected archives puts the contents next to each (in a
  folder named after it when it holds more than one item), and Enter on a file inside opens it from
  a private, read-only copy, deleted after a day unless something in its folder has changed. With
  several archives one Ctrl+Z undoes all of them, and one that cannot be read does not stop the
  others. Entries whose names would lead outside are left out, and the message says how many. Ctrl+Z leaves a `.xmp` that was in the folder before. Nordend makes
  every file itself in a hidden folder where nothing can lead out (no `..`, no link followed), and
  moves the items in only when all is written, never over anything ("x 2"); setuid bits are
  dropped, a program keeps its execute bits for a terminal but carries `user.xdg.origin.url`
  (the archive's own, or `nordend:extracted`), so Enter asks before it first runs, and where
  that cannot be written it loses the bits instead; a copy keeps the mark, and a copy or a
  move to a disk without user attributes loses the execute bits instead; links that lead
  outside left out, encrypted entries said. On FAT, exFAT and NTFS, names those disks refuse are
  changed as in a copy, at every depth, and links in the archive point to the new names. More than
  the free space is refused, and an archive that unpacks to more than 100 times its size (over
  1 GiB) is asked about. Shift+Esc stops it, leaving nothing behind. Where the disk refuses a
  rename that never replaces (NFS, NTFS-3G and other FUSE file systems), a file takes its name
  through a hard link and a folder after a check, as copies do.
  Making archives: "Compress to .zip" or "Compress to .tar.gz" in the menu puts the selection
  into one archive next to it, named after it and ready to rename; links are kept as links,
  permissions and times kept, ZIP64 when large; it is written under a hidden name and appears
  only when complete, on NFS, NTFS-3G and FUSE disks too. Shift+Esc stops it, Ctrl+Z sends it to
  the trash.
- **Disc images:** Enter (or a double click) on an `.iso` mounts it read-only through udisks2 and
  opens it: Nordend opens the file itself and hands udisks2 the open file, never a path; the
  kernel reads the file system, no parser of Nordend's. It shows among the drives with a disc
  icon; ejecting it unmounts it and lets its loop device go. An image mounted already just opens;
  a file without a file system the kernel can read says so and leaves nothing behind.
- **Favourites:** Ctrl+D adds the folder shown, "Add to Sidebar" the folders selected (or the
  folder, from its empty part), and folders dragged onto the "BOOKMARKS" title or below the last
  place are added at the end, a line showing where; dropping onto a place still moves into it.
  A favourite's right click: **Rename…** (F2 with the keyboard in the sidebar), a field on its
  row, Enter or a click elsewhere keeping the name, Escape leaving it, an empty name giving the
  folder's back; **Choose Folder…**, Nordend's own folder chooser in a window of its own,
  starting in the favourite's folder, the one chosen taking its place with its name and
  position (one with a favourite already is refused); **Move Up** and **Move Down** (Alt+↑,
  Alt+↓ with the keyboard in the sidebar), among the favourites shown; **Remove from Sidebar**.
  They are the GTK bookmarks: other file managers and the Open dialogs of other apps (Firefox's)
  show them too, renamed and in the same order. The file is written all at once on a worker,
  changing only that favourite's line and keeping the rest (remote bookmarks, other labels);
  a folder already there is not added twice. Dragging to reorder comes later.
- **Breadcrumb:** the folder's path as a row of clickable steps, starting from your home. A long
  path is shortened from the left.
- **Typing a path** (Ctrl+L, "Go to Path…" in Ctrl+K, or a click on the folder shown last in the
  breadcrumb, the caret then at the end): the breadcrumb becomes a field holding
  the folder's path, all selected. Tab completes the folder name after the last `/` (with several
  matches their common start, then each in turn; Shift+Tab goes back; the status bar says how
  many), from a listing made on a worker once per folder typed, so no key waits on the disk.
  When no folder starts with exactly what is typed, Tab ignores case: `~/doc` completes to
  `~/Documents`, spelled as on disk. `~`, relative paths, a pasted `file://` URI, `trash:///` and network addresses work; inside an archive it completes
  like anywhere else. The field turns red when nothing starts with what is typed; Enter goes only
  to a path that exists, and a file's path opens its folder with the cursor on it. Escape, a click
  elsewhere or another tab gives the breadcrumb back (0rgl's issue #35 and pull request).
- **Select by pattern** (Ctrl+S, or "Select by Pattern…" in Ctrl+K): the card of Ctrl+F's mode; as a
  pattern such as `*.ORF` is typed, a line says how many of the entries shown match, and one row
  selects them ("Add N to the Selection" appears when something outside the matches is already
  selected). Unicode case is ignored (`?` matches a full UTF-8 character), text without `*`, `?` or
  `[` matches anywhere in a name. Not while the
  file chooser saves: the status bar says why (0rgl's pull request for issue #37).
- **Status bar:** item count, selection, free space on the disk (updated after a copy into the
  folder), the three view buttons and "?". Messages appear here for a few seconds.

## The file chooser of other applications

- **Nordend as the desktop's Open and Save dialog**, through xdg-desktop-portal's FileChooser:
  Flatpak applications always ask the portal; Firefox, GTK and Qt applications when told to. A
  small service, `nordend-portal` (in `libexec`, or the folder a package sets: `lib` in Arch's),
  is started by D-Bus when an application asks, opens one `nordend --pick` window for each request
  and leaves after 30 s with nothing to do: no memory used while nobody is choosing, and a crash
  costs only that one window.
- **Choosing:** the same views, sidebar, Quick Look and thumbnails as Nordend itself (the grid
  the first time; its own `picker.toml` remembers the folder, view, tabs and size apart from the
  main window). Enter or a double click chooses a file, the selection when the application takes
  several; Ctrl+Enter or the application's button ("Open", "Select") chooses; Escape or Cancel
  cancels. Only folders, when the application asks for a folder.
- **Filters** the application offers, in a list at the bottom: patterns without case, MIME types
  with their subtypes, `image/*`; told by the name alone, as a GTK chooser does. The status bar
  counts what they leave out.
- **Saving:** a name field with the proposed name, its stem selected so typing keeps the
  extension; changing the format filter swaps the extension while keeping the stem, typing an
  explicit extension switches the matching filter, and saving a bare name appends the active
  filter's primary extension; New Folder; a question before replacing a file; several files saved
  into one folder with one question. The application's own choices (an encoding list, a checkbox)
  sit in the bar.
- **Over the application's window:** xdg-foreign and xdg-dialog keep the chooser over it, modal
  (Umbriel, GNOME, Plasma; Umbriel attaches it to the application's tile like any dialog); on a
  compositor without them it is a window of its own. Closing the application closes the chooser.
- **`nordend --set-file-chooser`** makes Nordend the chooser of the current desktop: one line in
  your `~/.config/xdg-desktop-portal/<desktop>-portals.conf`, where xdg-desktop-portal looks
  first (a new file starts as a copy of the desktop's own, so its other portals stay as they
  were). `--unset-file-chooser` takes it out again and brings back the line it replaced; a file
  it wrote and nobody changed is removed. xdg-desktop-portal reads the change at the next login,
  and finds Nordend only when it is installed under `/usr` (as the package is): the command warns
  otherwise.
- Tried with zenity, gnome-text-editor, Firefox and kate, on Umbriel, GNOME and Plasma.

## "Show in Folder"

- **Browsers and other applications reach Nordend** (issue #16): "Show in Folder" for a
  download (Firefox, Chromium and the browsers built on it, Electron apps such as VS Code, Flatpak
  apps through the desktop portal) calls `org.freedesktop.FileManager1`, which
  `nordend-portal --file-manager1` serves once you have asked for it:
  - `nordend --set-file-manager` writes the service file in your own
    `~/.local/share/dbus-1/services`, which the session bus reads before the system's (where
    Thunar, Nautilus or Dolphin put theirs): never for everyone, as two system files for one name
    would be a conflict. It says when another file manager holds the name right now (Nordend
    answers once it exits, or after the next login) and when folders do not open in Nordend
    (`nordend-setup configure` sets that). `--unset-file-manager` removes the file, only if it is
    Nordend's.
  - The service answers at once (Firefox gives up after a second and opens the folder itself)
    and starts `nordend --reveal`: each item's folder with the item selected, one tab per folder,
    a folder shown selected in its parent; "properties" also opens the info pane's details. It
    leaves after 30 seconds without a call.
  - The caller's activation token brings the window to the front; Nordend now reads
    `XDG_ACTIVATION_TOKEN` at start whoever started it (a launcher, a dock), and takes it out of
    the environment so the programs it starts never reuse it.
- **`nordend --reveal PATH...`** (and `--properties PATH...`) do the same by hand.
- **`nordend trash:///`** opens the trash, also with `--activate`. DIR can be a `file://` address
  too, if it names no host or this computer. A folder whose name looks like an address needs `./` in
  front (`./trash:`).
- **Focusing a running window** (`nordend --activate [DIR]`, or `[window] activate_existing = true`
  in `config.toml`; kobzar's issue #217): instead of opening another window from a launcher or key
  shortcut, asks a running Nordend window over D-Bus (`org.freedesktop.Application` at
  `io.github._0rgl.Nordend`) to come to the front through xdg-activation. With `DIR`, opens it in a
  new tab (or switches to the tab already showing it; with 32 tabs open, the tab shown goes there);
  a missing folder is logged and only raises the window. When no window is running or the session bus is unavailable, opens a new window as
  usual. `--new-window` always opens a new window even when `activate_existing = true`. Normal
  windows queue for the bus name without blocking startup so closing the first window hands
  ownership to the next; `--pick`, `--reveal`, `--properties` and `--test-scene` never claim the
  name.

## Installing and updating

- **nordend-setup**, one POSIX shell script that installs Nordend's package or builds it:
  `install`, `update`, `check`, `configure`, `status`, `uninstall`; without a command it shows
  the state and asks what to do. It can be piped into `sh`: the answers then come from the
  terminal, and a download cut short runs nothing. Every command is shown before it runs,
  `--dry-run` only shows them, `--yes` answers for you.
  Colours from the terminal's own palette, none with `NO_COLOR` or off a terminal.
- **From a package:** on Fedora 44 and 45, Debian 13, Ubuntu 26.04 and 26.10, Arch and openSUSE
  Tumbleweed (x86_64) `install` takes the package from COPR or the Open Build Service. It
  adds the repository and checks the Open Build Service key's fingerprint before trusting it. The
  package manager updates Nordend from then on; `uninstall` gives the settings back and removes the
  package. `--source` builds instead.
- **The system:** the distribution from os-release (derivatives by `ID_LIKE`), its package
  manager (apt, dnf, pacman, zypper, xbps), the compiler (GCC 14+), CMake, Ninja, Git and the 17
  libraries; what is missing is installed with the exact command shown, after
  one question for sudo. Releases known too old (Ubuntu 24.04 and older and their derivatives, Debian
  before 13) are told so. On NixOS it shows the Nix commands and stops; on Void it also mentions the
  xbps-src template.
- **Installing:** the newest release's tag, cloned over HTTPS (`git clone --depth 1`), built in
  the cache and installed into `/usr/local` (or `~/.local`, or `--prefix`); `nordend.portal`
  copied to `/usr/share` for the file chooser, on request. A Nordend from a package is left to
  its package manager: the script stops. A record beside the install keeps the version, the
  commit and every file installed.
- **Updating:** `check` asks GitHub for the newest release's tag (nothing else; Nordend itself never
  goes online), `update` builds it with the same choices and removes the files the new version no
  longer has, or none when it could not write the new list (a full disk). The script runs from a
  copy of itself, so it can replace itself.
- **Settings:** `configure` makes Nordend the file chooser (`nordend --set-file-chooser`) and
  the folder opener (`xdg-mime`, remembering the one before) or gives them back, and says where
  to set a key for it; `uninstall` gives them back before removing the files.
- Tried in CI (`.github/workflows/setup.yml`, weekly too) on Debian 13, Ubuntu 26.04, Fedora 45,
  Arch and openSUSE Tumbleweed, from a bare container to installed, updated and removed; by hand
  on Void with GNOME and Plasma.
- **Open Build Service:** OBS pulls the release tarball and packaging files (RPM spec and Debian
  files) from the newest `v*` tag through its source services (`packaging/obs/_service`), and the
  release workflow only triggers a run. The `.dsc` template (`packaging/debian/nordend.dsc`) is
  kept in the OBS package beside `_service`, since `set_version` does not see files that
  `obs_scm` extracts; it is uploaded again when `Build-Depends` change. Before triggering
  `runservice`, the release workflow fetches the public `nordend.dsc` from OBS and checks that it
  matches `packaging/debian/nordend.dsc` (ignoring `Version:`), stopping with an error if the
  template in OBS is out of date.
- **Arch Linux:** a second OBS package, `nordend-arch`, builds `packaging/arch/PKGBUILD` from
  `main` (`packaging/obs/nordend-arch/_service`) into a signed pacman repository. It is separate
  because the PKGBUILD gets a release's checksum only after the tag, and two tarballs in one
  package stop the Debian builds. `download_files` does not see a PKGBUILD that `obs_scm`
  extracts, so it takes the tarball's address from the RPM spec. The `obs-arch` workflow triggers
  a run when the PKGBUILD changes on `main`. It skips the run while the spec is at
  another version, as during a release. In OBS `pkgrel` is the build number, so pacman also
  updates to rebuilds for new library versions; the `.so` dependencies keep a library from being
  updated before that.
- **musl** (#189): built and tested on Alpine edge in CI (the `musl` job). Programs, the
  preview helper, `--version` checks and `nordend --pick` start with `clone` (`CLONE_VM`,
  `CLONE_VFORK`) and `close_range` there, glibc's `posix_spawn` with `closefrom` elsewhere:
  either way the child gets the descriptors it is given and nothing else, default signals and
  none blocked. Names sort as in the C locale, since
  musl's locales have no collation; the memory report has no malloc counters.

## Always current

- **Live folders:** files created, removed, changed or renamed by any program show up at once
  (inotify). A thousand-file copy arrives in a few smooth updates, not a thousand.
- **File types exactly as GTK sees them:** the freedesktop shared-mime-info database, read by
  name first and by content only when needed (and only for what is on screen), without changing
  the file's access time (`O_NOATIME`, as GLib, for your own files). 0 differences from `gio` on
  about 4 750 files.
- **Live theme:** change the palette in Noctalia and Nordend follows instantly (with the
  `nordend` template enabled in Noctalia); elsewhere, switch
  the desktop between light and dark or pick another accent colour and Nordend follows too.

## Looks

- Its own icon: a folder with the Nordend's snowy summit, in one ice-blue hue
  (`share/icons/hicolor/scalable/apps/nordend.svg`, named after the app id), shown by docks,
  launchers and menus on any desktop.
- **The icon follows the accent:** Nordend writes its icon in the desktop's accent (Noctalia's
  primary colour, else GNOME's or Plasma's accent from the portal) to
  `~/.local/share/icons/hicolor/scalable/apps/nordend.svg`, which docks and launchers read before
  the installed one, and rewrites it when the accent changes, only when it changes. The three
  tones keep the ice icon's lightness and steps in OKLCH, with the accent's hue and chroma (held
  to what the icon can carry); the snow stays white. No accent, or `icon.follow_accent = false`:
  the copy is taken away (installed under `~/.local`, the ice icon is written back). An icon not
  written by Nordend at that path is never touched.
- Noctalia's colors and the same line icons as Noctalia (Tabler), tinted by the theme; camera
  raw files and darktable sidecars have their own icons. The icons are compiled into the
  program (a 14 KB subset of the official Tabler font), so they show on any desktop.
- Sharp at any scale: fractional scaling (1, 1.25, 1.5, 2…), boxes snapped to the pixel grid.
- Text shaped by HarfBuzz, with font fallback for accents, emoji and CJK. Your font family and
  monospace font come from `config.toml`, and so does the text size (`[font] size`, 13 by
  default): the whole interface grows or shrinks with it in proportion (rows, paddings, icons,
  the sidebar, Quick Look's text), as sharp as at a fractional scale, while the window's frame and
  shadow stay as they are; the lists' zoom goes on from there (0rgl's issue #15).
- **One header, as a modern file manager** (GNOME Files, Finder): Nordend asks the compositor
  to leave the title bar to it (xdg-decoration, client-side). The sidebar runs to the window's
  top; the path row is the header, with back and forward (dimmed when there is nowhere to go;
  they act on release over them), the path, and minimize (when the compositor can), maximize
  (restore when maximized) and close at the right, close red under the pointer. Its free space
  and the top of the sidebar move the window, a double click maximizes it, a right click opens
  the compositor's window menu, also maximized; never while a menu, a dialog or Quick Look is
  open. Its colour is the theme's header bar (GTK's `headerbar_bg_color`, else the content's).
  With two tabs or more, the tabs come under it. The window's edges and corners resize it, with
  the matching arrows (not when maximized, nor on an edge tiled against the screen). No "Nordend"
  title: the path says where you are. `[window] title_bar = "compositor"` keeps the compositor's
  title bar (the path back in its own row, back and forward first, at the next start; 0rgl's
  issue #40); a compositor that insists on its
  own bar has the last word, and one that draws none always gets Nordend's header.
- **Rounded corners and a shadow** around Nordend's own header, as GTK draws them (radius 12 px,
  `[window] corner_radius` from 0, square, to 24, live; a lighter shadow when the window is in the
  back): the window's surface is 24 px larger on every side, the window geometry tells the
  compositor where the window itself is, and the opaque region spares it blending the window. The
  10 px of shadow nearest the window resize it, as in GTK; the rest lets clicks through. None
  when maximized, fullscreen or tiled, nor under the compositor's title bar.
- **A see-through background** (`[window] background_opacity`, 0-1, live; by barrulus): the
  window's and the panels' backgrounds let the desktop through (and the compositor's blur, where
  it has one), while text, icons, thumbnails and overlays stay solid; the shadow never shows
  through the window. Opaque by default.
- Pointer shapes from the compositor's cursor theme (cursor-shape-v1): a resize arrow on every
  draggable edge, a hand on what a click acts on (the status bar's buttons, a transfer's ×, the
  path's crumbs, a disk's eject icon, "More details", the buttons of a question), the text cursor
  over a name being edited. Where the compositor has no cursor-shape-v1 (GNOME, weston), Nordend
  draws them itself from the xcursor theme (`XCURSOR_THEME`, `XCURSOR_SIZE`, sharp at any
  scale); `NORDEND_FORCE_XCURSOR=1` does so on any compositor.

## Fast, and measured

| What | Time |
|------|-----:|
| First entries of a 10 000-file folder (warm / cold cache) | 0.8 ms / 1.7 ms |
| The whole folder loaded and sorted (warm / cold) | 19.5 ms / 81 ms |
| A scrolling frame at 2880x1620 (columns / grid / details) | 0.26 / 0.30 / 0.36-0.50 ms |
| Sorting 10 000 entries by size, date or type | 1-3 ms |
| Quick Look of an ORF on screen (its thumbnail at once) | 80-117 ms, median about 102 (target 100) |
| Reading every installed app to choose one | 0.5 ms |
| Copying 342 photos, 3.1 GB, warm cache (Nordend / `cp -a`) | 1.39 s / 1.39 s |
| CPU while nothing moves | 0 |

A 4.26 MB binary (3.55 MB stripped) with 17 direct libraries; 24 MB of its own memory at start.
Pictures are decoded in `nordend-preview` processes, one for each file, whose memory is free once
the picture is made; thumbnails of files of 20 MiB or more are decoded at most two at a time (Quick Look never
waits for them), so a grid of 100 MP photos peaks at about 1.2 GB in the helpers instead of 4.4 GB
(binary measured 2026-11-14, memory 2026-11-13 and 2026-11-24).

## Settings

- **In your language:** English, Polish, German, French, Spanish, Portuguese, Italian, Swedish
  and Russian, taken from the desktop's language (`LANG`, `LC_MESSAGES`; `LANGUAGE` picks another
  one, `LANGUAGE=en` keeps English), menus, messages, dialogs and the shortcuts card alike. Only
  the active language's catalog is read, mapped from disk (about 50 KB); in English nothing is
  looked up at all. Numbers and dates are written as before.
- `~/.config/nordend/config.toml`: font family, monospace font, text size, double-click time and distance,
  the icon in the accent, the sidebar's folder tree, a view for each folder, and `[render] software`
  to draw on the CPU through Mesa (`llvmpipe`) ([example](config.example.toml)). Nordend never writes
  to `config.toml`; the settings panel saves its changes in `~/.config/nordend/settings.toml` beside
  it (read after `config.toml`, watched live, and removed by Reset all). `nordend --check-config`
  checks both files and reports each problem with its file name and line.
- **Settings panel** (the gear in the status bar, <kbd>Ctrl</kbd>+<kbd>,</kbd> or "Settings" in
  Ctrl+K; not in the file chooser): every scalar key of `config.toml` on one card, by section, with
  a search field over names, hints and keys. Each row has a switch, − and + with the key's step and
  bounds, a choice, a text field, or a colour swatch with its hex value (empty: the theme's). A
  change goes to `settings.toml` at once, written on a worker thread one change after another; −
  and + write once they stop for 300 ms. The change takes effect as an edit of the file would, and
  keys read only at start say "after restart". A key `settings.toml` sets has a dot and ↺, which
  gives it back to `config.toml`; Reset all asks, then removes `settings.toml`. While
  `settings.toml` or `config.toml` has a problem the card shows it, opens that file, and only Reset
  all changes anything. Changes still waiting are written when Nordend quits. Keys work as in
  Find Files: while you type they stay in the search (Space is a space, as in "per folder"; ←→,
  Home, End and Delete edit the text). Once ↑↓ or a click have picked a row, Space or Enter
  toggles it or edits its text, ←→ change its value, Home and End pick the first or last row and
  Delete gives it back to `config.toml`; typing goes back to the search, and Shift+Space is always
  a space. Enter always acts on the selected row; Esc clears the search and then closes. Closed,
  it keeps no copy of the files or its rows; start and frame time are the same as without it
  ([benchmarks](benchmarks.md)).
- **`nordend --help`** (`-h`) prints usage to standard output and exits 0; its options complete in
  bash, zsh and fish (installed with it; 0rgl's issue #39).
- `config.toml` and `settings.toml` are followed while Nordend runs: the double click, the text size
  and the icon change at once, the font families and `[render] software` at the next start (a change
  to `[render] software` is logged once); a broken `config.toml` keeps the settings in use, a broken
  `settings.toml` keeps `config.toml`'s values, with the problems in the log.
  When Nordend enables software rendering itself (`--software` or `[render] software = true`), programs
  launched from Nordend do not inherit `LIBGL_ALWAYS_SOFTWARE`; if the variable was already set in the
  environment before startup, it is left untouched.
- **`nordend --about`**: Nordend's version and commit, the distribution, the kernel, the
  desktop, the versions of Noctalia and Umbriel when they are running (asked of the very
  programs running, never of another copy) and the GPU (from a surfaceless OpenGL context,
  noting whether it is robust and, in software mode, where it came from), one
  "Label: value" line each, ready to paste into a bug report; and the engines found, with
  their programs.
- Colors follow the user's theme with nothing to set up, as GTK apps do: GTK's named colours
  (`@define-color`) from `~/.config/gtk-4.0/gtk.css`, else `gtk-3.0/gtk.css`, with what they
  import, read again live when any of those files changes (written by Noctalia's GTK theming,
  Stylix, matugen, or by hand). The window, view, sidebar, card, popover, text, accent and
  error colours go to the places that show them; the other levels are derived around them
  (OKLCH), text kept readable. Values as GTK writes them: `#hex`, `rgb()`/`rgba()`
  (translucent ones drawn over the window), references; computed ones (`shade()`, `alpha()`)
  are left out. GTK's folders are only read, never created. Without GTK colours, Nordend
  follows the desktop through the freedesktop portal (GNOME, Plasma): light or dark, and the
  accent colour for the selection, icons and links, with neutral surfaces and text kept
  readable (WCAG AA contrast, tested for 15 accents). Without a portal either, a built-in
  default palette is used. `~/.config/nordend/colors.toml` (every role by name, as the
  Noctalia palette names them) still overrides all of them, for whoever wants exact colours.
- **Remembered from one start to the next** (`~/.local/state/nordend/state.toml`, written by
  Nordend): the view, the details' order and column widths, hidden files shown or not, the
  sidebar and the info pane (shown, width, "More details"), the window's size and whether it was
  maximized; with `[view] per_folder`, the views of folders; with two tabs or more, the tabs (each one's folder, view, cursor and, in the columns,
  where they start) and which was shown, back when Nordend starts without a folder (Super+E;
  folders gone meanwhile are left out). With one tab, not the last folder: Nordend opens Home, or
  the folder given. Not the back/forward history. A broken file only means the defaults. With
  several windows open, each writes only what it changed, so a change made in one is not undone
  by another.

## Standards it follows

freedesktop thumbnails, shared-mime-info, MIME applications associations, Desktop Entry, XDG
base and user directories, GTK bookmarks; Wayland xdg-shell, xdg-decoration, fractional-scale,
viewporter, cursor-shape, xdg-activation, xdg-foreign and xdg-dialog; xdg-desktop-portal's
FileChooser and portals.conf; org.freedesktop.FileManager1; org.freedesktop.Application;
logind's inhibitor locks; Desktop Notifications.

## Next

0.22.2 is out (newer files on a share survive a move; deep folders with musl),
after 0.22.1 (photos in the colours of their ICC profile),
after 0.22.0 (HEIC and AVIF photos; TTF and OTF fonts in Quick Look; "Extract Here" on several
archives; a click on a notification that opens the result; zips and the first folder read faster;
Quick Look that keeps the photos shown last),
after 0.21.1 (commands in the trash, the question about a taken name and a drag act only on the
files that were chosen; `nordend-setup` installs the package where there is one),
after 0.21.0 (Ctrl+Z after Replace; an undo that was stopped can be finished; faster large folders;
notifications and no automatic sleep during long operations; folders that open while files are
dragged over them; SHA-256 in the info pane; a process for each previewed file),
after 0.20.0 (network shares and phones in the sidebar, through gvfs; Delete on a share asks first;
a file is not replaced through its short name on FAT),
after 0.19.5 (files written through gvfs and kio-fuse are checked; each trashed `.xmp` stays with
its own photo; a link does not replace the file it leads to; a memory limit for archives; shares
that stop answering no longer block jobs, the file chooser or the sidebar; search ignores case in
every alphabet),
after 0.19.2 (file commands act only on the file Quick Look shows; safer dropped moves, Replace
and disks in use; nine smaller fixes for copies, renames and archives),
after 0.19.1 (files no longer lost through a second path to the same folder, a change during a
move, Empty Trash, or edits to files opened from an archive; only copies to and from phones and
gvfs or kio-fuse folders; an option to open every tab in split view),
after 0.19.0 (a cancelled move between disks keeps its files; Find Files results as a folder; LUKS
disks; names FAT, exFAT and NTFS refuse; a tab bar that scrolls; alternating rows),
after 0.18.0 (a settings panel over a `settings.toml` overlay; Set Default Application; recovery
from GPU resets and a software rendering mode; texture sizes checked before upload; less memory
in Quick Look; archives on NFS, NTFS-3G and FUSE),
after 0.17.1 (globs in Find Files; video thumbnails from the shared cache; disks and systemd
mounts reconnect after the system bus comes back; oversized FileManager1 calls refused;
non-dumpable preview helpers),
after 0.17.0 (Nordend's own D-Bus client instead of sdbus-c++; `--activate` focuses the running
window; systemd `.mount` network shares guarded like fstab ones; rclone copies under the final
name; C++23 with GCC 14; the repository is now `0rgl/nordend`),
after 0.16.7 (thumbnails made before 0.16.6 no longer flash stretched in Quick Look),
after 0.16.6 (Quick Look switches pictures without a stretched thumbnail or a blank frame,
raw files included),
after 0.16.5 (documents, tables, rendered Markdown and PDF metadata in Quick Look; copy and
open the shown file from Quick Look; Ctrl+Alt+N for an empty file; a split view button in the
status bar), after 0.16.0 (split view; pause and per-job cancel of transfers on the operations card; quitting
while a transfer runs asks first; programs start without freezing the window, even from a share
that stops answering), after 0.15.1 (builds and runs on musl, from Redefa's issue #189; programs and the file picker
start with nothing of Nordend's but what they are given), after 0.15.0 (a share that stops answering no longer freezes the window; nothing is written
under an fstab mount point with nothing mounted; Shift+Delete and moves between disks leave disks
mounted inside a folder alone; a copy ends when its disk has it; scrollbars fade out when not in
use; `[syntax]` sets the code colours), after 0.14.2 (the sidebar's Devices section is Drives, with the file system first among the
disks; Go to Link Target in the menu of a symbolic link), after 0.14.1 (New File in a filtered file chooser can be named; whole labels on the Disk Usage
buttons; `nordend-setup` checks for `msgfmt`; packages for openSUSE Tumbleweed in the Open Build
Service), after 0.14.0 (built-in Disk Usage analyzer with Treemap and GPU Sunburst; parallel `getdents64`
folder measurement with SSD/HDD detection; SaveFile extension matching and appending; sidebar
used-space bars, bind-mount filtering, `x-gvfs-*` hints, hidden mount-root `lost+found` and
expanded FUSE classification), after 0.13.7 (`.tar.*` treated as one extension everywhere; Enter on an unchanged name gives it to the others; each rename field tracks its own outcome; darktable sidecars indexed once per folder and taken only for regular files; Unicode case folding in `plan_one_name()`; Compress and Create Link hidden in read-only folders), after 0.13.6 (F2 on several entries gives them one name in place, numbered only where extensions repeat; the batch rename card on Shift+F2; the cursor left where a band ends; fewer libraries for the file chooser's service), after 0.13.5 (pictures and text dropped from other programs saved as files; several entries renamed at once, with find and replace, regular expressions and numbering; Ctrl+Z keeps what was done while undoing; F2 changes only the case of a name on FAT and exFAT), after 0.13.0 (Nordend in eight languages; shortcuts on non-Latin layouts, from l7v2uj's issue #130; the menu's Paste for files copied in another window), after 0.12.0 (type the start of a name to jump to it; a view and an order for each folder, off by default; places and disks moved and hidden from the sidebar's menu), after 0.11.0 (21 MiB less video memory per window; the compositor told which part of each frame changed; copies of large files that keep the page cache; pictures prepared for the GPU on the workers; text layouts looked up without allocating), after 0.10.3 (thumbnails of large files two at a time, and stopped once they scroll out of view), after 0.10.2 (names in your language's order; thumbnails taken out of the cache with their files, and kept out for removable disks and named folders; 2 inotify instances per window; two windows keep each other's state; four safety fixes; Fedora packages in COPR), after 0.10.1 (Link Here, the path field from a click, the sidebar's order and hidden places; six safety fixes; the repository moved to 0rgl/nordend-fm, handed over by pankaspe), after 0.10.0 (Create Link, the sidebar's folder tree, Ctrl+L to type a path, Ctrl+S to select by pattern, from 0rgl's issues and pull requests; the file chooser's Open when the cursor's file went away, slutsaint's issue #52), after 0.9.5 (scripts of your own in the context menu, from HOkket's issue #26; Ctrl+Shift+I, Ctrl+Shift+T, shell completions, back and forward under the compositor's title bar, access times left alone, from 0rgl's issues and pull requests), after 0.9.1 (Find Files ranks names first and takes terms in any order, from stradus64's issue #25; AppImages with the static runtime start, Evergaster's issue #23; copy, cut and mouse selection in every text field, slutsaint's issue #24; pasting into a folder reached through a link, issue #27; the last two with 0rgl's pull requests), after 0.9.0 (archives: zip, tar and tar.gz browsed like folders by Nordend's own caged reader, looked at with Quick Look, extracted safely and made from the menu; `.iso` images mounted; from veinhusk's issue #13; an RPM spec from 0rgl), after 0.8.1 (a name with room drawn whole at any text size, from 0rgl's pull request), after 0.8.0 (copying about twice as fast: a folder's files on eight threads, close to fcp and
ahead of `cp`; merging folders asks about each taken file, and Ctrl+Z after a merge takes away
only what was copied; Shift+Escape stops a transfer), after 0.7.6 (programs and AppImages started with Enter, safely, "Allow Running as Program" and
a dot on what can run, from Evergaster's issue #17; "Show in Folder" opening Nordend, from 0rgl's
issue #16), after 0.7.5 (the text size in `config.toml`, from 0rgl's issue #15; actions of your own in the
context menu, `[[action]]`, from 0rgl's issue #14; a folder's size in the info pane, or several
selected), after 0.7.4 (small fixes: the developer tools answer `--help` and refuse unknown options; an
ordinary logout is no longer logged as an error), after 0.7.3 (scrollbars that widen under the
pointer and can be dragged; the shortcuts card scrolls in a low window, from llego's issue #12),
0.7.2 (nordend-setup: Nordend
installed, updated, set up and removed by one script on any distribution, tried in CI on
Debian, Ubuntu, Fedora, Arch and openSUSE), 0.7.1 (Quick Look and grid thumbnails faster: the image scaler rewritten, portrait
photos fitted to the screen; the sidebar's bookmarks renamed, pointed elsewhere and reordered,
from Evergaster's issue #10), after 0.7.0 (Nordend as the file chooser of other applications
through xdg-desktop-portal: opening, folders, filters, saving, `nordend --set-file-chooser`;
tried on Umbriel, GNOME and Plasma), 0.6.2 (Ctrl+Shift+C copies the folder's path; the terminal chosen in
`config.toml`; both from Evergaster's issue #9), 0.6.1 (rounded corners and a shadow around Nordend's header,
square on request; a see-through background by barrulus; a clean exit at logout), 0.6.0 (the colours of your GTK
theme, read live with nothing to set up; one header for the whole window), 0.5.1 (grid thumbnails up to 512 px, hardened builds, a Nix flake,
sorting by type for names with several types), 0.5.0 (text previews with syntax colours, selecting and
copying, logs from their end; the helper became the first engine), 0.4.0 (image previews read by Nordend's own code in caged
helpers: DNG, TIFF, raw previews and EXIF without exiv2), 0.3.1 (more raw previews), 0.3.0 (the
command palette, finding files, the icon in the accent), 0.2.0 (Sort By, tabs, zoom in the
lists) and the first release, 0.1.0. Then, roughly in this order: network shares in the
sidebar, other common formats, colour labels and ratings, a Quick Look for photographers, a
dual pane. See the README's
[What's next](../README.md#whats-next).
