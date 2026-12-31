<p align="center"><img src="data/nordend.svg" width="96" height="96" alt=""></p>

<h1 align="center">Nordend</h1>

<p align="center">
  <b>A native file manager for Wayland: fast, light and safe.</b><br>
  No GTK, no Qt, no GLib: C++23 straight on Wayland and OpenGL ES.<br>
  At home on any Wayland desktop.
</p>

<p align="center">
  <a href="https://github.com/0rgl/nordend/releases/tag/v0.22.0"><img src="https://img.shields.io/badge/release-v0.22.0-2a6a9e" alt="release v0.22.0"></a>
  <img src="https://img.shields.io/badge/C%2B%2B-23-00599C?logo=cplusplus&logoColor=white" alt="C++23">
  <img src="https://img.shields.io/badge/Wayland-native-FFBC00?logo=wayland&logoColor=black" alt="Wayland native">
  <img src="https://img.shields.io/badge/tests-1628%20%C2%B7%20ASan%20%C2%B7%20TSan-4B32C3" alt="1628 tests, ASan, TSan">
  <img src="https://img.shields.io/badge/fuzzed-17%20parsers-c0392b" alt="17 parsers fuzzed">
  <a href="https://github.com/0rgl/nordend/actions/workflows/ci.yml"><img src="https://github.com/0rgl/nordend/actions/workflows/ci.yml/badge.svg?branch=main" alt="CI"></a>
  <img src="https://img.shields.io/badge/license-MIT-3DA639" alt="MIT license">
</p>

<p align="center">
  <img src="docs/images/readme-tour.webp" alt="A tour of Nordend in a dark theme: the details table with the info pane, columns, the thumbnail grid, Quick Look on a photo and on Markdown, split view, the context menu, the command palette, Find Files and Go to Path" width="100%">
  <br>
  <sub>Nordend in thirteen screenshots, in the colours of the desktop's theme. More on the <a href="https://0rgl.github.io/nordend/">website</a>.</sub>
</p>

> [!NOTE]
> **Latest update · Nordend 0.22.0**
>
> **HEIC and AVIF photos, font previews, and several archives at once.** HEIC and AVIF photos and
> TTF and OTF fonts open in Quick Look. "Extract Here" works on several archives, and a click on a
> notification opens the folder with the result.
> [Install it](#install).

## Install

Nordend is young software. It was built with safety in mind, but some bugs may still occur. It
requires Linux with a Wayland compositor that supports xdg-shell and a GPU driver with OpenGL ES
3.0 support. It has been successfully tested on Hyprland, Umbriel, Niri, GNOME and Plasma.

**One command, for most distributions:**

```sh
curl -fsSL https://0rgl.github.io/nordend/setup | sh
```

It opens a small menu, where Enter installs Nordend. On current Fedora, Debian, Ubuntu, Arch and
openSUSE Tumbleweed you get a package that updates with the rest of your system. Elsewhere the script
builds the latest release from source. It shows every command before running it and asks before it
uses `sudo`. Run the same line again to change the settings or uninstall Nordend.

You can [read the script](scripts/nordend-setup) first. The sections below have the details, and the
steps for each distribution if you prefer to type them yourself.

<details>
<summary><b>What the script does</b>: nordend-setup, step by step</summary>

1. It checks your system and shows whether Nordend is already installed.
2. On Fedora 44 and 45, Debian 13, Ubuntu 26.04 and 26.10, Arch and openSUSE Tumbleweed (x86_64) it
   adds Nordend's package repository and installs the package. The Fedora package comes from COPR,
   the others from the Open Build Service. For those, the script checks the fingerprint of the
   repository's key before trusting it.
3. On other systems with apt, dnf, pacman, zypper or xbps it installs what the build needs, builds
   the latest release and installs it into `/usr/local` or `~/.local`. This needs GCC 14 or newer,
   so Ubuntu 24.04 and Linux Mint 22 cannot build Nordend, and the script says so.
4. It asks whether Nordend should be your file chooser and open folders.

The script can also take a command and options, for example to see what it would do, or to build
from source where there is a package:

```sh
curl -fsSL https://0rgl.github.io/nordend/setup | sh -s -- --dry-run install
curl -fsSL https://0rgl.github.io/nordend/setup | sh -s -- --source install
```

All of them are in [nordend-setup](#nordend-setup). Nordend itself never checks for updates: only
the script goes online for that, when you run it.

</details>

<details>
<summary><b>On Fedora</b>: packages from COPR, updated with dnf</summary>

Nordend's RPM is built in [COPR](https://copr.fedorainfracloud.org/coprs/0rgl0/nordend/),
Fedora's build service, from the spec in [`packaging/rpm`](packaging/rpm), for the Fedora
releases supported now (x86_64). Each release is built when it is published, its tests
included, and comes with `dnf upgrade`:

```sh
sudo dnf copr enable 0rgl0/nordend
sudo dnf install nordend
```

`nordend-heif`, installed along with `nordend`, reads HEIC and AVIF photos. HEIC also needs
`libheif-freeworld` from [RPM Fusion](https://rpmfusion.org/Configuration); dnf installs it too if
that repository is enabled.

The package puts `nordend`, its desktop entry and icon, the shell completions and the file
chooser's portal files under `/usr`, so Nordend can be the file chooser of other applications
(below) without another step.

</details>

<details>
<summary><b>On openSUSE Tumbleweed</b>: packages from the Open Build Service, updated with zypper</summary>

Nordend's RPM for openSUSE is built in the [Open Build Service](https://build.opensuse.org/package/show/home:0rgl:nordend/nordend)
project `home:0rgl:nordend`, from the same spec as Fedora's, for Tumbleweed (x86_64):

```sh
sudo zypper addrepo --refresh https://download.opensuse.org/repositories/home:0rgl:nordend/openSUSE_Tumbleweed/home:0rgl:nordend.repo
sudo zypper refresh
sudo zypper install nordend
```

zypper asks once to trust the project's signing key. Updates come with `sudo zypper dup`.

`nordend-heif`, installed along with `nordend`, reads AVIF photos. HEIC photos have no preview
there, because openSUSE's libheif has no libde265 decoder.

</details>

<details>
<summary><b>On Debian and Ubuntu</b>: packages from the Open Build Service, updated with apt</summary>

The Open Build Service project `home:0rgl:nordend` also builds Nordend for Debian 13 and
Ubuntu 26.04 and 26.10 (amd64), from the packaging in [`packaging/debian`](packaging/debian).
For Debian 13:

```sh
curl -fsSL https://download.opensuse.org/repositories/home:/0rgl:/nordend/Debian_13/Release.key | gpg --dearmor | sudo tee /etc/apt/keyrings/nordend.gpg > /dev/null
echo 'deb [signed-by=/etc/apt/keyrings/nordend.gpg] https://download.opensuse.org/repositories/home:/0rgl:/nordend/Debian_13/ /' | sudo tee /etc/apt/sources.list.d/nordend.list
sudo apt update
sudo apt install nordend
```

On Ubuntu, put `xUbuntu_26.04` or `xUbuntu_26.10` in place of `Debian_13` in both lines. The key
is trusted for this repository only. Updates come with `sudo apt upgrade`.

`nordend-heif`, installed along with `nordend`, reads HEIC and AVIF photos. It is a recommended
package, so `--no-install-recommends` leaves it out.

</details>

<details>
<summary><b>On Arch Linux</b>: packages from the Open Build Service, updated with pacman</summary>

The Open Build Service project `home:0rgl:nordend` builds Nordend for Arch (x86_64) from the
[`PKGBUILD`](packaging/arch/PKGBUILD), its tests included, and signs the packages and the
repository.

pacman only installs packages signed with a key it trusts, so add the project's key once.
Download it and look at its fingerprint:

```sh
curl -fLO https://download.opensuse.org/repositories/home:/0rgl:/nordend/Arch/x86_64/home_0rgl_nordend_Arch.key
gpg --show-keys home_0rgl_nordend_Arch.key
```

It should be `E9993D2FB39098EA9A685F8D2B0E9BFABFC6D0B6`. If it is, tell pacman to trust the key:

```sh
sudo pacman-key --add home_0rgl_nordend_Arch.key
sudo pacman-key --lsign-key E9993D2FB39098EA9A685F8D2B0E9BFABFC6D0B6
```

Then add the repository at the end of `/etc/pacman.conf`:

```ini
[home_0rgl_nordend_Arch]
SigLevel = Required
Server = https://download.opensuse.org/repositories/home:/0rgl:/nordend/Arch/$arch
```

And install Nordend:

```sh
sudo pacman -Syu nordend
```

Updates come with `sudo pacman -Syu`. If pacman says the key has expired,
download it and add it again.

</details>

<details>
<summary><b>On Void Linux</b>: a package built from its xbps-src template</summary>

Nordend comes with an xbps-src template in [`packaging/void`](packaging/void). It builds the
latest release into a package that puts `nordend`, its desktop entry and its icon under `/usr`:

```sh
# 1. void-packages, once (skip if you already have a checkout)
git clone --depth 1 https://github.com/void-linux/void-packages
cd void-packages
./xbps-src binary-bootstrap

# 2. Nordend's template, then the package
git clone --depth 1 https://github.com/0rgl/nordend /tmp/nordend
cp -r /tmp/nordend/packaging/void/nordend srcpkgs/
./xbps-src pkg nordend
sudo xbps-install -R hostdir/binpkgs nordend
```

The package is the latest release, **0.22.0**. What `main` gains after it comes with the next
release; to have it at once, build from source.

</details>

<details>
<summary><b>On NixOS and with Nix</b>: the nixpkgs package, or the flake</summary>

Nordend is in nixpkgs as `nordend` since 0.17.1, on the unstable channels (`nixos-unstable`,
`nixpkgs-unstable`); NixOS 26.11 and older do not have it. Hydra builds it, so it comes from the
binary cache.

```sh
nix run nixpkgs#nordend           # try it
nix profile add nixpkgs#nordend   # keep it (nix profile install in older Nix)
```

On NixOS following `nixos-unstable`, add `pkgs.nordend` to `environment.systemPackages`.

A new release reaches nixpkgs once the package there is updated, and the channel a few days
later. The flake in this repository has every release at once: [`flake.nix`](flake.nix), with
the package in [`packaging/nix`](packaging/nix). Nix builds it on your machine, in a few
minutes, its tests included. Since 0.5.1, for x86_64 Linux, tried on NixOS 26.05 with GNOME.

```sh
nix run github:0rgl/nordend           # try it
nix profile add github:0rgl/nordend   # keep it (nix profile install in older Nix)
```

In a NixOS configuration made with flakes:

```nix
# flake.nix: inputs
nordend.url = "github:0rgl/nordend";

# a module (with inputs passed in specialArgs)
nixpkgs.overlays = [ inputs.nordend.overlays.default ];
environment.systemPackages = [ pkgs.nordend ];
```

</details>

<details>
<summary><b>From source</b>: on any distribution, with CMake</summary>

On Void Linux the packages are these; on other distributions, `sh nordend-setup status` (above)
prints the command for yours:

```sh
sudo xbps-install -S cmake ninja pkgconf wayland-devel wayland-protocols \
    libxkbcommon-devel libglvnd-devel MesaLib-devel \
    harfbuzz-devel freetype-devel fontconfig-devel tomlplusplus-devel \
    libwebp-devel libjxl-devel pcre2-devel zlib-devel
git clone https://github.com/0rgl/nordend
cd nordend
cmake -B build -G Ninja
cmake --build build
./build/nordend            # your home folder, or ./build/nordend ~/Pictures
cmake --install build --prefix ~/.local --strip   # nordend, its desktop entry and icon
```

`libheif-devel` (`libheif-dev` on Alpine) is optional: with it Nordend also shows HEIC and AVIF
photos.

It builds with musl too (Alpine, since 0.15.1). There names sort as in the C locale, since musl's
locales have no collation.

```sh
sudo apk add build-base cmake samurai pkgconf gettext-dev linux-headers wayland-dev \
    wayland-protocols mesa-dev libxkbcommon-dev harfbuzz-dev freetype-dev fontconfig-dev \
    tomlplusplus-dev libwebp-dev libjxl-dev pcre2-dev zlib-dev
```

To have Nordend as the file chooser of other applications (below), install it under `/usr`
instead: `sudo cmake --install build --prefix /usr --strip`.

</details>

### nordend-setup

`nordend-setup` is the script behind the [one-line install](#install). When it builds Nordend from
source, it also installs itself beside `nordend`; with a package, run the one line again. Without a
command it shows where things stand and asks what to do, or name the command:

| Command | What it does |
|---|---|
| `status` | Your system (distribution, compiler, libraries) and Nordend: every copy on your PATH with its version and who installed it, whether it is the file chooser and opens folders. Changes nothing. |
| `check` | Asks GitHub for the newest release and compares it with the one installed. Installs nothing. |
| `update` | For a Nordend built from source: builds the newest release and installs it in place of the old one, with the same choices as the first install (where, and the file chooser's file); removes the files the new version no longer has. Your settings stay as they are. |
| `install` | The first install: the package where there is one, else a build from source into `/usr/local` or `~/.local`. Every command is shown, with one question for sudo. Then it offers `configure`. |
| `configure` | Makes Nordend the file chooser of other applications and the application that opens folders, or gives them back to what you had before; says where to set a key for it. |
| `uninstall` | Gives the file chooser and folders back, then removes the package, or every file it installed from source and only those. |

A new release, when Nordend was built from source:

```sh
nordend-setup check     # ✓ Nordend 0.22.0 is out: nordend-setup update
nordend-setup update    # builds and installs it; your settings stay
```

Options: `--dry-run` shows every command and runs none; `--yes` takes the recommended answer to
every question (for scripts); `--source` builds even where there is a package; `--prefix DIR` installs into DIR, or picks the install there;
`--no-color` (or `NO_COLOR`) for plain output; `--help` lists them all.

What it keeps: `share/nordend/install-record` (the version, the commit it was built from, where,
when) and `share/nordend/installed-files` (every file) beside the install; the application that
opened folders before, in `~/.local/state/nordend-setup/settings`; nothing else. It builds in
`~/.cache/nordend-setup` and empties it afterwards. Where a package manager or Nix already installed
Nordend, nordend-setup does not install a second copy.

## Fast and safe, measured

| Fast | Safe |
|---|---|
| **26 ms** to the first frame (warm start, headless Weston) | Files from outside are read in a **caged helper**: seccomp and landlock, no files, no network, no programs |
| A 10 000-file folder: first entries in **0.17 ms**, all in **6.0 ms** | A broken or hostile file costs **at most its preview** |
| Quick Look on a 3200x2400 photo in **52 ms** (raw ORF ~102 ms on earlier hardware) | **Nothing is ever overwritten** without asking, nothing half-copied under a real name |
| Copies **twice as fast as `cp`**, on eight threads | **17 parsers and the rename rules fuzzed**; every change tested under ASan and TSan |
| **10.1 MB**, **21 MB** of memory, **0 CPU** while nothing moves | Never goes online by itself; never runs a program you did not allow |

Nordend talks to the compositor directly, with **no toolkit at all**: text, icons, scrolling and
animations come from its own renderer. It follows your desktop's theme by itself, live, and can
be the Open and Save dialog of other applications. Each number below comes with the tool and
method behind it ([Speed](#speed)), and each safety guarantee with how it is kept
([Safety](#safety)).

## Contents

- [Install](#install) and [keep it current](#nordend-setup)
- [Features](#features)
- [Speed](#speed) · [Safety](#safety)
- [Setting it up](#setting-it-up): [folders and a key](#folders-and-a-key),
  [the file chooser](#as-the-file-chooser-of-other-applications), [colours](#colours),
  [configuration](#configuration)
- [Versions](#versions)
- [What's next](#whats-next)
- [Documentation](#documentation) · [Development](#development) · [License](#license)

## Features

**Browsing**
- Three views of the same folder: columns, a thumbnail grid, a details table
  (<kbd>Ctrl</kbd>+<kbd>1</kbd> <kbd>2</kbd> <kbd>3</kbd>); switching keeps your place and your
  selection; zoom; sort by name, size, date or type; a view and an order for each folder if
  you want them (`[view] per_folder = true`)
- Tabs (<kbd>Ctrl</kbd>+<kbd>T</kbd>, or a middle click on a folder), each with its folder, view
  and history, all back at the next start
- Split view (<kbd>F3</kbd>, or the button in the status bar): two folders side by side in a
  tab, <kbd>Tab</kbd> between them, files dragged from one to the other
- Command palette (<kbd>Ctrl</kbd>+<kbd>K</kbd>): every command, place and tab, fuzzy-matched
  (fzy), the recently used first
- Find files (<kbd>Ctrl</kbd>+<kbd>F</kbd>): fuzzy search of every file under the folder, first
  results in milliseconds even among 270 000; <kbd>Ctrl</kbd>+<kbd>Enter</kbd> opens the matching
  names as a folder, where you can sort, copy, move, rename and delete them
- Sidebar: places, GTK bookmarks (renamed, pointed elsewhere and reordered in place), disks
  through udisks2 (mount, unmount, eject, unlock and lock LUKS), places and disks reordered or
  hidden from their menu or `config.toml`, and a folder tree if you want one
  (`[sidebar] tree = true`)
- Network shares (Samba, SFTP, FTP, WebDAV, Nextcloud) through gvfs: opened from a bookmark, or by
  typing the address in <kbd>Ctrl</kbd>+<kbd>L</kbd>
- Phones and cameras plugged in over USB, through gvfs: open files on them and copy them to the
  computer
- Type a path (<kbd>Ctrl</kbd>+<kbd>L</kbd>): <kbd>Tab</kbd> completes folder names, red when
  nothing matches
- Type the start of a name in a folder and the cursor goes to it
- Info pane beside every view: preview, dates, EXIF, and a folder's size added up in parallel on
  workers as you stop on it (or several selected)
- Built-in **Disk Usage** analyzer ("Disk Usage…" in folder menus, sidebar or `Ctrl+K`):
  interactive **Treemap** and GPU-rendered **Sunburst** ring chart with drill-down, Open Folder and
  Move to Trash
- Folders follow changes on disk (inotify); history with <kbd>Alt</kbd>+<kbd>←</kbd>
  <kbd>→</kbd> and the mouse's side buttons
- Keyboard first, mouse always: <kbd>F1</kbd> lists every shortcut
- Settings panel (<kbd>Ctrl</kbd>+<kbd>,</kbd> or the gear in the status bar): every key of the
  config file with a switch, a stepper or a field, saved to its own `settings.toml`

**Photos and previews**
- Quick Look (<kbd>Space</kbd>): photos fill the window, raw files included; text files on a
  scrollable page with syntax colours, to select and copy; the arrows walk the folder;
  <kbd>Ctrl</kbd>+<kbd>C</kbd> copies the file shown and <kbd>Ctrl</kbd>+<kbd>O</kbd> opens it
- Documents in Quick Look: the text of Word, Writer, Excel, Calc, PowerPoint, Impress, EPUB and
  RTF files, CSV and TSV as tables, Markdown rendered (<kbd>Ctrl</kbd>+<kbd>U</kbd> for the
  source), and a PDF's title, author, pages and dates, all read by Nordend's own code
- Fonts in Quick Look: a specimen of a TTF or OTF file with its name, style and version
- Raw files: the previews cameras embed in ORF, CR2, NEF, ARW, RAF, RW2, SRW, DNG, 3FR, found by
  Nordend's own reader, upright and cropped to the shot; DNGs with only a small preview (Leica,
  drones) developed by Nordend itself, with the file's own colour; EXIF in the info pane
- Images: PNG, JPEG, GIF ([wuffs](https://github.com/google/wuffs), memory-safe by
  construction), WebP, JPEG XL; HEIC and AVIF through libheif, in a helper of their own, when Nordend
  is built with it; TIFF, PGM and PPM with Nordend's own readers, checked pixel for
  pixel against libtiff and fuzzed; thumbnails in the shared freedesktop cache, removed with
  their files, and kept out of it for removable disks and the folders you name
  (`[thumbnails] skip`)
- darktable sidecars travel with their photo through every rename, copy, move and trip to the
  trash

**Files**
- Copy and move with progress and conflict questions, a folder's files on eight threads
  (nearly twice as fast as `cp`), merging folders asking about each taken file; rename, new
  folder, empty file (<kbd>Ctrl</kbd>+<kbd>Alt</kbd>+<kbd>N</kbd>) or file from templates, undo
  and redo (<kbd>Ctrl</kbd>+<kbd>Z</kbd>), a real freedesktop trash with restore, delete
  permanently
- An operations card: pause and resume transfers, cancel any queued one on its own; quitting
  while one runs asks first
- Drag and drop within Nordend and with other apps (pictures and text dropped from a browser
  become files); rubber-band selection; the system clipboard
- Symbolic links from the menu ("Create Link"), never made over anything; undo sends them to the
  trash, never what they lead to
- Renaming several files at once: F2 gives them one name, numbered only where extensions repeat;
  Shift+F2 opens batch renaming, which finds and replaces (plain text or a regular expression)
  and numbers them, every new name and every conflict shown before anything moves, undone in
  one step
- Actions of your own in the context menu (`[[action]]` in `config.toml`, like Thunar's custom
  actions): a name, a command, and which files they fit
- Archives: zip, tar, tar.gz and .gz open like folders (read by Nordend's own code in the caged
  helper), with Quick Look on what they hold and the files inside; extract with
  <kbd>Ctrl</kbd>+<kbd>C</kbd> <kbd>Ctrl</kbd>+<kbd>V</kbd> or "Extract Here", also for several at
  once (nothing can land outside the folder chosen, nothing is overwritten, archive bombs are asked
  about); make .zip or .tar.gz from the menu; disc images (`.iso`) mount with <kbd>Enter</kbd>
- Programs and AppImages start with <kbd>Enter</kbd>; "Allow Running as Program" from the menu,
  asked first when they may not run yet, never a script, and a small dot marks what can run

**On your desktop**
- The file chooser of other applications (the desktop portal's): open and save with Nordend's
  views, thumbnails and Quick Look, the application's filters and choices
- "Show in Folder" from browsers and other apps opens Nordend with the file selected
- Default applications and "Open With", resolved exactly as GLib does; a terminal in any folder
  (<kbd>F4</kbd>), the one you choose in `config.toml`
- Your theme's colours, live (Noctalia, Stylix, matugen, a hand-made `gtk.css`), or the
  desktop's light/dark style and accent (GNOME, Plasma); the icon follows the accent; fractional
  scaling; one header with the sidebar to the top, the path and the window's buttons
- Remembers views, order, tabs and window size; a short `config.toml`, reloaded live, the text
  size included (the whole interface follows it)

Everything it does, area by area: [docs/features.md](docs/features.md).

<a id="numbers"></a>

## Speed

| | |
|---|---|
| Binary | **12.3 MB** (10.3 MB stripped), x86-64 (Fedora 45, GCC 16); the decoders and the text and archive readers in `nordend-preview`, 1.78 MB, a separate caged helper; HEIC and AVIF in `nordend-heif`, 0.26 MB; the file chooser's service `nordend-portal`, 2.36 MB, started only when an application asks |
| Libraries | 16 direct (the helper 8, the service 6); no GTK, no Qt, no GLib |
| Code | about 141 000 lines of C++, 93 000 of tests (1628 test cases, under ASan and TSan too) |
| Memory | **21 MB** of its own at start (21.2 MB anonymous); pictures are decoded in processes of their own, whose memory is free as soon as each one is done |
| Idle | **0 CPU**: nothing is drawn while nothing moves |

The design's four targets (Ryzen 7 9800X3D, RX 9070 XT, Samsung 9100 PRO NVMe, Fedora 45
container, measured on 2026-12-02 unless noted):

| Target | Measured |
|--------|---------:|
| Cold start to the first frame on screen: < 150 ms | warm **25.9 ms** in headless Weston (first draw **19.6 ms**); **128 ms** cold / **76 ms** warm on earlier hardware (2026-11-01 / 11-13) |
| A 10 000-file folder: first frame < 50 ms | first entries in **0.17 ms**, all in **6.0 ms** |
| Quick Look of a photo: < 100 ms | **52 ms** at 1440p (**57 ms** at 4K) for a 3200x2400 JPEG (**43 ms** in the helper); raw ORF median **~102 ms** on earlier hardware (2026-11-14) |
| Scrolling with no dropped frame | median **0.18-0.31 ms**, worst frame **2.2 ms** (Details 1440p) / **3.5 ms** (Columns 4K), under 6.06 ms at 165 Hz |

Copying on eight threads (2026-12-02, ext4 on Samsung 9100 PRO, warm page cache): 10 000 small
files (95 MB) in **0.062 s** vs `cp` **0.140 s** (2.26x faster); a 4.2 GiB mixed tree in
**0.231 s** vs `cp` **0.462 s** (2.00x faster). Earlier comparison against other tools (Ryzen 7
5700G, SATA SSD): folders keep their dates, and a cancelled copy leaves nothing behind.

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/chart-copy-dark.svg">
  <img alt="Copying 10 000 small files from the disk: Nordend 1.26 s, fcp 1.09, xcp 1.63, cp 2.04. A 4.3 GB tree already in the page cache: Nordend 3.49 s, fcp 3.40, xcp 4.00, cp 6.6." src="docs/images/chart-copy-light.svg" width="760">
</picture>

Raw photos are read by Nordend's own code, in a caged helper; exiv2 stays as the reference in
the tests, which check the same previews on every sample.

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/chart-raw-dark.svg">
  <img alt="Finding a raw photo's thumbnail, exiv2 against Nordend: OM System ORF 3.45 against 0.03 ms, Nikon NEF 2.46 against 0.14, Sony ARW 3.31 against 0.21, Fujifilm RAF 3.56 against 0.38, Panasonic RW2 2.21 against 0.04, DJI DNG 1.87 against 0.03." src="docs/images/chart-raw-light.svg" width="760">
</picture>

Every measurement and its method is in [docs/benchmarks.md](docs/benchmarks.md).

## Safety

A file from outside is opened by Nordend and read only in the caged helper:

```mermaid
flowchart LR
  files([Files from outside]) -->|an open file, nothing else| cage
  subgraph cage [nordend-preview, caged]
    readers[Nordend's own readers<br>raws, TIFF, DNG, archives, text]
  end
  cage -->|sealed memory: pixels, text| ui
  subgraph ui [nordend]
    renderer[Its own renderer<br>Wayland + OpenGL ES] --- workers[Workers<br>listing, copying, thumbnails]
  end
  apps([Other applications]) -->|desktop portal| portal[nordend-portal<br>file chooser]
  portal --> ui
```

- **Untrusted files never reach the main program.** Photos, raw files, texts, documents and
  archives are read by `nordend-preview`, a separate helper caged by Nordend: seccomp lets
  through only the system calls it needs (opening a file is refused, and no memory can be made
  executable), landlock closes the file system, rlimits cap its memory, and `PR_SET_DUMPABLE`
  marks it non-dumpable so crashes skip core dumps and same-user processes cannot attach with
  `ptrace`. Each file is read by a process of its own, which ends after its one answer, so a file
  that takes it over cannot see the next one. It gets an open file and gives back sealed memory.
  HEIC and AVIF photos go to `nordend-heif`, a second helper in the same cage, so libheif is loaded
  for them only.
  If a file breaks it, only that preview is missing, and Nordend goes on.
- **Our own readers, fuzzed.** TIFF, DNG, the raw containers, lossless JPEG, archives, text,
  documents, Markdown and PDF are Nordend's own code, run under libFuzzer whenever one of them
  changes and again before the release that brings the change; real
  findings stay in the tests. PNG, JPEG and GIF go through
  [wuffs](https://github.com/google/wuffs), memory-safe by construction. Fonts are read by FreeType,
  in the same cage and under the same fuzzer.
- **The GPU never sees a file from outside.** Only Nordend's own shaders run on the GPU, and the
  only pixels it gets have come through the caged `nordend-preview` helper and a size check
  before upload. Where the driver supports it, the GL context survives a GPU reset: Nordend
  rebuilds it instead of leaving a broken window. Without a working GPU, or when its driver
  misbehaves, `nordend --software` (or `software = true` under `[render]` in `config.toml`)
  draws with Mesa's CPU renderer, llvmpipe. That renderer runs inside the Nordend process, so it
  is a fallback for a missing or faulty GPU, not an extra layer of isolation.
- **Nothing is overwritten.** Renames use `RENAME_NOREPLACE`; copies are written under a hidden
  name and appear only when complete (on an rclone mount, under their own name, never renamed or
  replaced); extracting an archive can never write outside the folder you
  chose, and archive bombs are asked about.
- **Nothing runs by surprise.** Enter on a script opens it as text; a program that may not run yet
  is asked about first.
- **Nothing goes online by itself.** Nordend makes no network connection of its own. gvfs connects
  to a network share when you open it.
- **Checked on every change:** the tests run in CI with GCC, clang and ASan + UBSan; TSan and
  clang-tidy before every merge; the parsers under the fuzzer before a release.

To report a security problem, see [SECURITY.md](SECURITY.md).

## Setting it up

With nordend-setup, `nordend-setup configure` does the first two for you.

### Folders and a key

Make Nordend the default for folders (`xdg-open`, and every "Show in Folder" without the
service below) and give it a key:

```sh
xdg-mime default nordend.desktop inode/directory
```

```lua
-- Hyprland's hyprland.lua (0.57)
hl.bind("SUPER + E", hl.dsp.exec_cmd("nordend"))
```

```toml
# Umbriel's config.toml; other compositors have their own way
"Mod+E" = { action = "spawn nordend", repeat = false }
```

To focus an already open window from the shortcut instead of opening a new one, run
`nordend --activate` (or set `activate_existing = true` under `[window]` in `config.toml`, with
`nordend --new-window` to open a separate window).

### "Show in Folder"

Browsers (Firefox, Chromium and those built on it), Electron apps and Flatpak apps ask the
desktop's file manager to show a download selected in its folder. To have Nordend answer, once:

```sh
nordend --set-file-manager     # --unset-file-manager gives it back
```

It writes a D-Bus service file in your own `~/.local/share/dbus-1/services`, which the session
bus prefers to the system's (Thunar's, Nautilus's), and tells you when another file manager holds
the name right now (Nordend takes over once it exits, or at the next login).

### As the file chooser of other applications

Nordend can be the Open and Save dialog of other applications, through the desktop portal. It
needs Nordend's `nordend.portal` under `/usr/share` (the Void package installs it; nordend-setup
copies it there), because xdg-desktop-portal looks for its backends only there. Then choose it
for your desktop, once:

```sh
nordend --set-file-chooser     # then log out and in again
```

It adds one line to your `~/.config/xdg-desktop-portal/<desktop>-portals.conf`, keeping the
desktop's other portals; `nordend --unset-file-chooser` takes it out again. Flatpak applications
use the portal by themselves; others only when asked:

- Firefox: `widget.use-xdg-desktop-portal.file-picker` set to `1` in `about:config`
- GTK 4 applications: `GDK_DEBUG=portals` in the session's environment (GTK 3: `GTK_USE_PORTAL=1`)
- Qt applications: `QT_QPA_PLATFORMTHEME=xdgdesktopportal`

### Colours

Nothing to set up: Nordend follows your theme by itself, as GTK apps such as Thunar do. It
reads the colours of your GTK settings (`~/.config/gtk-4.0/gtk.css`, else `gtk-3.0`, and what
they import) and changes with them, live. Whatever themes GTK writes them there: on Noctalia,
its GTK theming (the built-in `gtk4` and `gtk3` templates); Stylix, matugen, or your own
`gtk.css`. Without them, Nordend takes the desktop's light or dark style and accent, where its
portal offers them (GNOME, Plasma), else its own default palette.

### Configuration

Every key, with its default, is in [docs/config.example.toml](docs/config.example.toml): copy it
to `~/.config/nordend/config.toml`; `nordend --check-config` reports any problem in `config.toml`
and in the optional `settings.toml` overlay beside it (where the settings panel keeps its changes
without touching `config.toml`). The command
line: `nordend [DIR]`, `--activate`, `--new-window`, `--config FILE`, `--software`, `--version`,
`--about` (what Nordend runs on, for a bug report), and `--set-file-chooser` /
`--unset-file-chooser`.

## Versions

The latest three; every release is in [CHANGELOG.md](CHANGELOG.md):

| Version | What it brought |
|---|---|
| [0.22.0](https://github.com/0rgl/nordend/releases/tag/v0.22.0), 2026-12-31 | HEIC and AVIF photos in thumbnails, Quick Look and the info pane, by novakr12 (#362, #368, #372), from their #358; TTF and OTF fonts in Quick Look, by yugaaank (#349), from their #307; "Extract Here" on several archives (#366); a zip of 10,000 entries listed in 0.9 ms instead of 6.6 ms (#365); a click on a notification opens the folder with the result (#367); a folder of 10,000 files on screen 28 ms after the start instead of 45 ms (#363); Quick Look keeps the photos it showed last (#375) |
| [0.21.1](https://github.com/0rgl/nordend/releases/tag/v0.21.1), 2026-12-29 | Shift+Delete and Restore in the trash no longer take another file of the same name; the question about a taken name waits until you finish typing or answer "Delete permanently?"; a drag takes the file that was pressed; files that arrive leave your selection alone; `nordend-setup update` keeps the new Nordend when the disk is full (#355); `nordend-setup` installs the package where there is one, and runs from a pipe (#352) |
| [0.21.0](https://github.com/0rgl/nordend/releases/tag/v0.21.0), 2026-12-29 | Ctrl+Z brings back a file replaced by a copy, a move, a link or a restore (#344), and an undo that was stopped can be finished (#348); a folder of 100,000 files is listed in 33 ms instead of 91 ms (#342); the computer stays awake during long operations, and a notification says that they ended (#343); folders open while files are dragged over them, and the info pane calculates SHA-256 (#345); each previewed file is read by a process of its own (#347) |

## What's next

Nordend stays a native C++ file manager without GTK or Qt, at home on any Wayland desktop. A new
feature goes in only if Nordend stays as light, safe and fast as it is. Coming, roughly in this
order:

- **Previews, one family at a time**: other common formats one by one (SVG, audio tags);
  more archive formats (7z, xz, zstd)
- Colour labels and star ratings of your own, not tied to any raw editor
- A Quick Look for photographers: 100 % zoom, EXIF, histogram, comparison
- More languages; plugins in Luau (one system, each plugin caged, for things outside Nordend
  such as local AI search)

## Documentation

[Features](docs/features.md) ·
[Changelog](CHANGELOG.md) ·
[Devlog](docs/devlog.md) ·
[Benchmarks](docs/benchmarks.md) ·
[Compatibility](docs/compatibility.md) ·
[Upstream bug log](docs/buglog.md)

## Development

Contributions are welcome: bug reports, fixes, and features after a short discussion in an issue.
See [CONTRIBUTING.md](CONTRIBUTING.md).

Nordend is copiloted by **Claude Code Opus** (Anthropic), which assists with code writing, code analysis,
bug hunting, testing and documentation. Design decisions, testing on real hardware and every release
are the author's. Step numbers in code comments ("ROADMAP 6.3") refer to the internal roadmap.

## License

[MIT](LICENSE). Third-party code and data (the wuffs decoder, the Tabler icons, fzy, Noctalia's
default palette, and algorithms/shaders adapted from Luciole) are listed in
[THIRD_PARTY.md](THIRD_PARTY.md).

---

<p align="center">
  Originally created by <a href="https://github.com/pankaspe">pankaspe</a>, who handed the project and this repository over to <a href="https://github.com/0rgl">0rgl</a> in November 2026.<br>
  0rgl has maintained Nordend since then.
</p>
