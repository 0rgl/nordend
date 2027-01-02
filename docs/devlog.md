# Devlog

Work log, newest first. Each entry: what was done, decisions, measurements, open points.

---

## 2027-01-02 — Tests that do not depend on the disk or its timing

**Done**
- The disk usage test compares folders with different numbers of files. It used to compare two new
  files, and some file systems report 512 bytes for both right after writing. That stopped the
  nixpkgs build of 0.17.1.
- Three Quick Look tests wait until the folder shows the file they rewrote. One of them failed in 11
  of 300 runs on a busy computer.

---

## 2027-01-02 — One more check before a direct delete on a share

**Done**
- A moved file on a share gets a hidden name and is checked before it is deleted (#386). When the
  server refuses that name, the file is deleted directly. It is now compared with the copied one
  first, and a changed file stays and is reported.
- The usual way, when the server accepts the name, sends no more requests than before.

**Open**
- Between this comparison and the delete there is still a short moment in which a newer version can
  be lost. Without the hidden name it cannot be closed.

---

## 2027-01-02 — One paste while Ctrl+V is held

**Done**
- Holding Ctrl+V with a picture or text in the clipboard saved it again on every key repeat, and
  Ctrl+Z took back only the last file. The repeats are ignored now, except in text fields.

---

## 2027-01-02 — Retry for files that failed

**Done**
- After a copy or a move with errors, the operations card and Ctrl+K can retry only what failed. The
  engine keeps the source and the target of each file, link or folder that did not arrive, up to
  10,000.
- A retry is made of normal transfer requests with paths relative to the original source, so the
  checks for links and other disks apply to it too.
- If a sidecar arrived without its photo, the retry leaves the sidecar in the target alone.
- A folder that could not be read is no longer left empty in the target.
- As before, a new folder that arrived with errors is not undone by Ctrl+Z. After a retry, Ctrl+Z
  takes back only the retried files in it.
- A retry with files from many folders is one operation with one entry in the card. Its parts run
  one after another, and a stop ends all of them.
- Ctrl+Z waits for a retry of the operation it would undo. The button goes away only after the
  operation is fully undone.
- New Folder with Selection has no retry, because the new folder can be renamed at once and the
  noted targets would be wrong.

**Open**
- A pause set while the last file of a folder is being copied can end when the retry goes on to the
  next folder. Extracting several archives does the same.
- If one target folder is gone, the message names only that folder and not the files that arrived
  in the others.
- The notification at the end can open the main target folder instead of the one with the files.
- Ctrl+Shift+Z during a retry, or a retry that ends while an older operation is being undone, can
  leave only the retried files for Ctrl+Z.

---

## 2027-01-02 — The trash from the command line

**Done**
- `nordend trash:///` opens the trash, also with `--activate` and D-Bus `Open`. A longer address,
  such as that of one file in the trash, opens the whole trash.
- `file://` addresses with this computer's own name count as local on the command line, in Ctrl+L,
  in the clipboard and in drops. `ls --hyperlink` prints them that way.
- The desktop file does not register `trash:`. If it did, installing Nordend could take the trash
  over on desktops that have their own.

---

## 2027-01-02 — Very long selections

**Done**
- Opening tens of thousands of files with one application failed, because their paths did not fit in
  one command line. The list is now halved until each part fits, and the application starts once for
  each part.
- The limit is computed as the kernel does it, a quarter of the stack limit, less 16 KiB. musl's
  `sysconf(_SC_ARG_MAX)` always answers 128 KiB, which would split ordinary selections.
- Custom actions are not split. A command that creates one archive would create several.

---

## 2027-01-01 — Pictures in .kra and .ora files

**Done**
- `.kra`, `.krz` and `.ora` files have thumbnails and open in Quick Look. They are ZIP files that
  hold a finished PNG, and `nordend-preview` reads it with the ZIP and PNG readers it already has.
- Nordend reads the list of entries, the PNG it shows and the size of the full picture, so a large
  file on a share costs little.
- After a read error on the full picture the small one is not used in its place. That thumbnail would
  be saved and stay blurred until the file changed.

---

## 2027-01-01 — New Folder with Selection

**Done**
- New Folder with Selection, in the context menu and in Ctrl+K, makes a folder, moves the selection
  into it and opens the name field. The move goes through the transfer queue like any other.
- The first name given there is part of the same operation, so one Ctrl+Z undoes all of it. The
  folder is removed with `rmdir`, which fails when anything is left in it.
- The move may have to wait in the queue. When something else was selected meanwhile, the name field
  stays closed, so it does not take the keyboard.

---

## 2027-01-01 — Copy and move to the other pane

**Done**
- Copy to Other Pane and Move to Other Pane, in the context menu and in Ctrl+K, send the selection
  to the folder in the other pane. They use the same code as a drop, so archives, search results
  and phones work the same.
- The files go to the folder shown when the menu opens, even if the other pane changes folder
  before the choice.
- They have no shortcut.

---

## 2027-01-01 — Paths in any case

**Done**
- Tab in Ctrl+L falls back to folders that match in any case when none matches exactly, and the
  field no longer turns red for them. Names are compared by folded Unicode characters, so letters
  whose two cases take a different number of bytes work too.
- Files still have to be typed in their exact case, because Enter opens only a path that exists.

---

## 2027-01-01 — Pictures and text from the clipboard

**Done**
- Ctrl+V and the menu's Paste save a picture or text copied in another program as a new file. They
  used to say that the clipboard holds no files. The worker that saves drops reads the clipboard's
  pipe too, with the same size and time limits and the same check of a picture's bytes.
- A clipboard marked with `x-kde-passwordManagerHint` is refused without reading it, and so is such
  a drop, so the password is not written to disk.
- Files copied out of an archive carry the mark that drags out of one already had. Without it,
  another window would have saved their paths as "Pasted text.txt".

---

## 2027-01-01 — Digits on AZERTY and the keypad without Num Lock

**Done**
- Ctrl+1, 2, 3 and 0 and Alt+1 to 9 did nothing on layouts that give digits only with Shift (French,
  Belgian, Czech, Slovak). When the key's own symbol matches no shortcut, the digit on its Shift
  level is now tried. Ctrl with the 1 key still zooms in on a Czech layout, where that key is `+`.
- Without Num Lock the keypad's arrows, Home, End, Page Up, Page Down and Insert did nothing. They
  are now read as the plain keys, in one place for views, dialogs and text fields.
- Only a Ctrl or Alt event with such a digit is copied. Every other one is passed on as it is, since
  its text can be a character of a password, which is wiped from memory after use.

---

## 2027-01-01 — A moved file is set aside before it is deleted

**Done**
- A move off a network share checked each original and then deleted it, so a file saved from another
  computer between the two was lost: 2 to 6 of about 200 loose files when all of them were saved
  during the move. The original now gets a hidden name in its folder, is checked again and only then
  deleted. A changed file goes back under its name, or a numbered one when another file has taken it.
- sshfs answered the first check from its own cache, so moving a folder off it lost about 200 of 400
  newer files. The new name makes it ask the server.
- This applies to NFS, Samba and sshfs. Local disks get no extra system call.
- Tested on NFSv3, NFSv4.2, Samba and sshfs in a virtual machine: no newer file lost. With a network
  error put into every step in turn, no copy was lost either.
- On NFS this takes three more requests per file (LOOKUP, RENAME, GETATTR). Moving 2,000 small files
  from a server on the same machine takes 0.9 s instead of 0.4 s on NFSv3, 1.2 s instead of 0.5 s on
  NFSv4.2, 5.8 s instead of 4.0 s on Samba and 2.1 s instead of 0.7 s on sshfs.

**Open**
- When the connection breaks in the middle, an original can keep its hidden name
  (`.nordend-rename-` and eight characters). The error names it, and its copy is complete.
- A program that keeps a file open can still write to it between the second check and the delete.

---

## 2026-12-31 — Nordend 0.22.2

**Done**
- 0.22.2 released: newer files on NFS and Samba shares are no longer deleted by a move (#382), and
  very deep folders no longer crash Nordend with musl (#383).
- Version, spec, Debian changelog, nordend-setup, README, CHANGELOG and features.md updated.

---

## 2026-12-31 — Newer files on a share, deep folders with musl

**Done**
- A move between disks deletes a source file only if it is still the one that was copied. On a
  network share the kernel could answer from its attribute cache, so a file saved from another
  computer during the move was deleted. The check now uses `statx` with `AT_STATX_FORCE_SYNC`,
  which asks the server. In a test that saved 400 files again halfway through a move, about 200
  newer versions were lost on NFSv3, NFSv4.2 and Samba. Now none are.
- This costs one more request per file. Moving 10,000 small files off an NFS server on the same
  machine takes 1.6 to 2.0 s, up from 1.2 to 1.7 s. Local disks are as fast as before.
- musl gives a thread 128 KiB of stack, which overflowed when merging folders about 40 levels
  deep, copying or moving about 130 levels, or deleting about 180. `nordend` is now linked with an
  8 MiB `stack-size`. musl uses it for new threads, glibc ignores it, and memory use is the same.

**Open**
- A file saved in the instant between the check and the delete can still be lost.

---

## 2026-12-31 — Nordend 0.22.1

**Done**
- 0.22.1 released: photos in the colours of their ICC profile (#374), a clearer description of Run
  programs (#378) and the AVIF decoder in the openSUSE build (#379).
- Version, spec, Debian changelog, nordend-setup, README, CHANGELOG and features.md updated.

---

## 2026-12-31 — Photos in the colours of their profile

**Done**
- Photos with an ICC profile are converted to sRGB, by novakr12 (#374). They used to be drawn as if
  they were sRGB already, so Display P3 and Adobe RGB photos looked dull.
- The profile reader is Nordend's own and runs in the cage. A preview stored in a HEIC or AVIF uses
  its own profile, or the photo's when it has none.
- Compared with Little CMS, the colours of Display P3, Adobe RGB, ProPhoto and Rec. 2020 differ by
  at most 1 of 255. A thumbnail takes 0.7 ms longer, a 2880x2160 picture about 19 ms.

**Open**
- `nclx` in AVIF and `cICP` in PNG without an ICC profile, and HDR.

---

## 2026-12-31 — What Enter does with Run programs off

**Done**
- The description of the setting said only that Enter runs programs and AppImages. With it off,
  Enter opens them in the default application, often an AppImage manager, which looked as if the
  setting did nothing. The settings panel now says so in all eight languages, and so do
  config.example.toml and features.md.

---

## 2026-12-31 — Nordend 0.22.0

**Done**
- 0.22.0 released: HEIC and AVIF photos (#362, #368, #372, #375), font previews (#349), "Extract
  Here" on several archives (#366), a click on the notification (#367), zips listed from their
  directory (#365), a faster start (#363) and fixes (#371, #373).
- Fedora, openSUSE, Debian and Ubuntu get a `nordend-heif` package.
- Version, spec, Debian changelog, nordend-setup, README, CHANGELOG and features.md updated.

**Next**
- 0.22.1: photos in the colours of their ICC profile (#374).

---

## 2026-12-31 — HEIC photos with less processor work

**Done**
- Thumbnails of HEIC and AVIF photos use the small picture stored in the file when it is large
  enough and looks like the photo, by novakr12 (#372).
- Quick Look keeps the last eight photos it showed, up to 256 MiB, until it is closed. Going back to
  one of them decodes nothing.
- The photos next to the shown one are loaded only once it is ready.
- When photos pass quickly, Quick Look shows their thumbnails and decodes the full photo 120 ms
  after the last key press.
- The info pane makes no thumbnail while Quick Look covers it.
- `nordend-heif` decodes the photo shown in Quick Look on up to four threads. A photo made of tiles,
  as phones store them, has several tiles decoded at once. One without tiles is split by libde265
  itself.
- A smaller thumbnail is made from a larger one that is in the cache and up to date, for every
  format.
- The number of HEIC and AVIF photos decoded at once is at most half the number of processor
  threads, and never more than four.
- The process that reads the photo may start threads of its own. The filter lets `clone` through
  only with the exact flags glibc and musl use for a thread, and `clone3` fails with ENOSYS.
  `nordend-preview` has the same filter as before.
- The number of cores is read, and one empty thread started and ended, before the cage closes. Both
  need system calls that the cage does not allow.

**Measured** (Ryzen 7 9800X3D)

| Quick Look, 12 MP HEIC photos | processor time before | after |
|---|---|---|
| eight photos forward | 10.6 s | 6.6 s |
| eight forward and eight back | 10.3 s | 6.8 s |
| sixteen passed quickly | 8.4 s | 2.7 s |

| One HEIC photo, in the cage | one thread | four threads | peak memory |
|---|---|---|---|
| 12 MP in tiles | 580 ms | 199 ms | 109 MB |
| 48 MP in tiles | 2.35 s | 0.80 s | 434 MB |
| 200 MP | 7.6 s | 2.7 s | 1.7 GB |

- A 256 px thumbnail of a 12 MP photo takes 5 ms from a stored picture of 320 px and 11 ms from one
  of 512 px. Decoding the whole photo takes about 0.5 s.
- AVIF gains nothing from threads (105 ms for 12 MP), so it stays on one.

**Decisions**
- Four threads finish sooner but take as much processor time as one. With four photos of a folder
  decoded at a time that was 16 threads and a hot processor, so only the photo shown in Quick Look
  gets them.

**Open**
- Phones often store a picture of only 320 px, so thumbnails larger than that still decode the
  whole photo.
- A 200 MP photo without a stored picture takes longer than 3 s on one thread and has no thumbnail.
  Quick Look shows it in 2.7 s.

---

## 2026-12-31 — Info pane without a flash

**Done**
- When another file is selected, the info pane keeps showing the previous one until the next is
  ready, for 100 ms at most. It used to flash an icon in between. The pane's buttons do nothing
  during that time.
- The next file's thumbnail is asked for right away, so it arrives as early as before.
- "Extract Here" says how many entries with unsafe names, such as `../../file.txt`, it left out. It
  already skipped them, but did not say so.

**Open**
- A photo that takes longer than 100 ms to decode still shows its icon first.

---

## 2026-12-30 — Fixes before 0.22.0

**Done**
- Ctrl+Z after extracting a photo leaves a `.xmp` that was already in the folder. It used to go to
  the trash with the photo.
- After several archives the message covers all of them. When one was refused, it says how many
  were extracted.
- When the folder of a clicked notification is there but cannot be read, the message says so. It
  used to say that the folder no longer exists.
- The info pane shows a font's icon and asks for no thumbnail.
- A photo named with another format's extension, such as a JPEG called `.heic`, has a preview.
- `nordend-heif` knows a file of another format by its first 12 bytes and does not read the rest.
- A cancelled photo no longer waits for a free helper.
- A test notices when the folder read at startup is not used.

**Decisions**
- When the folder cannot be read before extracting into it, Ctrl+Z is off for that operation.
  Nordend cannot tell which `.xmp` files were there.

---

## 2026-12-30 — HEIC and AVIF photos

**Done**
- HEIC and AVIF photos show in Quick Look, as thumbnails and in the info pane, by novakr12 (#368,
  for #358). Only `nordend-heif`, a new optional helper, uses libheif, so nothing else loads it. The
  code both helpers share moved to `serve.cpp`.
- An engine's manifest can limit how many of its processes run at once. `nordend-heif` runs at most
  four.
- Files over 512 MiB are refused before they are read.
- When the HEVC or AV1 decoder is missing, Quick Look says which one to install. Both messages are
  in all eight languages.
- With libheif older than 1.22 AVIF is decoded with aom. The dav1d plugin of that version starts
  threads, which the cage does not allow.

**Measured**
- Eight 48 MP HEIC photos at once took 2.2 GB, and four take 1.05 GB.
- Four 48 MP AVIF photos at once take 1.6 GB with dav1d and 5.3 GB with aom.

**Open**
- Photos of 200 MP can go over the 3 s limit. The preview stored in the file could be used instead.
- Colour profiles are not applied, as with the other formats.
- When a missing decoder is installed while Nordend runs, the helper finds it only after it has been
  idle for 30 s. Thumbnails that already failed need a restart.

---

## 2026-12-30 — A click on the notification shows the result

**Done**
- Clicking the notification about a long operation raises the window and shows the folder where
  things arrived, with them selected. After a move to the trash or a delete it only raises the
  window.
- A tab that already shows the folder is used. A selection changed since the operation started is
  left alone, and names that are gone by then are left out.
- The folder is looked at off the window's thread. If the user presses a key or a button before a
  slow disk answers, nothing switches, so a Delete cannot land on other files.
- The connection to the bus closes half a second after the window becomes active, because some
  compositors activate the window before the click is reported.
- A click counts only when it comes from the server that showed the notification. The text still
  names no files, folders or servers.

---

## 2026-12-30 — Extract Here on several archives

**Done**
- "Extract Here" is in the menu when every selected entry is an archive. Before, it needed exactly
  one.
- The archives are listed and extracted one after another as one operation, so one Ctrl+Z undoes all
  of them. Two that would get the same folder become "a" and "a 2".
- Stopping it ends the current archive and the ones still waiting. Whatever was already extracted
  stays, and the message says how many archives that is.
- "Getting ready to extract" is shown from the start and can be stopped, also for one archive.
  Before, nothing was shown while a large archive was being listed.
- An archive that is empty or cannot be read does not stop the others. The message at the end names
  it, and the operations panel lists it.
- Everything that arrived is selected at the end, unless something else was selected meanwhile.

**Open**
- The message at the end counts the files of the last archive only, as it does after several copies.

---

## 2026-12-30 — Zips listed from the directory alone

**Done**
- Listing a zip reads the directory at the end of the file, and the data of symbolic links to get
  their targets. Before, it also read the header in front of every entry.
- An entry's own header is checked when the entry is read. One that does not match the directory is
  now reported when the file is opened or extracted, and the listing does not see it.
- A zip whose entries share bytes gives no entries, and the targets of its links are not read.
  Before, it was reported as damaged but could still be extracted.
- An entry's data may not reach into the directory.

**Measured**
- 10,000 entries: 0.9 ms instead of 6.6 ms, with 3 reads instead of 20,003.
- 1,000 entries with 1 ms added to each read, as on a network share: 3 ms instead of 2.1 s.

---

## 2026-12-30 — Font previews and engines chosen by type

**Done**
- Quick Look shows a specimen of TTF and OTF files, by yugaaank (#349, for #307). FreeType runs only
  in `nordend-preview`; the engine protocol is 11.
- A picture's engine is chosen by the file's type, by novakr12 (#362, for #358). This is the first
  step to HEIC and AVIF in an engine of their own.
- The two new messages in all eight languages.

**Measured**
- 526 of the 527 fonts of a Fedora system gave a specimen, usually in about 2 ms. The one left has
  only colour glyphs.
- With FreeType the helper starts 0.25 ms later and takes 0.1 MB more memory of its own.
- Thumbnails in the grid, from the start to all visible ones: 66 ms for 500 small pictures, 42 ms
  for 60 photos of 12 MP with an EXIF thumbnail, 566 ms for 60 without one. From the cache it is 43,
  31 and 30 ms. The slow case is the decoding of whole JPEGs, so nothing changes here for now.

**Open**
- The limits on helpers and on large files count for each engine. To look at again when there is a
  second one.

---

## 2026-12-30 — The startup folder read while the window is being made

**Done**
- The folder Nordend starts in (command line, active saved tab or home) is watched and read right
  after the config and the saved state, in parallel with Wayland, EGL and the fonts.
  `DirectoryModel::preload` starts it, and the first `open()` of the same path takes it over.
- Network shares, FUSE mounts, autofs, phones and removable disks are left out. For a saved tab only
  the text of its path and the mount table decide, so a sleeping disk does not hold up the window.
- Every folder is read right after `inotify_add_watch`, before the window's thread hears of it.
  Events that come in between are kept for each pending watch. If the folder was moved or replaced
  meanwhile, the watch is added again by path. An unmount is passed on as it is.
- The worker that reads a chunk of entries sorts it, and the window's thread only merges.

**Measured**
- From the start to the whole folder on screen, with 200, 10,000 and 100,000 files: 28.3, 27.6 and
  55.5 ms. In 0.21.1 it was 34.7, 45.0 and 63.4 ms, for the same processor time.
- Merging the waiting chunks outside the lock, in growing runs, made no difference even with
  1,000,000 files, so the simple merge stays.

**Open**
- With 1,000,000 files `inotify_add_watch` alone takes 37 ms, and the first frame comes about 40 ms
  later than without the early read.

---

## 2026-12-29 — Faster commands on large selections

**Done**
- Commands compared every entry of a folder with every selected name. They now look the names up in
  a set (`Browser::named_entries`): the context menu, Ctrl+K, Restore and Shift+Delete in the trash,
  and the start of a drag. With 100,000 files selected, one such search took 6.5 s and now takes
  6.5 ms.
- Batch rename with `.xmp` files, the listing after it, and the sizes of trashed folders had the
  same loop.

---

## 2026-12-29 — Nordend 0.21.1

**Done**
- 0.21.1 released: the fixes from the review of file safety (#355), and `nordend-setup` that installs
  the package and runs from a pipe (#352). Version, spec, Debian changelog, nordend-setup, README,
  CHANGELOG and features.md updated.

**Next**
- 0.22.0: the details of the files in view first, and font previews (#307).

---

## 2026-12-29 — Fixes from a review of file safety

**Done**
- In the trash, files of one original name are numbered at every reading. When the oldest went, the
  next one got its name, and the selection stayed on the name: Shift+Delete then deleted another
  file for good. The listing now compares items by their place in the trash and deletion date, and
  reports a new number as a rename. F5 reads the trash again without dropping the list first, and
  going back to the trash no longer looks for the name the cursor was on.
- The card for a taken name opened over a rename and took its letters, so "ar" meant "the same for
  the rest" and Replace. The card now waits, not drawn, until the text field closes. For 0.7 s after
  it opens it takes no clicks or letters, and it ignores letters less than 0.3 s apart.
- The card could also open under "Delete permanently?", whose Cancel button is where Replace is, and
  the click went to the card below. It now waits for that question too.
- A finished copy selects what arrived only if nothing else was selected since it started. Links,
  archives and content dropped from other programs do the same.
- A drag takes the entry that was pressed. Before, it took the row, which could hold another entry by
  the time the pointer moved.
- `nordend-setup update` stops when it cannot write the list of installed files. An empty list made
  all the new files look like old ones, and they were removed.
- `nordend-setup` also keeps a linked `mimeapps.list` a link, leaves a `nordend.portal` that belongs
  to a package, refuses an empty `--prefix` or `--ref`, and deletes only its own temporary copy.

**Next**
- Deleting works by name: a file that another program replaces while the deletion waits in the queue
  is deleted in place of the old one.

---

## 2026-12-29 — The packaging tokens move to an environment

**Done**
- The tokens that `packaging.yml` and `obs-arch.yml` use are in the `packages` environment, which
  opens only for `main` and `v*` tags. A workflow changed on another branch cannot read them.
- Both Open Build Service tokens are new, each limited to its own package.

---

## 2026-12-29 — nordend-setup installs the package

**Done**
- `nordend-setup install` installs Nordend's package where there is one: COPR on Fedora 44 and 45,
  the Open Build Service on Debian 13, Ubuntu 26.04 and 26.10, Arch and openSUSE Tumbleweed. Other
  systems, `--source`, `--ref` and `--prefix` build as before.
- The script knows the fingerprint of the Open Build Service key and adds nothing when the downloaded
  key is another one. Fedora's key comes from COPR through `dnf copr`.
- The script can be piped into `sh`. It reads the answers from `/dev/tty`, and no longer runs a file
  in the current folder that has the shell's name.
- `install` and `update` stop at a Nordend from a package before they install anything, and show the
  package manager's command. `uninstall` gives the settings back and removes the package.
- `check` works without Git: it reads the version from the address of GitHub's latest release page.
- `setup-package.yml` installs the published packages on the seven systems when the script changes,
  and weekly.

- The one-line install, `curl -fsSL https://0rgl.github.io/nordend/setup | sh`, is first in the
  README's Install section and on the website, which serves the script.
- On NixOS the script shows the Nix commands. On Void it mentions the xbps-src template.
- Tried on Fedora 45 in a virtual machine. With no other application for folders, Nordend opens them
  as soon as it is installed, and the script then offered to undo that. Right after an install it no
  longer asks to undo anything, and the questions in `configure` name what will change.

**Next**
- A new Fedora or Ubuntu release needs its version added to `find_package`.

---

## 2026-12-29 — Nordend 0.21.0

**Done**
- 0.21.0 released: large folders (#342), long operations (#343), undo for Replace (#344, #348),
  folders that open while dragging and SHA-256 (#345), and a process for each previewed file (#347).
  Version, spec, Debian changelog, nordend-setup, README, CHANGELOG and features.md updated.
- The author tried a package of `main` on a laptop with Umbriel 1.1.0. Escape during a drag did
  nothing there (NB-002). Umbriel fixed it after 1.1.0.

**Next**
- 0.22.0: the details of the files in view first, and font previews (#307).

---

## 2026-12-28 — A process for each previewed file

**Done**
- `nordend-preview` no longer reads files itself. It forks for each request. The new process adds the
  usual seccomp filter (no new processes) on top of the cage it inherits, reads the file and answers
  on a socket pair of its own. The helper passes on that one answer, then kills the process and waits
  for it.
- The helper's own filter also allows what `fork` takes. The helper sees a file's name in the request
  and its details (EXIF, PDF) in the answer. It wipes both before the next request, because the next
  process starts with a copy of its memory.
- `PR_SET_PDEATHSIG` ends the reading process when Nordend kills the helper after a timeout or a
  stop. Both hold the end of a pipe, and the helper's place in the pool is free only once that pipe
  is closed. So a share that hangs cannot gather more than 8 readers, as before.
- Reads of an archive's entries stay in one helper, which narrows its own cage first. Nordend already
  ended that helper after them.
- Tests: the forked process cannot fork, and it goes with its helper in the middle of a long listing.

**Decisions**
- Starting a new helper for each file was measured too: 1.4 ms more for each file, against 0.3 ms.
- glibc's huge pages (`glibc.malloc.hugetlb=1`) would make up for the page faults of fresh memory. But
  when memory is fragmented the kernel compacts it first, and a batch of 48 MP pictures took 0.7 to
  1.4 s instead of 0.4 s. Not used.

**Measured**: "A process for each previewed file" in [benchmarks.md](benchmarks.md).

---

## 2026-12-28 — Folders open while dragging

**Done**
- A drag held for a second over a folder (list, grid, columns), a tab, a mounted place or a step of
  the breadcrumb opens it (`browser_drag.cpp`). One timer, only while a drag is over something that
  can open.
- After an opening the drop target is the opened folder as a whole. The ordinary targets come back
  once the view is loaded and drawn at rest for 400 ms and the pointer has moved 24 px. After a tab
  there is no target until then.
- A drop takes the marked target. Before, it looked again under the pointer, so a list that changed
  between the last motion and the drop could send the files into another folder. If another folder is
  shown there by then, the drop goes nowhere. A list that scrolls at its edge moves the mark only
  when it did scroll.
- Whether a folder answers is checked on the thread of its mount (`DirectoryWatcher::probe`): the
  mount table first, so an automount is not set off, then `open(O_DIRECTORY)`.
- Giving up brings back the pane that was put aside (list, grid) or the columns the drag closed
  (`ColumnView::undo_opened`), with their selection, scroll position and history. After a drop in a
  view, that pane stays where it is. After a drop on the sidebar or the breadcrumb, the view goes
  back.
- A disk or share that goes away during a drag also brings the view back, and nothing takes the drop
  until it has settled.
- `[view] open_on_drag` in `config.toml` and Settings, on by default, read live.
- Tests in `drag_drop_test.cpp` ("open on drag"): drops at each moment of an opening, lists that
  change under the pointer, folders deleted and devices unplugged, Ctrl and Shift, going back.

**Decisions**
- The Trash never opens: files dropped on it are trashed, as before.
- Another program's drag that leaves the window goes back at once, because nothing tells whether it
  has ended. Nordend's own drag keeps the opened folder until it ends.

**Measured** (container, 5000 folders shown, 20 000 motion events of a drag): 0.7 to 1.1 µs per
event with the option on, 0.3 to 0.6 µs with it off.

---

## 2026-12-28 — SHA-256 in the info pane

**Done**
- The info pane adds up the SHA-256 of one regular file on request ("Calculate" on the row,
  "Calculate SHA-256" in Ctrl+K), with progress, Cancel and Copy. A click on the sum selects it and
  Ctrl+C then copies it instead of the file.
- `fs::sha256_of()` reads through one descriptor and compares size, times and inode before and
  after, also of the file now under that path. Any difference means "changed", never a sum.
- Each sum has its own short-lived `ProbeLanes`, so the thread ends with the read, and one stuck on
  a dead share holds no worker and does not delay closing the window.
- `cold_chunks()` moved out of the copy engine: both now drop from the page cache only the 8 MiB
  chunks that were not cached before.
- Tests: the FIPS 180-4 examples, files changed, replaced, cut and deleted during the read,
  cancelling.

**Decisions**
- wuffs, already in `third_party/`, has SHA-256, so there is no new dependency. It runs at about
  430 MB/s on one core. Code using the processor's SHA instructions would be about six times faster,
  but it would be our own cryptography for one row of the pane.
- wuffs sets its initial state in the first update, so the sum of an empty file was wrong until
  `Sha256` made an empty one itself.

---

## 2026-12-28 — Undoing Replace

**Done**
- A file replaced by a copy, a move, a link or a restore goes to the trash of its disk, at any size,
  and Ctrl+Z brings it back. Before, it was gone. Ctrl+Shift+Z replaces it again.
- `ReplacedFiles` (`src/fs/src/replaced.cpp`) writes the old file's `.trashinfo`, renames the new file
  into the trash's `files/`, then swaps the two with `RENAME_EXCHANGE`. The name is never missing, and
  both files are on the disk after every step. If a step fails, the new file goes back and the old one
  stays.
- exFAT and NTFS have no `RENAME_EXCHANGE`. There the old file goes to the trash first and the new one
  then takes its name, so the name is missing for a moment.
- `TransferResult::kept` lists what was replaced, where it went and what it was (inode, size, date).
  Undoing a copy, a link or a restore swaps the files again (`TransferKind::swap`, `fs::run_swap`). An
  undone move brings the old file back and takes the new one to where it was.
- An undo starts from the last file replaced. One paste from two disks can replace the same name twice.
- An undo does nothing to a file whose old version is no longer in the trash, or when another file has
  taken its place there. It looks again right before the rename, as a copy back may take long. A file
  edited since the operation is asked about, and Keep both gives its sidecars the new name too.
- For an edited file with no old version to come back (an `.xmp` the copy added), the card has its own
  text: Replace moves it to the trash. A Replace "for the rest" given on another question does not
  answer it.
- If the new file is gone, the old one still comes back, and there is nothing to redo. If the disk is
  not mounted, the undo fails and Ctrl+Z can try again once it is.
- An undo or redo that did only a part leaves the rest. A finished item moves between what Ctrl+Z and
  what Ctrl+Shift+Z would do, and an unfinished one stays where it is. Before, a skipped question or
  Escape dropped the rest. The worker reports what is done or gone for good
  (`TransferResult::settled`); anything it does not name counts as unfinished. A missing file is kept
  when its folder is missing too, or when `fstab` has a disk there that is not mounted (`Gone`).
- The transfers of one undo share an `UndoBatch`. After Escape or a cancel none of the rest starts. A
  file that was left keeps its place, so an older file pasted there under the same name waits with it.
  Before, one paste from two disks could end with the files in each other's folders. The queue's thread
  looks at this between transfers; sent one by one from the window, an operation started meanwhile could
  get in between them.
- An undo takes the last items first, also those that replaced nothing. A redo tells the trash which
  files the undo swapped, so a photo gets its own sidecar back and not that of another photo with its
  name.
- A file that takes another's place in the trash gets a new deletion date, so a program that empties
  the trash by age does not delete it early.
- A photo and its sidecars are undone together. An `.xmp` that only the old photo had stays with it.
- An undo leaves an `.xmp` that lay beside the photo's name before the photo came, and a redo does not
  bring back one that was in the trash before. Such files are the exception, so an operation remembers
  only them (`TransferResult::strangers`). An `.xmp` written since still follows its photo.
- The card says whether the old file goes to the trash or is deleted for good. It is deleted on network
  mounts, in nested btrfs subvolumes, in bind mounts of the home trash's disk and where no trash can be
  made. Asking makes no trash folder, only replacing does.

**Measured** ([benchmarks](benchmarks.md#replaced-files-kept-in-the-trash))
- 5000 files replaced by a move on one disk: 77 ms before, 158 ms now. Copies take the same time as
  before.

**Known limits**
- If Nordend is killed between the rename into the trash and the swap, the new file is in the trash
  under the old one's path. The old file is untouched.

---

## 2026-12-28 — Notifications after long operations

**Done**
- `platform::Notifier` shows a desktop notification (`org.freedesktop.Notifications.Notify`) when
  the queue is done, its operations took 10 s or more, and the window is not active. Until now the
  end of an operation showed only in the status bar and the operations card.
- One notification for the whole queue: "File operation finished" or "3 file operations finished".
  After an error or a warning it says that something needs a look and to open Nordend. No names of
  files, folders or servers. Cancelled operations are not counted, nor is their time.
- The operations card shows a warning (such as a phone that gave a wrong size) in place of "Done".
- `[notifications] long_operations = true` (read live) in `config.toml`, `config.example.toml` and
  the Settings panel.
- The session bus is contacted for the first notification. The connection then stays open until the
  window is active again, because GNOME Shell removes a notification when its sender leaves the
  bus. Nothing wakes up for it meanwhile.
- When Nordend quits by itself after the last transfer, the window closes first and the program
  waits up to 0.5 s until the notification is delivered. It does not wait when none is on its way.

**Open points**
- A click on the notification does nothing of its own: it has no action to bring the window forward.
- GNOME Shell still removes a notification when Nordend quits, because the sender is gone.

---

## 2026-12-28 — No sleep during transfers

**Done**
- `platform::SleepInhibitor` holds a logind lock (`Inhibit`, `sleep`, `block`) while transfers run:
  copying, moving, compressing, extracting, deleting, the Trash and uploads to shares. Its reason
  is a fixed text without file names.
- `fs::TransferQueue` says when it works. It counts the threads of a transfer that are at work, and
  a pause or a question releases the lock only when the last of them waits: an upload finishes its
  current file first, and files already handed to the copying threads are copied while a question
  is open. A question answered by "for the rest" does not count. Cancelling releases the lock at
  once, even if a share does not answer.
- The count changes when a thread starts to wait or goes on, not with every piece of data.
- The lock is asked for after 2 s of work, so short operations never open a connection. logind ties
  it to the descriptor, not to the bus connection, so Nordend disconnects as soon as it has the
  answer.
- Without logind, or when polkit refuses or no answer comes in 10 s, the transfer goes on without
  the lock. Everything is asynchronous on the event loop and the transfer never waits for it.

**Open points**
- `systemctl suspend` fails while the lock is held, also when an idle daemon runs it. logind
  ignores the lock when the lid is closed (`LidSwitchIgnoreInhibited=yes` is its default).

---

## 2026-12-28 — Large folders

**Done**
- `DirectoryModel` kept a set with a copy of every name in the folder, only to tell an added entry
  from an updated one. It now looks the changed names up in the listing.
- In a folder of 100,000 files the model takes 16.2 MB instead of 24.0 MB. Applying one changed file
  there takes 0.7 ms longer, because the lookup goes through the whole listing.
- `read_directory()` asked for the size, date and permissions of one file after another. Past 1024
  entries on a solid-state disk, up to three idle workers now help. 100,000 files are listed in
  33 ms instead of 91 ms with a warm cache, and in 81 ms instead of 266 ms with a cold one.
- Chunks that reach the loop thread while it is busy are merged into the list as one.
- Loading 10,000 entries or more now asks for the idle `malloc_trim` that leaving such a folder
  already did. Two seconds after opening 100,000 files, Nordend holds 33.6 MB of anonymous memory
  instead of 49.7 MB.

**Decisions**
- The plan was to list the names first and fill in the details later. Entries stay complete instead:
  Rename, the permissions menu, the file chooser's filter and thumbnails all use them, and with a
  warm cache four threads are about as fast as leaving the details for later.
- The thread reading the names never waits for a free worker. Until one joins, it reads the details
  itself, and later it takes the chunks no worker has taken.
- Spinning disks, network shares, FUSE and disks of unknown kind are read by one thread, as before.
- A link or a mount point may lead to a share that does not answer. The helping workers leave both to
  the thread reading the names, which reads them last, so such a share holds one worker at most.
- Where one thread reads, it still asks for each file's details right after its name. FUSE sends the
  details along with the names only while something asks for them.

**Open points**
- With a cold cache, listing the names alone would still be two to three times faster.
- Reading a spinning disk with several threads was not measured.

---

## 2026-12-28 — Nordend 0.20.0

**Done**
- 0.20.0 released: network shares and phones through gvfs (#320 to #336), short names on FAT (#338)
  and folders cut short by a silent server (#340). Version, spec, Debian changelog, nordend-setup,
  README, CHANGELOG and features.md updated.

**Next**
- 0.21.0: faster large folders, undoing Replace, notifications for long operations.

---

## 2026-12-28 — Folders cut short by a silent server

**Done**
- When an SFTP server goes silent, or its connection ends, while it sends a folder's list,
  `gvfsd-fuse` waits 60 s and returns the names it has, without an error. Nordend showed 1350 of
  3000 files as the whole folder. A copy ended as a success with 1350 files.
- `fs::cut_listing()` looks at how long the first read of a folder took. `gvfsd-fuse` collects the
  whole list before it answers that read, so a list cut this way always takes 60 s or longer. From
  55 s on, a folder on a gvfs network share counts as cut short. Other folders cost two looks at the
  clock; the server is never asked.
- The view keeps the files that came and warns in the status bar. Copies, merges, archives,
  deletions and renames report the folder with the error they already had for an unreadable one.

**Decisions**
- Phones and cameras are left out: a large folder there can take a minute without being cut.
- Counting before a copy and the search ignore it. The copy reads each folder again.

**Open**
- An SFTP server that answers with an error in the middle of a list cannot be told apart: `gvfsd`
  takes the error for the end of the folder.
- A healthy folder whose list takes 55 s or longer gets the same warning.

---

## 2026-12-28 — Short names on FAT

**Done**
- On FAT, "Program Notes.txt" also answers to a short name, "PROGRA~1.TXT". Copying or moving a file
  really called "PROGRA~1.TXT" there asked about a file that the folder does not show, and Replace
  wrote over "Program Notes.txt". A folder "PROGRA~1" was merged into "Program Files", without a
  question when that was inside another merged folder.
- `fs::is_other_short_name()` finds such names: the name has the 8.3 shape and is taken, but the
  folder's listing does not have it in any case. The folder is listed only for names of that shape,
  and only on FAT, NTFS, FUSE and SMB.
- Copies, moves, links and restores from Trash give the item a number, as Keep both does. The save
  window refuses the name.
- On FAT, exFAT and NTFS a file with such a name is copied after the ones before it, because one of
  them may get that short name.

---

## 2026-12-28 — Disconnecting network shares on quit

**Done**
- Closing the last normal Nordend window disconnects network shares that Nordend itself connected
  (ignoring shares mounted by other programs, pre-existing mounts, phones and cameras).
- Added `platform::ShareSession` using `flock` files (`windows.lock` and `session-shares`, mode
  `0600`, opened with `O_NOFOLLOW`) under `$XDG_RUNTIME_DIR/nordend`: each normal window holds a
  shared lock released automatically on crash, and only the last window upgrades to exclusive and
  disconnects recorded shares after verifying exact `(dbus_id, object_path)` against live gvfs
  mounts.
- File chooser portal windows (`--pick`) never hold the window lock and never disconnect shares;
  picking a file from a share marks it to stay connected. Shares with files opened in another
  program, dragged out to another program, copied on Nordend's clipboard, or with unfinished
  upload cleanups stay connected.
- The Wayland window is destroyed and flushed immediately on quit; unmounting runs afterwards
  without forcing (`flags = 0`), ignoring busy/errors, capped at 2 seconds total. With no recorded
  shares, gvfs is not contacted.
- Added `[network] disconnect_on_quit = true` (read live) to `config.toml`, `config.example.toml`,
  and the Settings panel ("Disconnect shares on quit").

---

## 2026-12-28 — Command palette entries for network shares

**Done**
- Added **Connect to Server…** to Ctrl+K: opens the address bar empty with format hints
  (`smb://server/share`, `sftp://…`, `nextcloud://user@server`), leaving Ctrl+L unchanged.
- Added **Remove … from Sidebar** for bookmarked network shares (removing only the GTK bookmark
  without disconnecting), alongside the existing **Go to …** and **Disconnect …** items.
- Every network share item in Ctrl+K shows its protocol and sanitized server name (`Nextcloud`,
  `WebDAV`, `Samba`, `SFTP`, `FTP`) dimmed at the right, shortened before it can cover the label,
  and disambiguated with user or folder when two shares share a name and server. Passwords, control
  characters and bidi overrides are stripped.
- Typing in Ctrl+K also searches that right-hand detail while keeping label matches ranked above
  detail matches.

---

## 2026-12-28 — Unplugged phones and cameras

**Done**
- Mounted USB phones and cameras are probed off the window thread with `USBDEVFS_CONTROL`
  `GET_STATUS` (500 ms limit) every 3 s while connected through gvfs, and right away on a read
  error, an empty phone root or F5. Without a mounted phone or camera no timer runs.
- Two consecutive `EPROTO`, `EILSEQ`, `ENODEV`, `ESHUTDOWN` or missing-node replies about 1 s apart
  hide the row from **DRIVES**, show one disconnected message and request a normal background gvfs
  unmount so `gvfsd-mtp` stops polling. Timeouts and permission errors leave the device alone.
- A reconnected device with a new bus/device number shows up right away; the same number is checked
  again on udev events and when the window regains focus.
- On unplug (with or without a udev event), a split pane showing the device closes when the other
  pane shows something else, phone tabs close without entering the reopen stack, and the last view
  moves to the home folder. Quick Look, menus, F2 and cards on that view close cleanly.
- The "Unlock the phone…" hint appears only after the device answers a presence check.

---

## 2026-12-28 — Large archives on network shares

**Done**
- Closing Nordend no longer waits until a large archive on a share has been listed. The helper that
  reads it is ended within 100 ms of the cancel. This covers the info pane, Quick Look, an archive
  opened as a folder, the path field, "Extract Here" and extracting.
- Disconnecting a share cancels the info pane's read first. If gvfs still says the share is in use,
  Nordend asks once more after 500 ms, and only then shows the message.
- The info pane does not list archives on network and FUSE file systems by itself, nor a tar.gz
  over 3 GiB on any disk: the whole file has to be inflated to list it.

**Measurements**
- A 7.1 GB zip over SFTP kept two workers busy for more than two minutes after the window was
  closed: a zip's listing checks the local header of every entry, one read from the server each.

---

## 2026-12-28 — Delete on network shares

**Done**
- Delete on a gvfs network share opens the permanent-delete card. Before, it failed because the
  share has no trash. Enter confirms the card, as after Shift+Delete; a held Delete or a held
  Enter does not.
- Once confirmed, the files go the same way as with Shift+Delete.
- The share is recognized from the mount table, without asking the server, and once more before
  deleting, in case a link leads elsewhere by then.

**Decisions**
- A link on a local disk goes to the trash, even when it leads to a share.
- Search results never mix a share with other disks, because a search stays on one file system.

---

## 2026-12-28 — Strip invented execute bits from gvfs shares

**Done**
- Regular files copied or compressed into `.zip`/`.tar.gz` archives from gvfs WebDAV (`dav`,
  `davs`, `dav+sd`, `davs+sd`), Samba (`smb-share`) and FTP (`ftp`, `ftps`, `ftpis`) shares lose
  their execute bits (`S_IXUSR | S_IXGRP | S_IXOTH`). Other bits, dates, folders and other
  mounts (`sftp`, phones/cameras, kio-fuse, local disks, kernel `cifs`/`nfs`) stay unchanged.
- `gvfs_invents_execute(fd, mountinfo)` reads `/proc/self/fd` locally without touching the share
  and runs only for executable files on a `fuse.gvfsd-fuse` device.

---

## 2026-12-27 — Phones and cameras in the sidebar

**Done**
- Phones (MTP) and cameras (PTP) get a row in **DRIVES**. They are read from
  `/run/udev/data/c189:*` on a worker, and a netlink socket (udev's group, only messages from root)
  tells when to read again. `drives_order` and `drives_hidden` work for them.
- A click mounts `mtp://<ID_SERIAL>` or `gphoto2://<ID_SERIAL>` through gvfs. A device that another
  program mounted shows as connected.
- Messages for a missing package, a device in use and an empty phone. F5 reloads ordinary folders
  too.
- Menus, the palette and shortcuts refuse writing on a phone.
- Copies from a device run on one thread. A size of 0 B or 4 294 967 295 B gives a warning with the
  file's name, and a copy longer than announced is reported like a shorter one.

**Decisions**
- No `gvfs-mtp-volume-monitor` and no libudev: udev's files already have the serial number that
  gvfs uses as the address.
- Read-only in 0.20.0.
- The `usb` and `aperture` icons are used until the set gets a phone and a camera.

---

## 2026-12-27 — Uploading to WebDAV shares through gvfs `Push`

**Done**
- Copies to gvfs WebDAV shares (`dav`, `davs`, Nextcloud) go through `org.gtk.vfs.Mount.Push`.
  Written through FUSE, a 300 MB file took `gvfsd-dav` to 550 MB of memory. With `Push` it peaked
  at 19 MB for a 700 MB file.
- The engine in `fs` gets the upload as a callback, `TransferCallbacks::upload`, which
  `network_shares.cpp` connects to `platform::Gvfs`. The source is passed as
  `/proc/<pid>/fd/<n>`, so gvfs reads the file that was already opened and checked.
- Progress is accepted only from the share's own process, on a random object path, and never goes
  back or past the file's size.
- An upload fails after 2 minutes without progress, or when there is no answer 10 minutes after
  the last byte.

**Decisions**
- gvfs 1.62 ignores `Cancel` for `Push`: the whole file arrives even when the caller is gone. A
  cancelled transfer ends at once, and its `.nordend-part-…` file is removed when gvfs answers.
  Closing the window before that asks.
- Pause works between files. During an upload the status bar says "Pausing after current file".

**Open**
- Compressing and extracting straight onto a WebDAV share still write through FUSE.

---

## 2026-12-26 — Opening a network share by its address

**Done**
- Ctrl+L takes network addresses. The share is connected and opened, and listed in NETWORK until it
  is disconnected, so that connecting can be cancelled there.
- `nextcloud://user@server` becomes `davs://user@server/remote.php/dav/files/user/`. It is its own
  scheme because a WebDAV server may also be opened at its root.
- Bookmarking a folder of a share writes its network address, read from the name gvfs gives the
  mount. The path under `/run/user` would lead nowhere after disconnecting.

---

## 2026-12-26 — Network shares in the sidebar

**Done**
- Network addresses in the GTK bookmarks have a NETWORK section between the bookmarks and the
  drives. A click connects a share through gvfs and opens it, and its row can cancel and disconnect.
  A share connected by another program counts as connected. Asked for by @dMopp in #7.
- Without such bookmarks there is no D-Bus connection for gvfs and nothing to wake up for. With them,
  starting Nordend neither starts gvfs nor contacts a server.
- When several shares connect at once, their questions wait in line. One share has the card until it
  is connected or given up, so a password never reaches another server.
- After a cancelled connection, a share is unmounted only when gvfs has asked us about it and then
  answers our own call. One that another program made stays.
- Thumbnails on gvfs shares come only from the cache, looked up without touching the share. Other
  network mounts are as before.
- A password in a bookmark is neither shown nor copied, and the line in the file keeps it.

---

## 2026-12-26 — A sign-in card for network shares

**Done**
- `views::NetworkAuthCard` asks for the username, domain and password of a share, or as a guest, and
  shows what gvfs says about an unknown certificate or SSH key. The window does not use it yet.
- "Remember password" is off until ticked. FTP and plain WebDAV say that the password is sent
  unencrypted.
- Enter and Escape refuse an unknown certificate or key; accepting takes a click on its button.
  Control characters and those that change the direction of the text are taken out of the
  server's words, so that they cannot disguise a fingerprint.
- The password can be pasted, as app passwords are long and random, but not copied or cut.

---

## 2026-12-26 — A gvfs client

**Done**
- `platform::Gvfs` mounts and unmounts network shares through gvfs, over Nordend's own D-Bus
  client. The window does not use it yet. The way was described by @dMopp in #7.
- Reading the list of mounts never starts gvfs; mounting does.
- gvfs asks for passwords and about certificates; the questions go to the caller and are answered
  once. Only gvfs may ask, and only for a mount in progress. A password in an address is dropped.
- A mount that finishes after it was cancelled, or after 30 seconds without an answer from the
  server, is unmounted again if gvfs had asked us about it. The clock stops while a question is open.
- Tried with gvfs 1.62.0 against Samba, OpenSSH, vsftpd and Nextcloud 35 in a virtual machine.

**Measured**
- Uploading 300 MB to Nextcloud through gvfs-fuse took `gvfsd-dav` from 39 to 550 MB of memory. Its
  `Push` method reads the file from the disk and will be used for WebDAV.

---

## 2026-12-26 — Phones and cameras are read-only

**Done**
- Nordend opens and copies files from phones and cameras, and refuses every operation that would
  change one before it starts. A device may report a wrong size, and a write to it may be told as
  done when it was not.
- `fs::is_phone_path()` decides from the mount table: `fuse.mtpfs`, `fuse.jmtpfs`,
  `fuse.simple-mtpfs`, `fuse.aft-mtp-mount`, `fuse.gphotofs` and `fuse.ifuse` by type, `mtp:`,
  `gphoto2:` and `afc:` folders in the gvfs mount, `camera` and `mtp` in kio-fuse. Network shares on
  the same gvfs mount stay writable.
- Reading a folder reads the mount table once more, on the worker: 13 µs.

---

## 2026-12-26 — A pacman repository for Arch Linux

**Done**
- `packaging/obs/nordend-arch/_service` builds the PKGBUILD in the Open Build Service, which
  publishes a pacman repository with signed packages and a signed database. The `obs-arch`
  workflow triggers it when the PKGBUILD changes on `main` (secret `OBS_RUNSERVICE_TOKEN_ARCH`).
- The PKGBUILD takes `pkgrel` from the OBS build number, so pacman sees rebuilds.
- README: "On Arch Linux".

**Open**
- The AUR package waits for the AUR to accept new accounts.

---

## 2026-12-26 — Nordend 0.19.5

**Done**
- 0.19.5 released: the fixes in #309, #310, #311, #312, #313 and #315. 0.19.3 and 0.19.4
  were not released. Version, spec, Debian changelog, nordend-setup, README, CHANGELOG and features.md
  updated.

**Next**
- Network shares and phones (MTP) for 0.20.0.

---

## 2026-12-26 — Last fixes before 0.19.5

**Done**
- A folder and a file trashed from it earlier, restored together: the file (with its `.xmp`) gets a
  free name without asking, in either order and through links. `Restorer` keeps the folders it has
  put back and the ones it had to make; a folder that was there before still asks.
- Replace on a hard link to the same file removes the trash entry, as `rename()` does nothing there.
  Only when `statx` shows two separate names on one mount; otherwise it is refused.
- `nordend-setup` refuses `.` and `..` in the prefix for install and update, before any change.
- `Engine::copy_link()` limits its first buffer to 1 MiB, whatever `st_size` says.

---

## 2026-12-26 — One more fix for 0.19.5

**Done**
- Restoring two trashed versions of the same file at once, and answering Replace, deleted the one
  put back a moment before. `Restorer` now remembers what it has put back (path and inode) and gives
  the second version a free name without asking, as copies and moves already do.

---

## 2026-12-25 — Fixes for 0.19.5 (part B)

**Done**
- Nineteen audit and review fixes, each with regression tests:
  - `Engine::copy_link` retries `readlink()` with a growing buffer so symlinks reporting
    `st_size == 0` (such as `/proc/self/exe`) keep their full target.
  - Archive extraction creates implicit folders and the extract-into folder with `0777` inside the
    `0700` staging directory so they inherit the process `umask`, while the staging directory stays
    `0700` and folders with explicit archive entries keep their recorded permissions.
  - `Sidebar::set_places()` finds the previous cursor by section and path, then by volume or
    encrypted device, so unmounted drives with empty paths do not jump to another drive.
  - `DetailsView::draw()` displays `model.problem()` instead of raw `model.error().message()`.
  - `InfoPane` multi-selection resolves real paths with `Folder::path_of()` in Trash and skips disk
    measurement altogether inside archives.
  - Shared UTF-8 case folding (`fold_utf8`, `fold_utf8_into`) and whole-character glob matching
    (`glob_match_utf8`) with an ASCII fast path in `core/utf8.hpp` power Find Files (`NameQuery`),
    Select by Pattern (`Folder::matching`), fuzzy search (`FuzzyQuery`) and `TypeAhead`, while
    keeping names with invalid UTF-8 bytes matchable.
  - The RTF preview reader honors `\ansicpg` and decodes Windows-1250 and Windows-1251 in addition
    to Windows-1252.
  - `FileFilterMatch` resolves `application/x-zerosize` entries by filename via
    `MimeDatabase::to_open()` so empty files match MIME-type filters.
  - `parse_state()` clamps valid positive details column widths to `[kColumnMin, kColumnMax]`
    instead of rejecting widths over 800 px back to defaults.
  - `transfer_paths_of()` ignores `request.destination` (`home_trash_`) for `TransferKind::trash`
    so trashing on another disk does not block unmounting the home disk.
  - `Window` tracks the last normal (unmaximized, unfullscreen, untiled) size via `ConfiguredSize`
    and restores it on `0x0` unmaximize configures.
  - `Seat::on_keyboard_leave()` clears depressed and latched modifiers while preserving locked
    modifiers and layout group, and `on_keyboard_enter()` applies held keys from
    `wl_keyboard.enter` when no `modifiers` event arrived beforehand.
  - `Trasher`'s `disk_usage()` honors transfer pause and cancellation and omits the
    `directorysizes` entry if stopped early.
  - `script_environment()` omits individual `NAUTILUS_SCRIPT_*` variables that would exceed Linux's
    128 KiB per-variable limit while keeping variables that fit and all positional arguments.
  - `Volume` retains all `mount_points` reported by udisks2 and `with_volumes()` matches every
    mount point of a volume. Unmounting one is refused while an operation uses any of them.
  - `nordend-setup` skips downloading and building when the latest release is already installed,
    but still runs the `nordend.portal` copy step and updates `install-record` / `installed-files`
    if needed. `update` only restores a copy made before, and without a terminal nothing is asked.
  - "Choose Folder…" forwards `--config` alongside `--software` to the child `nordend --pick`.
  - `nordend --help` and `-h` print usage to stdout and exit 0, and are listed in bash, zsh and
    fish completions.
  - `run_link()` refuses Replace when an absolute link would lead through the symlinked folder it
    replaces. Relative links are made from the real paths and are still allowed.

---

## 2026-12-25 — Fixes for 0.19.5 (part A)

**Done**
- Nine audit fixes, each with regression tests:
  - Sidebar disk usage classifies mounts from `/proc/self/mountinfo` (`fs::mount_type_at`) without
    calling `statfs` or `stat` on shares, skips remote and `autofs` mounts, and runs at most one
    refresh at a time (coalescing requests during a pass into one follow-up pass).
  - Save probes (`save_pick`, Replace re-checks, and `save_files_into`) run off the window thread
    on `DirectoryWatcher::probe()` so Cancel stays responsive and late results after a folder,
    name or cancel change are ignored. `PlacesWatcher` reloads on `WorkerPool` off the loop thread
    (one pass at a time), repointed bookmarks move the sidebar cursor one-shot on the next changed
    `set_places()` unless the cursor moved meanwhile, and `load_places` skips `stat` for explicit
    `user-dirs.dirs` entries on remote or `autofs` mounts.
  - Background job callbacks in `Browser` hold `std::weak_ptr<Folder>`, `DirectoryModel::stop()`
    guards `watcher_.unwatch()` with a shared alive flag on `DirectoryWatcher`, and
    `EventLoop::~EventLoop()` drops posted callbacks before closing timer descriptors.
  - `ConfirmDialog` queues overlapping questions with per-question ids, lets `ask_erase()` update
    and close only its own question, answers `false` on every close without a choice, ignores
    repeated Enter presses, and promotes queued questions with `Default::cancel` (no Enter hint;
    clicking the action button still confirms).
  - Trashing from a non-mount-point top (such as a nested btrfs subvolume) reports its top
    directory, stores it under `[trash] extra` (merged across windows, and merged across
    `state.toml` and `picker.toml` at startup in both modes while each mode saves only its own
    file), and includes it in Trash listings and Empty Trash after checking ownership and
    rejecting symbolic links or missing folders.
  - `nordend-setup` normalizes `--prefix` (leading `~`, repeated slashes, and trailing slashes)
    once when reading arguments for `install`, `update` and `uninstall`, refuses `/usr` and `/`
    up front on `install`, and stops `uninstall` with a non-zero exit before changing desktop
    settings if `installed-files` is missing or yields no removable files.
  - Copying and extraction skip the free-space check when `statvfs()` reports `f_blocks == 0`.
  - The file chooser uses `Folder::path_of()` in search results, refuses Trash entries with the
    existing message, and rejects any non-absolute path before passing choices to the caller.
  - The info pane shows the Trash heading, trash icon and item count when nothing is selected in
    Trash, without querying `trash:///` on disk or showing "More details" and an error.

---

## 2026-12-25 — Four fixes for 0.19.5

**Done**
- Four bugs found after 0.19.2, each fixed with regression tests:
  - Copies onto gvfs and kio-fuse mounts (`takes_copies_only()`) now write the files inside a new
    folder through a temporary name and a rename as well, then check the size. `close()` on gvfs
    returns before the upload ends, so its error was lost. Extraction, compression and a new file
    from a template share the same check. A file of the wrong size is removed. If the server reports
    size 0 for a file that is not empty, the file stays and the error says it could not be checked.
    Other disks and rclone work as before.
  - A darktable `.xmp` in the trash belongs to at most one photo of its original path: the one with
    the closest `DeletionDate`. Names in `files/` break a tie only when there are as many `.xmp`
    files as photos. If any date is missing or malformed, dates are not used. An `.xmp` that cannot
    be matched stays in the trash on delete and on restore.
  - `ArchiveTree` stops at 256 levels and at 256 MiB for its paths and a fixed cost per entry, fails
    with `Failure::too_large` and frees its memory. The kept trees share the same 256 MiB, and the
    newest one always stays. A 6 KB archive with 400 deep paths took over 3 GB; it is now refused
    at 6 MB. An archive close to 1,000,000 entries with long paths can be refused too.
  - With Replace, copy, move (also inside merged folders), restore from the trash and "Link Here"
    call `link_leads_to()`. It follows the link for up to 40 steps and refuses when a step is the
    entry being replaced, compared by folder and name. A link to another hard link of that file is
    still allowed.

---

## 2026-12-24 — Nordend 0.19.2

**Done**
- 0.19.2 released: the fixes from a second review of the code (#303, #304). Version, spec, Debian
  changelog, nordend-setup, README, CHANGELOG and features.md updated.

**Next**
- Network shares and phones (MTP) for 0.20.0.

---

## 2026-12-24 — More file operation fixes for 0.19.2

**Done**
- Nine smaller problems from the same review of 0.19.1:
  - An entry renamed to a hidden or filtered-out name leaves the selection, the cursor and the
    range anchor, unless it is held in view.
  - Copying, counting and merging compare each folder by inode with the destination, its
    ancestors, the temporary folder and the folders being walked. A destination mounted inside the
    source is reported as an error for that folder and is not copied into itself.
  - Size totals of archives and folders stop at `UINT64_MAX`, and tar and zip offsets are checked
    before they are added.
  - Redo after an undo that only replaced files says so and clears itself. An undo or redo with
    nothing to do no longer blocks the next one.
  - All `RENAME_NOREPLACE` fallbacks share one check for `EINVAL`, `ENOSYS` and `EOPNOTSUPP`.
  - `fuseblk` mounts (`ntfs-3g`, `exfat-fuse`) are synced whole at the end of a copy. Network and
    phone FUSE mounts are not.
  - Batch rename orders chains and cycles by folded names, so chains that differ in case work and
    can be undone on case-insensitive file systems.
  - The save dialog checks for a folder after adding the extension, and again after Replace is
    confirmed.
  - A failed folder copy makes the folders it created writable, through open descriptors and
    without following links, and then removes its temporary folder.

---

## 2026-12-24 — Data-safety fixes for 0.19.2

**Done**
- Six problems found in a review of 0.19.1, each with a regression test:
  - A move dropped from another program is never confirmed to it, so that program does not delete
    its files if the transfer fails or is cancelled. The bookmarks accept a copy only.
  - Replace during a copy flushes the new file with `fsync` before it takes the old one's name; if
    that fails, the old file stays. Copies without Replace are as fast as before.
  - Unmount, Lock and Eject are refused while a running, paused or queued operation uses the disk,
    or another partition of the drive being ejected. Operations also hold their folders open
    (`O_PATH`), so an external `umount` fails until they end.
  - A restore with Replace counts the replaced files and leaves them out of the undo list, so
    Ctrl+Z says how many cannot be brought back.
  - A taken darktable sidecar name is asked about by that name, counts as replaced for undo, and
    never replaces a folder.
  - While Quick Look is open, file commands act only on the shown file, and do nothing if the cursor
    has moved away from it.

---

## 2026-12-23 — Nordend 0.19.1

**Done**
- 0.19.1 released: the fixes from the check of every place that removes or replaces files (#299),
  only copies on gvfs, kio-fuse and MTP mounts (#300) and the split view option (#297). Version,
  spec, Debian changelog, nordend-setup, README, CHANGELOG and features.md updated.
- The review of the whole series before the release found that a short copy from a phone could
  replace a whole file. That is fixed in #300.

**Next**
- Network shares and phones (MTP) for 0.20.0.

---

## 2026-12-23 — Only copies on gvfs and MTP

**Done**
- For #298: phones and network folders that gvfs has mounted can already be opened by their path. A
  move from there could delete the original after an incomplete copy, because a phone may report a
  wrong file size. A move to there could do the same, because gvfs does not pass on an error when a
  file is closed. Replace on a phone deletes the old file before the new one gets its name.
- Moving to or from such a mount and replacing files there are now refused, as on an rclone mount.
  Copying, merging folders and renaming in place still work.
- Every disk a transfer meets is checked, so a phone mounted inside a folder that is being merged is
  covered too.
- Files dragged between two folders of such a mount are copied, because a move would be refused.
- The mount types are `fuse.gvfsd-fuse`, `fuse.kio-fuse`, `fuse.mtpfs`, `fuse.jmtpfs`,
  `fuse.simple-mtpfs`, `fuse.aft-mtp-mount` and `fuse.gphotofs` (`takes_copies_only()`).
- On KDE, programs reach cameras (PTP) and network folders through kio-fuse, which does not support
  MTP. It passes on write errors, but a wrong file size does the same harm there.
- A copy from there that ends before the reported size is kept, with a warning to check it before
  deleting the original. The size may have been wrong, or the file may be incomplete. It never
  replaces a file.
- A copy made there cannot be undone, because there is no trash.

**Open**
- A size that is wrong but matches what was read cannot be noticed.
- Not tried with a phone. The list of mount types comes from the programs' sources.

---

## 2026-12-23 — Every place that removes or replaces files

**Done**
- Every place where Nordend removes, replaces, moves or renames files was checked for what is left
  after a read or write error, a full or unplugged disk, a crash, a power cut or a cancel. The
  problems below were all there in 0.19.0.
- A folder can be reached by two paths, for example a share mounted twice. Moving files from one
  path to the other with Replace deleted them without a message. The engine now compares inodes as
  well as paths, and a move refuses to replace a file with itself. If the device numbers differ,
  the same inode, size and dates count as the same file, but only for a move. An unchanged file in
  a btrfs snapshot looks the same, and copying it back has to work. When a folder is moved onto one
  with the same dates, for example from a writable snapshot, each file is checked on its own. Files
  that differ are moved.
- Copying a folder into itself by its other path nested it hundreds of times. It is refused now.
- A single file changed while it was being moved to another disk lost the newer version. It now
  stays where it was, as files inside a moved folder already did.
- Empty Trash also deleted what was trashed after the question had been asked. It now deletes the
  items that were listed (`TransferRequest::only`).
- A file opened from an archive lies in the cache, and its folder was deleted after a day, together
  with any changes saved there. The file is now read-only, and the folder is deleted only if nothing
  in it has changed since. What an interrupted extraction left there is also removed after a day,
  as nothing in it was opened yet. Other folders left by earlier versions are left alone.
- A read error in the middle of a folder listing ended the program. It is now reported like other
  errors. A photo whose folder cannot be listed is not copied, moved, trashed or deleted, since its
  darktable sidecars would be left behind. For the same reason a photo is not restored from a trash
  that cannot be read.
- Extracting reports an item it could not put in place, which it used to skip without a message.
- A new archive is written out to the disk while it is made, and flushed before it gets its name.
- If a disk error hides that a settings file is a link, the link is no longer replaced by a file.

**Open**
- A crash while names are being swapped ("a" to "b" and "b" to "a") can leave one file under a
  hidden `.nordend-rename-…` name. Its contents are whole.
- On disks that cannot refuse to replace a file in a rename, the check and the rename are two steps.
- Extracted files are not flushed to the disk; the archive they came from stays.

---

## 2026-12-23 — Split view in every new tab

**Done**
- `[view] split_view`, off by default and in the settings panel as "Always use split view", opens
  new tabs and windows with two panes on the same folder. The left pane is active.
- It covers tabs opened behind the one shown, Show in Folder and `--activate`. Tabs from the last
  session and those reopened with Ctrl+Shift+T come back as they were left.
- A single tab split by the option is not saved as a session, like a single tab with one pane.
  Otherwise a folder opened from another program would replace the saved tabs.
- A change applies to the tabs opened after it. The file chooser has no split view, as before.

---

## 2026-12-23 — Nordend 0.19.0

**Done**
- 0.19.0 released: names that FAT, exFAT and NTFS refuse (#285, #287), the scrolling tab bar (#286),
  LUKS disks (#288), Find Files results as a folder and operations on them (#289, #290, #291),
  alternating rows (#282, by didntchooseaname), the translations (#292), moves that keep their
  files when stopped (#293), swapped folders and names given back by an undo (#294). Version, spec,
  Debian changelog, nordend-setup, README, CHANGELOG and features.md updated.
- The review of the whole series before the release found the two problems fixed in #294. The lost
  files (#293) turned up while they were being fixed.
- LUKS was tried in a virtual machine only, not on a real disk. The polkit password window was not
  tried either.

**Next**
- A check of every place where Nordend removes, replaces or renames files: what is left after a
  cancel, an error, a full disk or a crash.

---

## 2026-12-23 — Undo gives back the names inside moved folders

**Done**
- A move to FAT, exFAT or NTFS changes the names those disks refuse, inside folders too. Ctrl+Z
  brought such a folder back with the changed names in it and still said "Undone". The move now
  records each changed name (`TransferResult::changed_names`), and the undo gives them back
  (`TransferRequest::give_back`). Redo changes and records them again.
- The names are given back once the folder is in its old place, starting with the deepest ones,
  because a folder's own name may have changed as well. These renames never replace a file. If a
  name is taken or the file is gone, the file stays as it is and the status bar says how many names
  stay changed.
- A photo and its darktable sidecars get their names back together or not at all, and a sidecar made
  on the other disk follows its photo.
- If a file cannot be read during the undo, its folder comes back without it. The names of what
  came back are restored there too, and Redo leaves such a folder alone.
- The undo can be repeated for a file that did not come back. If a sidecar is still on the other
  disk, or came back earlier without its photo, the photo keeps the changed name too.
- Only changed names are recorded, at most 10 000 for a transfer. The status bar counts the rest as
  names that stay changed. A copy records none, as its undo moves the copies to the trash.
- `move_back()` in `undo.cpp` makes the transfers that undo a move.

**Open**
- A sidecar made on the other disk may come back before its photo, if the photo cannot be read the
  first time. It then looks like a file that was in the folder before, and keeps its name when the
  photo gets the old one.
- The status bar message is not tested in `Browser`, which reads the real mount table.

---

## 2026-12-23 — A folder swapped for a link during an operation

**Done**
- Trash, delete, copy, move and compress checked the folders of the selected items once and then
  used full paths. If another user with write access put a link in the place of such a folder
  during the operation, it went on in the folder the link points to. A permanent delete could
  remove files there.
- `OpenFolders` opens each folder from the searched one step by step without following links, and
  the items and their sidecars are reached through its descriptor. It keeps only the last folder
  open. The threads that copy open their own, one each at a time.
- If the folder was replaced, its items stay where they are and an error says so.
- Compress reads the whole tree this way, so a folder swapped deeper inside is not followed either.

**Open**
- A copy, or a move to another disk, still goes through the inside of a selected folder by path. A
  link put in there at the right moment is followed: its files are copied, and a move then removes
  them from where they were.
- A copy or a move takes the items that lie directly in its source folder by path, so a link put in
  the place of that folder itself is followed too.

---

## 2026-12-23 — A stopped move of a folder keeps its files

**Done**
- A folder moved to another disk is built under a hidden name, and each file was removed from the
  old place as soon as its copy was there. When the move was cancelled, or the folder's name was
  taken meanwhile, the hidden folder was deleted and the files already moved were lost. This has
  been so since 0.1.0.
- The originals now stay until the folder has its name in the new place (`Engine::remove_moved()`).
  If the move stops before that, the old folder is still whole and the unfinished copy is removed.
- A file written to after it was copied is not removed: both versions stay and an error names it.
- When the folder has arrived but something of the old one stays, the move can still be undone.

**Decisions**
- Each folder being moved remembers the name, size and dates of the files that arrived, until the
  move ends. The time of the last change of any kind (`ctime`) is one of them, so a file replaced by
  one of the same size and date stays too. A new file put into the old folder in the meantime is
  never removed.
- The new folders are flushed to the disk once each, not after every file.

---

## 2026-12-23 — Translations for 0.19.0

**Done**
- The 35 new texts are translated into all eight languages: encrypted disks, Find Files results as a
  folder, names changed on FAT, exFAT and NTFS, the tab limit and the alternating row colours.
- The catalogs are merged with the current `nordend.pot`. No entry is fuzzy or missing.

---

## 2026-12-23 — Operations on Find Files results

**Done**
- Copy, cut, trash, delete, F2, Shift+F2, compress and dragging out work in the results (#217). The
  menu and the palette offer them. Pasting, dropping, links and new files are still refused.
- A selection is one request with paths below the searched folder. The search never leaves its
  disk, so one request is enough. If a folder was replaced by a link or a mount after the search,
  its items stay where they are and an error says so.
- Files dropped or pasted from several folders used to make a transfer for each folder.
  `by_disk()` now puts those on one disk into one request, so files with the same name are numbered
  as they are in the results. A disk mounted in two places counts as two, because each place has its
  own trash. The lookup runs on a worker, and files from one folder skip it.
- `rename_paths()` renames in several folders, all or nothing. If one folder fails, the folders
  already done get their old names back. A file whose old name was taken in the meantime keeps the
  new one, and Ctrl+Z tries again. Each folder is opened step by step from the searched one without
  following links. What is inside a renamed folder goes before the folder, and Ctrl+Z goes the other
  way round.
- `plan_renames()` and `plan_one_name()` take paths and change only the last part. The names already
  in those folders are read on a worker, so Shift+F2 in the results opens after that.
- Compress puts the archive into the deepest folder that holds everything selected, and the paths in
  it start there. The searched folder may be far above the files.
- The cursor stays in its place when its file leaves the results.
- `SortKey::folder` compares folders name by name, so what is inside a folder comes right after it.
  `Listing` keeps one sort key for each folder. The order is shared with the other views, and
  outside the results it means by name.
- Files that were cut are faded in the results and in their own folder.

**Open**
- Actions, scripts, Extract Here, Create Link and Allow Running as Program are not offered in the
  results.
- Links dropped with Alt from several folders still ask about equal names.
- The file chooser does not offer the results.

---

## 2026-12-23 — Find Files results as a folder

**Done**
- Ctrl+Enter in Find Files, or Show All Results at the bottom of the card, opens the matches in the
  current tab (#217). The card keeps its limit of 200, and the folder lists up to 10 000.
- The results have a path, `search:///?QUERY/FOLDER`, as the trash has `trash:///`. Back, Forward,
  a new tab and split view work with it unchanged, and going back to it searches again, so
  nothing is kept in memory for a tab that shows something else.
- `Entry::name` is the path below the searched folder and `file_name()` its last part, which the
  views show. The type, sort key, type-ahead and Select by Pattern use the last part.
  `Folder::path_of()` gives the real path and `Folder::base()` the searched folder.
- `search_folder()` walks the tree on a worker, reads the matches a folder at a time and sends them
  in chunks. It stops at the first match over the limit, stays on one disk and follows no links.
- The card also finds names that only have the typed letters scattered in them, and ranks them
  last. A folder sorted by name would mix them in with the rest, so there every word has to be in
  the name, or match it as a glob.
- There is no inotify watch on the folders of the results, as there may be thousands. After each
  of Nordend's own operations the results look again at the paths it changed, at what is inside
  them and at their darktable sidecars. After a transfer of over 1000 items they search again.
- F5 searches again and keeps the selection and the scroll position.
- Before each search the searched folder is looked at on its own disk's thread, so a network share
  that stopped answering does not hold a worker. When fstab names the share but it is not mounted,
  the results say so instead of showing an empty list.
- Copy, cut, paste, delete, rename, compress, links, new files and drops are refused in the
  results, and the menu leaves them out. A path built by mistake from the folder's own path would
  not exist on disk.
- The tab is left out of the session, and the results have no entry in the per-folder views.
- `walk()` stops when its callback returns false.
- `nordend-bench-find --results` times it.

**Open**
- Operations on the results: copy, cut, trash, delete, rename, compress and dragging out.
- The Folder title does not sort, and the file chooser does not offer the results.

---

## 2026-12-23 — One operation on items of several folders

**Done**
- `TransferRequest::names` may hold relative paths ("Trip/x.jpg") for copy, move, trash and erase,
  so files picked in several folders make one job, with one check of the free space and one Ctrl+Z.
  No view sends such a request yet; the folder of search results (#217) will.
- `by_folder()` groups the names by their folder, and sidecars are looked up in each. An item
  inside another picked one is left out, because it goes with it.
- Two items with the same name from different folders are both kept: the second gets a number
  without a question. Only what was in the destination before is asked about. A moved item that is
  already in the destination stays there and cannot be replaced by the others.
- A sidecar picked without its photo gets a number when a photo of that name comes from another
  folder. Otherwise the wrong photo would get its edits.
- The items must be on one disk and their folders may not be symbolic links. Those that do not fit
  are left where they are and listed as errors. A view with items on several disks makes a request
  for each.
- `nordend-transfer --erase DIR Trip/..` emptied DIR, and a name with enough ".." reached files
  outside it. Copy, move, trash and erase now refuse a name that is not below the folder.
- Grouping the paths of a trash request or an undone move by folder took quadratic time in the
  number of folders. It now uses a map.

**Open**
- Onto FAT, exFAT and NTFS, items of several folders get their new names from the picked items
  alone, while those of one folder get them from the whole folder.

---

## 2026-12-23 — Unlocking LUKS disks

**Done**
- A locked LUKS volume was missing from Drives, and one unlocked elsewhere kept Eject from
  powering its drive off. `volumes_from()` now lists a Block with `IdType` `crypto_LUKS` while no
  other Block names it as `CryptoBackingDevice`. The unlocked file system counts as being on the
  drive of its LUKS partition, since udisks2 can give the mapped device no drive.
- `Udisks::unlock()` and `lock()`. Eject unmounts, locks, then powers off. A mount right after
  unlocking is retried while udisks2 probes the volume, as for a new loop device.
- `PassphraseCard` keeps the passphrase in `core::Secret`, a fixed 512-byte buffer (cryptsetup's
  limit) that is zeroed when it is handed over, on Escape and when the disk goes. The outgoing
  D-Bus buffers use an allocator that zeroes memory before freeing it, which covers growth, errors
  and a lost bus. `Seat` zeroes the text of each key after the handler has run.
- An empty passphrase is never sent: udisks2 takes it as "use the one in crypttab".
- The card takes keys before a transfer's question does, so a conflict that turns up in the middle
  of typing gets neither the characters nor the Enter.
- A test searches the process's own memory for the passphrase after an answer, a cancel and a lost
  bus. With the allocator's zeroing taken out, it fails.
- The card stays open when its disk goes or another program unlocks it. Closing it would send the
  rest of the passphrase to the file view as shortcuts and type-ahead.
- `AlreadyMounted` counts as mounted: Nordend asks udisks2 for the mount point. Mount, Unmount,
  Lock and Unlock wait up to five minutes, because unmounting writes out pending data first. If
  Mount gets no answer in that time, the volume is not locked again: it may still be mounted.
- An unlocked LUKS volume with no file system to open (LVM, swap, not formatted) stays in Drives
  with Lock and Eject.
- Quitting while a disk is being unlocked, locked or ejected asks first. If you wait, Nordend
  locks the disk and then quits, also when the disk was already being mounted. If the disk cannot
  be locked, Nordend stays open and says so.
- If udisks2 does not answer an unlock that was cancelled with Escape, Nordend says that the disk
  may be unlocked.
- `lock` added to the icon font.

**Open**
- Nordend cannot clear copies outside its own buffers: libwayland and xkbcommon, the
  compositor, the kernel's socket buffers, the bus daemon, udisks2 and swap.
- A volume has one UUID locked and another unlocked, so `drives_order` and `drives_hidden` treat
  the two as different disks.

---

## 2026-12-23 — Extracting to FAT, exFAT and NTFS

**Done**
- An archive entry named "02:11" failed with "Invalid argument" on these disks. `run_extract()` now
  changes names by the same rule as a copy, at every depth and in the name of the folder that
  "Extract Here" makes. `TransferResult::renamed` counts them. `items` keeps the archive's names,
  which Ctrl+Shift+Z needs to extract them again.
- `fitting_names()` is shared through `names.hpp` and asks its caller which names are folders. For
  an archive, names and answers come from the listing of the whole folder, including the entries
  that are not extracted.
- Symbolic links are rewritten to the new names, even when a target passes through another link.
  The checks that keep links inside the extracted folder run on the rewritten target.
- Numbering many names that become the same one took quadratic time, in copies too. Now 262,144 of
  them take 0.16 s. If a photo's sidecars do not fit after 100 free numbers, they are numbered
  separately from it. Rewriting link targets stops after 4 million path parts; a link left with an
  old name is dropped and listed as an error.
- "A.txt" and "a.txt" are one name on these disks: on extraction the second file failed with "File
  exists", and two such folders were merged. The first now keeps its name and the others get a
  number ("a 2.txt"), in copies too. Files left out of the copy or extraction do not count here, so
  "a.txt" copied alone stays "a.txt". A photo and its sidecars change together.
- Enter on a file in an archive also works when the disk with the cache folder does not accept the
  file's name.

**Open**
- A link copied to NTFS keeps its target, so it breaks if the copy renames the file it points to.

---

## 2026-12-23 — More tabs than the bar has room for

**Done**
- Tabs stop shrinking at 90 px. Past that, the rest of them, the + and sometimes the tab shown were
  drawn beyond the window's right edge. `TabBar` now scrolls (`ui::Scroller`, wheel and touchpad)
  and brings a tab into view when it is shown or the width changes. Once you scroll away from the
  tab shown, opening or closing other tabs leaves the bar where it is. The tab shown has a line in
  the accent colour on top.
- When the tabs do not fit, the + stays at the right, beside a button with the number of tabs. The
  button opens a menu of all the tabs with the one shown marked.
- A window opens at most 32 tabs (`Browser::kMaxTabs`). At the limit the + is dimmed and the status
  bar says why nothing opened. "Open in New Tabs" opens as many folders as fit, and a closed tab
  waits for Ctrl+Shift+T until there is room. A folder that `nordend --activate DIR`
  or another program sends to a full window opens in the tab shown.
- `state.toml` still keeps up to 64 tabs, so a session saved with more than 32 comes back whole.
- `ContextMenu` scrolls when it is taller than the window, submenus too.

---

## 2026-12-23 — Names that FAT, exFAT and NTFS refuse

**Done**
- Copying "02:11" to FAT, exFAT or NTFS, or moving it there from another disk, failed with
  "Invalid argument". Each `\ : * ? " < > |` and control character is now replaced with `_`, and
  so is a dot or space at the end of a name, for files inside folders too.
  `TransferResult::renamed` counts the changed names for the status bar.
- `fitting_names()` works out the new names from the whole source folder before copying starts,
  so a file gets the same name whether it is copied alone or with others. If the new name belongs
  to another file in that folder, a number is added. darktable sidecars are renamed with their
  photo and never attached to a different one. On these disks, Keep both skips names that later
  files in the same transfer will need.
- Ctrl+Z after a move restores the original names (`TransferRequest::new_names`). After Keep both,
  a file moved as "P1 2.ORF" came back under that name instead of "P1.ORF".
- The disk is recognised by its type in mountinfo: `vfat`, `msdos`, `exfat`, `ntfs`, `ntfs3`, or
  `fuseblk` (ntfs-3g and exfat-fuse).
- The rule follows noctalia-dev/luciole `d155711`; no code was taken.

**Open**
- Ctrl+Z after a move does not restore names changed inside a moved folder.

---

## 2026-12-23 — Alternating rows in the details view

**Done**
- `[view] alternate_rows` (#282, by didntchooseaname) tints every other row of the details view,
  off by default and followed live. The key goes through the key table, the reader, the
  `settings.toml` overlay and the panel. Nordend draws a selected or hovered row without the
  tint: its own fill is inset, so the tint would show as a thin rim around it.

---

## 2026-12-22 — CONTRIBUTING after the settings panel

**Done**
- CONTRIBUTING.md still said there is no settings window. It now says where a new key goes (the
  key table, `config.example.toml`, the reader and the switches the compiler points at) and that
  the panel saves to `settings.toml`, while Nordend never writes `config.toml`.

---

## 2026-12-22 — Nordend 0.18.0

**Done**
- 0.18.0 released: Set Default Application (#267), texture bounds (#268), one UTF-8 check (#269),
  GL robustness and reset recovery (#270), software rendering (#271), lower memory use (#272), the
  config key table (#273), the `settings.toml` overlay (#274), the settings panel (#275, #277,
  #278), archives without `RENAME_NOREPLACE` (#276) and the translations (#279). Version, spec,
  Debian changelog, nordend-setup, README, CHANGELOG and features.md updated.
- Review of the whole series before the release (Opus 5.5, high): Left, Right and Delete in the
  settings search acted on the selected row while typing; fixed in #278. Nothing else survived
  checking: the overlay writes, `place_new_at()`, `mimeapps.list`, the GPU reset path, the
  software mode's environment and the UTF-8 checks.
- Credits: the overlay, the panel's search and hints, Quick Look's held thumbnail (0.16.6) and the
  archive fix follow noctalia-dev/luciole; the devlog entries say so. No code was taken.

---

## 2026-12-22 — Arrows and Delete in the settings search

**Done**
- The 0.18.0 series review found that `on_rows_` (Space in the settings search) guarded Space
  only: Left and Right stepped the selected row and Delete with an empty search unset it while the
  keyboard was in the search, so fixing a typo in "opacit" with Left lowered the window's opacity
  and wrote `settings.toml`, and Delete right after opening the card dropped the first row's
  override.
- `SettingsPanel::key()`: Left, Right, Home, End and Delete act on the selected row only on the
  rows (`on_rows_` and a row shown); otherwise they go to the search field and move the caret or
  delete a character. Up, Down, Page Up and Page Down still pick a row, Enter still acts on it.
- Tests: typing, Left, Delete, Home, Right and End edit the search and write nothing; Delete in an
  empty search unsets nothing; Down then Home picks the first row.

---

## 2026-12-22 — Archives on disks without RENAME_NOREPLACE

**Done**
- "Compress to …" and extracting placed their result with `renameat2(RENAME_NOREPLACE)` alone, so
  on NFS, NTFS-3G and other FUSE file systems, which refuse the flag with `EINVAL`, both failed
  with "Invalid argument" after the whole archive was written. Copies, moves, renames and the
  trash already had a fallback.
- `fs::place_new_at()` (`src/fs/src/operations.cpp`): `renameat2(RENAME_NOREPLACE)`, else a file
  or link takes the name through `linkat` (fails with `EEXIST` on a taken name, as the flag does)
  and its temporary name goes; a folder, or a file where `linkat` fails with anything but `EEXIST`
  (file systems say "no hard links" as `EPERM`, `EOPNOTSUPP`, `ENOTSUPP` from NFS, `EACCES` or
  `EIO`), is checked with `fstatat` and then renamed, as `rename_noreplace()` does. Both
  descriptors are closed before (the archive's at the end of the write, an extracted file's after
  it), so NFS and FUSE keep no `.nfsXXXX` or `.fuse_hiddenXXXX`.
- `close()` is now checked there: NFS and FUSE may report a write error (`EDQUOT`, `ENOSPC`,
  `EIO`) only then. The archive is refused and removed; the extracted file is left out with the
  error, as a read error leaves it.
- `compress.cpp` and `extract.cpp` `publish()` use it; "x 2" numbering is unchanged.
- `fs::place_new_at_without_noreplace()` is the fallback alone, for tests: a privileged mount of
  NFS or FUSE is not available to them.
- Tests: a file, a folder and a link placed onto a taken and a free name, with and without the
  flag; a missing source.

**Decisions**
- Semantics after noctalia-dev/luciole #518 (1.3.0, `5936f7a`); no code taken.

---

## 2026-12-22 — Space in the settings search

**Done**
- Space toggled or edited the selected row and was never typed, so a search of two words ("per
  folder") jumped into the first row's text field instead (found on a laptop build of main).
- It now works as in Find Files (`CommandPalette::in_list_`): `SettingsPanel::on_rows_` is set by
  Up, Down, Page Up, Page Down, Home, End and a click on a row, and cleared by any change of the
  search text or caret, a paste, a cut, a click in the field and opening the card. Only on the
  rows does Space act on the selected row; Shift+Space is always typed. The search caret fades
  while on the rows. Enter is unchanged.
- Tests: two words typed, Space toggling after Down, Shift+Space, typing going back to the search.

---

## 2026-12-22 — Settings panel

**Done**
- `views::SettingsPanel` (`src/views/src/settings_panel.cpp`): a card over the window, built like
  the shortcuts card, with every scalar key of `core::kConfigKeys` by section and a search field.
  Controls: switch (boolean), − value + (integer and float, the key's step and bounds), two segments
  (`[window] title_bar`), a text field (fonts, terminal) and a swatch with a hex field (`[syntax]`).
  A dot and ↺ mark a key `settings.toml` sets; "after restart" marks keys with `live = false`.
  Footer: Open config.toml (opens it, or goes to its folder when it does not exist) and Reset all
  (asks through the confirm card).
- Labels and section names are in the views; the key table's descriptions of scalar keys are now
  marked for translation and shown as the hints.
- `core::current_setting()` reads a key's value from a `Config` (the inverse of
  `apply_settings_overlay()`); `core::load_settings_snapshot()` gives `config.toml` alone and
  `settings.toml` over it, with the first problem that stops changes from applying: `config.toml`'s
  first (the watcher keeps the settings in use while it does not parse), then the overlay's.
- Opening: the gear in the status bar between split view and "?" (`StatusBar::kSettingsButton`,
  hidden without a handler), Ctrl+, (`Command::show_settings`, in the shortcuts card) and "Settings"
  in Ctrl+K. The file chooser and the test scene get no hooks, so none of them is there.
- `main.cpp` writes through a queue on the worker pool, one change after another in order; an error
  goes to the status bar. The config watcher refreshes the open panel when no write is waiting;
  the last write of a queue refreshes it too.
- `nordend-snapshot --settings CONFIG` gives the panel a config's files (changes are only logged).

**Decisions**
- Changes are shown at once and written in the background: `fsync` of the file and its folder
  stays off the loop thread. Steps of − and + wait 300 ms after the last one; closing the panel
  writes what waits. On quit `main.cpp` closes the panel and writes the rest of the queue before it
  exits, the one on the pool included (it waits for it, or writes it again).
- `[window] title_bar` has two values, so it is two segments instead of a drop-down list.
- Space toggles or edits the selected row and is not typed into the filter; Delete with an empty
  filter gives the selected key back to `config.toml`; Left and Right change the value, so the
  filter's caret does not move with them.
- While `settings.toml` has a problem (`read_overlay_for_update()` would refuse it anyway) the card
  only shows values, the problem without the folder, and "Open settings.toml"; Reset all still
  works. A problem in `config.toml` does the same with "Open config.toml".
- Closed, the panel frees its rows, both files' values and its text fields.
- `--config` naming `settings.toml` itself (or a link between the two files) gets no panel:
  `settings_overlay_is_config()` keeps it from rewriting or removing the user's config.

**Decisions**
- One card with a search over names, hints and keys, and a hint under each setting, after
  noctalia-dev/luciole's settings dialog; no code taken.

**Measured** (container, see benchmarks.md): first frame 26.2 → 26.3 ms, RSS and frame time the
same as `main` within noise.

---

## 2026-12-21 — Settings overlay (`settings.toml`)

**Done**
- Extended configuration loading (`src/core/include/nordend/core/config.hpp`,
  `src/core/src/config.cpp`) with a scalar overlay file `settings.toml` beside `config.toml`
  (`~/.config/nordend/settings.toml` by default, or beside `--config FILE`):
  - `load_config()` reads `config.toml` first and, if `settings.toml` exists beside it, parses the
    overlay on top of the loaded `Config` via `parse_config(..., ConfigMode::overlay)`. When
    `settings.toml` is absent, startup does only a single failing `open()` call.
  - Non-scalar keys (`terminal.args`, `sidebar.*_order`/`*_hidden`, `thumbnails.skip`, `[[action]]`)
    and unknown keys in `settings.toml` are reported with the overlay file path and ignored while
    keeping the rest of the overlay active. Control characters in overlay strings are rejected.
  - Refined overlay diagnostics: `read_hex` now reports the kept `#rrggbb` colour when a base colour
    came from `config.toml` (preserving `"using the theme's"` when unset), and a syntax or read error
    in `settings.toml` reports `"config.toml values kept"`. `--check-config` output for a standalone
    `config.toml` without an overlay is unchanged byte for byte; when `settings.toml` exists,
    `--check-config` checks and reports both files separately.
- Added the settings overlay data layer (`src/core/include/nordend/core/settings_overlay.hpp`,
  `src/core/src/settings_overlay.cpp`):
  - `SettingValue`, `SettingsOverlay`, `validate_setting()`, `format_settings_overlay()`,
    `parse_settings_overlay()`, `load_settings_overlay()`, `apply_settings_overlay()`,
    `set_setting()`, `unset_setting()`, and `reset_settings()`.
  - Pure TOML serializer emits keys in `kConfigKeys` order with a two-line header comment, escapes
    TOML basic strings after validating UTF-8 (`core::valid_utf8`) and rejecting control characters,
    formats floats via `std::to_chars` for exact round-trip, and validates every value against
    `kConfigKeys` before writing.
  - Atomic updates reuse `core::write_file_atomically()` (`mkostemp` `O_EXCL`, `0600` for new files
    or the existing mode, `fsync`, `rename`, directory `fsync` via `core::sync_directory()`,
    resolving symlinks to their target and touching the link). `set_setting()`, `unset_setting()`,
    and `reset_settings()` serialize on an exclusive `flock` lock file beside `settings.toml`,
    re-read the current overlay before writing so concurrent edits are preserved, and refuse to
    overwrite a file with read, syntax, unknown-key, or invalid-value problems. `reset_settings()`
    removes a regular file (`core::remove_file_atomically()`) or clears the target of a symlink
    while keeping the link intact.
- Extended `core::FileWatcher` (`src/core/include/nordend/core/file_watcher.hpp`,
  `src/core/src/file_watcher.cpp`) to watch multiple file names in one directory, settle from the
  last event using lazy re-arm, and skip creating watches when the name list is empty. Added
  `core::ConfigWatcher` to follow both `config.toml` and `settings.toml` plus symlink target
  directories outside the config folder (recomputed after reloads), and wired it into
  `src/app/main.cpp`. `--check-config` attributes `[syntax]` contrast notes to the file that set
  each colour.
- Added `TextFileStatus` to `core::TextFile` (`src/core/include/nordend/core/file.hpp`,
  `src/core/src/file.cpp`) so `load_config()` skips the overlay on any config read error (FIFO,
  directory, permission denied) via enum rather than error strings, and rejected trailing-slash or
  empty `--config` values in `src/app/cli.cpp`.
- Added unit tests in `tests/config_test.cpp` and `tests/file_watcher_test.cpp`, plus the
  `nordend-fuzz-settings` libFuzzer target (`tests/fuzz/fuzz_settings.cpp`,
  `tests/fuzz/CMakeLists.txt`).
- Updated `docs/config.example.toml`, `README.md`, and `docs/features.md`.

**Decisions**
- A separate `settings.toml` of overrides that Reset removes, after noctalia-dev/luciole's
  settings writer (`view_preference_writer`); no code taken.
- Kept `config.toml` strictly user-owned; Nordend never writes to it. All future settings-panel
  writes go through `settings.toml` so hand-written comments, formatting, arrays, and `[[action]]`
  blocks in `config.toml` stay untouched.
- Reused `core::write_file_atomically()` directly (same helper as `mimeapps.list`) instead of
  duplicating temporary-file and symlink-resolution logic.
- Unsetting the last override removes a regular `settings.toml` so future startups take the fast
  no-overlay path, while keeping symlinked files intact with an empty header-only target.

---

## 2026-12-21 — Configuration key table (`core::ConfigKey`)

**Done**
- Added a static `constexpr` configuration key table (`src/core/include/nordend/core/config_keys.hpp`,
  `src/core/src/config_keys.cpp`) covering all 33 documented entries of `config.toml` (32 keys
  across 11 sections plus the `[[action]]` table array):
  - Each entry stores its section, key name, value type (`boolean`, `integer`, `floating`,
    `enumeration`, `string`, `color`, `string_array`, `table_array`), default value, numeric bounds
    and step (with `double` bounds/step for floating keys) or allowed enum values, whether it
    applies live or at the next start, whether it is scalar (for the upcoming settings overlay and
    panel), whether it is optional/unset by default (`terminal.program` and `[syntax]`), and a
    one-line English description.
  - Added compile-time validation of table invariants (entry count matching `ConfigKeyId::count`,
    contiguous section blocks, unique `(section, name)` pairs, bounds/step/optional/enum
    consistency, alignment with `Config::Syntax::kKeys`), validation helpers (`accepts_int()`,
    `accepts_float()`, `accepts_string()`, `parse_color()`, `accepts_color()`, `enum_index()`,
    `enum_value()`), and linear lookup helpers (`config_keys()`, `find_config_key()`,
    `has_config_section()`, `config_section_count()`), with zero startup allocations.
- Switched `core::Config` defaults (`src/core/include/nordend/core/config.hpp`) and the TOML
  document reader (`src/core/src/config.cpp`) to draw section names, key names, defaults (including
  `Config::Window::kDefaultTitleBar`), numeric bounds, string/hex-colour validation, and enum values
  from the table without changing any parsed result or `--check-config` diagnostic output. `read_enum`
  now preserves the existing value on error (matching `read_bool`/`read_int`/`read_string`) and
  `parse_config()` accepts an optional `Config base` parameter.
- Added tests in `tests/config_test.cpp` verifying 1:1 parity between the key table,
  `docs/config.example.toml`, and `core::Config{}`, section contiguity, numeric steps, `double`
  fractional bounds, string/colour/range/enum validator parity with the parser, and enum
  preservation when parsing onto a non-default base `Config`.

**Decisions**
- Kept legacy compatibility aliases (`[sidebar]` `devices_order` and `devices_hidden`), custom path
  filtering for `[thumbnails] skip`, and per-entry `[[action]]` validation (`read_action` /
  `read_action_exec`) hand-written in `src/core/src/config.cpp` rather than turning the parser into
  a generic engine.
- Stored scalar defaults directly in trivially copyable `constexpr` fields without `std::optional`
  or `std::variant` so the table stays in `.rodata` and avoids GCC `-O3` `-Wmaybe-uninitialized`
  warnings.

---

## 2026-12-21 — Lower memory use (Quick Look mipmaps, idle malloc_trim, fs::Entry layout)

**Done**
- Added an optional `ui::Mipmaps` parameter (`yes` default, `no` opt-out) to `ui::Texture::make()`
  (`src/ui/include/nordend/ui/texture.hpp`, `src/ui/src/texture.cpp`):
  - `Mipmaps::no` skips `glGenerateMipmap()`, sets `GL_TEXTURE_MIN_FILTER` to `GL_LINEAR`, and
    reports exact base image bytes in `Texture::bytes()` instead of adding the ~1/3 mipmap overhead.
  - Stored `mipmaps_` in the existing padding after `id_` so `sizeof(ui::Texture)` is unchanged.
- Switched Quick Look's sharp image upload (`QuickLook::draw_image()` in
  `src/views/src/quick_look.cpp`) to `ui::Mipmaps::no`: sharp previews are requested at the
  preview area's physical pixel size and drawn at most 1:1 (`max_physical_scale = 1.0`). When
  the window shrinks so the current sharp image would be drawn below 0.5x physical scale on
  either axis, Quick Look debounces for 200 ms (`EventLoop` timer, lazy re-arm without per-frame
  syscalls) and re-requests the current slot at the new size while keeping the existing sharp
  texture on screen until the replacement arrives. Grid thumbnails, Quick Look thumbnails (drawn
  up to 2x), and cached video thumbnails keep mipmaps.
- Added `core::IdleTrim` (`src/core/include/nordend/core/memory.hpp`, `src/core/src/memory.cpp`):
  - Coalesces memory-freeing events into a single deferred `EventLoop` timer (`2000 ms` quiet
    window) calling `core::give_back_free_memory()` (`malloc_trim(0)`) on glibc only; on non-glibc
    (musl) the default constructor is a no-op and never arms a timer.
  - `note_activity()` postpones a pending trim while frames or input arrive without touching the
    event loop on the hot path, so `malloc_trim(0)` never runs during drawing or input handling.
  - Wired into `views::Browser` (`src/views/include/nordend/views/browser.hpp`,
    `src/views/src/browser.cpp`) for closing Quick Look (`QuickLook::set_close_handler`), closing
    a tab (`Browser::remove_tab`), and leaving a folder with at least 10 000 entries
    (`Folder::set_destroy_handler` wired through `ColumnView`, `GridView`, and `DetailsView`).
- Moved `fs::Entry::is_hidden` next to `is_link` (`src/fs/include/nordend/fs/entry.hpp`),
  shrinking `sizeof(fs::Entry)` from 104 B to 96 B on x86_64 glibc/libstdc++ (checked with
  `static_assert`).
- Added unit tests in `tests/renderer_runs_test.cpp`, `tests/quick_look_test.cpp`, and
  `tests/memory_test.cpp`, plus the measurement table skeleton in `docs/benchmarks.md`.

**Decisions**
- Visual inspection in the container showed noticeable aliasing when a Quick Look window with a
  non-mipmapped sharp texture shrank by more than 2x. Reloading only the current slot after a
  200 ms quiet debounce once physical scale drops below 0.5x keeps sharp images crisp after a
  shrink without paying the ~1/3 mipmap cost, without flashing a thumbnail, and without
  reloading neighbours or triggering on window growth.
- Used lazy re-arm in `core::IdleTrim` and `QuickLook`'s resize debounce: activity updates a
  timestamp without touching `timerfd` on every frame or pointer event, and the single timer
  re-arms once for any remaining quiet window.

---

## 2026-12-21 — Explicit software rendering mode (`--software` and `[render] software`)

**Done**
- Added `--software` CLI flag (`src/app/cli.hpp`, `src/app/cli.cpp`) and `[render] software = false`
  config key (`src/core/include/nordend/core/config.hpp`, `src/core/src/config.cpp`):
  - Precedence is `--software` > `[render] software` > external `LIBGL_ALWAYS_SOFTWARE`.
  - When enabled by the flag or config, `main()` sets `LIBGL_ALWAYS_SOFTWARE=1` single-threaded
    before `SignalFd`, `ui::Display`, `ui::EglContext`, and `core::WorkerPool` start.
  - Explicit `--activate` fast path (and config-driven `activate_existing` hand-off) still exits
    before reading GL or touching `LIBGL_ALWAYS_SOFTWARE`.
  - Live reloads of `config.toml` log once when `[render] software` changed, noting it takes effect
    at the next start.
  - `nordend --about` reads the config (honoring `--config`), applies `--software` / `[render]
    software` before creating its surfaceless `ui::Offscreen`, and appends where software mode
    came from (`--software`, `[render] software`, or `LIBGL_ALWAYS_SOFTWARE`) to the `Graphics:`
    line.
  - The internal bookmark folder chooser (`nordend --pick --folders`) forwards `--software` when
    the parent window was started with it.
- Kept process-only environment overrides out of child processes in one place (`core::spawn` and
  `core::spawn_clone` in `src/core/include/nordend/core/spawn.hpp`, `src/core/src/spawn.cpp`):
  - `core::set_process_only_env()` sets the variable for Nordend itself and records whether it was
    absent or had a different value before. Both `spawn_posix` and `spawn_clone` filter `envp` on
    spawn (zero allocations when no overrides are active), covering `platform::Launcher` (Opener,
    terminal, actions, scripts, FileManager1), `platform::ProgramOutput`, `platform::version_of`,
    and `isolate::Helpers`.
  - When `LIBGL_ALWAYS_SOFTWARE` was already set by the user before startup, children keep the
    user's original value unchanged.
- Updated `docs/config.example.toml`, shell completions (`data/completions/`), `README.md` (CLI
  option list), and `docs/features.md`.
- Added unit tests in `tests/config_test.cpp`, `tests/application_test.cpp`, `tests/spawn_test.cpp`,
  and `tests/platform_test.cpp`.

**Decisions**
- Filtered child environments inside `core::spawn` / `core::spawn_clone` rather than only in
  `platform::Launcher` so every child process path (including `ProgramOutput`, `about::version_of`,
  and `isolate::Helpers`) obeys the same rule automatically, with a fast-path atomic flag so normal
  GPU runs incur zero overhead.
- Treated `--software` like `--config` in `parse_args()` (accepted alongside any command and applied
  where GL is used: window modes and `--about`) so wrapper scripts or aliases with `--software` do
  not break `--version` or `--check-config`.

---

## 2026-12-21 — OpenGL ES context robustness and reset recovery

**Done**
- Added shared EGL robustness and reset-recovery helpers (`src/ui/src/egl_robustness.hpp`) used
  by both `ui::EglContext` (`src/ui/src/egl_context.cpp`) and `ui::Offscreen`
  (`src/ui/src/offscreen.cpp`):
  - Requests robust buffer access and `LOSE_CONTEXT_ON_RESET` only when the EGL display advertises
    `EGL_EXT_create_context_robustness`, using EGL 1.5 core tokens
    (`EGL_CONTEXT_OPENGL_ROBUST_ACCESS`, `EGL_CONTEXT_OPENGL_RESET_NOTIFICATION_STRATEGY` =
    `EGL_LOSE_CONTEXT_ON_RESET`) on EGL 1.5+ and the `_EXT` tokens on EGL 1.4. If robust context
    creation fails, logs a debug message and falls back to the plain OpenGL ES 3.0 attribute list;
    without the extension, creation is unchanged with zero extra cost.
  - Resolves `glGetGraphicsResetStatusKHR` (via `GL_KHR_robustness`) or
    `glGetGraphicsResetStatusEXT` (via `GL_EXT_robustness`) with `eglGetProcAddress` once the
    context is current.
- Added per-frame reset detection and recovery in `ui::Window` (`src/ui/src/window.cpp`):
  - Queries `glGetGraphicsResetStatus` once per frame right after `eglSwapBuffers` (and handles
    `EGL_CONTEXT_LOST` from `eglMakeCurrent` and `eglSwapBuffers`). In Mesa, `GetGraphicsResetStatus`
    returns `GLenum` and is marshalled synchronously under `glthread`, so it calls
    `_mesa_glthread_finish()`, which is already drained by `eglSwapBuffers` (`dri_flush`) and
    queries kernel reset status without waiting on the GPU.
  - On reset, invalidates the process-wide `ui::Texture` context epoch
    (`Texture::advance_context_generation()`), abandons `Renderer`'s programs, VAOs, VBOs and glyph
    atlases without calling `glDelete*` in the replacement context, recreates the `EGLContext`,
    `wl_egl_window`, `EGLSurface` and `Renderer`, notifies `views::Browser::on_context_lost()` so
    `Thumbnails` and `QuickLook` forget old textures and reload visible entries, and redraws
    immediately.
  - Caps recovery to 3 attempts within a 10 s sliding window (`ui::ResetLimiter` /
    `ui::ResetRecovery`). Exceeding the limit or failing to recreate abandons GL handles, logs an
    error (including the count of pending transfers stopped), and exits the event loop cleanly.
- Updated startup logging (`GL: renderer | version (robust|non-robust)`) and `nordend --about`
  (`Graphics: renderer (robust|non-robust)`). `nordend-snapshot` also queries
  `offscreen.graphics_reset_status()` once per rendered frame so `--bench` exercises the per-frame
  check.
- Added offscreen EGL tests in `tests/gl_robustness_test.cpp` using a reset-status injection hook
  on `ui::Offscreen`, covering extension matching, sliding-window rate limiting, renderer and
  glyph-atlas recreation, safe destruction of stale `ui::Texture` handles without deleting reused
  texture IDs in the new context, `Thumbnails` and `QuickLook` texture reload after context loss,
  repeated resets within the limit, and clean fatal handling once the limit is exceeded.
- Updated `docs/features.md`.

**Decisions**
- Used `EGL_EXT_create_context_robustness` as the capability gate (with EGL 1.5 core tokens on
  EGL 1.5+ and `_EXT` tokens on EGL 1.4), avoiding `EGL_KHR_create_context` whose robustness flags
  are invalid for OpenGL ES (`EGL_BAD_ATTRIBUTE`).
- On fatal context loss after exceeding the retry limit, Nordend logs any active transfers and
  quits instead of opening the quit-confirmation modal, because that dialog requires a working
  OpenGL renderer and would otherwise block shutdown invisibly.

---

## 2026-12-21 — Unified UTF-8 validation and Open With in archives

**Done**
- Added header-only `core::valid_utf8()` (`src/core/include/nordend/core/utf8.hpp`) checking
  RFC 3629 UTF-8 (no overlong encodings, UTF-16 surrogates, or code points above U+10FFFF) with
  an 8-byte ASCII fast path and `std::string_view` / `std::span<const std::uint8_t>` overloads.
- Replaced duplicate UTF-8 validators with `core::valid_utf8()`:
  - `views::State` and `views::Browser` (`src/views/include/nordend/views/state.hpp`,
    `src/views/src/state.cpp`, `src/views/src/browser.cpp`): fixed a missing upper bound on
    `lead >= 0xE0U` that accepted `0xF5..0xFF` lead bytes and could write invalid UTF-8 to
    `state.toml`.
  - `fs::run_compress()` (`src/fs/src/compress.cpp`): fixed missing checks for 3/4-byte overlong
    sequences, surrogates, and code points above U+10FFFF when setting the ZIP UTF-8 flag.
  - `platform::with_default()` (`src/platform/src/applications.cpp`).
  - `platform::dbus` (`src/platform/dbus/src/wire.cpp`, `src/platform/dbus/src/match.cpp`,
    `src/platform/dbus/CMakeLists.txt`): unified D-Bus string and match-rule validation through
    `wire::is_valid_string()` (`!text.contains('\0') && core::valid_utf8(text)`).
  - Isolated format helpers (`src/formats/document/src/output.cpp`,
    `src/formats/archive/src/zip.cpp`), reusing their existing `src/core/include` header path.
- Hid **Open With…** in the command palette inside archives (`src/views/src/browser_palette.cpp`),
  matching the context menu: `open_with_palette()` passed virtual archive paths directly to
  `Opener::open()` without extracting a copy, failing with `ENOTDIR`/`ENOENT` on `chdir` or
  handing a nonexistent path to the target application.
- Added unit tests (`tests/utf8_test.cpp`, `tests/state_test.cpp`,
  `tests/command_palette_test.cpp`) and a `nordend-fuzz-utf8` target
  (`tests/fuzz/fuzz_utf8.cpp`, `tests/fuzz/CMakeLists.txt`) checking `core::valid_utf8()` against
  an independent RFC 3629 decoder and `mbrtowc` in `C.UTF-8`.

**Decisions**
- Kept `core::valid_utf8()` header-only in `nordend/core/utf8.hpp` so `nordend_platform_dbus`,
  `nordend_formats_document`, and `nordend_formats_archive` share it without linking
  `nordend::core`.
- Left `formats::text::utf8_prefix()` (`src/formats/text/src/read.cpp`) separate because it
  returns the valid prefix length before a truncated trailing sequence rather than a boolean.

---

## 2026-12-21 — GPU texture and glyph-atlas bounds checks

**Done**
- Replaced the unchecked `ui::Texture` constructor with `ui::Texture::make()`
  (`src/ui/include/nordend/ui/texture.hpp`, `src/ui/src/texture.cpp`) using a private passkey so
  callers handle upload refusal without exceptions on the draw loop:
  - Validates `width > 0`, `height > 0`, overflow-safe `width * height * 4 == premultiplied_rgba.size()`,
    and `width, height <= GL_MAX_TEXTURE_SIZE` before `glTexImage2D`.
  - Queries `GL_MAX_TEXTURE_SIZE` once per context via `ui::Texture::refresh_max_size()` (called
    from `ui::Offscreen` and `ui::Renderer` creation), passing the renderer's limit directly to
    `ui::Texture::make()` where available and keeping an atomic snapshot for worker threads;
    `ui::Offscreen` restores the previous snapshot on destruction so tests stay order-independent.
  - Drains `glGetError()` once after `glTexImage2D` and `glGenerateMipmap`, deleting the texture
    handle and returning `nullptr` with one `log::warn` on `GL_OUT_OF_MEMORY` or any other GL error.
  - Computes `Texture::bytes()` as `base + (base / 3)` to avoid an intermediate `* 4` overflow on
    32-bit `size_t`.
- Extracted `ui::GlyphAtlas` (`src/ui/src/glyph_atlas.hpp`) from `src/ui/src/renderer.cpp`:
  - `insert()` rejects `width <= 0`, `height <= 0`, `pixels == nullptr`, buffer sizes smaller than
    `width * height * texel_bytes`, and dimensions exceeding the atlas without signed overflow or
    mutating cursor state on failure.
  - Clamps `max_size` to `min(kAtlasMaxSize, GL_MAX_TEXTURE_SIZE)` and `start_size` to
    `min(kAtlasStartSize, max_size)`, binds its own texture before `glTexParameteri`, drains GL
    errors on `allocate()`, resets `size_` if fallback allocation fails, and logs OOM once per
    failure.
- Updated upload callers (`src/views/src/thumbnails.cpp`, `src/views/include/nordend/views/quick_look.hpp`,
  `src/views/src/quick_look.cpp`):
  - `Thumbnails::fetch()` remembers a `nullptr` texture upload as a failed slot (covered by
    `max_failed_slots_`), counts only succeeded uploads toward the per-frame upload budget, and
    never retries or warns on subsequent frames.
  - `QuickLook` caps requested dimensions to `GL_MAX_TEXTURE_SIZE`, downscales any image still
    exceeding `GL_MAX_TEXTURE_SIZE` on the worker with `picture::scale_to_fit()` before
    `picture::premultiply()` (same guard in `Thumbnails::fetch()`), passes `renderer.max_texture_size()`
    to `ui::Texture::make()`, records `image_upload_failed` so rejected uploads fall back cleanly
    without retrying every frame, and drops failed video thumbnail uploads straight to the info
    card on the same frame.
- Added offscreen EGL unit tests in `tests/renderer_runs_test.cpp`, `tests/thumbnails_test.cpp`,
  and `tests/quick_look_test.cpp` covering zero dimensions, under/oversized pixel buffers,
  `size_t` overflow in `width * height * 4`, dimensions exceeding `GL_MAX_TEXTURE_SIZE`,
  `Offscreen` snapshot restoration, invalid glyph bitmaps, shelf preservation on failed `insert()`,
  zero-sized atlas binding isolation, atlas clamping, non-retrying `nullptr` handling in
  `Thumbnails` and `QuickLook` (sharp image and thumbnail), and worker-side downscaling of
  oversized images.
- Updated `docs/features.md`.

---

## 2026-12-21 — Set Default Application (For #241)

**Done**
- Added **Set Default Application…** to the end of the Open With submenu and next to Open With…
  in the command palette (silovaa's issue #241):
  - Pure formatter `platform::with_default()` and I/O helper `platform::set_default_application()`
    (`src/platform/include/nordend/platform/applications.hpp`,
    `src/platform/src/applications.cpp`): validates the MIME type, desktop ID (rejecting empty
    strings, control characters, `;`, `=`, `[`, `]`, `\`, `/`, edge spaces and invalid UTF-8) and
    existing file text (NUL bytes, invalid UTF-8, 1 MiB read limit via `core::read_text_file`);
    canonicalizes MIME aliases against `MimeDatabase`; updates only the first matching key in
    `[Default Applications]` (selected ID first, remaining entries preserved without duplicates,
    trailing `;`) while keeping all other sections, key order, comments, blank lines and LF/CRLF
    line endings byte for byte; writes atomically to `$XDG_CONFIG_HOME/mimeapps.list` through
    `core::write_file_atomically()` (preserving permissions and following symlink chains without
    replacing the link).
  - `platform::Opener::choices()` and `platform::Opener::set_default()`
    (`src/platform/include/nordend/platform/opener.hpp`, `src/platform/src/opener.cpp`):
    `choices()` returns the detected canonical MIME type alongside candidate applications so
    `set_default()` saves that exact type without re-sniffing the file; saves are serialized in a
    loop-thread FIFO queue (one write at a time); after saving, `default_for()` is checked and if
    a higher-priority `<desktop>-mimeapps.list` in `$XDG_CONFIG_HOME` still overrides the choice,
    the status bar message names that file without modifying it.
  - `views::Browser` (`src/views/include/nordend/views/browser.hpp`,
    `src/views/src/browser.cpp`, `src/views/src/browser_palette.cpp`, `src/app/main.cpp`): reuses
    the command palette as the picker (instant when launched from Open With because the loaded
    choices are passed straight through), shows the target MIME type in the prompt and marks the
    current default; hidden in `--pick`, the trash, archives, on folders and on mixed-type
    selections.
  - Added unit tests in `tests/platform_test.cpp`, `tests/context_menu_test.cpp` and
    `tests/command_palette_test.cpp`, refreshed `po/nordend.pot`, and updated `docs/features.md`.

**Decisions**
- Reused the command palette (matching `open_with_palette()`) rather than adding a new dialog:
  filtering, keyboard navigation, Enter to confirm and Escape to cancel already match Open With.
- Hid the action on folders (Open With handles `inode/directory`, but Enter in Nordend always
  navigates into a folder and rewriting `inode/directory` changes the desktop-wide file manager)
  and on mixed-type selections (single-type multi-file selections remain active).
- Left `core::write_file_atomically()` unchanged because it already preserves existing file modes
  and atomically updates the resolved target of symlink chains while keeping the symlink intact.

---

## 2026-12-20 — Nordend in nixpkgs

**Done**
- NixOS/nixpkgs#597060 (`nordend: init at 0.17.1`) merged on 2026-12-19, with 0rgl as the
  maintainer. README's Nix section now starts with the nixpkgs package (unstable channels
  only; NixOS 26.11 does not have it) and keeps the flake for releases not yet in nixpkgs.
- The website's "Get it" paragraph names the nixpkgs package.

---

## 2026-12-18 — Nordend 0.17.1

**Done**
- 0.17.1 released: globs in Find Files (#258), video thumbnails from the shared cache (#259),
  the FileManager1 argv budget (#260), non-dumpable preview helpers (#261), Udisks and
  SystemdMounts reconnecting after losing the system bus (#262). Version, spec, Debian
  changelog, nordend-setup, README, CHANGELOG and features.md updated.
- Review of the whole series before the release (Opus 5.5, high): cached thumbnails had no size
  limit, SystemdMounts gave up when systemd was not yet back after a bus restart, a borrowed
  error string in `on_bus_lost()`, and two comparisons to other programs; all fixed in #263. A
  reported exponential `fnmatch` case was measured at 0.016 ms on 255-byte names and dropped.
- All 15 fuzz targets ran 15 minutes on the series before #263 with no finding.

---

## 2026-12-18 — Review fixes for 0.17.1

**Done**
- Bounded cached thumbnail dimensions and downscaled larger fallback hits:
  - Added `picture::png_dimensions()` (`src/picture/include/nordend/picture/png.hpp`,
    `src/picture/src/png.cpp`) to read width and height from the PNG `IHDR` chunk without decoding
    pixels.
  - Updated `thumbs::Cache::get()` and `thumbs::Cache::lookup()`
    (`src/thumbs/include/nordend/thumbs/cache.hpp`, `src/thumbs/src/cache.cpp`) to reject cached
    PNGs whose longer side exceeds `pixels(candidate)` before full decoding (with a post-decode
    check as well). When `lookup()` uses a larger directory than requested, it downscales on the
    worker with `picture::scale_to_fit()` to `pixels(requested)` and reports the requested `Size`
    while keeping `full_width`/`full_height` and `shown_width`/`shown_height` intact.
  - Added oversized-PNG and fallback-downscale coverage in `tests/thumbs_test.cpp`, updated
    `tests/thumbnails_test.cpp`, and noted downscaling in `docs/benchmarks.md`.
- Made `platform::SystemdMounts` retry transient `ServiceUnknown`/`NameHasNoOwner` after
  reconnect (`src/platform/include/nordend/platform/systemd_mounts.hpp`,
  `src/platform/src/systemd_mounts.cpp`):
  - Once `org.freedesktop.systemd1` has answered on the bus, a missing service after bus restart
    retries through `ReconnectBackoff` (up to 30 s) instead of stopping permanently, calling
    `backoff.note_ready()` only after systemd itself replies so failed retries keep backoff
    logging quiet. Startup without systemd still stops without retrying.
  - Decision: kept the last known mount snapshot while waiting for systemd to return, matching
    `on_bus_lost()` so `fs::missing_mount()` protection stays active across brief bus restarts.
  - Updated `tests/dbus_clients_test.cpp` to cover startup without systemd on an existing bus and
    late systemd registration after reconnect.
- Copied `connection->last_error().reason` into a `std::string` at the start of `on_bus_lost()` in
  `src/platform/src/udisks.cpp` and `src/platform/src/systemd_mounts.cpp` so the reason string
  stays valid across callbacks.
- Rewrote two comparisons to other programs in `src/views/include/nordend/views/fuzzy.hpp` and
  `docs/features.md` to describe the behaviour directly.

---

## 2026-12-18 — System bus reconnect for `Udisks` and `SystemdMounts`

**Done**
- Added automatic system-bus reconnection with exponential backoff (1, 2, 4, 8, 16 s, then 30 s) to
  `platform::Udisks` and `platform::SystemdMounts`, closing the 2026-12-17 open point ("Udisks and
  SystemdMounts do not reconnect after losing the system bus"):
  - Private helper `platform::ReconnectBackoff` (`src/platform/src/reconnect_backoff.hpp`)
    doubles the retry interval without overflow, schedules at most one loop timer, logs one line on
    bus loss, at most one line for failed retries during backoff, and one line with the attempt
    count once reconnected, and resets back to the initial delay only after a connection survives at
    least `max_delay` (30 s) so repeated drops cannot force a tight reconnect loop; named defaults
    `kDefaultReconnectInitial` (1 s) and `kDefaultReconnectMax` (30 s) live on `Udisks` and
    `SystemdMounts`.
  - Added an optional `log_loss` flag to `DbusLoop` (`src/platform/include/nordend/platform/dbus_loop.hpp`,
    `src/platform/src/dbus_loop.cpp`) so reconnecting clients own their bus-loss logging instead of
    logging "no longer following it" on every retry failure.
  - `platform::Udisks` (`src/platform/include/nordend/platform/udisks.hpp`,
    `src/platform/src/udisks.cpp`): remembers its bus address (including explicit test addresses)
    and accepts optional test backoff bounds; reconnects only after losing a working connection
    (a missing bus or udisks2 at startup still logs once and stays idle); on bus loss clears
    `objects`/`volumes`, fails every pending loop-probe timer immediately alongside in-flight D-Bus
    calls so every caller gets an error once, notifies `changed()`, and tears down the old
    `DbusLoop`/`Connection` from the retry timer rather than inside the lost handler. Also
    subscribes to `org.freedesktop.DBus.NameOwnerChanged` (`arg0='org.freedesktop.UDisks2'`) to
    clear volumes when udisks2 disappears and run a full `GetManagedObjects` when a new owner
    takes the name.
  - `platform::SystemdMounts` (`src/platform/include/nordend/platform/systemd_mounts.hpp`,
    `src/platform/src/systemd_mounts.cpp`): remembers its bus address and accepts optional test
    backoff bounds; reconnects only after losing a working connection, keeps the last known mount
    snapshot while disconnected, resets `subscribed`/`subscribe_failed` on reconnect so the new
    connection re-subscribes and refreshes `.mount` units, and stops permanently without retrying
    if systemd is absent (`service_unavailable`) at start or after reconnecting.
- Added unit tests for `ReconnectBackoff` and private `dbus-daemon` tests in
  `tests/dbus_clients_test.cpp` covering startup without a bus, `NameOwnerChanged` restarts,
  bus kill and restart on the same socket, once-only errors for pending `mount`/`unmount`/loop
  probes, exponential backoff growth, short-lived connections not resetting backoff,
  `service_unavailable` after reconnect, destruction during backoff, and file-descriptor counts.
- Updated `docs/features.md` (Disks section).

---

## 2026-12-18 — Non-dumpable preview helpers (`PR_SET_DUMPABLE`)

**Done**
- Set `prctl(PR_SET_DUMPABLE, 0)` alongside resource limits before seccomp in `enter_sandbox()`
  (`src/isolate/src/sandbox.hpp`, `src/isolate/src/sandbox.cpp`), verified via `PR_GET_DUMPABLE`
  and recorded in `SandboxStatus::non_dumpable` and `SandboxStatus::limited`. Skipped in sanitizer
  builds (`kSanitized`) so LeakSanitizer can still trace itself with `ptrace`.
  - Why: `RLIMIT_CORE = 0` alone still invokes pipe `core_pattern` handlers (such as
    `systemd-coredump`) on every `SIGSYS`/`SIGABRT`/`SIGSEGV`; marking the helper non-dumpable
    skips core dumping in the kernel and also blocks `ptrace` and `/proc/<pid>/mem` from other
    processes of the same user.
  - Audited all `/proc` reads in `src/`: none read `/proc/<helper_pid>/...` (Nordend controls
    helpers only over their socket, `kill(SIGKILL)`, and `waitpid`, all unaffected by
    `PR_SET_DUMPABLE = 0`).
- Marked test helpers that do not enter `enter_sandbox()` non-dumpable as well
  (`tests/fake_preview_helper.cpp`, `landlock` mode in `tests/sandbox_probe.cpp`, outside
  sanitizer builds).
- Changed the portal crash test picker script in `tests/portal_service_test.cpp` from
  `kill -SEGV $$` to `kill -KILL $$` so it still tests non-`SIGTERM` signal termination
  (`kResponseOther`, discarding partial stdout) without triggering core dump handlers.
- Added `"dumpable"` mode to `tests/sandbox_probe.cpp` and a test in `tests/sandbox_test.cpp`
  checking `SandboxStatus::non_dumpable` (via `PR_GET_DUMPABLE`) and verifying that
  `/proc/<pid>/mem` refuses `open()` with `EACCES` when running unprivileged without sanitizers.
- Updated sandbox descriptions in `docs/features.md` and `README.md`.

---

## 2026-12-18 — FileManager1 argv budget

**Done**
- Added total `execve()` argv + environment budget checking to `org.freedesktop.FileManager1`
  (`src/portal/include/nordend/portal/file_manager.hpp`, `src/portal/src/file_manager.cpp`),
  closing the 2026-12-17 open point ("FileManager1 has no total budget for the size of its
  arguments"):
  - Pure `argv_bytes()` and `argv_fits()` count `strlen + 1 + sizeof(char*)` per argument (with the
    program path at `argv[0]`) and per environment entry, plus the two terminating null pointers,
    using saturating addition; the D-Bus handler measures `argv` together with the child
    environment (`environ` scanned via `std::string_view` with the same key-replacement rules as
    `platform::Launcher::spawn()`, plus `XDG_ACTIVATION_TOKEN` / `DESKTOP_STARTUP_ID`) in one
    allocation-free pass that returns both the total byte size and whether any entry hits
    `kMaxSingleArgBytes`.
  - `argv_budget()` always uses half of `sysconf(_SC_ARG_MAX)`, falling back to half of
    `kFallbackArgvBudget` (64 KiB, half of Linux's guaranteed 128 KiB minimum `ARG_MAX`) when
    `sysconf` returns `<= 0` or less than `kFallbackArgvBudget`; any single argument or environment
    entry whose length including NUL exceeds Linux's 128 KiB `MAX_ARG_STRLEN`
    (`kMaxSingleArgBytes`) is also rejected.
  - Checked in the D-Bus method handler before sending the reply: oversized calls log a warning
    with the URI count, byte size, and budget, return `org.freedesktop.DBus.Error.LimitsExceeded`
    (`"too many files"`), and never spawn `nordend`. Normal lists are unchanged.
- Added unit tests for `argv_budget()` / `argv_bytes()` / `argv_fits()` and a private `dbus-daemon`
  test for oversized `ShowItems` rejection followed by a normal call in
  `tests/file_manager_test.cpp`.

---

## 2026-12-18 — Cached video thumbnails from freedesktop cache (For #246)

**Done**
- Added read-only cache lookup `thumbs::Cache::lookup()` (`src/thumbs/include/nordend/thumbs/cache.hpp`,
  `src/thumbs/src/cache.cpp`) with the same checks as `get()` (`stat`, `access(R_OK)`, `skipped`
  folders, cache self-exclusion) and strict `Thumb::URI` + `Thumb::MTime` validation (no stale
  entries even at `normal`). Checks the requested size first, then larger sizes upward and smaller
  sizes downward, decoding PNGs via wuffs with a bounded `O_NOFOLLOW` regular-file read; never
  generates thumbnails, writes PNGs, or creates `fail/` markers. Recorded the matched `Size` on
  `thumbs::Thumbnail`.
- Added inline `views::is_video_mime()` (matching the `video/` MIME prefix only) and
  `views::Thumbnails::lookup()` (`src/views/include/nordend/views/thumbnails.hpp`,
  `src/views/src/thumbnails.cpp`) without adding a new engine family in `data/engines`: runs
  cache-only lookups on workers, remembers misses per `(file, modified_ns, size)` with an LRU cap
  (`kMaxFailedSlots = 4096`), and skips the in-flight scan in `end_frame()` when idle.
- Wired cached video thumbnails into `GridView` (`src/views/src/grid_view.cpp`), `InfoPane`
  (`src/views/src/info_pane.cpp`, shown like an image when present and unchanged otherwise), and
  `QuickLook` (`src/views/include/nordend/views/quick_look.hpp`, `src/views/src/quick_look.cpp`,
  showing the `large` cached thumbnail as an image capped at 2x physical pixels via
  `video_thumbnail_rect()` instead of the info card when available, sharing the `own`/`peek`/`held`
  stage logic with `draw_image()` and keeping existing metadata and info card fallback). Archive
  entries remain unchanged.
- Added unit tests in `tests/thumbs_test.cpp`, `tests/thumbnails_test.cpp`, and
  `tests/quick_look_test.cpp`, and updated `docs/features.md`.

**Measured**
- `Cache::lookup()` on 1 000 files in [benchmarks](benchmarks.md#video-thumbnails-from-the-shared-cache-0171):
  a miss costs about 5 µs (four sizes tried), a hit 0.16-0.32 ms (PNG decode, on a worker).

---

## 2026-12-18 — Glob patterns in Find Files (For #217)

**Done**
- Added filename glob matching to Find Files (Ctrl+F) in `FuzzyQuery::path_rank()` and
  `FuzzyQuery::path_positions()` (`src/views/include/nordend/views/fuzzy.hpp`,
  `src/views/src/fuzzy.cpp`), keeping command palette matching (`score()` / `positions()`)
  unchanged.
- Any space-separated term containing `*` or `?` matches the entry's filename via `fnmatch`
  (`FNM_CASEFOLD`), mixing freely with fuzzy terms (`faktura *.pdf`), while bracket-only terms
  without `*` or `?` (such as `[2024]`) stay fuzzy so literal bracketed names still match.
- Glob terms leave `PathRank::Tier` and fuzzy score untouched (sorting pure glob results by depth
  and path) and add no highlight positions, while mixed queries keep highlighting their fuzzy
  terms. Aligned `match_paths()`'s full-heap cutoff in `src/views/src/file_finder.cpp` with
  `better()`'s lexicographical tie-breaker so equal-depth, equal-length glob results stay
  deterministic across batches.
- Added unit tests in `tests/file_finder_test.cpp` and `tests/command_palette_test.cpp`, and
  updated `docs/features.md`.

**Measured**
- `nordend-bench-find` before/after in [benchmarks](benchmarks.md#finding-files-roadmap-8b):
  fuzzy queries unchanged (3-4 ms over 200 000 paths), glob queries 2 ms.

---

## 2026-12-17 — Nordend 0.17.0

**Done**
- 0.17.0 released: Nordend's own D-Bus client replaces sdbus-c++ (#247, #248, #249,
  #250), `--activate` (#251), systemd `.mount` shares (#252), rclone copies (#242),
  translated slide and sheet headings (#240), C++23 (#243). Version, spec, Debian
  changelog, nordend-setup, README, CHANGELOG and features.md updated.
- Review of the whole series before the release (Opus 5.5, high): one finding, a message over
  16 MiB or with more than 16 descriptors closed the system bus connection for good; fixed in
  #253 with a streaming `HeaderFdScanner` and descriptors matched by `UNIX_FDS`.
- All 14 fuzz targets ran 15 minutes on the series with no finding; `dbus` again on #253.
- The repository moved to `0rgl/nordend`, the website to its `site` branch (#254, #255).

**Open**
- Udisks and SystemdMounts do not reconnect after losing the system bus.
- FileManager1 has no total budget for the size of its arguments.

---

## 2026-12-17 — Systemd network `.mount` units outside `/etc/fstab`

**Done**
- Extended Nordend's unmounted-share protection (`fs::missing_mount()`, closing the 2026-12-08 and
  PR 8 open point) to cover network shares defined as native systemd `.mount` units outside
  `/etc/fstab` (semantics inspired by Luciole's `systemd_mounts.cpp` / `system_mount_monitor.cpp`,
  MIT, written from scratch on `dbus::Connection` with no GLib or borrowed code):
  - `nordend::platform::SystemdMounts` (`src/platform/include/nordend/platform/systemd_mounts.hpp`,
    `src/platform/src/systemd_mounts.cpp`): connects asynchronously to the system bus on its own
    `dbus::Connection` + `DbusLoop` (separate from `Udisks` so neither client couples its error
    lifecycle, call timeouts, or `Subscribe` state to the other). Calls `Subscribe`
    (`AlreadySubscribed` treated as OK), `ListUnitsByPatterns([], ["*.mount"])`,
    `Properties.GetAll("org.freedesktop.systemd1.Mount")` (`Where`, `What`, `Type`, `Options`), and
    `Properties.Get("org.freedesktop.systemd1.Unit", "FragmentPath")` for network units only.
  - All `.mount` units (both standalone `.mount` and `.mount` + `.automount` pairs) are queried
    with `kNoAutoStart`, a shared 2 s per-refresh deadline, a 4096-unit cap, bounded in-flight
    pipelining (`kMaxInFlight = 32`), and filtering through `fs::is_network_fs_type()` and
    absolute non-root `Where` paths. Units are never loaded or started.
  - Retaining `FragmentPath` for discovered network units preserves protection when systemd
    unloads an inactive `.mount` unit after unmount, dropping the entry once the unit file is
    removed from disk.
  - Subscribes to `UnitNew` / `UnitRemoved` (filtered to `.mount` / `.automount`), `Reloading`
    (on `false`), and `PropertiesChanged` on `org.freedesktop.systemd1.Mount` / `Automount`,
    coalescing bursts with a 150 ms settle timer. Without a system bus or `org.freedesktop.systemd1`
    (containers, musl / non-systemd setups), logs once, closes the socket, and leaves the list
    empty.
- Thread-safe snapshot in `nordend::fs` (`src/fs/include/nordend/fs/places.hpp`,
  `src/fs/src/places.cpp`) with no `fs -> platform` dependency:
  - `set_systemd_mounts()` / `systemd_mounts()` publish an immutable
    `std::shared_ptr<const std::vector<FstabMount>>` under a mutex with a monotonic generation
    counter; `missing_mount()` merges `/etc/fstab` and the systemd snapshot with fstab entries
    taking precedence at the same mount point (both literal and symlink-resolved), reusing the
    existing network-share link-resolution guard (#196) so workers do no D-Bus or extra I/O on the
    hot path.
- Created `SystemdMounts` in `src/app/main.cpp` for every window with a `Browser` (normal windows,
  `--reveal`, and `--pick` / `--save` file choosers), feeding `fs::set_systemd_mounts()`.
- Updated `docs/features.md`; added unit, private `dbus-daemon` integration, fd-leak, and
  multi-threaded TSan tests in `tests/places_test.cpp` and `tests/dbus_clients_test.cpp`, and
  extended `nordend-fuzz-dbus-clients` (`tests/fuzz/fuzz_dbus_clients.cpp`,
  `tests/fuzz/make_dbus_client_seeds.py`, `tests/data/dbus/clients/systemd_*.bin`).

**Open**
- Opening a window directly on an unmounted systemd-only share (not in `/etc/fstab`) starts its
  initial `read_directory()` before `SystemdMounts` completes its first asynchronous system-bus
  read (~1–3 ms later), so that first listing can see an empty snapshot; subsequent operations
  and reloads use the published snapshot without blocking startup.

---

## 2026-12-17 — Focusing a running window via `org.freedesktop.Application` (#217)

**Done**
- Added single-instance window activation on top of `dbus::Connection` and `dbus::ObjectServer`
  (requested by kobzar in #217, item 4; semantics inspired by Luciole's `instance_service.cpp` and
  `c1750793dd`, implemented from scratch on Nordend's own D-Bus client with no GLib or borrowed
  code):
  - `nordend::platform::ApplicationService` and `activate_existing()`
    (`src/platform/include/nordend/platform/application.hpp`, `src/platform/src/application.cpp`):
    exports `org.freedesktop.Application` at `/io/github/_0rgl/Nordend` before requesting the
    well-known name `io.github._0rgl.Nordend` asynchronously on `EventLoop` (zero blocking during
    normal window startup). Requests the name with `flags = 0` (no `DO_NOT_QUEUE`) and subscribes
    to `NameAcquired` / `NameLost` from `org.freedesktop.DBus` so secondary normal windows wait in
    the queue and take ownership automatically when the primary window closes.
  - Supports `Activate(a{sv})` and `Open(asa{sv})`; `ActivateAction(sava{sv})` is exported so
    introspection matches the freedesktop interface and replies `org.freedesktop.DBus.Error.NotSupported`
    (Nordend defines no desktop actions).
  - Untrusted session-bus input validation without exceptions (`parse_open_uri()`,
    `parse_activate_call()`, `parse_open_call()`): accepts only local `file://` URIs naming
    absolute paths without NUL bytes, caps URI length at 4096 bytes, URI count per `Open` at 32,
    `platform_data` entries at 64, and `activation-token` / `desktop-startup-id` at 1024 bytes
    without CR/LF, replying `InvalidArgs` on violation.
  - Client `activate_existing()` uses `kNoAutoStart` and a 1000 ms total deadline (including
    connect, SASL auth, Hello, and reply). On `NameHasNoOwner` / `ServiceUnknown`, connection
    failure, remote error, or timeout, `nordend` falls back quietly to opening a new window (logging
    the reason).
- Added CLI options `--activate` and `--new-window`, and config key `[window] activate_existing`
  (default `false`, read at start):
  - Extracted command-line parsing into `src/app/cli.hpp` / `src/app/cli.cpp` (`nordend_cli`) so
    argument validation is unit-tested directly. `--activate` and `--new-window` conflict with each
    other and with `--pick`, `--save`, `--reveal`, `--properties`, `--test-scene`,
    `--check-config`, `--version`, `--about`, and `--set-*`/`--unset-*`; none of those modes claim
    the bus name or hand off to another window.
  - Startup fast path in `src/app/main.cpp`: explicit `--activate` runs `activate_existing()` before
    loading `config.toml`, translations, Wayland, EGL/GL, or fonts; `[window] activate_existing`
    runs right after loading `config.toml`, still before translations, Wayland, GL, and fonts.
- Activation token and tab handling:
  - Target window calls `ui::Activation::activate(token, window.surface())` immediately once the
    first frame has been drawn (or defers onto the first draw if called earlier). When no caller
    token is passed, `ui::Activation::activate()` requests an unauthenticated token via
    `xdg_activation_v1.get_activation_token` and activates with it so the compositor can focus or
    mark the window urgent without receiving an empty token string.
  - Added `Browser::open_or_select_tab()` and `Browser::open_or_select_tabs()`: probes folders off
    the UI thread via `watcher_.probe()`, logs and skips non-existent or non-directory paths
    (still raising the window), switches to an existing tab/pane when the folder is already open,
    and otherwise opens it in a new tab.
- Updated shell completions (`data/completions/nordend.bash`, `nordend.fish`, `_nordend`),
  `docs/config.example.toml`, `docs/features.md`, and `README.md`.
- Added unit and private `dbus-daemon` integration tests in `tests/application_test.cpp` (CLI
  parsing and conflicts, URI and `platform_data` validation, `Browser::open_or_select_tabs()`,
  `Activate`/`Open`/`ActivateAction`, queued handover on owner close, fast `not_running` fallback,
  hanging-server timeout, bad URI rejection, and fd-leak checks) and `[window] activate_existing`
  tests in `tests/config_test.cpp`.

**Open**
- Network `.mount` units from systemd via `dbus::Connection` (PR 8).

---

## 2026-12-17 — D-Bus object export, `nordend-portal` migration, and removing sdbus-c++

**Done**
- Added D-Bus object export on top of `dbus::Connection` (`object_server.hpp`/`object_server.cpp`
  in `nordend::platform::dbus`):
  - `ObjectServer` registers interfaces and methods (path -> interface -> method + typed
    in/out `ArgSpec`), validates incoming signatures and bodies via `validate_body()`, copies
    handlers onto the stack before invocation, and answers with standard errors (`UnknownObject`,
    `UnknownInterface`, `UnknownMethod`, `InvalidArgs`), suppressing replies when
    `kNoReplyExpected` is set.
  - Move-only `MethodReply` supports deferred replies (held across picker lifetime), sends at
    most one reply, and emits `org.freedesktop.DBus.Error.Failed` if destroyed unanswered while
    the server is still alive (silent when the server or connection is already gone).
  - Automatic `org.freedesktop.DBus.Introspectable.Introspect` (XML with DTD, methods,
    arguments, child nodes, and XML escaping) and `org.freedesktop.DBus.Peer` (`Ping`,
    `GetMachineId` validated as 32 hex chars from `/etc/machine-id` or `/var/lib/dbus/machine-id`).
    `org.freedesktop.DBus.Properties` is not needed: `org.freedesktop.impl.portal.FileChooser`,
    `org.freedesktop.impl.portal.Request`, and `org.freedesktop.FileManager1` define no properties.
  - Synchronous `request_name()` helper (`kRequestNameDoNotQueue`, `RequestNameReply`,
    `is_name_acquired()`).
- Migrated `nordend-portal` (`src/portal/src/main.cpp`, `file_chooser.*`, `file_manager.*`) onto
  `dbus::Connection`, `DbusLoop`, and `dbus::ObjectServer`:
  - Export objects before calling `request_name(..., kRequestNameDoNotQueue)`; exit with code 1
    and an error log unless `primary_owner` or `already_owner`.
  - Pure `parse_chooser_call()`, `write_chooser_reply()`, and `parse_show_call()` without
    exceptions, enforcing bounds for untrusted session-bus callers (`kMaxPendingRequests = 8`,
    `kMaxPendingLaunches = 16` with `LimitsExceeded` in `FileManager1`, `kMaxTotalArgsBytes` =
    256 KiB total picker argv budget, handle path validation rejecting `/` and `kObjectPath`,
    sender ownership check on `Request.Close`, and string/path/option/filter/choice/URI caps)
    while preserving existing filters, `wayland:` parent filtering, NUL-byte checks,
    path-traversal stripping, `file://` filtering, and `--` separator.
- Removed `BusLoop` (`bus_loop.hpp`/`bus_loop.cpp`) and `tests/bus_loop_test.cpp`; rewrote
  `tests/portal_service_test.cpp` and `tests/file_manager_test.cpp` on `dbus::Connection` +
  `DbusLoop` + `ObjectServer`, added `tests/dbus_export_test.cpp`, and added libFuzzer target
  `nordend-fuzz-dbus-export` (`tests/fuzz/fuzz_dbus_export.cpp`) with seeds in
  `tests/data/dbus/export/` generated by `tests/fuzz/make_dbus_export_seeds.py`.
- Removed `sdbus-c++` from CMake (`CMakeLists.txt`, `src/platform`, `src/portal`, `tests`), CI
  (`.github/workflows/ci.yml`), packaging (`rpm`, `arch` `PKGBUILD`/`.SRCINFO`, `void`, `debian`
  `control`/`nordend.dsc`, `nix`), `scripts/nordend-setup` (updating the Ubuntu 24.04 / Mint 22
  message to cite the default GCC < 14), `README.md` dependency lists, and `docs/features.md`.

**Open**
- Single-instance window activation via `org.freedesktop.Application` (PR 7).
- Network `.mount` units from systemd via `dbus::Connection` (PR 8).
- Memory, startup, and binary size measurements vs `sdbus-c++` in `docs/benchmarks.md`.

---

## 2026-12-17 — D-Bus clients migrated off sdbus-c++ (`udisks`, `portal`, `file_manager_config`)

**Done**
- Added two small utilities to `nordend::platform::dbus`:
  - `run_until()` (`run_until.hpp`/`run_until.cpp`): synchronous `poll()` helper (`POLLIN`, `POLLOUT`
    while `wants_write()`, `on_timeout` at `next_deadline()`, `EINTR` retry) used strictly for
    portal startup and the one-shot CLI `bus_name_owner()` query, never inside the event loop.
  - `VariantReader`, `read_variant()`, and `read_properties()` (`properties.hpp`/`properties.cpp`):
    typed `a{sv}` / variant reading without exceptions; mismatched variant types are validated and
    skipped with `Reader::skip()`, leaving defaults intact, while wire errors reject the message.
- Migrated all three clients in `nordend::platform` from `sdbus-c++` to `dbus::Connection` and
  `DbusLoop` (`bus_loop.*` and `src/portal/` untouched for PR 6):
  - `udisks.cpp` / `udisks.hpp`: system-bus `Connection::connect()` + `DbusLoop`, pure
    `parse_managed_objects()` over `a{oa{sa{sv}}}` with NUL-stripped `ay` byte strings, signal
    subscription `MatchRule{.sender = "org.freedesktop.UDisks2"}` into `kSettle`, all methods
    (`Mount`, `Unmount`, `Delete`, `SetAutoclear`, `LoopSetup` with read-only `UniqueFd` duplicated
    by `Connection::call()`, `PowerOff`, `Eject`), `CallError` mapping to `readable()` /
    `no_filesystem()` / `power_off_refusal()`, and `alive` guards for teardown safety.
  - `portal.cpp` / `portal.hpp`: session-bus `ReadAll(["org.freedesktop.appearance"])` driven via
    `run_until()` up to `kStartWait` (300 ms including connect/auth/Hello; late replies stay in
    flight and arrive through `DbusLoop`), pure `parse_portal_read_all()` and
    `parse_portal_setting_changed()` (`color-scheme` as `u`, `accent-color` as `(ddd)`, wrong types
    ignored), and `alive` guards on destruction.
  - `file_manager_config.cpp` / `file_manager_config.hpp`: `bus_name_owner()` queries
    `NameHasOwner` and `GetConnectionUnixProcessID` through `run_until()` within a single 5 s
    deadline, rejecting PID 0 and returning empty on errors or timeout without exceptions.
  - Added explicit `dbus::Address` overloads to `Udisks`, `DesktopPortal`, and `bus_name_owner()`
    so tests target a private `dbus-daemon` without mutating process environment variables.
- Added unit and private `dbus-daemon` integration tests (including fd-leak checks via
  `/proc/self/fd`) in `tests/dbus_clients_test.cpp`, plus libFuzzer target
  `nordend-fuzz-dbus-clients` (`tests/fuzz/fuzz_dbus_clients.cpp`) and seeds in
  `tests/data/dbus/clients/` generated by `tests/fuzz/make_dbus_client_seeds.py`.

**Open**
- Object export for `nordend-portal` (`FileChooser`, `FileManager1`) and removing `sdbus-c++`
  from CMake, packaging, and CI (PR 6).

---

## 2026-12-16 — D-Bus Unix-socket transport (`platform/dbus`, `DbusLoop`)

**Done**
- Added the non-blocking D-Bus transport layer on top of `nordend::platform::dbus` (no `nordend::core`
  dependency inside `src/platform/dbus/`, existing `sdbus-c++` `BusLoop` and clients untouched):
  - Address parser (`address.hpp`/`address.cpp`): semicolon-separated list taking the first usable
    `unix:path=` or `unix:abstract=` entry with `%xx` decoding and optional `guid=`; rejects
    `tcp:`, `nonce-tcp:`, `unixexec:`, `launchd:`, `autolaunch:` and other transports; resolves
    session fallback to `$XDG_RUNTIME_DIR/bus` (socket check) and system default to
    `/run/dbus/system_bus_socket`.
  - SASL state machine (`auth.hpp`/`auth.cpp`): leading NUL byte, `AUTH EXTERNAL <hex-uid>`,
    `OK <guid>`, `NEGOTIATE_UNIX_FD` (`AGREE_UNIX_FD` or `ERROR` fallback without fd passing),
    `BEGIN`, 16 KiB line and 8-line limits, returning consumed byte count so trailing bytes from
    the same `recv()` pass straight into message framing.
  - Safe match rules (`match.hpp`/`match.cpp`): `format_match_rule()` with D-Bus single-quote
    escaping (`'\''`) and 1024-byte cap, plus local `matches_signal()` verification.
  - RAII descriptor wrapper (`unique_fd.hpp`) and non-blocking `dbus::Connection`
    (`connection.hpp`/`connection.cpp`): `SOCK_CLOEXEC | SOCK_NONBLOCK` + `EINPROGRESS` handling,
    16-byte prefix size validation via `message_size()` before body allocation, bounded outgoing
    queue (32 MiB / 256 messages) with partial `sendmsg()` and `SCM_RIGHTS` on the first byte,
    `recvmsg(MSG_CMSG_CLOEXEC)` with immediate `UniqueFd` capture and stream-offset fd accounting,
    automatic `Hello`, non-zero serials with sender-checked reply matching, per-call timeouts and
    cancellation, `AddMatch`/`RemoveMatch`, incoming `METHOD_CALL` hook, and single-shot
    connection-lost notifications.
  - `nordend::platform::DbusLoop` (`dbus_loop.hpp`/`dbus_loop.cpp`): `core::EventLoop` glue
    alongside the existing sdbus `BusLoop`.
- Added unit and private `dbus-daemon` integration tests in `tests/dbus_transport_test.cpp` and
  libFuzzer target `nordend-fuzz-dbus-auth` in `tests/fuzz/fuzz_dbus_auth.cpp` with seeds in
  `tests/data/dbus/auth/`.

**Open**
- Migrating `udisks.cpp`, `portal.cpp`, and `file_manager_config.cpp` onto `dbus::Connection` and
  `DbusLoop` (PR 5).
- Object export for `nordend-portal` and removing `sdbus-c++` (PR 6).

---

## 2026-12-16 — D-Bus message format (`platform/dbus`)

**Done**
- Added a standalone static library `nordend::platform::dbus` in `src/platform/dbus/` with no
  external dependencies (not yet linked into `nordend::platform`), covering the D-Bus wire format
  from the freedesktop specification:
  - Signature validation and inspection (`signature.hpp`/`signature.cpp`): all basic and container
    types, 255-byte limit, 32-array and 32-struct nesting limits, dict entries only inside arrays
    with basic keys, and no empty structs.
  - Name validation (`names.hpp`/`names.cpp`): object paths, interface/error names, member names,
    and unique or well-known bus names.
  - Zero-copy, allocation-free `Reader` (`reader.hpp`/`reader.cpp`) supporting little- and
    big-endian wire input with strict checks on alignment, zero padding, booleans (0/1), UTF-8
    without interior NUL, trailing NUL, array bounds and element multiples, `h` descriptor bounds,
    single-type variants, and total container depth (<= 64).
  - Little-endian `Writer` (`writer.hpp`/`writer.cpp`) with alignment, zero padding, array length
    patching (excluding alignment padding before the first element), descriptor tracking for `h`,
    and signature tracking.
  - Message framing (`message.hpp`/`message.cpp`): `message_size()` from the first 16 bytes for
    early size rejection, `parse_message()` with required header fields per message type and
    skipping of unknown header fields and flags, `validate_body()`, and `build_message()`.
  - Default limits (`limits.hpp`): 16 MiB message, 16 MiB array, 16 file descriptors per message
    (capped at the specification's 128 MiB / 64 MiB), sized for `udisks2` `GetManagedObjects`,
    portal `ReadAll`, `FileChooser`/`FileManager1` URI lists, and `LoopSetup` (1 fd).
- Added unit tests in `tests/dbus_message_test.cpp` (hand-calculated little- and big-endian wire
  vectors, full round-trips, and individual rejection cases), libFuzzer target `nordend-fuzz-dbus`
  in `tests/fuzz/fuzz_dbus.cpp`, and 12 seed messages in `tests/data/dbus/` generated by
  `tests/fuzz/make_dbus_seeds.py`.

**Open**
- Unix socket transport, SASL EXTERNAL/NEGOTIATE_UNIX_FD, `SCM_RIGHTS`, and `BusLoop` integration
  (PR 4).
- Migrating the `udisks2`, portal settings, and file-manager config clients onto the new client
  (PR 5).
- Exporting `nordend-portal` objects (`FileChooser`, `FileManager1`) and removing `sdbus-c++`
  (PR 6).

---

## 2026-12-16 — README tour and the website

**Done**
- `docs/images/readme-tour.webp` replaces `readme-demo.webp` at the top of the README: 13
  screenshots of a dark theme (Noctalia's Kitten) as an animated WebP, 1400x838, 2.5 s each,
  268 kB against 2.33 MB. The screenshots come from a container with sample files only.
- The website, https://0rgl.github.io/nordend/ (repo `0rgl/nordend`), shows the same screenshots;
  the README links to it.
- The 22 older screenshots in `docs/images` (`guide-*`, `shot-*`, 1.5 MB) are removed: nothing
  linked to them, and they showed an older Nordend.

---

## 2026-12-16 — C++23

**Done**
- `CMAKE_CXX_STANDARD` 23 (was 20), `.clang-format` `Standard: Latest` (no file changes). No
  code rewritten: new code may use what GCC 14 and clang have of C++23, first of all
  `std::expected` and `std::byteswap` for the D-Bus message format of 0.17.0.
- GCC 14 is the oldest compiler: the oldest release Nordend supports, Debian 13, has it.
  `nordend-setup` asks for GCC 14 (`min_gcc`), `docs/features.md` and `CONTRIBUTING.md` say so.
  Not used: what only GCC 15 has (`std::flat_map`, `std::flat_set`).
- README, `docs/features.md`, the RPM spec and the Debian description say C++23.

**Open**
- The README's line counts are refreshed with the next release.

---

## 2026-12-16 — Copies onto rclone mounts, and no-replace renames without RENAME_NOREPLACE

**Done**
- rclone mounts (`fuse.rclone`): `rclone mount` and `cmount` reject `renameat2` with flags, and
  `mount2` accepts and ignores them, so `RENAME_NOREPLACE` protected nothing there; a rename is a
  move on the server, which remotes without server-side move refuse after the whole upload. The
  engine now looks the destination's device up in the mount table once per request
  (`mount_type_of()`, now public in `measure.hpp`) and, onto rclone, writes each file
  (`O_CREAT | O_EXCL`), link and folder (`mkdir`) under its own name at once, without a hidden
  temporary or a rename (`Engine::rclone_`, `src/fs/src/transfer.cpp`).
- Nothing under a public name there is deleted: a failed or cancelled file or folder stays and
  the error says "incomplete, left on the rclone mount at …". A move into an rclone mount is
  refused before anything is done ("Cannot move into …, an rclone mount: copy instead"), and so is
  one that turns into a copy on `EXDEV`; a file whose name is taken is not replaced ("an rclone
  mount does not replace files: not copied"). Skip, Keep both and Merge work as before.
- `TransferResult::no_undo`: such a copy is not kept for Ctrl+Z, and the operation before it is
  forgotten too (`Browser` batch completion), so an undo never trashes uploads on the server. A
  move off an rclone mount onto another disk gets it too: its undo would be a move into rclone.
- Symbolic links onto rclone are made directly too: without `--links` rclone refuses them and the
  error is shown, with `--links` they become `.rclonelink` files.
- `publish()` puts a finished copy's temporary in place: where `renameat2(RENAME_NOREPLACE)`
  gives `EINVAL`, `ENOSYS` or `EOPNOTSUPP` (NFS, NTFS-3G, other FUSE), the name is taken through
  `linkat()` and the temporary unlinked, so a file that appeared meanwhile gives `EEXIST` instead
  of being replaced. Only where hard links fail too (`EPERM`, `EOPNOTSUPP`, `ENOSYS`, `EMLINK`) is
  the name checked and then renamed (`rename_new()`, as before). Moves and folders keep
  `rename_new()`: unlinking a file another program has open would leave `.nfsXXXX` or
  `.fuse_hiddenXXXX` in its folder. For the same reason the copy's descriptor PacedWriter would
  keep is closed before the link (`close()` errors still stop it; such a file is not paced, and
  `close()` sends it on NFS and FUSE), and a disk synced whole at the end is held through the
  destination folder's descriptor, not the first file's. Semantics after noctalia-dev/luciole
  #443 and #484; no code taken.
- Tests: copy onto a mount table that makes the destination rclone (names at once, links,
  folders, `no_undo`), a cancelled copy staying with its message, move and Replace refused,
  Merge and Keep both working, a move off rclone with `no_undo`.

**Open**
- With rclone's VFS cache (`--vfs-cache-mode writes` or `full`) rclone uploads after the copy
  ends; Nordend cannot see when it is done.
- Other FUSE file systems that ignore rename flags as `mount2` does are not recognised.
- A name taken on rclone between the conflict check and `O_EXCL` gives an error for that item,
  as a race with a local rename does, instead of going back to the conflict card.
- The `publish()` link path has no test of its own: tmpfs and ext4 support `RENAME_NOREPLACE`, and
  checking it needs a FUSE mount, which the tests do not use.
- The undo path is not tested in `Browser`: it reads the real mount table.

---

## 2026-12-14 — Slide and Sheet headings in the language of the interface

**Done**
- Documents without names for their slides or sheets showed "Slide 2" and "Sheet 1" in English
  in Quick Look and the info pane, because the caged `nordend-preview` helper worded them and it
  has no gettext. `TextBuilder::add_placeholder_heading()` (`src/formats/document/src/output.cpp`)
  now leaves an empty line and records `text::PlaceholderHeading` (line, `HeadingKind`, number);
  `zip_doc.cpp` uses it for PPTX, ODP, ODS and for XLSX sheets the workbook does not name. A
  sheet or slide with a name of its own is sent as text, as before. `TextBuilder::finish()` and
  `add_blank()` keep these empty lines.
- IPC: `TextResponse` has a `headings` count (36 bytes), the text payload carries the headings
  after the spans as three 32-bit numbers each, and `engines::kProtocol` is `10`
  (`data/engines/base.toml`, `protocol.{hpp,cpp}`, `helper_main.cpp`, `helpers.cpp`).
  `decode_text_payload()` refuses a heading on a line that is not empty or not there, out of
  order, of an unknown kind, or numbered 0 or above 1 000 000; at most one per line and 1 024 in
  all, and only for extracted documents.
- `preview::resolve_headings()` (`src/preview/src/providers.cpp`) turns them into "Slide {}" and
  "Sheet {}" through `trf`, with the heading colour, in `TextProvider` and in `summarize()`.
  Both texts are in `po/` in pl, de, fr, es, pt, it, sv and ru.
- The number comes from the member's name as before, and a member is never dropped for it:
  `ppt/slides/slide0.xml` or `xl/worksheets/sheet0.xml` still show their content, and a number
  outside 1 to 1 000 000 gets its place in the numeric order instead (`heading_number()` in
  `zip_doc.cpp`). `add_placeholder_heading()` itself refuses a number outside that range, marks
  the text cut and returns false.
- ODP shows at most `kMaxSlides` (100) pages, named or not, as PPTX does, and marks the text cut;
  before, only the line limit stopped it. The 1 024 headings of the protocol stay as a guard that
  the slide limit always meets first.
- `resolve_headings()` colours a heading only when the text has one list of spans per line, so a
  text without a language keeps its empty `spans`; documents always have both.
- Tests: parser (kind and number instead of text, order, out-of-range numbers, named sheets
  stay text), payload round trip and validation, the caged helper against the in-process reader
  for a PPTX, the wording in English and through the test catalog.

**Open**
- Hovering a row damaging the status bar under Hyprland's `debug:damage_blink` (open since
  0.11.0): no cause in the code, see below. A recording of a hover walk on this branch, with the
  damage printed, would tell which of the cases below it is.
- A member numbered outside 1 to 1 000 000 takes its place in the order as its number, which
  another member may already have: `slide0.xml` beside `slide1.xml` gives two "Slide 1".
- A placeholder heading counts as an empty line against the text limits; its worded title
  ("Diapositivo 1000000", about 20 bytes) is added in the main process after them.

**Looked at, not changed**
- `StatusBar::draw()` (`src/views/src/status_bar.cpp`) reads nothing a hover changes: its text
  is the folder's count, selection and free space, its buttons' hover is its own (`hovered_`).
  `DetailsView::update_hover()` (`src/views/src/details_view.cpp`) only redraws when the row
  under the pointer changes, and the row's box is clipped to the rows. The renderer damages
  tiles whose hash changed (`Renderer::end_frame()`, `src/ui/src/renderer.cpp`), so a redraw of
  the same pixels adds nothing. What can still mark the bar: a hovered row in the last tile row
  above the bar (a 64 px tile shared with the bar's top), the free space changing between two
  frames, and a glyph atlas start over (`atlas_resets_` is in every glyph's hash). No input of
  the status bar depends on the pointer, so there is no work to take out. Not seen in
  `nordend-snapshot` either (0.13.5).

---

## 2026-12-14 — Nordend 0.16.7

**Done**
- 0.16.7 released: thumbnails Nordend made before 0.16.6 no longer flash stretched in Quick
  Look; one of unknown size waits 150 ms behind the previous picture, and Nordend remakes once
  its old large thumbnails without size keys (#236, #238). Version, spec, Debian changelog,
  nordend-setup, README, CHANGELOG and features.md updated.
- No parser changed since 0.16.6, so no fuzzing before this release.

---

## 2026-12-14 — Old thumbnails no longer stretch in Quick Look

**Done**
- Quick Look (`src/views/include/nordend/views/quick_look.hpp`, `src/views/src/quick_look.cpp`):
  - Added `QuickLook::thumbnail_size_known()` to tell certain thumbnails (with `full` or `shown`
    dimensions, or smaller than `thumb_side` on both sides) apart from uncertain ones (full-size
    thumbnails without dimension keys that would stretch to fill the area).
  - Updated `image_stage()` and `draw_image()` source order: `own` (sharp image or certain slot
    thumbnail) → `fallback` (nothing coming: error/icon) → certain `Thumbnails::peek` → held
    previous picture (up to `kHoldLimit` / 150 ms) → uncertain thumbnail (slot, then `peek`) only
    once `kHoldLimit` has passed since the shown file changed (including on `open()`) → `blank`.
  - Generalized `hold_timer_` (`arm_hold_timer(delay)`) so waiting for an uncertain thumbnail also
    triggers a single one-shot redraw after the remaining portion of 150 ms without using
    `animating()`, keeping steady-state frames allocation- and timer-free.
- Thumbnail cache (`src/thumbs/src/cache.cpp`):
  - Stamp `X-Nordend::Thumb::Version` = `2` on every successful Nordend thumbnail (including when
    dimensions are unknown, so they are not regenerated in a loop; failure markers unchanged).
  - In `matches()`, treat cached thumbnails with `Software` = `Nordend` and without the version
    stamp as stale so `Cache::get()` regenerates and atomically replaces pre-0.16.6 Nordend
    thumbnails with dimension keys; thumbnails from other apps are left untouched.
- Added tests (`tests/quick_look_test.cpp`, `tests/thumbs_test.cpp`) and updated `docs/features.md`.

**Measured**
- Recording in the test container (6 ms frames, neighbour prefetch off, eight small screenshots
  with pre-0.16.6 Nordend thumbnails): `main` drew a stretched thumbnail for one frame on three
  of the six steps (459, 411 and 459 px wide where the picture lands at 390, 284 and 309 px, in a
  frame scaled to 640 px); with this change no frame differs in size from the final picture by
  more than the thumbnail's blur.

**Follow-up**
- `src/thumbs/src/cache.cpp`: split `Match::stale` out of `Match::ok` so pre-0.16.6 Nordend
  thumbnails without dimension keys are regenerated once only at `large+` sizes; `normal` grid
  thumbnails and 0.16.6 thumbnails that already carry dimension keys are reused from cache as-is.
- `src/views/src/quick_look.cpp`: when loading finishes without a sharp picture (`!coming`), show
  an available uncertain slot thumbnail (`ImageStage::own`) instead of falling back to an icon,
  restoring 0.16.6 behaviour for undecodable files with a cached thumbnail.
- `tests/quick_look_test.cpp`: wake and drain cancelled loader gate workers between steps so the
  uncertain-thumbnail test does not stall on the 5 s gate timeout.

---

## 2026-12-14 — Nordend 0.16.6

**Done**
- 0.16.6 released: Quick Look switches pictures without a stretched thumbnail (#231) or a blank
  frame (#232), and sizes the thumbnails of raw files and DNGs by the picture it shows (#234);
  the OBS `.dsc` template beside the services (#230), checked before each run (#234). Version,
  spec, Debian changelog, nordend-setup, README, CHANGELOG and features.md updated.
- Fuzzed before the release only what #234 changed (the raw preview reader and DNG development):
  `camera`, `dng` (with `dng::developed_size()` added to its target) and `picture`, 5 minutes
  each: 1.4 M, 7.8 M and 74 k runs, no crashes.

---

## 2026-12-14 — Review fixes before 0.16.6

**Done**
- Raw files with small embedded previews (`src/picture/include/nordend/picture/load.hpp`,
  `src/formats/image/include/nordend/formats/image/preview.hpp`,
  `src/formats/image/src/camera/previews.{hpp,cpp}`, `src/formats/image/src/preview.cpp`,
  `src/formats/image/src/dng/develop.{hpp,cpp}`, `src/formats/image/src/load.cpp`):
  - Added upright `shown_width`/`shown_height` to `picture::Loaded`: equal to `full` for ordinary
    images and camera JPEGs, equal to the largest embedded preview's upright size (from metadata
    alone, without decoding extra pixels) for raw files shown from a preview (including when a
    thumbnail request decoded a smaller preview), and for DNGs computed via metadata-only
    `dng::developed_size()` sharing validation with `dng::develop()` (half-resolution crop when
    developable and larger than the preview; otherwise the largest preview). Incomplete dimension
    pairs with one zero side normalize to `0×0`.
  - Bumped `engines::kProtocol` from 8 to 9 (`src/engines/include/nordend/engines/engines.hpp`,
    `data/engines/base.toml`, `src/isolate/src/protocol.hpp`, `helper_main.cpp`, `helpers.cpp`),
    sending `shown_width`/`shown_height` in `protocol::Response` and validating both pairs to
    `1..262140` (else 0) on receipt.
  - Thumbnail cache (`src/thumbs/include/nordend/thumbs/cache.hpp`, `src/thumbs/src/cache.cpp`):
    store `X-Nordend::Image::Width` and `X-Nordend::Image::Height` on successful thumbnails only
    when `shown` is known and differs from `full`; parse and validate them in the same `png_text()`
    pass inside `matches()`.
  - Carry `shown_width`/`shown_height` through `Thumbnails` and `QuickLook` (slot thumbnail,
    `peek`, `held`), preferring `shown` over `full` in `QuickLook::thumbnail_image_rect()` so raw
    thumbnails land at the sharp preview's size instead of the sensor's.
- Legacy `normal` grid thumbnails without dimension keys (`src/views/src/quick_look.cpp`):
  - `QuickLook::peek_thumbnail()` ignores `Size::normal` entries that have neither `full` nor
    `shown` dimensions, falling back to Quick Look's own `large` thumbnail and the held picture so
    129–256 px images with legacy cache entries do not flash stretched. `peek` with dimensions or
    at `large` and above is unchanged.
- Steady-state `ImageStage::own` (`src/views/src/quick_look.cpp`):
  - Only call `release_held()` when holding a picture, owning a transferred texture, or running the
    hold timer, and update `held_.slot_key` and dimension fields only when they change, avoiding
    per-frame string copies and allocations at rest.
- OBS `.dsc` check (`.github/workflows/packaging.yml`):
  - Before triggering `runservice` in the `obs` job, fetch the public `nordend.dsc` from OBS
    without any token and diff it against `packaging/debian/nordend.dsc` (ignoring `Version:`),
    failing the job with an explicit `::error::` message and unified diff if the OBS template was
    not updated.
- Updated `docs/features.md` and added unit, IPC, cache and offscreen OpenGL tests
  (`tests/dng_test.cpp`, `tests/load_test.cpp`, `tests/fake_preview_helper.cpp`,
  `tests/helpers_test.cpp`, `tests/thumbs_test.cpp`, `tests/thumbnails_test.cpp`,
  `tests/quick_look_test.cpp`, `tests/engines_test.cpp`).

---

## 2026-12-14 — Quick Look shows the next picture at once

**Done**
- Shared thumbnails (`src/views/include/nordend/views/thumbnails.hpp`, `src/views/src/thumbnails.cpp`):
  - Store each slot's original `full_width`/`full_height` returned by `thumbs::Cache::get()`.
  - Added read-only `Thumbnails::peek(file, modified_ns)`, which returns the largest already-uploaded
    GPU texture (`xx-large` → `x-large` → `large` → `normal`) with its `thumbs::Size` and original
    dimensions without starting jobs, uploading pixels, or disturbing grid requests, marking the
    slot used in the current frame so `end_frame()` keeps it.
- Quick Look (`src/views/include/nordend/views/quick_look.hpp`, `src/views/src/quick_look.cpp`,
  `src/views/src/browser.cpp`):
  - Pass `Browser::thumbnails_` to `QuickLook`. When the current slot has no sharp or thumbnail
    texture yet and is not inside an archive, `draw_image()` peeks `Thumbnails` first and draws the
    shared texture in `thumbnail_image_rect()` without retaining the pointer across frames;
    `ensure()` skips starting a redundant `thumbnail_job` when `peek` already provides `large` or
    larger.
  - When no prepared thumbnail is available yet, keep drawing the last shown picture (sharp or
    thumbnail texture with its sizing dimensions) for up to `kHoldLimit` (150 ms) from the file
    change, with the new file's caption. On jumps past neighbours (`Home`/`End`, `PageUp`/`PageDown`,
    rapid arrows), `drop()` moves the held texture's `std::unique_ptr<ui::Texture>` into `QuickLook`
    instead of retiring it, avoiding pixel copies or GPU re-uploads.
  - End holding after 150 ms with a single one-shot `EventLoop` timer (`hold_timer_`) instead of
    `animating()`, avoiding unnecessary repaints on high-refresh displays. Retire the held texture
    and cancel the timer as soon as the new slot gets a texture, `peek` provides one, the 150 ms
    limit expires, the new image fails, the cursor lands on a non-image entry, or Quick Look closes.
  - Extracted pure `QuickLook::image_stage()` covering the full source order (own → fallback when
    nothing is coming, with error → `Thumbnails::peek` → held → blank), added unit and offscreen
    OpenGL tests (`tests/thumbnails_test.cpp`, `tests/quick_look_test.cpp`), and updated
    `docs/features.md`.

**Decisions**
- The thumbnail already in memory first, then the sharp picture, after noctalia-dev/luciole's
  preview (`PreviewController::sync`); no code taken.

**Measured**
- `nordend-snapshot --record` with 6 ms frames, 1280×720, grid of eight white 2066×3714 PNG pages,
  Quick Look, four arrows, End, Home: before, End left Quick Look blank for 3 frames (about 18 ms)
  until the sharp page arrived; now the grid's thumbnail of the last page is on screen in the first
  frame, at the sharp page's size, and no frame is blank.

---

## 2026-12-14 — Quick Look thumbnail at the sharp image's size

**Done**
- Thumbnail cache (`src/thumbs/include/nordend/thumbs/cache.hpp`, `src/thumbs/src/cache.cpp`):
  - Store the standard freedesktop `Thumb::Image::Width` and `Thumb::Image::Height` keys on
    successful thumbnails (skipped on failure markers and when the loader reports 0).
  - Read and validate those keys (`1..262140`) in the same `png_text()` pass inside `matches()`,
    including thumbnails written by other apps (GNOME, Tumbler), returning `full_width`/`full_height`
    on `thumbs::Thumbnail` from both `get()` and `make()`.
- Quick Look (`src/views/include/nordend/views/quick_look.hpp`, `src/views/src/quick_look.cpp`):
  - Extracted pure `QuickLook::sharp_image_rect()` and `QuickLook::thumbnail_image_rect()`.
  - Draw the thumbnail stage at the sharp image's final size (orienting the stored original
    dimensions to the upright thumbnail and fitting the thumbnail's aspect inside the sharp box,
    never above `1 / scale`), preventing small images from flashing stretched across the window for
    one frame before the sharp image lands.
  - When original dimensions are unknown: draw thumbnails smaller than 256 px on both sides at
    their own pixels, and let full-sized legacy thumbnails without dimension keys fill the area as
    before so instant previews remain for large photos.
- Added unit and integration tests (`tests/thumbs_test.cpp`, `tests/quick_look_test.cpp`) and
  updated `docs/features.md`.

---

## 2026-12-13 — The OBS .dsc template beside the services

**Done**
- The first service run in `home:0rgl:nordend` from the 0.16.5 tag failed in `set_version`
  (`No such file or directory: 'nordend.dsc'`): it does not see the template `obs_scm` extracts.
  `packaging/obs/_service` no longer extracts `packaging/debian/nordend.dsc`; the template sits in
  the OBS package beside `_service`, as in the trial project, and the run gives 0.16.5.

---

## 2026-12-13 — Nordend 0.16.5

**Done**
- 0.16.5 released: documents and tables (#222), rendered Markdown (#223) and PDF metadata (#225)
  in Quick Look; copy and open the shown file from Quick Look (#220); Ctrl+Alt+N for an empty
  file (#221); a split view button with tooltips in the status bar (#219); no Ctrl+F flicker
  (#224); tests in the Void template (#218); OBS source services from the tag (#226), with the
  review fixes in #227. Version, spec, Debian changelog, nordend-setup, README, CHANGELOG and
  features.md updated.
- Fuzzed before the release only the parsers changed since 0.16.0 (PDF, document, Markdown,
  text); the others are unchanged since their last run.

---

## 2026-12-13 — Pre-0.16.5 review fixes

**Done**
- Document parsers (`src/formats/document/src/xml.cpp`, `src/formats/document/src/zip_doc.cpp`,
  `tests/document_test.cpp`):
  - Capped XML entity semicolon scanning in `decode_entities()` to a 16-byte window so inputs with
    many unclosed `&` characters stay O(n).
  - Replaced the single paragraph flag in ODT/ODP and DOCX extraction with a paragraph stack so
    nested `<text:p>` / `<w:p>` (footnotes, annotations, text boxes) no longer truncate the outer
    paragraph and instead emit cleanly after it; skipped `mc:Fallback` subtrees in DOCX so
    `mc:AlternateContent` text boxes are not duplicated; enforced `kMaxParaBytes` on `<text:s>` and
    `<text:tab>` / `<w:tab>`.
  - Buffered repeated empty cells in ODS extraction so mid-row repeats (`table:number-columns-repeated`)
    preserve column alignment up to `kMaxTableCols` while trailing empty cells still drop without
    allocating.
  - Mapped XLSX `<sheet r:id="…">` entries through `xl/_rels/workbook.xml.rels` in workbook tab
    order, skipping chartsheets and external targets, with a sorted `sheetN.xml` fallback when
    relationships are missing.
- PDF metadata reader (`src/formats/document/src/pdf.cpp`, `tests/pdf_test.cpp`):
  - Replaced fixed 64 KiB/128 KiB reads for indirect objects, classic xref sections, trailers and
    xref streams with a 4 KiB initial window that grows on demand up to existing caps inside the
    same 2 MiB `pread` budget, and raised `kMaxXrefTables` to 32 so PDFs with ~20 incremental
    updates still yield `/Pages` and `/Info`.
- Quick Look and Markdown view (`src/views/include/nordend/views/browser.hpp`,
  `src/views/src/browser.cpp`, `src/views/src/markdown_view.{hpp,cpp}`, `tests/quick_look_test.cpp`,
  `tests/markdown_test.cpp`, `tests/CMakeLists.txt`, `docs/features.md`):
  - Restored `Enter` and `Ctrl+O` in Quick Look on folders, archives opening as folders, and in
    `--pick` to match `v0.16.0` (stepping into folders/archives or accepting the picker) while
    keeping plain files, entries inside archives, disc images and Trash unchanged.
  - Swallowed `Ctrl+A` in Quick Look whenever `shows_text()` is false (rendered Markdown, images,
    info/archive/PDF cards) so it never selects files in the folder underneath.
  - Added a bounded per-document word-width cache in `MarkdownView` (keyed by word, typeface and
    size, capped at 8 192 entries / 512 KiB, cleared on font/scale/document change and preview
    close) so resizing Quick Look rewraps lines without re-shaping words through HarfBuzz.
- Packaging workflow (`.github/workflows/packaging.yml`):
  - Split the OBS source-service trigger into an independent `obs` job (`permissions: {}`, no
    checkout) so failures in the Void/PKGBUILD update job cannot block OBS runs, and wrapped the
    bot commit body to ≤ 72 characters per line.

---

## 2026-12-13 — Open Build Service source services from release tags

**Done**
- Added the `debtransform` template `packaging/debian/nordend.dsc` (`Version: 0.0.0`,
  `Build-Depends` matching `packaging/debian/control`) and checked in `packaging/obs/_service`
  (`obs_scm` on `@PARENT_TAG@` / `v*` extracting the RPM spec, `nordend.dsc` and `debian.*`,
  `download_files`, and `set_version` for `nordend.dsc`).
- Extended `.github/workflows/packaging.yml` with a step triggering the OBS source services via
  `OBS_RUNSERVICE_TOKEN` (skipping cleanly when unset, never logging the token).
- Added `scripts/check-debian-dsc.sh` and wired it into the existing `format` CI job
  (`.github/workflows/ci.yml`) so `Build-Depends` drift between `packaging/debian/control` and
  `packaging/debian/nordend.dsc` fails CI.
- Documented the automated OBS flow in `docs/features.md`.

---

## 2026-12-13 — PDF metadata in Quick Look and the info pane

**Done**
- Added a bounded PDF metadata model (`src/text/include/nordend/text/pdf_info.hpp`, `src/text/src/text.cpp`)
  and Nordend's own restricted PDF metadata reader (`src/formats/document/include/nordend/formats/document/pdf.hpp`,
  `src/formats/document/src/pdf.cpp`), linked only into `nordend-preview`, tests and fuzzers (zero
  new external libraries, no `pdftoppm`/poppler/mupdf, no page rendering):
  - Reads header (`%PDF-x.y`), classic `xref` + `trailer`, PDF 1.5+ cross-reference streams
    (`/Type /XRef`, `/W`, `/Index`, `/Filter /FlateDecode` via existing `zlib` with PNG predictors
    10–15), `/XRefStm` hybrid tables, incremental `/Prev` chains (with visited-offset cycle guard),
    and compressed `/Type /ObjStm` objects (cached, max 2 streams).
  - Extracts page count from `/Root` → `/Pages` → `/Count` (never walks page trees), `/Encrypt`
    detection (flags encrypted files and skips decoding `/Info` strings), and `/Info` fields
    (`Title`, `Author`, `Subject`, `Creator`, `Producer`, `CreationDate`, `ModDate`) in
    `PDFDocEncoding` (ISO 32000-1 Annex D), `UTF-16BE` with BOM (including surrogate pairs) and
    `UTF-8` with BOM, formatting PDF dates to `YYYY-MM-DD HH:MM` / `YYYY-MM-DD`.
  - Hard bounds: 2 MiB total `pread` budget per file, 64 KiB tail scan, 16 `/Prev` tables, 32
    indirect object lookups, nesting depth 16, 4 096 parsed values per object (`PdfValue`
    move-only with iterative destructor), 4 096 entries per `ObjStm`, 1 MiB compressed / 2 MiB
    inflated stream cap with 200:1 decompression ratio cap above 64 KiB, indirect stream `/Length`
    restricted to direct type-1 objects (eliminating `ObjStm` recursion), strict `num == obj_num`
    matching, rollback of partial classic `xref` sections on error, strict `/Index` validation, and
    255-byte UTF-8-safe field cap (control bytes `< 0x20` and `0x7F` also rejected on IPC decode).
- Raised `engines::kProtocol` to `8`, added `engines::Shows::pdf` (`data/engines/base.toml`,
  `src/engines/`), and extended the helper IPC protocol (`Kind::pdf_info`, 24-byte `PdfInfoHeader`
  with explicit zero-checked `reserved`/`pad`, `encode_pdf_info`/`decode_pdf_info`, `helper_main.cpp`,
  `helpers.{hpp,cpp}`).
- Wired `preview::Kind::pdf` and `preview::Pdf` (`preview.hpp`, `providers.cpp`, `summary.cpp`),
  added the PDF metadata card in Quick Look (`quick_look.{hpp,cpp}`) and the `DOCUMENT` section
  (plus extra fields under `MORE`) in the info pane (`info_pane.cpp`).
- Added libFuzzer target `nordend-fuzz-pdf` (`tests/fuzz/fuzz_pdf.cpp`), unit and caged helper
  tests (`tests/pdf_test.cpp`, updated `tests/engines_test.cpp`), translations (`po/nordend.pot`
  and all 8 `.po` catalogs) and `docs/features.md`.

---

## 2026-12-13 — Fix Ctrl+F (Find Files) panel flicker while typing

**Done**
- Stopped `FileFinder::set_query()` (`src/views/include/nordend/views/file_finder.hpp`,
  `src/views/src/file_finder.cpp`) from clearing `results_` and firing `changed_()` immediately
  when batches are already present. Matches for a new query now accumulate in `pending_` and swap
  into `results_` with a single `changed_()` once the `set_query()` shares finish
  (`pending_shares_ == 0`), preventing both the palette collapse/step-growth flicker and starvation
  from ongoing scan batches. Replaced `std::ranges::merge` in `merge_results` with a bounded
  two-pointer move-merge capped at `kMaxResults`.
- Kept immediate `fill_nearest()` for empty queries, immediate clear when no batches exist yet,
  routing of late scan batches into `pending_` while `replacing()` is active, and status updates
  during scanning without clearing the displayed list.
- Added pending-result handling in `CommandPalette` (`src/views/include/nordend/views/command_palette.hpp`,
  `src/views/src/command_palette.cpp`, `src/views/src/browser_palette.cpp`): `Enter`,
  `Shift+Enter`, or `Space` in the list while results are still being replaced waits and runs on
  the first result of the current query once replacement finishes (or does nothing if no results
  match), never opening a row from the stale list; clicking a row while results are pending is
  ignored so it cannot open an unrelated row after the list swaps.
- Added regression tests in `tests/file_finder_test.cpp` covering `FileFinder` (single swap, rapid
  consecutive queries, active scan replacement), `Browser`'s palette and deferred actions.

---

## 2026-12-13 — Rendered Markdown preview and Preview/Source toggle in Quick Look

**Done**
- Extended `ui::FontSystem` (`src/ui/include/nordend/ui/text.hpp`, `src/ui/src/text.cpp`) with
  `Typeface::bold`, `italic` and `bold_italic`, discovered lazily via fontconfig (`FC_WEIGHT_BOLD`,
  `FC_SLANT_ITALIC`) on first use and deduplicated with already-loaded font files (0 B idle RAM
  cost when no Markdown preview is opened; ~150–400 KiB for FreeType/HarfBuzz faces once bold and
  italic variants are first shaped).
- Added a bounded flat `text::MarkdownDocument` model (`src/text/include/nordend/text/text.hpp`)
  and Nordend's own linear-time Markdown parser (`src/formats/text/src/markdown.cpp`, zero external
  libraries, linked only into `nordend-preview`, tests and fuzzers):
  - ATX & Setext headings, bold/italic/bold-italic (preserving `snake_case`), inline code, links
    and reference links as text (never opened), autolinks, images rendered as alt text only (never
    fetched from the network or opened from disk), horizontal rules, YAML/TOML front matter
    omission, bullet/numbered/task/nested lists, nested blockquotes, fenced/indented code blocks
    with existing `formats::text::highlight` syntax colouring, and GFM tables with alignments and
    escaped/code pipes.
  - Hard bounds: 2 048 blocks, 256 inline runs per block, 512 lines per code block, 200 × 32 table
    cells, nesting cap 6, inline recursion depth cap 4, 512 KiB text budget, 2 MiB payload cap,
    and per-opener failure memoization so pathological inputs stay O(n).
- Raised `engines::kProtocol` to `7` (`data/engines/base.toml`, `protocol.{hpp,cpp}`,
  `helper_main.cpp`, `helpers.cpp`): `TextRequest::markdown` opts into Markdown parsing (set by
  `TextProvider` for Quick Look; off in `preview::summarize` so the info pane keeps its plain
  highlighted first lines without extra work), serialized in the same `sealed memfd` alongside the
  highlighted source lines so switching Preview ↔ Source needs zero extra I/O or IPC.
- Added `MarkdownView` (`src/views/src/markdown_view.{hpp,cpp}`) and integrated rendered Markdown
  and a `Preview | Source` toggle pill + `Ctrl+U` shortcut (`quick_look.{hpp,cpp}`, `browser.cpp`,
  `shortcuts.cpp`) without conflicting with `Ctrl+C`, `Ctrl+O`, `Enter`, `Ctrl+A`, `Home`/`End` or
  `PgUp`/`PgDn`.
- Added libFuzzer target `nordend-fuzz-markdown` (`tests/fuzz/fuzz_markdown.cpp`), unit and caged
  integration tests (`tests/markdown_test.cpp`, updated `tests/engines_test.cpp`), translations
  (`po/nordend.pot` and all 8 `.po` catalogs) and `docs/features.md`.

---

## 2026-12-13 — Document and table previews in Quick Look and the info pane

**Done**
- Added `src/formats/document/` (linked only into the caged `nordend-preview` helper, tests and
  fuzzer — never into `nordend`, with zero new libraries):
  - Restricted iterative streaming XML parser (`xml.cpp`, depth cap 64, element cap 500 000, ignores
    DOCTYPE/DTD, decodes only the 5 predefined XML entities and numeric character references).
  - Shared `TextBuilder` (`output.cpp`) enforcing `text::Limits` (`max_bytes`, `max_line_bytes`,
    `max_lines`), UTF-8 sanitization, paragraph wrapping and aligned monospace table formatting
    with column/row caps (500 rows × 64 columns).
  - Parsers for CSV/TSV (table with `,`/`;`/`\t` detection and RFC 4180 quotes), RTF (text
    extraction with `\uN` and CP1252 `\'hh`, skipping header/destination groups), ODF
    (`.odt`/`.ods`/`.odp`), OOXML (`.docx`/`.xlsx`/`.pptx`) and EPUB (`.epub`) built on top of the
    existing caged ZIP reader with zip-bomb caps (4 MiB per member, 8 MiB total, 200:1 ratio cap
    above 256 KiB, 4 096 entries max).
- Added `.conf` and `.cfg` to INI syntax highlighting (`src/formats/text/src/languages.cpp`).
- Added `text::Text::extracted` (hiding source line numbers and encoding/CRLF/minified suffixes in
  Quick Look captions for extracted documents/tables), raised `engines::kProtocol` to `6`, and
  registered the `document` family in `data/engines/base.toml`.
- Added libFuzzer target `nordend-fuzz-document` (`tests/fuzz/fuzz_document.cpp`), unit and caged
  integration tests (`tests/document_test.cpp`, updated `tests/engines_test.cpp` and
  `tests/syntax_test.cpp`) and updated `docs/features.md` (all error strings reuse existing
  translations in `po/`).

---

## 2026-12-13 — New empty file shortcut (Ctrl+Alt+N)

**Done**
- Added `Command::new_file` bound to `Ctrl+Alt+N` in `shortcuts.cpp` (group "Files", beside
  `Ctrl+Shift+N`; `Ctrl+N` stays free).
- Routed `Ctrl+Alt+N`, the command palette's "New Empty File" entry (now displaying `Ctrl+Alt+N`)
  and the context menu's "Empty File" item (also showing `Ctrl+Alt+N`) through a shared
  `Browser::new_empty_file()` helper, keeping the exact behaviour of `Browser::new_file`
  (default name, inline rename, `Ctrl+Z` undo, `--pick`, read-only folder error) and matching
  `Command::new_folder` in the trash and inside archives.
- Updated `po/nordend.pot`, all 8 `.po` catalogs, `tests/shortcuts_test.cpp`,
  `tests/command_palette_test.cpp`, `tests/context_menu_test.cpp` and `docs/features.md`.

---

## 2026-12-13 — File actions in Quick Look (Ctrl+C, Ctrl+O / Enter)

**Done**
- In Quick Look, `Ctrl+C` without a text selection copies only the shown file (never a
  multi-selection underneath), while a text selection on a text page still copies the selected
  text.
- `Ctrl+O` and `Enter` in Quick Look open the shown file in its default application (including
  extracting a file inside an archive and mounting disc images) while keeping Quick Look open;
  on folders and in `--pick` they do nothing, and in the trash they show "Restore it first to
  open it".
- Added a brief top notice pill in `QuickLook` driven by a one-shot `EventLoop` timer (cleared on
  open, close and destruction; 0 timers in idle), fed from `Browser::show_message()` while Quick
  Look is open so copy and open confirmations stay visible above the scrim.
- Updated the Quick Look group in `shortcuts.cpp`, `po/nordend.pot` and all 8 translation
  catalogs, `tests/quick_look_test.cpp` and `docs/features.md`.

---

## 2026-12-13 — Split view button and tooltips in the status bar

**Done**
- Added a split view toggle button (`columns-2` from Tabler Icons 3.50.0, rebuilt with
  `scripts/make-icon-font.sh` and updated in `THIRD_PARTY.md`) beside the view buttons in
  `StatusBar`, highlighted while split view is active and hidden in `--pick`.
- Added hover tooltips with shortcuts from `shortcuts.cpp` (`keys_for()`) on all five status bar
  buttons (Columns, Grid, Details, Split View / Close Split View, Keyboard Shortcuts), driven by a
  one-shot `EventLoop` timer that is cleared on leave, press, key events and destruction (0 timers
  in idle) and drawn above the view clamped to the window bounds.
- Updated `tests/icon_test.cpp`, `tests/split_view_test.cpp` and `docs/features.md` (all tooltip
  labels reuse existing translated strings in `po/`).

---

## 2026-12-13 — Void template tests and root test guards

**Done**
- Enabled `nordend-tests` in `packaging/void/nordend/template` (dropped `-DNORDEND_BUILD_TESTS=OFF`
  and added `checkdepends="doctest-devel shared-mime-info dejavu-fonts-ttf"`).
- Skipped the read-only setgid `user.xdg.origin.url` checks in `tests/permissions_test.cpp` and
  `tests/program_test.cpp` when `geteuid() == 0`, since root can remove xattrs on read-only files.

---

## 2026-12-10 — Nordend 0.16.0

**Done**
- 0.16.0 released: split view (#212), the operations card with pause and per-job cancel (#210),
  a question before quitting while a transfer runs (#213), programs started off the loop thread
  on per-mount threads (#209, #211), with the review fixes in #214. Version, spec,
  Debian changelog, nordend-setup, README, CHANGELOG and features.md updated.

---

## 2026-12-10 — Pre-0.16.0 review fixes

**Done**
- `parse_state()` now validates `split_fraction` in `float` (after checking `[0.0, 1.0]` in `double`
  to keep `NaN` and out-of-range values rejected without UB), so boundary values `0.2F` and `0.8F`
  written as `"0.2"` / `"0.8"` round-trip cleanly instead of dropping the split.
- `Browser::transfer_progress()` skips `sync_operations()` while `operations_panel_` is closed;
  `open_operations()` syncs on open and state transitions (`submit`, `transfer_done`, pause,
  cancel) keep updating the panel.
- Fixed `docs/features.md` and the split view devlog entry to match the code (`Swap Panes` and
  `Open Same Folder in Other Pane` are in `Ctrl+K` only; the shortcuts card lists `F3` and `Tab`;
  archive extraction pauses between entries in the helper).

---

## 2026-12-10 — Confirm before quitting with active or queued transfers

**Done**
- Added `TransferQueue::cancel_all()` to cancel the running transfer, unblock any waiting conflict
  prompt or pause, and drop queued jobs cleanly; guarded queued `ask_` callbacks in
  `TransferQueue::work()` under `shared->mutex` so a conflict posted right before `cancel()` or
  `cancel_all()` is ignored instead of opening a stale dialog.
- Added `ConfirmDialog::Default` (`action` by default, keeping existing dialogs unchanged; `cancel`
  makes both `Enter` and `Escape` cancel and drops the `↵` hint from the action button so only a
  click confirms), plus live `set_title()`, button/card width sizing for longer labels, narrow-window
  button clamping inside card padding, and clearing `buttons_` in `open()`/`close()`/`choose()` so
  clicks before the first draw do nothing.
- Added `Browser::request_quit()` and unified `confirm_exit()` backed by a dedicated `quit_confirm_`
  `ConfirmDialog` drawn and dispatched above every other overlay (`conflict_`, `confirm_`, panels,
  menus, Quick Look) and ahead of `drag_` Escape handling. When `transfers_.pending() > 0`
  (including paused transfers), `Ctrl+Q`, palette *Quit*, the title bar `×` button, compositor
  `xdg_toplevel` close, and `--pick` exits (`PickBar` Cancel, `Escape`, accepting a selection) open
  the confirmation card with a live summary matching the status bar from the first moment via
  `transfer_summary()` / `set_initial_transfer_detail()` (`Stop the transfer and quit?` / `Stop {}
  transfers and quit?`, action *Stop and Quit*). Cancelling returns to whatever card, conflict
  dialog or file chooser was open underneath; confirming resets any pending `erase_`, cancels all
  transfers and runs the original exit/pick action; repeating quit while the card is open does not
  duplicate it; if all transfers finish on their own while the card is open, Nordend closes the
  dialog and completes the pending exit.
- Added regression tests in `tests/quit_confirm_test.cpp`, updated `po/nordend.pot` and all 8
  translation catalogs, and documented quit confirmation in `docs/features.md`.

---

## 2026-12-10 — Split view (two panes in a tab)

**Done**
- Each tab in `Browser` now holds a primary `Pane`, an optional secondary `Pane`, which side is
  active and a split fraction clamped to `[0.2, 0.8]` (default `0.5`). `pane()` returns the active
  pane so the breadcrumb, status bar, info pane, Quick Look, file operations, undo/redo and
  `Ctrl+L` follow whichever side has focus.
- `F3` opens a second pane on the current folder and focuses it, or closes the inactive pane when
  pressed again (disabled in `--pick`). `Tab` switches between panes when split (outside text
  fields, menus, the palette and `--pick` save mode). Clicking or scrolling over the inactive pane
  activates it right away; dragging the divider resizes the split (double click resets to `0.5`).
- Drag and drop works across panes through `Browser::view_hit` and the existing transfer engine.
  While split, the shared `InfoPane` draws once on the right of both panes when there is room
  instead of inside each pane, and split tabs show `left | right` in the tab bar.
- Command palette (`Ctrl+K`) exposes *Split View* / *Close Split View*, *Switch Pane*, *Swap Panes*
  and *Open Same Folder in Other Pane*, the shortcuts overlay (`?`) lists `F3` and `Tab`, and
  folder context menus add *Open in Split View* / *Open in Other Pane*.
- `State::Tab` persists the split pane's folder, mode, root, cursor, zoom, fraction and active
  side in `state.toml` (including for a single split tab, backwards compatible with older state
  files; a split tab with Trash on one side keeps the non-Trash pane; `NaN` or out-of-range
  `split_fraction` drops the split cleanly), and `Ctrl+Shift+T` restores closed split tabs along
  with both histories while dropping a secondary pane whose folder disappeared.
- Documented split view in `docs/features.md`.
- `ColumnView` guards its `Folder` change callback with a shared alive flag so a folder detached
  before its pane is destroyed cannot call back into a freed view.
- Hardened split interactions: `F3` releases sidebar focus, `Tab` does not swallow keys when not
  split, `close_split()` closes Quick Look symmetrically with `toggle_split()`/`switch_pane()`,
  `leave_pane()`/`drop_if_gone()` and narrow windows cancel active divider/info drags, DnD
  auto-scroll skips `split_info_area_`, and `report_done()`/`drop_saved()` select arriving files
  in either pane of the active tab.

---

## 2026-12-10 — Spawn lane routing through symlinks, risky-mount programs and nordend-open wait

**Done**
- `Launcher::spawn` no longer picks the mount lane lexically via `ProbeLanes::mount_of()` (now
  removed). Instead, it always routes through `directory`'s resolved mount lane (following symlinks
  across mounts via `ProbeLanes::leaves_mount`, or `argv[0]` when `directory` is empty), and only
  forwards to `argv[0]`'s mount lane when `directory` sits on a fixed local mount while `argv[0]`
  is a path that resolves through fixed local mounts onto a risky mount: network or non-block FUSE
  (`fs::is_remote_mount_type`, reusing `fs::is_network_fs_type`, with `fuseblk` treated as local),
  `autofs`, or removable media mounted under `/run/media/` or `/media/`.
- `ProbeLanes::leaves_mount` and risky-mount program lookup share one `walk_links` helper that
  stops before calling `readlink` on any risky mount, so the common fixed-local case (such as
  `/usr/bin/app` or `~/.local/bin/tool` opening a file in `~/`) incurs no extra lane hop, a local
  `/home` program opening a folder on a dead NFS share stays on the NFS lane without blocking
  `/home`, and a program on removable media or an unmounted `autofs` mount never touches that mount
  from a fixed local directory's thread.
- Added `Opener::kStartTimeout` (30 s), `platform::wait_for_open()` and `Launcher::cancel_starting()`,
  wired into `src/tools/open.cpp`: `nordend-open` waits for `opener.planning()` (including queued
  `Launcher::spawn` starts) before starting the `kQuickExit` window; if starting does not finish
  within `Opener::kStartTimeout`, `wait_for_open()` cancels queued starts (`run_spawn` checks the
  cancel token right before `core::spawn`, while a child that already spawned is still watched and
  reaped without running `on_started`), and `nordend-open` prints the timeout message, flushes
  stdio and exits via `std::_Exit(1)` so a stuck worker in `~WorkerPool()` cannot hang exit.
- Documented the #210 operations queue, pause/resume and per-job cancel in `docs/features.md`.
- `~Launcher()` and `OwnedFd::~OwnedFd()` now run non-blocking `waitid(P_PIDFD, ..., WEXITED | WNOHANG)`
  before `close(pidfd)` so children that have already exited are reaped without blocking destruction
  (children still running at destruction are not waited for and remain unreaped until the process
  exits).
- `PacedWriter::reserve()` now checks `cancelled_()` (and therefore `wait_if_paused`) outside
  `mutex_`, so a paused copier thread never holds the mutex against other copier threads.

---

## 2026-12-10 — Operations queue with pause and per-job cancel

**Done**
- `fs::TransferQueue` now assigns each submitted transfer a `TransferId`, supports pausing and
  resuming (`pause()`, `resume()`, `toggle_pause()`) and cancelling any running or queued transfer
  by id (`cancel(TransferId)`).
- Pause uses a lock-free `std::atomic<bool>` fast path on the transfer threads and sleeps on the
  queue's condition variable while paused (0 CPU), wired through `TransferCallbacks::wait_if_paused`
  into copy/move, extract, compress, erase, trash, restore and link engines. Resuming or cancelling
  wakes all waiting threads at once; finishing or emptying the queue clears pause so later
  transfers start right away.
- `views::OperationsPanel` shows the active transfer (with progress bar, Pause/Resume and Cancel),
  queued transfers (each with its own Cancel button) and up to 10 recent operations from the
  current session (with Clear). Opened by clicking the transfer text in the status bar or through
  `Ctrl+K` ("Operations Queue"); the status bar also has a Pause/Resume button beside the stop
  button and dims the progress bar while paused.
- `Browser` matches finished transfers by `TransferId` so cancelling a queued job leaves the
  active transfer's progress, rate, conflict dialog and undo batches intact.

---

## 2026-12-10 — Starting programs off the loop thread

**Done**
- `Launcher::spawn` with a `fs::ProbeLanes` now runs `core::spawn` on the thread of the working
  directory's mount (or the program's mount when the directory is empty or on `/` while the
  program is a path on another mount). Previously `Opener::start_one` called `Launcher::spawn`
  on the loop thread, so `posix_spawn` or `clone(CLONE_VFORK)` waited in the kernel for the
  child's `chdir` and `execve` and froze the window when the folder or binary sat on a dead
  network share.
- `Opener` shares `DirectoryWatcher`'s `ProbeLanes` in `main.cpp` (and keeps its own when none is
  passed). `Launcher` builds the child environment on the loop thread, hands the spawned `pidfd`
  back in a reference-counted RAII wrapper so a late completion after `~Launcher()` or
  `~ProbeLanes()` closes it instead of leaking, and cancels queued starts on destruction.
- `Opener::run_action` now runs `find_program` and `in_terminal` off the loop thread too (on
  `ProbeLanes` when the command is a path, on the worker pool when looked up in `PATH`), so a
  custom action pointing at a stalled mount cannot block the window before spawning either.

---

## 2026-12-09 — Nordend 0.15.1

**Done**
- musl support from Redefa's issue #189 (#205, #206) and `nordend-setup` tried on Fedora 45
  (#204).
- The version, the spec, the Debian changelog, `nordend-setup`, the README, the CHANGELOG and
  features.md for 0.15.1.
- The `musl` job is required in the ruleset of `main`; `fedora-43` is no longer.

---

## 2026-12-09 — The preview helper's cage and musl's stdio

**Done**
- musl's stdio writes and reads through `writev` and `readv`, which the preview helper's seccomp
  filter did not allow: with `NORDEND_LOG=debug`, or a decoder library printing a warning, the
  helper was killed on musl. Both are allowed now; like `write` and `read`, they reach only
  descriptors the helper already has. The sandbox probe writes to stderr and reads a memfd
  through stdio inside the cage.
- `nordend-snapshot --memory --trim` says there is no `malloc_trim` without glibc instead of
  timing a call that does nothing.

---

## 2026-12-09 — musl (#189)

**Done**
- Nordend builds on Alpine edge (musl 1.2.6, GCC 15) with `-Werror` and passes all 931 tests;
  a `musl` job in CI keeps it so.
- `core::spawn` starts the launcher's programs, the preview helpers, About's `--version` checks
  and `nordend --pick` (ProgramOutput, which until now neither closed Nordend's other
  descriptors nor reset every signal). With glibc it is `posix_spawn` with `closefrom` and
  `pidfd_spawn`, each action's error checked. musl has neither, so there it does what libcs do
  inside posix_spawn: `clone` with `CLONE_VM` and `CLONE_VFORK` (and `CLONE_PIDFD` when asked)
  on a 64 KiB stack of its own, only system calls in the child, `close_range` for every
  descriptor not given (one by one up to `RLIMIT_NOFILE` where it is missing), every signal
  blocked around the clone, default signals and an empty mask, PATH searched as glibc does, and
  the errno back through a close-on-exec pipe. The plan was `clone3`, but container seccomp
  profiles answer it with ENOSYS, and without `CLONE_VM` every start copied Nordend's page
  tables. The clone path is tested on glibc too.
- The preview helper's socket is set up before its stdin and stdout, so a Nordend started with
  them closed still gives the helper its socket.
- glibc's malloc calls (`mallinfo2`, `mallopt`, `malloc_trim`) only with glibc: mallocng maps
  large blocks itself and gives freed memory back on its own. The memory report says
  "malloc: n/a" there.
- The preview helper's seccomp filter refuses `stat` and `lstat` with EACCES, as `open`: musl's
  `stat()` uses them where glibc uses `newfstatat`, and the helper would have been killed.
- gettext comes from libintl with musl (`find_package(Intl)`); a second `init_translations`
  makes GNU libintl forget the old language (`textdomain`), which musl's `setlocale` does not.
- Smaller musl differences: `CMSG_NXTHDR` and `msg_controllen` types, `f_type` unsigned,
  `towupper` turning ß into ẞ (kept ß, as glibc).
- Tests: musl's locales have no collation (names sort as in C), so the collation tests skip
  there; `true(1)` as a copied program only when it is not a multi-call binary.

---

## 2026-12-09 — nordend-setup tried on Fedora 45

**Done**
- Fedora 43 reached its end of life on 2 December: the `setup.yml` job that runs `nordend-setup`
  from a bare container to removed now uses `fedora:45`, and the README and features.md say so.

---

## 2026-12-09 — Nordend 0.15.0

**Done**
- Paths looked at off the loop thread (#190, #200), fading scrollbars (#191), mounted disks left
  alone by Shift+Delete and moves (#192, #193, #194), `[syntax]` (#195), nothing written under an
  fstab mount point with nothing mounted (#196, #198), copies done when the disk has them (#197,
  #199), and no icon flash in Quick Look (#201).
- The version, the spec, the Debian changelog, `nordend-setup`, the README, the CHANGELOG and
  features.md for 0.15.0.
- The `--pick` modal release barrier is dropped: the dimmed parent on KWin was not reproduced.

---

## 2026-12-09 — Quick Look: no icon between two images

**Done**
- Walking through images with Quick Look open showed the file's icon for a frame or two before
  the thumbnail or the image arrived. While either is on its way the area now stays empty under
  the caption, as text and archives already did; the icon, with the reason, is left for an image
  that failed. An empty thumbnail redraws too, so a failure that came first shows its icon at
  once.

---

## 2026-12-08 — Pre-release review: links to a share, and two small regressions

**Done**
- A folder reached through a link into another mount (`~/NAS` to `/mnt/nas`) was looked at on
  the link's mount, so a share that stopped answering held every folder of the home disk behind
  it. The lane now follows the path's links with `readlink` alone, only for the parts on its own
  mount, and hands the look to the thread of the mount the path reaches (through the loop
  thread, which owns the lanes), which reads the name it was handed before going on: a link
  there may lead on to a third mount. At most 8 such hand-overs and 40 links.
- Shift+Delete opened each folder it empties as `openat(folder, ".")`, which needs the right
  to enter it: an empty folder of someone else's readable but not searchable (r--) could no
  longer be deleted. It is reopened through `/proc/self/fd` instead, which needs only the
  right to read, as before 0.15.
- Save in the file chooser did nothing while a share that does not answer held the question
  before it; it now says "Still waiting for /mnt/nas to answer". One new text, in all eight
  languages.

---

## 2026-12-08 — Pre-release review: copies on the disk, done right

**Done**
- A write error of a paced file was lost: after `sync_file_range` reported EIO, the fallback
  `fdatasync` on the same open file found it already told and returned 0. `fdatasync` is now
  only for a file system without `sync_file_range` (EINVAL, ESPIPE, ENOSYS, EOPNOTSUPP), as in
  `DropBehind`.
- A copy of files of 64 MiB and more never reached `syncfs`, so FAT's table could stay unwritten
  after the end. The disk of every copied file is noted, one per device, whatever its size.
- `syncfs` waits for every program's writes on the disk: one small file took 10.2 s while another
  program had 1 GiB to write at 100 MB/s. Only a disk that needs it is synced whole: FAT, exFAT
  and NTFS (`fstatfs`), or by sysfs a USB disk, an SD card (not an eMMC), a removable one, and
  what LUKS, LVM, md or a loop file sit on; for btrfs, the device mountinfo names. fuseblk on a
  stick counts, a share never. The copy above takes 0.009 s. Its error is said of the
  destination, not of a file that arrived well.
- A copier waited for files still being copied, so with files of 32 to 64 MiB reading never
  overlapped writing: 10 x 40 MiB at 20 MB/s each way took 40.3 s, as `cp` + `sync`. Files being
  copied now count against twice the limit (128 MiB), so one is read while the last is written;
  a copier waits for one to be added, never for one being written: 27.3 s.
- A cancel is looked at before each file the end waits for and before each `syncfs`.

**Open**
- A cancel on a slow disk ends a little later (6 s after it at 10 MB/s, 4 s before): more is in
  flight.
- A copy of only folders and links never notes its disk, so FAT is not synced whole then.

---

## 2026-12-08 — What the fstab check missed

**Done**
- The file chooser of other applications could still save under a point with nothing mounted:
  Save, of one file or several, asks `missing_mount()` on a worker first, one question at a
  time, so a second Enter while a share is slow to answer does not hand the choice over twice.
- New Folder and New File ask `missing_mount()` on their worker too, so a share unmounted while
  its folder is shown gets the same refusal instead of a folder on the disk beneath.
- Paste, New Folder and New File were refused in any folder shown for an error, a write-only
  one (0733, a drop box) included, which took files before. Only ENODEV, nothing mounted, is
  refused now; the other errors are left to the operation.
- A point inside a network share fstab mounts follows the share's resolved path instead of
  `weakly_canonical()` on its parent: a share that does not answer no longer hangs the workers
  when fstab is read. Under a local disk, links are still resolved, as mount(8) does.
- `ignore` entries are left out like swap, and a line without its options ("defaults") counts.

**Open**
- A share whose point is written through a link, with a mount under its resolved path at the
  same depth, may still be resolved with `weakly_canonical()` first; so is a share of the
  generic `fuse` type (`sshfs#...`). As before this change, a share that does not answer can
  then hold a worker while fstab is read.

---

## 2026-12-08 — A copy is done when its disk has it

**Done**
- Measured on a disk slowed to 10 MB/s in the container (`podman --device-write-bps`):
  50 files of 10 MiB were "copied" in 28 ms and on the disk 50 s later. A stick pulled out
  when the bar said done lost them, and Shift+Escape had nothing left to stop. One large file,
  a move and a cancel mid-file were fine already (`DropBehind` from 64 MiB, fsync in moves).
- `PacedWriter`: before a file under 64 MiB is copied, its copier takes room for its bytes,
  writing out the oldest waiting files while 64 MiB (files being copied included) or 64 files
  wait (`sync_file_range` WAIT_BEFORE | WRITE | WAIT_AFTER, then `POSIX_FADV_DONTNEED`). The
  copied file keeps a duplicate of its descriptor and its writeback starts once it has its
  name. The end waits for the rest and then `syncfs()`, since `sync_file_range` writes no
  metadata and FAT keeps its table apart. A write error is reported for that file.
- NFS, SMB, FUSE, Ceph, 9p and AFS (`fstatfs`) get `fdatasync` instead: `sync_file_range`
  sends nothing to a server. `close()`'s error counts, as NFS reports there.
- Cancelled, nothing is waited for: a cancel after 2 s ended at 14 s before this, at 5.9 s
  now, the rest being writeback the kernel had started on files the cancel deletes.
- At most 64 descriptors wait, against the 1024 of the default `RLIMIT_NOFILE`.
- `nordend-transfer --progress`, `--cancel-after S` and `--sync` for the measurement.
- On the NVMe the copy itself is slower (100 x 10 MiB: 55 to 82 ms), and the data is on the
  disk sooner (142 to 83 ms), with no writeback left behind.

**Open**
- A file whose writeback fails is reported, but stays under its name.

---

## 2026-12-08 — Nothing is written where a share is not mounted

**Done**
- A share or a disk `/etc/fstab` mounts that is not mounted (a `nofail` one that failed at
  boot, a `noauto` one, an `x-systemd.automount` whose mount failed) leaves its mount point an
  empty folder on the disk beneath. Nordend showed it as an empty folder, and a copy, a move, a
  drop or a new folder there landed on that disk instead of the share.
- `missing_mount()` finds the fstab mounts at a folder or above it and opens each point
  (`O_PATH | O_DIRECTORY`, which sets off an automount and needs no right to read). One that is
  no mount root (statx's `STATX_ATTR_MOUNT_ROOT`, so a bind mount counts), holds only the
  automount (`fstatfs()`: `AUTOFS_SUPER_MAGIC`) or cannot be opened has nothing mounted, unless
  a file system is mounted between it and the folder (a disk mounted in a share that is not).
- Only disks and shares count: swap and file systems in memory (tmpfs, proc, sysfs...) are left
  out of fstab. In a container (`/run/.containerenv`, `/.dockerenv`) /etc/fstab is the image's
  and says nothing of its mounts: it is not read. CI showed it, its image's fstab naming a tmpfs
  at /tmp that the container never mounts.
- The folder's links are resolved (`weakly_canonical()`, on the worker), and so are those of the
  folders above each point when fstab is read, so `~/NAS` linked to `/mnt/nas` and a point under
  `/mnt` linked to `var/mnt` match. fstab is read again only when its inode, size, mtime or ctime
  changed, outside the mutex workers share; only the mounts above a folder are copied out of
  it, mostly none, the deepest first.
- `read_directory()` asks it first: a folder at or under such a point is not listed, `ENODEV`
  and "Nothing is mounted at /mnt/nas: //nas/photos is not mounted" (a folder left beneath by
  an earlier copy too). Folders fstab does not name, nor one above, are never judged, so autofs
  maps such as `/net` list as ever.
- A folder shown for an error is not writable: New Folder, New File and Paste say why and
  make nothing (they did not look before).
- A copy, a move, an extraction, a link (Link Here after an Alt drag), an archive and a picture
  or text dropped as a new file ask too, on the worker: a destination at or under such a point is refused before anything is written, from
  wherever it came (a drop on the sidebar, a crumb or a row too).
- `ReadOptions::fstab` and `TransferRequest::fstab` let tests use a fstab of their own; a
  folder of the test's stands in for the share, and `/proc` for one that is mounted.
- Two new texts, in all eight languages.

**Open**
- A share mounted later is not noticed by the folder showing the message (a mount sends no
  inotify event): opening it again lists it. systemd `.mount` units outside fstab come with
  the D-Bus work in 0.16.
- `TransferRequest::fstab` and `ReadOptions::fstab` default to /etc/fstab, so the other tests
  read the host's too (read only); a destination of theirs is never under one of its points.

---

## 2026-12-08 — Code colours of your own: [syntax]

**Done**
- `[syntax]` in config.toml: keyword, type, string, number, comment, function, added and removed
  as `"#rrggbb"`, each on its own over `syntax_colors()`, and background for the code's page
  (else surface_container). A given colour is drawn as written, without `readable()`; the
  others are made to read on the page in use, the user's background too. A value that is not
  `"#rrggbb"` is a problem like any other in the file and keeps the theme's colour.
- `--check-config` warns, without changing its verdict, about a given colour below 4.5:1 on its
  page (the palette in use decides the page when no background is given):
  `syntax.comment #5c6370 on #282c34: contrast 2.3:1, below 4.5:1`.
- The code's colours were worked out on every frame of Quick Look and the info pane, eight
  colours of up to 100 steps each. Theme now makes them once, when the palette or `[syntax]`
  changes, into `Palette::syntax` and `Palette::code_background`; the views only read them.
- The plain text on the page and the line numbers beside it are made to read on the page too
  (`code_text`, `code_muted`): light text from a dark theme turns dark on a light background of
  one's own. A colour moves toward white or black, whichever reads better on the page (it went
  by a lightness of 0.6, and on a mid grey page from #787878 to #7e7e7e nothing reached 4.5:1).
  `paint_code()` does it all, for Theme and for `nordend-snapshot`, whose palettes
  are made without one.
- Read live: a config reload hands `[syntax]` to the theme, which repaints when it changed.

**Open**
- `--check-config` judges a colour without `background` against the palette from colors.toml or
  GTK's colours; without either, against the default dark page, as it does not ask the desktop
  portal whether the desktop is light.
- On a background of one's own, the selection on the page (secondary_container) and the page's
  scrollbars (on_surface_variant) keep the theme's colours, and the line numbers are drawn at
  70% of code_muted, below 4.5:1.

---

## 2026-12-08 — Clearer refusals for a move with a mount, and less work

**Done**
- A file in a merged folder that is itself mounted said a disk was mounted in the file; it now
  says the file is on a disk mounted at the folder. A photo whose darktable sidecar is a mount
  names the sidecar instead of saying a disk is mounted in the photo. Two new texts, in all
  eight languages.
- The mount table is read only once a move copies: from the start between disks, or at the first
  rename refused with `EXDEV`. A move on one disk, the common case, no longer reads
  `/proc/self/mountinfo` at all.
- With a mount under the request's folder, each item's folders were resolved with
  `weakly_canonical()` twice (before the move and as it was copied). A move only goes into real
  folders under the request's, so their paths are now mapped onto the resolved request folder
  without a system call.

---

## 2026-12-08 — A move between disks leaves mounted disks alone

**Done**
- A move between file systems copies, then removes each file once it arrived: a folder with a
  USB disk, a share or a bind mount mounted in it had that disk's files carried off it. The
  engine now reads the mount table (`mounts_within()`, as #192's permanent delete) when a move
  copies and refuses the whole request when an item, or a darktable sidecar, has a mount at or
  under it, before anything is counted.
- The mount points under the request's folder are found once (that folder's own mount aside:
  moving off a disk is what a move does), so with none, nothing more is looked at. Every item a
  move copies is checked as it comes, after a rename refused with `EXDEV` on one disk (a bind
  mount) and inside a merge too: a mount at it, under it or above it on the way from the
  request's folder (a merged folder that is itself mounted), or one mounted at it since the move
  started (`is_mount_point_at()`, a merged folder's too), leaves it with an error. While a folder is copied, a subfolder
  that is a mount point is not entered, its folder above stays. The check before the move stops
  when the move is cancelled.
- A copy is unchanged (it takes what is mounted, as `cp -r`), and a move on one disk stays a
  rename, the mount going along.
- `TransferRequest::mount_table` lets tests stand a folder in for a mounted disk without
  mounting anything; the permanent delete reads it too.
- Four new texts, in all eight languages.

**Open**
- A subfolder mounted after its folder was listed for the copy is noticed by path, not through
  the opened folder: its files are copied first, so nothing is lost, but they could leave it.
- On the `EXDEV` path (a bind mount of one disk) the check comes item by item, so a photo can
  arrive before its sidecar, itself a mount, is refused; and from the first `EXDEV` on, the rest
  of the request is copied, not renamed, without the free space check.
- A file bind-mounted inside a copied folder after the check is copied, its removal then fails
  with `EBUSY`.

---

## 2026-12-08 — Permanent delete never enters a mounted disk

**Done**
- `run_erase()` went into every folder it removed, mount points too: Shift+Delete on a folder
  with a USB disk, a share or a bind mount mounted in it emptied that disk. A folder moved to the
  trash takes its mount along, so Empty Trash did the same later.
- `plan_erase()` reads `/proc/self/mountinfo` (`every_mount_point()`) and leaves out the items a
  file system is mounted at or under, their darktable sidecars too (`mounts_within()`, the folders
  on the way resolved once each, the item itself not, as a link to a mount point is only a link):
  `ErasePlan::mounted`. For Shift+Delete
  and Delete in the trash folder any of them refuses the whole request before the card asks,
  and nothing is counted, so a dead share is never read; Empty Trash leaves them and empties the
  rest, the card saying how many stay (and nothing red after). A refused delete leaves the
  cursor where it was, even when Enter came before the size was added up.
- While removing, each folder is opened (`O_PATH`) and then looked at through that descriptor
  (`is_mount_root()`: statx's `STATX_ATTR_MOUNT_ROOT`, which knows bind mounts on the same disk;
  on kernels before 5.8, another device than its parent's, so a btrfs subvolume counts too): one
  mounted since the card was confirmed is never entered, even if the mount comes between the look
  and the opening, and when it cannot tell, it does not enter. A read-only folder is opened up
  through the same descriptor (`/proc/self/fd`), never a disk mounted there since.
- Five new texts, in all eight languages.

**Open**
- Moving a folder with a mount in it to another disk moved the mounted disk's files along: done
  in "A move between disks leaves mounted disks alone".
- A disk mounted over the folder that holds the items (not in them) after the card was
  confirmed is not noticed: the items are removed by their full paths, so a folder of the same
  name on that disk would be emptied. Removing them relative to the folder opened at the plan
  would close it.
- Empty Trash with only items that have a disk mounted in them is refused, and the orphaned
  `.trashinfo` files stay until then.

---

## 2026-12-08 — Scrollbars that fade out

**Done**
- A scrollbar shows while used: for `ScrollBar::kLinger` (1 s) after the user scrolls, the
  pointer leaves its edge or a drag ends, then it fades out in three steps of 50 ms, as GTK's
  overlay scrollbars do. `ui::Scroller::moved_by_user()` tells the user's scrolls (the wheel, the
  fingers, a key or the cursor gliding, a band or a text selection dragged past an edge) from the
  program's (`jump_to()`: a folder opened, a new size; a list grown or shrunk; the columns' strip
  following the focus), and only those show the bar. Under the pointer and while dragged it
  stays; a faded one is still found from 14 px away and shows as the pointer comes, while a
  press, a drop or a right click there before that goes to the row under it. Every bar does it:
  details, grid, each column and the columns' strip, Quick Look, the shortcuts card and Disk
  Usage, all through `views::ScrollBar`.
- `[view] scrollbar_always_visible = true` keeps them as before. Read live; turned off, the bars
  stay a second before they fade.
- No frames while a bar lingers or stays under the pointer: it asks for the one where its fade
  starts through `ScrollBar::set_wake()`, and the window keeps one loop timer for the earliest
  asked. The fade takes three frames, one for each step, whatever the screen's rate.

---

## 2026-12-08 — Paths looked at off the loop thread

**Done**
- `inotify_add_watch()` resolves the path it is given, and on a network share that stopped
  answering it blocks until the share does: opening a folder, unfolding the sidebar's tree, the
  trash's `info/` folders and the scripts folder all did that on the loop thread, so the window
  froze. `DirectoryWatcher::watch()` now returns the id at once and adds the kernel watch off
  the loop thread; `ready(error)` reaches the caller on the loop thread with the handler already
  in place.
- `fs::ProbeLanes` runs those looks on one thread per mount, the mount found by the longest
  mount point in `/proc/self/mountinfo` that holds the path (read again on its `POLLPRI`, no
  `stat()` that could hang). A dead share stalls only the folders on it: a local folder opened
  after it loads at once. A mount's thread starts with its first look and ends after 30 s
  without one. The threads are detached: closing does not wait for one stuck in the kernel, and
  once the lanes are gone a stuck look delivers nothing.
- inotify gives a second watch on a directory the descriptor of the first. Kernel watches are
  removed at once, and noted while watches are being added: an added watch that got a
  descriptor removed after it was sent is added again (descriptors are not reused soon). A watch
  dropped before it is in place removes its descriptor if nobody uses it, and its `ready` is
  never called. The trash's `info/` folders and the scripts folders read again once their watch
  is in place, for what changed before; the scripts keep the watches of folders still there.
- `DirectoryModel::open()` is loading at once and lists the folder (or opens the archive, or
  fails) once the watch says so; `FolderTree::unfold()` the same.
- `restore_tabs()` brings every tab back at once; a tab whose folder is gone (an unplugged disk)
  closes when the watcher's thread says so, unless it was taken elsewhere meanwhile (in the
  columns, a stop on the way to the folder still counts as there), and the last one left opens
  the start folder, the state then forgetting the tabs as before. Tabs are found again by a
  number of their own, never by address. Ctrl+Shift+T, Alt+←/→ through the history and
  `--reveal` look at their folders there first too, each on its own mount's thread (history
  steps one at a time, the nearest first); `Browser::loading()` counts those looks, so the
  window shows it is busy meanwhile. A second Alt+← in the same tab while the first is being
  looked at is ignored; other tabs travel as usual.
- A mount's thread that cannot be started (none left, stuck ones on dead mounts count) is
  logged, and its looks wait for the next one there.

**Measured** (G14 laptop, Fedora 45, in a container: a FUSE file system whose `/dead` answers
only after 8 s; a small program, kept out of the repository, opens a `DirectoryModel` on it and
then on a local folder, with a 10 ms timer on the loop)

| | before | after |
|---|---|---|
| `open()` on the dead folder | 8003 ms, the loop stopped | 0.9 ms |
| local folder opened right after | waits for the share | loaded in 0.8 ms |
| destructors at exit | 1.0 ms | 0.4 ms |

**Open**
- The process itself still ends only when the share answers: a FUSE or `hard` NFS request
  already sent to the server waits in the kernel, whatever the threads do. The window goes at
  once.
- ~~A folder reached through a link into another mount is looked at on the link's mount.~~
  Followed to its own mount since (pre-release review).
- The shared workers (listing, thumbnails) still read a dead share's folders and can be taken by
  them; a listing waits behind its watch now, so that happens less.
- Events between the kernel watch being added and its handler being in place on the loop
  thread are dropped (a folder moved away then is not seen); the folder is listed after that.
- While a look into a dead share hangs, Alt+←/→ in that tab waits and the window stays busy.
- A restored tab whose folder turns out gone closes even if the user went up to a folder above
  it meanwhile.

---

## 2026-12-06 — Nordend 0.14.2

**Done**
- Drives in the sidebar (#185) and Go to Link Target (#186).
- The version, the spec, the Debian changelog, `nordend-setup`, the README, the CHANGELOG and
  features.md for 0.14.2.
- The `--pick` modal release barrier planned for 0.14.2 moves to 0.15: the dimmed parent on
  KWin 6 has not been reproduced yet.

---

## 2026-12-06 — Go to Link Target

**Done**
- "Go to Link Target" in the context menu of a symbolic link and in Ctrl+K (issue #61): the
  folder that holds the link's target opens with the cursor on it, as Dolphin's "Show Target"
  does. `fs::link_target()` reads the link on a worker and follows it one step: one
  `symlink_status()` on the path it names says whether the kernel finds something there, nothing
  (ENOENT, ENOTDIR) or cannot look (EACCES, ELOOP), and the status bar says what the link holds in
  the last two cases. The path stays the one being browsed; only when it holds `..` are the
  folders before the last name resolved with `weakly_canonical()`, so `deep/../f.txt` through a
  linked `deep` leads where the kernel would. A link to a link stops at the second one. The
  result is dropped when the user opened another folder or tab meanwhile. Shown only for the
  cursor's one link, never in the trash or an archive.
- Texts in all eight languages.

---

## 2026-12-06 — Drives in the sidebar

**Done**
- The sidebar's Devices section is Drives, and "File system" moved there from Places, first
  among the disks, as Thunar lists it with them. Its used-space bar comes with it.
- `[sidebar] drives_order` and `drives_hidden` replace `devices_order` and `devices_hidden`, which
  are still read (config.toml and state.toml) unless the new key is there too (then the old one
  is said and left out); state.toml is written with the new names. An old order gets
  "filesystem" in front, so the file system stays first, unless it was hidden. The file system
  goes by "filesystem" (in any case) or "/" in `drives_*`. `with_filesystem_in_drives()` takes
  it out of `places_order` and moves it from `places_hidden` to `drives_hidden`: from config.toml
  only when the order did not keep it shown, from state.toml always (Hide from Sidebar leaves a
  name in the order). `--check-config` notes "filesystem" among the places without failing.
- `with_volumes()` leaves the file system's entry alone: the volume mounted at "/" would
  otherwise give it Unmount (and Eject on a system running from a USB stick).
- "DRIVES" in the eight translations; `po/` refreshed with `scripts/update-po.sh`.

---

## 2026-12-06 — The Debian packaging in the repository

**Done**
- The `debian/` folder the Open Build Service builds the Debian 13 and Ubuntu 26.04/26.10
  packages from lived only in OBS. It is now `packaging/debian`, beside the RPM spec and the
  PKGBUILD. `copyright` names every holder from `THIRD_PARTY.md` (the Luciole adaptations, fzy and
  the Tabler icons were missing) and carries the MIT text; `Standards-Version` is 4.7.2.
- Built with `dpkg-buildpackage` in a `debian:13` container from the 0.14.1 tarball; lintian
  reports no errors, only a missing manual page and `debian/watch`.

---

## 2026-12-06 — Debian and Ubuntu packages in the README

**Done**
- The README's Install section shows how to add the Open Build Service apt repository for
  Debian 13 and Ubuntu 26.04 and 26.10, with the key kept in `/etc/apt/keyrings` and trusted
  through `signed-by` for that repository only. The 0.14.1 packages were installed from it in
  clean `debian:13`, `ubuntu:26.04` and `ubuntu:26.10` containers.

---

## 2026-12-06 — Nordend 0.14.1

**Done**
- Fixes after 0.14.0: New File in a filtered file chooser (#180), the TIFF decoder's errors with
  `std::format` (#179), one RPM spec for Fedora and openSUSE (#178), and pankaspe's two fixes
  below (#176, #177).
- The version, the spec, `nordend-setup`, the README (an openSUSE install section, from the Open
  Build Service), the CHANGELOG and features.md for 0.14.1. #169 in the 0.14.0 notes is #171: the
  Disk Usage analyzer was merged from the second pull request.

---

## 2026-12-06 — A file made in the file chooser can be named past its filter

**Done**
- With an application's filter in use (say "Images"), "New File" made the file but the chooser
  left it out of the listing, so the name field had nothing to sit on and the file could not be
  named. While a name field is open in a filtered chooser, its entry is shown whatever the filter
  says (`Listing::hold()`, a name of its own beside the hidden-entry `keep`). The field closing
  without a rename gives the entry back to the filter and the cursor to the nearest entry still
  listed; a rename drops the hold with the old name, so the renamed file is listed only when the
  filter passes it (`draft.jpg` under "Images" stays, `draft.txt` goes).
- `Listing::add()` applied the filters to new entries only while hidden files were left out: with
  Ctrl+H on, a file appearing in a filtered chooser was listed whatever the filter. New entries
  now follow the chooser's filter either way.

---

## 2026-12-06 — TIFF errors built with std::format

**Done**
- GCC 16 with LTO (the Fedora and openSUSE package builds) warned `-Wstringop-overread` in
  `layout_of()` of the TIFF decoder, on a message joined from `std::to_string()` pieces. The code
  was right; the warning came from the inlined concatenation. The four error messages there are
  now made with `std::format`, and a RelWithDebInfo build with `-flto=auto` no longer warns.

---

## 2026-12-06 — One RPM spec for Fedora and openSUSE

**Done**
- `packaging/rpm/nordend.spec` builds on openSUSE Tumbleweed as well, for the Open Build Service
  project `home:0rgl:nordend`. Under `%if 0%{?suse_version}`: openSUSE's names for the build and
  test dependencies (`ninja`, `gettext-tools`, `Mesa-libGLESv3-devel`, `dbus-1-daemon`, `Mesa-dri`,
  `Mesa-libEGL1`, `dejavu-fonts`, `adwaita-icon-theme`), Ninja as the builder, and ownership of
  `/usr/share/fish` and its `vendor_completions.d`.
- OBS refused the earlier package in `50-check-filelist` for directories nobody owned: the hicolor
  icon folders (now `BuildRequires: hicolor-icon-theme` there), fish's completion folder and the
  portal folder (owned by the package).
- `%cmake` moved into `%build`: openSUSE's `%cmake_build` runs in the folder `%cmake` left it in.
  `%files` names the completion folders `CMakeLists.txt` installs to, instead of macros that
  openSUSE does not define.

---

## 2026-12-04 — Disk Usage buttons and msgfmt in nordend-setup

**Done**
- The Disk Usage panel's header and footer buttons showed their labels cut (`Tre…ap`,
  `Su…urst`): `draw_centered` keeps 12 px free on each side, while the buttons were sized text
  width + 22 px. The five buttons now share `kButtonPadding = 26` (#177, pankaspe).
- `nordend-setup` passed its system check on Void without gettext, then CMake failed to find
  `msgfmt`. The build tools check now looks for `msgfmt` and stops when it is missing (#176,
  pankaspe).

---

## 2026-12-03 — Nordend 0.14.0

**Done**
- SaveFile format filter extensions (#166): `MimeDatabase::extensions()` / `has_known_extension()`
  and `glob_extension()` / `primary_extension()` / `matched_extension_length()` /
  `known_extension_length()` keep the stem when switching filters, switch filters on typed
  extensions and append the primary extension to bare filenames.
- Sidebar & filesystem polish (#167): thin used-space bars under mounted local disks (red at
  ≥90%, measured asynchronously on `WorkerPool`), bind-mount filtering with btrfs `subvol=`
  preservation, `/etc/fstab` + `mountinfo` `x-gvfs-show`/`x-gvfs-hide`/`x-gvfs-name` hints,
  mount-root `lost+found` hidden until `Ctrl+H`, and expanded network/removable FUSE type tables.
- Parallel folder measurement (#168): `StorageKind` (SSD vs spinning block device) and
  multi-threaded `ParallelTreeWalk` (`getdents64` + `fstatat`) wired into `fs::Measurer`.
  `/usr/share` (202 112 files, 12 908 folders, 3.56 GB, Ryzen 7 9800X3D + Samsung 9100 PRO, warm
  cache): 298.5 → 48.7 ms (6.1× faster).
- Built-in Disk Usage analyzer (#171): parallel allocated-block scanner (`walk_disk_usage`),
  squarified Treemap + adaptive-ring Sunburst layouts, instanced GLES 3.00 SDF sunburst pipeline in
  `ui::Renderer`, interactive `DiskUsagePanel` overlay with drill-down, keyboard navigation, Open
  Folder and Move to Trash + automatic rescan; refreshed `po/` with Polish translations.
- Algorithms and SDF shader adapted from `noctalia-dev/luciole` (commit `c48c32db0ca4`, MIT),
  attributed in `THIRD_PARTY.md`. Zero new dependencies (17 direct libraries).
- Release commit: CMake `0.14.0`, `setup_version=0.14.0`, RPM spec `Version` and `%changelog`,
  `README.md`, `CHANGELOG.md`, `docs/features.md`.

**Measured** (Fedora 45, GCC 16.2.1): `nordend` 7.50 MB (6.39 stripped, 17 direct libraries),
`nordend-preview` 1.37 MB (8), `nordend-portal` 0.35 MB (4); about 80 600 lines of C++20 and
35 000 of tests, 889 test cases.

---

## 2026-12-02 — Nordend 0.13.7

**Done**
- Release commit: CMake `0.13.7`, `setup_version=0.13.7`, RPM spec `Version` and `%changelog`,
  `README.md` (release badge, Latest update, `nordend-setup` tag, Void note, check example,
  Versions table), `CHANGELOG.md`, `docs/features.md` Next.
- Pre-release fuzz on `nordend-fuzz-rename` (15 minutes on `main` `eb8f39d`): 2 101 692 executions
  (cov 2909, corpus 1811 inputs, 2332 exec/s), 0 crashes, leaks, OOMs or timeouts.

**Measured** (Fedora 45, GCC 16.2.1): `nordend` 6.88 MB (5.87 stripped, 17 direct libraries),
`nordend-preview` 1.30 / 1.17 MB (8), `nordend-portal` 0.34 / 0.27 MB (4); about 76 500 lines of
C++20 and 34 600 of tests, 879 test cases.

---

## 2026-12-02 — Benchmarks on Ryzen 7 9800X3D and Fedora 45

**Done**
- Re-measured start-up, idle memory, 10k directory loading, scrolling at 1440p and 4K, copying
  against `cp`, 100 MP thumbnails, Quick Look on a 3200×2400 JPEG, renaming plans, and binary
  sizes inside rootless podman `fedora:45` containers (AMD Ryzen 7 9800X3D, RX 9070 XT, Samsung
  9100 PRO NVMe, GCC 16.2.1).
- Updated `docs/benchmarks.md` (replaced the Machine table with the current hardware and added the
  2026-12-02 section and binary measurements) and `README.md`.

---

## 2026-12-02 — Hide Compress and Create Link in read-only folders

**Done**
- `read_directory()` checks `faccessat(dir_fd, ".", W_OK, AT_EACCESS)` on the worker alongside the
  listing and reports `ReadResult::writable`. `DirectoryModel::is_writable()` and
  `Folder::is_writable()` expose it (false in the trash and in archives), and `IN_ATTRIB` events
  on the directory itself re-check it on a worker so a `chmod` updates live without touching the
  loop thread.
- `Browser::entry_menu()` hides "Compress to .zip", "Compress to .tar.gz", and "Create Link" when
  `!folder->is_writable()`, and the command palette (`Ctrl+K`) hides "Create Link" there too.

---

## 2026-12-02 — Unicode case folding in plan_one_name()

**Done**
- `folded()` in `batch_rename.cpp` now folds non-ASCII letters with PCRE2's Unicode simple case
  folding (`\L$0` with `PCRE2_DOTALL | PCRE2_UTF | PCRE2_MATCH_INVALID_UTF`), keeping a pure-ASCII
  fast path so 20 000 ASCII names keep the same speed. On exFAT or casefolded ext4, `plan_one_name()`
  now skips numbers taken in another Unicode case ("Łódź 1.jpg" vs "łódź 1.jpg") and groups
  non-ASCII extensions case-insensitively instead of rolling back the batch in `rename_batch()`.
  Invalid UTF-8 bytes stay untouched while valid runs around them are folded.

---

## 2026-12-02 — Message when renaming in the trash or an archive

**Done**
- `Browser::can_rename()` replaces `renames_several()` and is checked in every rename entry point:
  `start_rename()` (for one entry too), `start_batch_rename()`, `rename()`, `rename_entries()`,
  and `rename_several()`. Refusing a rename in the trash or an archive now always shows why
  instead of returning quietly, and closes an open name field.

---

## 2026-12-02 — Only regular files take darktable sidecars in renaming plans

**Done**
- `RenameItem::regular`: `plan_renames()` and `plan_one_name()` now look up darktable sidecars
  only for regular files, matching `rename_batch()` (`S_ISREG`). `Browser::rename_targets()` sets
  it from `EntryKind::file && !is_link`, so a symlink's `.xmp` is neither shown as a follower in
  Batch Rename nor dropped from F2 when selected alongside the link. `fuzz_rename` exercises
  non-regular items too.

---

## 2026-12-01 — darktable sidecars found once per folder

**Done**
- `SidecarIndex`: the sidecars of a folder's files from one pass over its names, a map from each
  photo to its `.xmp` files and duplicates' (`X_01.ORF.xmp`). Every operation on many files of
  one folder read all of its names again for each file (`sidecars_of()`), so selecting 20 000
  photos cost 20 000 × 45 000 name checks. The index now serves both renaming plans,
  `rename_batch()`, moving to the trash, restoring, copying and moving, deleting, and the
  loop thread's list of what goes with a selection (`going_with_sidecars()`). `sidecars_of()`
  stays for one file, where a pass is cheaper than a map, and a test checks the index against
  it on 3000 random folders.
- Restoring read the whole trash once per item, twice: to find it and to gather its folder's
  names, then again for each sidecar. `Trashed` reads a trash once, finds items in a map and
  indexes each folder's names when first asked.
- A sidecar selected with its photo is dropped from the groups through a set instead of
  looking through every group's sidecars for every group (trash, restore, copy).
- `nordend-bench-rename` times the plans and the index (benchmarks, "Renaming plans"): 20 000
  photos, `plan_one_name()` 1614 → 60 ms, `plan_renames()` 1669 → 136 ms.

---

## 2026-12-01 — .tar.gz and the like as one extension

**Done**
- `extension_start()`: a name's extension starts at its last dot, or at the ".tar" before a
  compressor's (gz, bz2, xz, zst, zstd, lz, lz4, lzma, lzo, lrz, Z), ASCII case aside, as Thunar
  and Dolphin take `.tar.gz` for one. Only `.tar` pairs count, so "song.mp3.gz" keeps ".gz" alone,
  and a hidden ".tar.gz" is a name with ".gz".
- Every place that keeps an extension or numbers a name before it takes it: F2's field selects
  "backup" in "backup.tar.gz", for several entries too; `plan_one_name()` groups and numbers by
  it ("Trip 1.tar.gz"), `plan_renames()` replaces in it (the extension part is "tar.gz") and
  numbers before it; keep both ("backup 2.tar.gz"), a new file from a template, a link's number,
  Compress (which had its own check for `.tar.gz` only) and its proposed name ("backup.zip" for
  "backup.tar.xz"), and the file chooser's name field when saving.
- darktable sidecars still go by the last dot, as darktable names them.
- The batch card's extension part of "a.tar.gz" is "tar.gz": "gz" taken out leaves "a.tar", and
  no empty part is left behind ("a.gz" when "tar" goes).

**Open**
- "Compress to .tar.gz" on one `backup.tar.gz` proposes its own name, so the archive comes out
  as "backup 2.tar.gz", which looks like a copy of the original.
- `link_name()` numbers before the extension by its length from the end, so a translation of
  "Link to {}" that does not end with the name would put the number in the wrong place (every
  catalog ends with it today).

---

## 2026-12-01 — F2: Enter on an unchanged name, and each field its own outcome

**Done**
- Enter on the name unchanged with several selected closed the field and renamed nothing, though
  the others would have taken it. It now goes to them: the entry the field is over keeps its
  name, and the others sharing its extension take numbers from 2, as keep both names a copy
  ("IMG_1 2.jpg"), others alone with theirs the name as it is. `plan_one_name()` does it with
  `keep`, the name of that entry, wherever the view's order puts it by then; a sidecar that
  follows its photo, or an entry no longer named so, changes nothing. Only Enter does this: a
  click elsewhere or another tab closes the field as before. When nothing else would change,
  the field just closes. The fuzz target runs that plan too.
- A rename's outcome goes only to the field it was confirmed in. "Rename…" from the menu opened
  a field while another one's rename was still on its way, and that outcome then closed the new
  field, or took it out of waiting while its own rename ran. `NameEditor` counts its fields
  (`session()`), and `finished()` leaves another field's outcome alone.
- A sidecar whose photo stays no longer takes a number from the items after it.

**Open**
- Such a sidecar still counts among the items sharing its extension, so the only other one
  renamed gets "Trip 1.xmp" where "Trip.xmp" would do (from the review; nothing lost).
## 2026-12-01 — apt tried again in the setup jobs

**Done**
- The ubuntu-26.04 job of `setup.yml` failed three times on #148 and once on main before
  anything was built: `archive.ubuntu.com` and `security.ubuntu.com` did not answer for minutes,
  `apt-get update` only warned, and installing git found no package. The Debian and Ubuntu jobs
  now fetch the lists in a step of their own, with `--error-on=any`, up to five times with
  pauses of 30 s to 4 min, and `Acquire::Retries "5"` retries every download after that,
  `nordend-setup`'s too.

---

## 2026-12-01 — 0.13.6

**Measured** (Release, in a `void-glibc-full` container with Void's GCC 14.2.1, as the README's
numbers): nordend 5.99 MiB (4.96 stripped; 0.13.5: 5.92 / 4.91), nordend-preview 1.24 (1.11),
nordend-portal 0.44 (0.35). Direct libraries: nordend 17, the helper 8, the service 5, as
`-Wl,--as-needed` (#151) leaves out what they do not call; in Void's build nordend drops
`libbasu`, which `libsdbus-c++` loads by itself. About 76 100 lines of C++20 and 34 200 of
tests, 867 test cases, green in the four builds.

**Fuzzed**: `nordend-fuzz-rename`, which now runs `plan_one_name()` too and stops when a ready
plan gives a name another one of the folder has, ASCII case aside, for 30 minutes on its corpus:
6.0 million runs, nothing found. The parsers the other targets cover did not change since 0.13.0.

---

## 2026-12-01 — Libraries only where used

**Done**
- `-Wl,--as-needed` for every target: a shared library becomes a program's dependency only
  when the program calls it. CMake passes a static library's link interface on to everything
  linked with it, so nordend-portal listed `libpcre2-8` (from `nordend_fs`, #140),
  `libtomlplusplus` and `libz` without using them. It now loads 7 libraries instead of 10;
  nordend and nordend-preview load as many as before (benchmarks, "Libraries only where
  used"). The Fedora packages were built with the flag already.

---

## 2026-12-01 — F2 on several entries: one name in place

**Done**
- F2 (and "Rename…") with several selected no longer opens the batch card: the field opens in
  place on the topmost selected entry, holding its name without the extension, all selected.
  The name confirmed goes through `plan_one_name()` and `rename_batch()` on a worker, so the
  numbering, the sidecars and the single Ctrl+Z are those of the card. A name that cannot be
  one is refused at once, a problem found by the plan keeps the field open with the reason, and
  Escape or an unchanged name renames nothing. In an archive or the trash it says why, as the
  card did.
- The card is "Batch Rename…" in the context menu and Ctrl+K, and Shift+F2 opens it, for one
  entry too.
- Three new texts, translated in the eight catalogs; the shortcuts card's F2 line changed.
- From the reviews: a kept file named like a sidecar (`Trip.xmp`) keeps its photo's name taken,
  so an item before it does not become "Trip" and take it; a name ending in ".xmp" goes to no
  item that has sidecars, which such a name would leave behind. After the rename every selected
  entry stays selected, those that kept their names and the sidecars that followed too.
  `rename_several()` refuses the trash and archives on its own, as `rename_entries()` does. A
  selected sidecar whose photo is not selected keeps its name: renamed, it would leave the
  photo without its darktable edits.

**Open** (from the reviews, rare, nothing lost)
- A selected sidecar of a link (or anything not a regular file) is planned to follow it, but
  `rename_batch()` moves sidecars of regular files only: it keeps its name, and the selection
  waits for the new one.
- `backup.tar.gz` named "Trip" with others becomes "Trip.gz": the extension is what follows the
  last dot, here as for one entry.
- Enter on the first entry's name unchanged renames nothing with several selected, though the
  others would get it.
- In the trash or an archive the field refuses Enter without a message (it cannot open there
  from F2, which says why).
- A slow batch that ends after the field was opened again for something else (New Folder)
  closes that field; the same holds for one rename.

---

## 2026-12-01 — One name for several entries: the plan

**Done**
- `plan_one_name()` for F2 on several entries (the field comes next): every item keeps its
  extension and takes the one name typed. Only items sharing an extension get numbers, in the
  view's order, "Trip 1.jpg", "Trip 2.jpg", while one alone takes the name as it is
  ("Trip.png"). Extensions are compared with ASCII case aside, so `.JPG` and `.jpg` count as
  one, as they would collide on FAT; a folder shares "no extension" with files that have none.
- A number is skipped while an entry that stays has that name, in any case, or a sidecar of
  the photo would land on one ("Trip 1.ORF.xmp" left over takes P1.ORF to "Trip 2.ORF"). Names
  of selected entries count as free, so renaming "Trip 1.jpg" again with others is a chain
  that `rename_batch()` already handles. One alone whose name is taken gets "Trip 2", as keep
  both does. Selected sidecars of a selected photo follow it instead of being renamed on their
  own.
- A name is not free either when an earlier item or its sidecar got it (a file without an
  extension takes "Trip.xmp" for its sidecar, so a stray `c.XMP` gets "Trip 2.XMP"), when
  another selected entry going away holds it in another case (`rename_batch()` does not wait
  for that one, and FAT would refuse the batch), or when an
  item alone with its extension already has the name and keeps it, with its sidecars.
- Whose darktable sidecar is whose stays as it was. One rule, the one `sidecars_of()` reads,
  tells the photos a `.xmp` name goes with ("a.jpg.xmp" a.jpg's, a duplicate's "a_01.jpg.xmp"
  a.jpg's too unless `a_01.jpg` is there), for the entries that stay and the names given so
  far. No entry, a folder neither, gets the name of a photo such a sidecar would then go with
  ("Trip 1.ORF.xmp" left over takes P1.ORF to "Trip 2.ORF"); no file named like a sidecar
  (`c.xmp`) or sidecar that moves gets a name that would go with another entry ("P_01.ORF.xmp"
  next to P.ORF, "Trip.xmp" next to a `Trip`). A file called just `.xmp` has no extension and
  none of this.
- Case is folded for ASCII letters only. Where an exFAT stick has "ŻAGLE 1.jpg" and the name is
  "Żagle", the number is not skipped: the rename that meets it fails ("already exists") and
  the batch puts back what it moved, as for any failed step.
- What is in the way of a plan (`block()`) is now shared with `plan_renames()`. The fuzz target
  `nordend-fuzz-rename` runs the new plan on the same input and stops when a plan ready to go
  gives a name that another name of the folder has, ASCII case aside.

**Open**
- A folder or other entry named like a photo's duplicate ("a_01.jpg") keeps "a_01.jpg.xmp" from
  being a.jpg's sidecar; renaming it away, as moving it or sending it to the trash, hands that
  sidecar to a.jpg. Sidecars go by names everywhere, so this is for all operations at once.
- The plans count darktable sidecars for a link or any other entry that is not a regular file,
  as `plan_renames()` did since 0.13.5, while `rename_batch()` moves them only for regular
  files: the list shows sidecars that stay.

---

## 2026-12-01 — A band leaves the cursor on what it selected

**Done**
- A band drawn from empty space left no cursor: the press there takes it away
  (`set_cursor(nullopt)`) and the band only selected. F2, Enter, Open, Open With and Open in
  Terminal look at the cursor, so after such a band F2 and Enter did nothing, the menu had no
  Open With and the terminal opened in the folder around. When the button comes up, the cursor
  now goes to the corner of what the band touched on the pointer's side, without scrolling,
  and the anchor for Shift+click to the opposite corner: in the lists the last or first entry,
  in the grid one of the rectangle's four corners (by the grid's column count, the last row
  maybe short). The corners are kept by name as the band moves and the cursor goes there once,
  at let-go, only while the selection is still what the band last made it (Escape or Ctrl+A
  pressed after the last motion keeps its own; a motion after it selects again): not while the
  band grows (in the columns view a folder under the cursor alone opens its column, a listing
  and a watch at every step), not when a press or the pointer leaving ends the band, not when
  a key moved the cursor meanwhile, and not when the folder is no longer shown.
- F2 takes the selected entry, the cursor's only when nothing is selected: a cursor left on
  another entry (Ctrl+click on the selected one) renamed that one. It moves the cursor there
  when it is elsewhere, the selection as it was, so the field is in sight. With several
  selected it opens the batch card as before, also without a cursor.
- Tests: the cursor after a band in the three views, Shift+click after it, a band that ends
  with the pointer leaving, F2 after a band in the grid, and F2 with the cursor on an entry
  that is not selected.

---

## 2026-12-01 — 0.13.5

**Measured** (Release, in a `void-glibc-full` container with Void's GCC 14.2.1, as the README's
numbers): nordend 5.92 MiB (4.91 stripped; 0.13.0: 5.71 / 4.73), nordend-preview 1.24 (1.11),
nordend-portal 0.44 (0.35). nordend now loads `libpcre2-8` (18 libraries). In a Fedora 45
container the library keeps 0.16 MB in memory after the start and 0.39 MB once the batch card
has matched a regular expression, clean pages of its file, shared with every other program that
uses PCRE2. nordend-portal lists it too (9) without using it: `nordend_fs` is a static library,
CMake passes its `libpcre2-8` on to every program linked with it, and without `-Wl,--as-needed`
the linker keeps the entry. The Fedora packages are built with that flag and do not have it;
adding it to the CMake build is left for later. About 75 600 lines of C++20 and 33 800 of tests, 852 test cases, green
in the four builds.

**Fuzzed**: `nordend-fuzz-rename` for 30 minutes on its corpus from #140, 12.2 million runs,
nothing found. The parsers the other targets cover did not change since 0.13.0.

**Closed without a change**: the status bar redrawn when a row is hovered (Open since 0.11.0)
did not show in `nordend-snapshot` (a pointer moved over the rows, the damage of each frame
printed) at scales 1, 1.5 and 2 in the details view, the grid and the columns: only the band of
rows under the pointer changes.

---

## 2026-12-01 — F2 changes only the case of a name on FAT and exFAT

**Done**
- F2 from `a.JPG` to `a.jpg` said "a.jpg already exists" on a FAT or exFAT stick, and in any
  folder where case does not count (ext4 or tmpfs with `casefold`): there the new name finds
  the entry itself, and `RENAME_NOREPLACE` refuses it. `rename_entry()` now goes through a
  hidden name then, as `rename_batch()` from #141 does, for the photo and for its sidecars,
  whose check for a taken name stopped at `a.JPG.xmp` before. Should the way back from the
  hidden name fail too, the message says where the file is ("“.nordend-rename-…” could not be
  named “a.JPG” again", a text the catalogs have from #141).
- When it is a change of case: the two names differ only in case by Unicode's case folding
  (`only_case_differs()`, PCRE2 matching one literally and caselessly against the other, so
  "Ärger" to "ärger" counts), they find the same file (`same_file()`), and the folder's listing
  does not have the new name as it is spelled. FAT also takes "a.jpg." for "a.jpg"; that stays
  "already exists" instead of a rename that would change nothing. F2 reads the listing for a
  regular file, as it did for the sidecars, and for anything else only on that last check. A
  listing that stops at a read error used to throw on the worker; now F2 on a file leaves
  everything as it was and says why, rather than rename a photo without its sidecars. A batch
  uses the listing it reads at the start, looked up in a set made at the first change of case,
  so 5000 changes of case on an SD card read the folder once. From the review: a file's link count says nothing here, so a photo with a hard
  link elsewhere changes case too, and two hard links of a file where case counts stay two
  names, the name said to be taken at once.
- The listing showed both names afterwards: the watcher reads each changed name again with
  `stat`, and the old name still found the file under its new one. `DirectoryModel` now notes
  the names whose last event since the refresh moved them away (`moved_away_`); one of them
  still found stays only if `readdir` lists it as it is spelled (`drop_unlisted()`). Only a
  change of case or a swap (`mv --exchange`, which inotify reports as two renames) reads the
  folder; an editor that saves by renaming the old file away makes the name again, and nothing
  is read. A change of case by another program left the same ghost before.
- A file renamed again from where a rename put it is one rename for the views (`add_rename()`,
  joined as the events come, the renames kept by their new name, so an event does not look
  through all the others): `a.JPG` to the hidden name to `a.jpg`. Something else arriving
  on a name, or its deletion, ends the rename to it. So the cursor follows the file after F2,
  Ctrl+Z and Ctrl+Shift+Z, and after another program's rename through a temporary name.
- Checked on tmpfs mounted with `casefold` in a user namespace (`unshare -rm`, `TMPDIR` there):
  the rename, model, batch rename and undo tests pass; without the fixes `renameat2()` gives
  `EEXIST`, the listing keeps `P1.JPG` beside `P1.jpg`, and the cursor is lost.

---

## 2026-12-01 — What is done during an undo stays undoable

**Done**
- An undo or a redo runs on a worker or as a transfer, and other work goes on meanwhile. When
  something finished in that time (an F2 rename, a new folder or file, a batch rename, a paste,
  or a permanent delete, which is remembered at once), `record()` for the undo then dropped it:
  Ctrl+Z had nothing to undo, or undid the undo instead. `Browser::remember()` now notes an
  operation of the user's that comes while an undo is on its way (`superseded_`), and the undo,
  once done, leaves it as what Ctrl+Z undoes, with nothing to redo, as after any new operation.
  The undo's own message still says what it did, the replaced files it could not bring back
  included: an operation of the user's finished meanwhile no longer clears their count.
- Tests with one worker, so the order is fixed: a batch rename asked for before Ctrl+Z, or
  before Ctrl+Shift+Z, is done before the undo or redo; a permanent delete planned first is
  confirmed while the undo runs.

---

## 2026-11-30 — Batch renaming, third part: the card (#20)

**Done**
- F2, "Rename…" in the context menu and Rename in Ctrl+K open `views::RenamePanel` when more
  than one entry is selected; one still renames in place. The menu's and Ctrl+K's Rename were
  offered for one entry only. The card: Find and Replace, with `.*` (Alt+R) and `Aa` (Alt+C,
  case matched by default); In Name, Extension or Both (Alt+N, Alt+E, Alt+B); Number, a
  template with `{n}` and `{name}` that Before, After and Only fill in; Start, Step and
  Digits. Below, every old name beside its new one, the new one in the accent, what is in the
  way under it in red, "+1 sidecar" at the right; then "5 to rename · 1 problem", Cancel and
  Rename, which is off until something changes and nothing is in the way. Tab and Shift+Tab go
  from field to field, Enter renames, Escape closes, Page Up and Page Down or the wheel scroll
  the list. Ctrl+C, Ctrl+X, Ctrl+V and Ctrl+Z work in its fields as in every other.
- The plan is made again on a worker at each change (`plan_renames()` from #140), only the last
  one asked for shown, so a long selection never holds the window up; a Start, Step or Digits
  that is not a whole number says so in the list instead. Rename hands the changes to
  `Browser::rename_entries()` from #141.
- The items are in the view's order, so the numbers follow the sorting. The rules stay for the
  next time, as Thunar's bulk renamer keeps them.
- From the review: the card is drawn under the transfer's question and the delete confirmation,
  which take the keys first, so what is seen is what answers. Rename acts on the folder the card
  was opened for, even if another one is shown meanwhile ("Show in Folder" over D-Bus). The
  hidden entries count against the new names too (`Listing::hidden()`), so `.trip_1.jpg` is
  said before anything moves. The selection is looked up in a set: Ctrl+A in 50 000 photos and
  F2 would otherwise compare 1.25·10^9 names on the loop thread. In an archive or the trash the
  card does not open and says why. An Enter typed before the plan for the last key arrives
  renames once it does, if it can; a plan no longer wanted is cancelled before it starts; a
  touchpad's or a fine wheel's fractions of a row add up.
- Its labels have the context "batch rename" for the translators ("Name" and "Replace" mean
  other things elsewhere); 24 new texts in the eight catalogs. The entry #141 left obsolete in
  them is gone.
- Drawn with `nordend-snapshot --keys` in the test container: the card, a conflict under its row
  and a sidecar's count.

---

## 2026-11-30 — The tests' private bus, ready when it is

**Done**
- CI's gcc job failed once on "portal: OpenFile on the bus runs the picker" with
  `ECONNREFUSED: Failed to open bus`, in a pull request that did not touch the portal; run
  again, it passed. `tests/private_bus.hpp` took the bus as ready once its socket's file
  existed, but dbus-daemon makes the file at `bind()` and accepts connections only after
  `listen()`: a test connecting in between was refused. The daemon now prints its address on
  a pipe of its own (`--print-address=3`, its stdout staying `/dev/null`), which it does once it
  listens, and the bus is ready when the address arrives, as GLib's `GTestDBus` waits. A
  missing dbus-daemon still skips the tests that need it; one that starts and gives no address
  within 30 s (sanitizer builds are slow) fails them instead of letting them skip quietly. The
  bus loop, portal and FileManager1 tests use it: 50 runs in a row, all green.

---

## 2026-11-30 — Batch renaming, second part: the renames (#20)

**Done**
- `fs::rename_batch()` renames entries of one folder all at once, as a plan from
  `plan_renames()` says, each with the darktable sidecars it has at that moment. A rename goes
  once nothing stands on its new name: a chain (1→2, 2→3) from its end, each rename freeing the
  name the next one waits for. Only a cycle (a swap) takes a hidden `.nordend-rename-` name
  first, for one of its entries. Every step is `renameat2(RENAME_NOREPLACE)` within the folder,
  opened once as a descriptor and listed through it (a check first where the file system has
  no `RENAME_NOREPLACE`): nothing is ever replaced, even by a file another program made since
  the plan. When a step fails, the steps done are undone in reverse and nothing is renamed; if
  putting back fails too, the message says where each entry is. A change naming anything but
  an entry of the folder (`/`, `..`, empty) is refused, and so is a folder whose names cannot
  be read (the sidecars could not follow), before anything moves.
- A first version moved every entry through a hidden name. The review found the cost: an
  undone F2 became "removed, added" for the watcher instead of a rename, so the cursor no longer
  followed the file, and an end mid-batch (a logout, the OOM killer) would leave entries under
  random hidden names. 200 files renumbered by one take 200 renames now, not 400.
- `Browser::rename_entries()`: the batch on a worker, the new names selected, the thumbnails
  following them, one operation for Ctrl+Z ("Undone: 12 items renamed"), "Renamed 12 items; 3
  darktable sidecars followed". The panel that calls it comes next.
- Ctrl+Z and Ctrl+Shift+Z of any rename, F2's single one too, go through `rename_batch()`, all
  or nothing: a name taken meanwhile leaves everything where it is and says so. A batch undone
  has its names selected again; one renamed with sidecars says so, as F2 does.
- Thumbnails after a swap or a renumbering: a moved item's old thumbnails are kept when its old
  name is there again (an undo), and in a batch the old name may be another file's now, burst
  photos having the same mtime to the second, which is all the cache compares. A batch forgets
  the thumbnails of an old name another of its entries took, whatever is there; a move, the
  trash and a restore keep their rule (a skipped item has both names and keeps its thumbnails).
- Where case does not count (FAT and exFAT on cards, casefolded ext4), "a.JPG" to "a.jpg" finds
  the entry itself under its new name: `RENAME_NOREPLACE` says it exists. When both names are
  one inode, the rename goes through a hidden name. F2 has the same limit, left for later.
- Two changes wanting one name (a sidecar's, found at that moment, perhaps) are refused before
  anything moves.
- Five new texts in the eight catalogs. A message with two counts ("{} items with {} sidecars")
  is split in two, as Polish and Russian need a plural form for each.

---

## 2026-11-30 — Batch renaming, first part: names from rules (#20)

**Done**
- `fs/batch_rename.hpp`: `plan_renames()` gives the new names of several entries of one folder
  from rules, checked before anything moves; the panel and the renames themselves come next.
  Find and replace first, in the name without its extension, the extension or both (a folder's
  name is whole); then numbering in the items' order through a template, `{n}` the number and
  `{name}` the name so far (`bug-report_{n}`, `{name} {n}`), with a start, a step and zero
  padding; numbering keeps the extension the replacement left (`photo 1.tar.gz`). A new name is
  refused when it cannot name an entry (`name_problem()`) or is only an extension (`.jpg` would
  hide the file), when an entry that stays has it, or when another item or sidecar takes it
  too. Swaps and chains pass, since a name freed by a rename counts as free; the check runs
  again until nothing new is blocked, as a blocked item keeps its name and may block another.
  darktable sidecars follow a photo that gets a new name, also when they are selected with it,
  as copies do; a selected sidecar of a photo that stays is renamed on its own.
- `sidecars_of()` looks for a duplicate's photo among the names only after the cheap checks:
  3000 raw files and their 3000 sidecars, all selected, were about 10^11 string compares a
  plan, and a plan runs at each key typed in the panel.
- `fs::NamePattern`: PCRE2 (`libpcre2-8`, a new dependency, already on every system Nordend
  packages for) instead of `std::regex`, whose libstdc++ matcher recurses and can exhaust the
  stack or backtrack for minutes on a 255-byte name. No JIT; at most 100 000 match steps, a
  depth of 10 000 and 1 MiB of heap per name, and a pattern of 1000 bytes at most: `(a+)+$`
  on 250 `a`s and a `!` gives up in 0.8 ms with "The pattern takes too long on this name". Plain
  text goes through PCRE2 too (`PCRE2_LITERAL`, `PCRE2_SUBSTITUTE_LITERAL`), so case folding is
  Unicode's either way. `PCRE2_MATCH_INVALID_UTF`: names that are not valid UTF-8 are searched
  as well. Regular expressions take `PCRE2_UCP` (`\w` matches "ż"); replacements take `$1`,
  `${1}`, `${name}` and `$$`, a group that took no part in the match inserting nothing
  (`PCRE2_SUBSTITUTE_UNSET_EMPTY`, as sed and Perl). A bad pattern says where, in characters.
- Only `nordend` and `nordend-portal` load `libpcre2-8`; the caged `nordend-preview` does not.
- `nordend-fuzz-rename`: pattern, replacement, template and names from the input; a new name
  the plan lets through must pass `name_problem()`.
- `pcre2` in the RPM spec, the PKGBUILD, the Void template, the Nix package, CI and
  nordend-setup (apt `libpcre2-dev`, dnf, zypper and xbps `pcre2-devel`, pacman `pcre2`).
- Five new texts in the eight catalogs.

---

## 2026-11-30 — Pictures and text dropped from other programs (#63)

**Done**
- A picture, a web address or selected text dragged from a browser or an editor into Nordend
  becomes a new file where it is dropped, as in Dolphin; before, only files could be dropped
  ("Only files can be dropped"). What the drag offers decides, in this order: local files in
  `text/uri-list` are copied as before; else a picture (`image/png` first, then WebP, JPEG, GIF,
  AVIF, JPEG XL, TIFF) is saved as `Dropped image.<ext>`; else the http and https addresses of the
  `text/uri-list`, one per line, as `Dropped text.txt`; else text (`text/plain;charset=utf-8`
  first) as `Dropped text.txt`. A taken name gets a number ("Dropped image 2.png"), nothing is
  replaced, and Ctrl+Z trashes the new file. Nordend never fetches an address.
- The data never passes through Nordend's memory whole: `ui::Clipboard::receive_drop()` hands a
  non-blocking pipe to a worker, and `fs::save_stream()` writes what comes into a hidden
  `.nordend-part-` file in the folder, which `renameat2(RENAME_NOREPLACE)` names when all of it
  arrived. More than 64 MiB, or longer than 10 s, and it is given up with nothing left behind.
- A picture's extension comes from its first bytes (`fs::image_extension()`, seven formats), not
  from the type the program announced; bytes that are none of them are refused. Nothing is
  decoded in the main process.
- Pictures and text are taken as a copy only: a program that saw them moved could delete the
  text it gave. When the drag also offers `text/uri-list` the action may still settle on a move
  (it could carry files); if no file was moved, the drop is let go instead of finished, and the
  source keeps everything. They go into no trash and no sidebar bookmark (the drag is refused
  there), and, as before, into no archive. Nordend's own drag out of an archive carries
  `application/x-nordend-archive-drag`, so another window does not save its paths as text.
- `ui::DropEvent` carries the drop's number. `read_drop()` no longer ends the drop: the browser
  calls `finish_drop(drop, taken)` when it has what it needs, so it can read `text/uri-list`
  and then the picture. `ui::Clipboard` keeps every unfinished drop by its number (8 at most):
  a second drop while a picture still streams leaves the first one open, so its source keeps
  sending (an offer destroyed early cancels the source, which could close the pipe midway and
  leave a cut picture), and a late `finish_drop()` never ends a newer drop.
- The pipe is closed by its job's last owner, also when the pool drops a job before it runs. A
  `text/uri-list` that cannot be read ends the drop at once, without asking for the picture.
- Six new texts in the eight catalogs.

---

## 2026-11-30 — 0.13.0

**Measured** (Release, in a `void-glibc-full` container with Void's GCC 14.2.1, as the README's
numbers): nordend 5.71 MiB (4.73 stripped; 0.12.0: 5.66 / 4.69), nordend-preview 1.24 (1.11),
nordend-portal 0.44 (0.35); the eight catalogs, installed beside them, 49 to 66 KB each. About
73 200 lines of C++20 and 32 400 of tests, 810 test cases, green in the four builds. No fuzzing
for this release: the parsers the fuzz targets cover only had their texts marked.

---

## 2026-11-30 — Eight languages

**Done**
- Catalogs for Polish, German, French, Spanish, Portuguese (Portugal), Italian, Swedish and
  Russian, 656 texts each, in `po/` and `po/LINGUAS`. Terms follow the file managers of each
  language (Thunar's catalogs as the reference: `nordend-plans/i18n/thunar-terms.md`), the
  language's own quotation marks, plural forms as gettext defines them (three in Polish and
  Russian, where the first also covers 21, 31…). Every catalog passes `msgfmt --check` and a check
  of its own (`nordend-plans/i18n/check-po.py`: the same placeholders as the English, the "…",
  leading spaces, headings in capitals, every plural form). The shortcuts group "Moving" is
  moving the cursor: "Navigation" and the like, not the word for moving files.
- RPM: `%find_lang` lists the catalogs. The `.mo` files are 49 to 66 KB; only the active one is
  opened.

---

## 2026-11-30 — Toward 0.13: texts ready for translation

**Done**
- gettext from glibc, domain `nordend`, nothing new to link. `core::init_translations()` at start
  takes only LC_MESSAGES from the environment (`setlocale(LC_MESSAGES, "")`): numbers, sorting and
  dates keep the C locale, as before. Catalogs are looked for beside the program (the build
  tree's `locale/`) and then in `<prefix>/share/locale`, found from `bin` like the helpers, so
  `cmake --install --prefix` and `nordend-setup`'s `~/.local` work as well. `.mo` files are mapped
  by glibc, the active language's only. Without a catalog for the user's language (English, or
  one Nordend is not translated into) gettext would look for it at every call, about 450 ns a
  text: `init_translations()` asks once (gettext answers "" with a found catalog's header), and
  `tr()` then returns the English text at once, about 1 ns. A translated text takes about 75 ns.
- `nordend/core/i18n.hpp`: `tr()`, `trc()` (a context), `trn()`, and `trf()`/`trnf()` for
  `std::format` texts. A translated format string goes through `std::vformat`; one that does not
  take the arguments (a broken catalog) gives the English text instead of throwing, and the build
  rejects such a catalog first (`msgfmt --check`, which reads `c++-format`). An empty text stays
  empty: gettext would answer it with the catalog's header. `translatable()` only marks a text:
  the preview helper uses it, as it never reads the catalogs, and Nordend translates the text
  where it shows it.
- About 650 texts marked in the views, the file operations, the opener, the sidebar's places, the
  file chooser, Quick Look and the info pane (EXIF labels, archive problems). Sentences built from
  pieces became whole sentences per verb ("Getting ready to copy…"), counts use plural forms.
  English stays as it was, but for a few counts of 1 that said "1 items" or "1 bytes". Logs,
  `--help`, `--about` and config problems stay English.
- Default names a catalog gives ("New Folder", "Archive", "Link to …") go through
  `fs::default_name()`: one that could not name an entry (a /, "..", nothing) falls back to
  English, so no catalog makes a file elsewhere.
- The shortcuts card's headings are uppercased with `towupper_l` in C.UTF-8, as type-ahead
  lowercases: "Skróty" is "SKRÓTY", not "SKRóTY".
- `po/`: `nordend.pot`, `LINGUAS`; `scripts/update-po.sh` refreshes them (xgettext with the
  keywords above, `--add-comments=TRANSLATORS:`), CI's format job checks the template is current.
  CMake compiles each language with `msgfmt --check` and the desktop entry's Name, GenericName,
  Comment and Keywords with `msgfmt --desktop`. gettext joins the build dependencies (CI, RPM,
  PKGBUILD, Void, Nix, `nordend-setup`); `NORDEND_TRANSLATIONS=OFF` builds without it.
- Tests: a catalog of their own (`tests/data/i18n/xx.po`) with Polish plural forms, a reordered
  and a broken translation. gettext ignores LANGUAGE under C and C.UTF-8, so the catalog test
  needs a real locale and skips with a warning without one.

---

## 2026-11-30 — Shortcuts on non-Latin layouts

**Done**
- #130 (l7v2uj): shortcuts did nothing with a Cyrillic layout active. `Seat::press()` takes the
  keysym of the active layout, so Ctrl+C on a Russian layout came as Ctrl+`Cyrillic_es`, and every
  place that matches shortcuts compares Latin keysyms. When the keymap arrives, `Seat` notes which
  of its layouts are Latin, one bit each (`latin_layouts()`: their A key gives a to z). A key
  pressed with Ctrl, Alt or Super on a layout that is not Latin is read in the keymap's first
  Latin layout, at the level the modifiers give (`shortcut_keysym()`), so Ctrl+Shift+С is
  Ctrl+Shift+C. The layout decides, not the keysym: Greek and Hebrew have ASCII on some letters'
  keys (; on Q, ' on W), and a second Latin layout (Czech, Turkish, German) keeps all its keys.
  ASCII the active layout gives already gives way only to a letter, so with `fr,ru` Alt+1 and
  Ctrl+minus stay themselves instead of French's & and ). The text is left as it was: the places
  that read it check the modifiers. A composed character is never read by its last key, and a
  keymap with no Latin layout leaves keys as they are. One place, so the shortcuts table, the text
  fields, Ctrl+K and Quick Look need no change. The cost: four bytes per seat, and for a key with
  a modifier one lookup of the key's layout; two more, without allocating, only on a layout that
  is not Latin. Tests compile keymaps written out in full (us,ru; ru,us; ru alone; a Greek-like
  layout; fr,ru; us,cz; us,de), reading no xkeyboard-config files.

---

## 2026-11-30 — An Arch Linux package for the AUR

**Done**
- `packaging/arch/PKGBUILD`, to be published in the AUR as `nordend` with the next release
  (the name is free there and in Arch's own repositories). Written to the CMake guidelines of the
  Arch developer manual: `CMAKE_BUILD_TYPE=None`, so makepkg's flags (`-O2`, its fortify level,
  LTO) are the ones used, with `-DNDEBUG` added to C and C++, since `None` leaves it out; Ninja,
  `NORDEND_WERROR=OFF`. `build()` makes only what the package installs (`nordend`, the two
  helpers), `check()` adds `nordend-tests` and runs it through `ctest --no-tests=error`, so a
  build without doctest cannot pass with no tests run. Every dependency is in
  `core` or `extra`; namcap's list, with `libgcc` and `libstdc++` instead of `gcc-libs`, plus
  `shared-mime-info`, read at run time. The helpers go to `/usr/lib/nordend`
  (`CMAKE_INSTALL_LIBEXECDIR=lib`), as Arch asks: in `/usr/libexec` namcap reports them as
  errors. The licenses of Nordend, wuffs, fzy and Tabler Icons go to
  `/usr/share/licenses/nordend/`.
- CI's `aur` job (`arch.yml`) builds the PKGBUILD from the commit under test in
  `archlinux:latest`, checks that `.SRCINFO` matches it, runs namcap (failing on its errors, as
  namcap itself exits 0), installs the package, checks with `--about` that nordend finds its
  preview helper in `/usr/lib/nordend`, then removes it.

**Open points**
- `pkgver` is still 0.12.0, whose tag installs the helpers to `/usr/libexec`: the AUR gets the
  package from 0.12.1, with `pkgver`, `b2sums` and `.SRCINFO` updated and the PKGBUILD built
  once from its real source, checksums checked, before the push.
- The palette taken from Noctalia (MIT) has no license file of its own in the packages (RPM and
  Arch alike); THIRD_PARTY.md names it.

---

## 2026-11-30 — The helpers' folder from CMake

**Done**
- `nordend-preview` and `nordend-portal` go to `<libexecdir>/nordend`, from GNUInstallDirs'
  `CMAKE_INSTALL_LIBEXECDIR`: `libexec` as before unless a package asks for another folder. Arch
  wants `/usr/lib/<package>` (namcap reports ELF files in `/usr/libexec` as errors), so its
  package passes `lib`. CMake works out the two paths the programs need, relative to their own
  (`NORDEND_HELPERS_FROM_BIN`, `../libexec/nordend` by default, and `NORDEND_BIN_FROM_HELPERS`),
  and passes them as definitions: `locate_program()` and `portal_program()` find the helpers
  from `nordend`, `default_picker()` finds `nordend` from the portal, and the bus's service file
  names the portal by the same folder. Nothing changes for Fedora, Void, Nix or `nordend-setup`.

**Open points**
- `default_picker()` takes the portal for an installed one when its folder is named `nordend`,
  so a build tree in a folder of that name runs the installed `nordend` (older than this change).

---

## 2026-11-30 — Paste in the menu from another window

**Done**
- The context menu's Paste was greyed out in a second window (or after copying files in another
  file manager), while Ctrl+V in the same place pasted them. Each window is its own process, and
  both menus (on entries and on empty space) enabled Paste only for `clipboard_`, what Ctrl+C or
  Ctrl+X took in that window; `paste()` asks the system clipboard first. `Browser::can_paste()`
  makes the same choice as `paste()`: another program's offer decides when there is one (files
  as `x-special/gnome-copied-files` or `text/uri-list`, text alone leaves Paste off), else what
  was taken here. It only looks at the MIME types the compositor already announced
  (`ui::Clipboard::types()`, in memory): nothing is read from the clipboard until Paste runs.
  Ctrl+K's Paste asks the same function, instead of a check of its own.

---

## 2026-11-29 — 0.12.0

**Done**
- #60: typing the start of a name moves the cursor to it. A character without Ctrl, Alt or
  Super, reaching no command, goes to `TypeAhead` in `Browser::take_key()`, after the commands
  and before the view, so Space stays Quick Look and "?" the shortcuts. The text lasts while keys
  come less than `TypeAhead::kPause` (1 s) apart, in one folder; Backspace takes a character off
  (once it is empty, Backspace is the parent folder again, but a key held down stops there
  instead of climbing on), Escape drops it before anything else Escape does (cut marks, a file
  chooser's Cancel), and any command, key the view takes or other tab ends it. Characters are
  not `listed()` for the views (`typed_character()`), so a view that reacted to a letter would
  still fail the shortcuts test. `first_starting()` walks the folder's entries in the order shown,
  so hidden files count only while shown, and in the columns the focused column is the one
  searched. Case is folded with `towlower_l` in `C.UTF-8`, since Nordend keeps the C locale,
  whose case mapping stops at ASCII, so "ż" finds `Żaba.txt`; a byte that is not UTF-8
  (overlong, a surrogate, past U+10FFFF) matches only itself. Names are not normalized: one
  written decomposed (NFD, as macOS writes them) is not found by a composed letter typed. The status bar shows the text for the pause (`show_message` takes a time now),
  in the error colour when nothing matches. A prefix check per key over what is in memory: no
  timer of its own, nothing while idle.
- #64: a view and an order for each folder, off by default (`[view] per_folder`). `State` has
  `folder_views` (`[[folder_view]]` in `state.toml`: folder, mode, sort, descending), the last
  500 kept, oldest first; a `State` is copied once a frame, so the list is shared and replaced,
  never changed in place, and copies cost a reference count. Two windows merge it folder by
  folder: what one set or forgot since it read the file goes over the other's. A choice made by
  the user (`choose_mode()`, `choose_sort()`: Ctrl+1, 2, 3, the status bar's buttons, Sort By, a
  details title, Ctrl+K) is remembered for the folder shown and becomes the view and order
  chosen last (`Pane::chosen`, `Browser::chosen_sort_`), which folders without their own take,
  as Thunar's "last active view". A folder takes its view in `open()` (its order before it is
  listed, so it is sorted once), in `go_to()` (Back, Forward), when restoring a tab, and when
  `note_location()` sees the grid or the details go into a new folder; walking through the
  columns changes nothing, and the columns keep one order. `state.toml` keeps the views chosen
  last, not those of the folder shown. With the key off nothing changes: one order for the
  window, a view per tab, and the remembered views stay in the file. The lookup is a string
  compare over at most 500 paths, once per folder opened. The file chooser leaves it off, and the
  trash keeps none (it has no path to keep). A window whose list is full drops the oldest to
  make room, so its merge takes nothing away from the other window's then. Turned on live, the
  folder shown takes its view at once; turned off, the tab goes back to the view chosen last.
- #54, second step: Places and Devices arranged from the sidebar. A place's or a disk's menu has
  Move Up, Move Down and Hide from Sidebar, and Alt+↑/↓ in the sidebar moves whatever is under
  the cursor (`Sidebar::MoveHandler` takes the `Place` now; F2 still renames bookmarks only).
  What the menu does goes to `State::sidebar_menu`, an `fs::SidebarRules` written under
  `[sidebar]` in `state.toml` with the same names as `config.toml`'s keys (a place's key, a
  disk's UUID or else its mount point), never into `config.toml`. It goes over `config.toml`'s,
  as decided for step 2: `show_places()` arranges the places by the file first, then by the
  menu's order (the whole section, saved at the first move), then leaves out what the menu hid,
  so a place hidden from the menu goes even when the file's order keeps it, under whatever name
  the file gives it, and a place the file hides later is still hidden. A move goes one step
  among the entries shown, past hidden ones and disks away, which keep their slots (the order
  is built from the one before, or from how the file arranges the section), so Show in Sidebar
  brings a place back where it was; it says so when the file still hides it. The cursor follows
  the entry moved by its section, key and disk, not its path, which a bookmark or another disk
  may share. The file chooser keeps its own `picker.toml` but shows Nordend's arrangement, read
  from `state.toml`, and offers no way to change it. Ctrl+K lists Show in Sidebar for each place the menu hid (by its
  label, or its name while it is not there) and Reset Sidebar Order while there is a menu
  order. An entry with no name (a disk with neither a UUID nor a mount point, a place made up by
  hand, a name that is not UTF-8) has no menu entries and does not move. Each list keeps at most
  64 names. Nothing runs
  until a menu entry or a key is used.


**Measured** (Release, in a `void-glibc-full` container with Void's GCC 14.2.1, as the README's
numbers): nordend 5.66 MiB (4.69 stripped; 0.11.0: 5.59 / 4.64), nordend-preview 1.24 (1.11),
nordend-portal 0.44 (0.35). About 72 800 lines of C++20 and 32 000 of tests, 799 test cases,
green in the four builds. No fuzzing for this release: the parsers the fuzz targets cover are
the same code as in 0.11.0. The paragraph on how versions are numbered is gone from the README
and the CHANGELOG.

**After the release**
- Packit built 0.12.0 in COPR by itself (build 11407196, Fedora 43, 44 and 45 green). It installs
  and runs in clean Fedora 43, 44 and 45 containers.
- The three features were tried by hand on Fedora 45 with Hyprland before the release, with
  `[view] per_folder = true`.

---

## 2026-11-29 — 0.11.0

**Done**
- #77: textures are premultiplied on the workers, and a frame uploads at most 8 MiB of
  thumbnails. `ui::Texture` copied the RGBA pixels into a new vector and multiplied them by alpha
  on the loop thread, while drawing; it now takes pixels already premultiplied and uploads them
  as they are. `picture::premultiply()` does it in place, on pointers (with the hardening's index
  checks the old copy and loop took 13 ms for an opaque 3840x2160 picture and 57 ms for one
  with alpha; in place it takes 10.5 and 21, on a worker), in the thumbnail jobs of `Thumbnails` and Quick
  Look and in Quick Look's picture job. `Thumbnails::get()` uploads up to
  `kUploadBytesPerFrame` (two 1024 px thumbnails, or 32 of 256 px) and always at least one; the
  rest stays as pixels, asks for another frame, and counts in `loading()`; `nordend-snapshot`
  draws a frame whenever one is asked for while it waits, as a window does. Walking a grid of cached thumbnails shows no difference: see
  [benchmarks](benchmarks.md#2026-11-29-textures-premultiplied-on-the-workers-77).
- #76: a text layout lookup allocates nothing, and a full cache keeps what is drawn.
  `FontSystem::layout()` built its key with `std::format` (the text, then both sizes printed as
  text) before every lookup, about 250 a frame in a details view. The key is now a struct (text,
  sizes, ellipsis, typeface) looked up through a `std::string_view` with a transparent hash, the
  sizes compared by their bits. Instead of clearing all 8192 layouts at once, the cache keeps two
  generations of 4096: a hit in the older one moves its node to the newer one (same address, no
  copy), and when the newer one is full the older one goes. A frame draws hundreds of labels, so
  what is on screen is never shaped again. 250 hits take 20 us instead of 140 (see
  [benchmarks](benchmarks.md#2026-11-29-text-layout-lookups-76)).
- #67: the glyph atlases are made as they are needed. Both were made at 2048x2048 at start, 4
  MiB for text (`R8`) and 16 MiB for color glyphs (`RGBA8`), and Mesa reserved all of it. The
  color atlas is now made for the first color glyph (an emoji in a name), and an atlas starts at
  1024x1024 and grows to 2048x2048 the first time it fills. A full atlas starts over on its own:
  the glyphs of the other one stay. If the GPU has no memory for the larger texture, the atlas
  stays at 1024 and the log says so. `Renderer::atlas_bytes()` counts what is allocated. A window
  takes 21 MiB less VRAM (58.3 -> 36.8 MiB at 2880x1620, 71.9 -> 50.3 at 3840x2160 with a 20 px
  font), and the text atlas did not fill at 1024 in either: see
  [benchmarks](benchmarks.md#2026-11-29-glyph-atlases-made-when-needed-67).
- #81: copies of large files leave the page cache as they found it, and listings ask only for
  what an entry keeps. `copy_data()` asks for sequential reading on the source of anything over
  one buffer. From 64 MiB on, `DropBehind` starts the writeback of every 8 MiB chunk of the copy,
  waits for the chunk before it, and drops it (dirty pages cannot be dropped, hence the wait), and
  the tail at the end. The source's pages are dropped only in the chunks that were not cached
  before the copy: `cachestat` (Linux 6.5) is asked for every chunk at the start, since
  readahead fills the next chunk before it is copied. It answers for one's own files only, and
  podman's default seccomp profile refuses it; then the source stays as it is. A write error
  from `sync_file_range` fails the copy: the wait takes the error that `fsync` would report
  later, and a move between disks would then delete the original. Where `sync_file_range` does
  not work, the copy is not dropped. The time to "done" is now the time the data takes to reach
  the disk: 1.6-1.8 s instead of 1.0-1.5 s for 2 GiB on NVMe, where the old copy left the rest to
  be written after it ended.
- `stat_entry()` uses `statx()` with only the fields `Entry` keeps, each used when the file
  system gave it, and `AT_NO_AUTOMOUNT` as `fstatat` implied it. `AT_STATX_DONT_SYNC`, as #81
  proposed, is left out: on FUSE (sshfs) and CIFS it never revalidates, so sizes and dates could
  stay old for good, not for a few seconds. Locally the listing takes the same time.
  Measurements in [benchmarks](benchmarks.md#2026-11-29-copies-and-the-page-cache-81).
- #75: each frame tells the compositor what changed. `Window::draw()` swapped with
  `eglSwapBuffers`, so Mesa damaged the whole surface for a hover or a cursor step. The renderer
  now hashes every draw into 64x64 tiles of the buffer, in paint order: a box with its shadow's
  reach, a glyph with the atlases' resets (glyphs move in them), an image with its texture's
  serial (GL hands ids out again, serials never), a background clear, each cut to its clip with
  the clip in the hash. `end_frame()` compares the tiles with the last frame's and merges the
  changed ones into rectangles (runs along a row, grown down while the span matches; more than
  64 become their bounding box); a change of size, scale, clear or window frame damages
  everything. `Window::swap()` passes them to `eglSwapBuffersWithDamageKHR` (or EXT) when EGL has
  it, rows counted from the bottom, and one pixel when nothing changed (no rectangle would mean
  everything). A failed swap makes the next frame whole; a drag icon drawn by the same renderer
  leaves the window's history alone. Rendering stays a full redraw: buffer age and partial
  update would need numbers first. The damage chosen this way never misses a change the views
  make, which rectangles passed by each of about 250 `redraw_()` calls could. Walking a list,
  the compositor is told of 17 % of the buffer in the columns and 49 % in the details view
  (where the list scrolls), instead of all of it: see
  [benchmarks](benchmarks.md#2026-11-29-damage-75). `nordend-snapshot --walk` prints the share.

**Measured** (Release, in a `void-glibc-full` container with Void's GCC 14.2.1, as the README's
numbers): nordend 5.59 MiB (4.64 stripped; 0.10.3: 5.58 / 4.62), nordend-preview 1.24 (1.11),
nordend-portal 0.44 (0.35). About 71 800 lines of C++20 and 31 000 of tests, 761 test cases,
green in the four builds. No fuzzing for this release: the parsers the fuzz targets cover are
the same code as in 0.10.3, fuzzed for 15 minutes each before it.

**After the release**
- Packit built 0.11.0 in COPR by itself (build 11406707, Fedora 43, 44 and 45 green). It installs
  and runs in clean Fedora 43 and 44 containers, and on Fedora 45.
- The damage checked on Hyprland with `debug:damage_blink`: hovering a row marks a band of a few
  rows (the 64 px tiles), the path field's cursor a small area, scrolling the whole window, and
  nothing is left stale on screen.

**Open**
- Hovering a row also redraws the status bar, and sometimes other places. Worth finding out what
  changes there, and whether it is work that can go.

---

## 2026-11-28 — 0.10.3

**Done**
- #79: at most two pictures of large files at once. `HelperOptions` has `large_file` (20 MiB)
  and `large_at_once` (2); `Helpers::load()` reads the file's size with `fstat` on the descriptor
  it already holds, and a file of `large_file` bytes or more waits on `large_done_` (beside
  `mutex_`) until fewer than `large_at_once` are being made, before it takes a helper. Smaller
  files never wait, and neither does the picture shown in Quick Look: `preview::Request::shown`
  becomes `picture::LoadRequest::jumps_queue`, so what the user is looking at never queues
  behind thumbnails, while the neighbours read ahead do (at worst two large thumbnails and one
  preview at once). Only stills are counted;
  an animation's sequence keeps its own helper. A guard gives the turn back however the request
  ends. The size on disk misses pictures that are small files but many pixels (a 0.6 MB PNG of
  100 MP took 706 MB); a budget in pixels would need the size from the helper first, a protocol
  change, left out. The threshold is not in `config.toml`. The fake helper's `slow` mode answers
  after 300 ms, for the test: with the limit at one, two large files take twice as long as one,
  while two small ones, a small one beside a large one, or a large one that jumps the queue run
  side by side. Measured in [benchmarks](benchmarks.md#preview-helpers-memory).
- #78, second part: a thumbnail no longer wanted stops, even mid-picture. The job made in
  `Thumbnails::get()` ignored its `CancelToken`, so `end_frame()` dropped only the queued jobs and
  one already started ran to its end. `picture::LoadRequest` has `stopped` (with `{}`, so the
  designated initializers stay as they are); `Helpers::load()` returns "stopped" at once when it
  is set, stops waiting for a large file's turn (asked every 50 ms, since a cancel wakes nothing),
  and otherwise hands it to `run()` and `exchange()`, which let the helper go mid-work as the
  archive sequence does. Quick Look's picture gets its job's token too. `Cache::get()` passes it
  on, for skipped folders too; a stopped picture stores nothing, not a thumbnail nor a fail
  marker, and one finished before the stop is still stored. A new helper answers its first small
  picture in about 3 ms against 1 ms for a warm one, and a 100 MP picture takes 0.8 to 2 s, so
  letting a helper go costs far less than finishing.

**Measured** (Release, in a `void-glibc-full` container with Void's GCC 14.2.1, as the README's
numbers): nordend 5.58 MiB (4.62 stripped; 0.10.2: 5.57 / 4.62), nordend-preview 1.24 (1.11),
nordend-portal 0.44 (0.35). About 71 200 lines of C++20 and 30 700 of tests, 754 test cases,
green in the four builds. Every fuzz target for 15 minutes on the release's tree, about 24
million runs in all (dng 15.7 million, text 2.9, ljpeg 2.7, archive 1.4, camera 1.1, tiff 0.6,
picture 0.05; fewer than for 0.10.2, on a slower Ryzen 7 4800HS): nothing found.

**After the release**
- Packit built 0.10.3 in COPR by itself once the release was published (build 11404427, Fedora
  43, 44 and 45 green), and it installs and runs in clean Fedora 43, 44 and 45 containers: the
  Fedora 43 chroot added by hand for 0.10.2 was all it needed.
- The openSUSE Tumbleweed job failed on #111 to #114 before building anything. The repository
  was halfway through a glib2 update (`libglib-2_0-0` 2.90.2 beside `glib2-devel` 2.90.1, so
  `harfbuzz-devel` could not be installed), and once its server answered 403. The other twelve
  checks were green, so those pull requests were merged past it.

---

## 2026-11-27 — 0.10.2

**Done**
- Two windows and `state.toml` (from the handover's list): each window wrote its whole state, so
  the one that wrote last undid what another had changed (an order chosen in one window went back
  when the other was resized, a window opened on a folder wiped the tabs another had saved).
  `StateKeeper::File` now keeps a base, what this window wrote last, and each write reads the
  file and puts over it only the fields this window changed since its base (`merged_state`).
  Fields that go together change together: the tabs with the one shown, the window's size with
  maximized, the order with its direction. The read and the write are under an exclusive `flock`
  on the state folder (made first, so the first write is locked too), waited for two seconds at
  most; without a lock (a file system without flock, a Nordend stopped while holding it) the
  write goes on and the log says so once. The base is the file as read at start, before Nordend
  adjusts it (the picker's first grid is written), and empty tabs when the saved ones were not
  restored (`opened_without_tabs`): a window opened on a folder does not count its one tab as a
  change. A missing or unparsable file gets this window's whole state; one that cannot be read
  is not written over, and the write is tried again 10 s later, its base kept, so no change is
  lost. The handover's other two transfer items were already done in 0.8.0: a merge asks about
  each file whose name is taken, and Shift+Escape stops a transfer. Escape during a drag works
  on Hyprland as it is: keys still reach the focused window during a drag there, and a source
  destroyed by its client ends the drag (`DataDevice.cpp`, `onDestroyDataSource` →
  `abortDrag`); Umbriel's is still NB-002.
- #73, second part: `[thumbnails] skip` (absolute paths or `~/`, a relative one is reported and
  left out) and `skip_removable`, true by default, for `/run/media` and `/media` (where udisks2
  and VeraCrypt mount; `/mnt` stays cached, as data disks live there). `thumbs::Cache` keeps the
  folders behind a mutex (`set_skipped`, set again on every reload of `config.toml`), and
  `get()` and `make()` for a file inside one make the thumbnail without reading the cache or
  writing to it, a lasting failure included; the views keep it in memory as before. `~` becomes
  `$HOME` as written and as resolved (on Fedora Atomic `/home` leads to `/var/home`); a bad
  entry is reported and left out alone, so the others still apply. A file's path is compared
  normalised, then, failing that, with its links resolved against the folders resolved once on
  a worker: a reload of `config.toml` never waits on a disk. What the cache already holds for a
  folder stays until its files go. With `skip_removable` on, photos on a card are decoded again
  each time they come back into view.
- #73, first part: thumbnails go with their files. `thumbs::Cache::forget()` removes a file's
  PNG at the four sizes, whoever wrote it (the cache is shared, and the spec lets any program
  clean it), and the markers in every `fail/nordend*` folder; other apps' `fail/` folders stay.
  `forget_inside()` makes one pass over the same folders for a folder that went: it reads each
  regular PNG only up to its image data and removes those whose `Thumb::URI` starts with the
  folder's URI and a slash. `picture::png_text` now reads `zTXt` and `iTXt` as well as `tEXt`:
  Qt compresses any value of 40 characters or more (`qpnghandler.cpp`), so KDE's thumbnails keep
  their URI in `zTXt`, and `Cache::get()` now takes them as valid instead of making its own over
  them. `Browser` gathers what to forget once a transfer ends: the old places of moved, trashed
  and restored items, plus, for a move, each named item that a Replace or a merge left out of
  the items; and what Delete and Empty Trash removed, which `run_erase` now reports
  (`TransferResult::erased`, `erased_folders`), so a cancelled or failed delete forgets nothing
  that stays and only folders cost a pass. A rename and its undo count as moves. One job at a
  time runs on a worker at the lowest priority, the next requests gathered meanwhile; an item
  whose old place exists again (an undo) is left alone, a pass stops when the browser goes. The
  thumbnails are deleted, not renamed to the new URI: they are made again when shown. Changes
  made by other programs are not followed.
- #82: names sort by the locale's collation. `fs::set_collation("")` at start reads
  `LC_COLLATE` with `newlocale`, so the process's own locale stays "C". Each name gets a key
  (`fs::make_sort_key`) that is compared as bytes: the name with each run of digits written as
  its length's length, its length and its value (numbers still sort by value) and each dot as
  `0`, all through one `strxfrm_l`. A whole name's letters are weighed before its accents and its
  case, as `strcoll` does: `Report.doc` comes before `report.pdf`. Polish puts `ą` after `a` and
  `Ł` after `L`, Swedish puts `å` after `z`. The dot becomes a digit because the locales ignore
  punctuation at the first level: left as it is, `ab.txt` came before `a.txt` and dotfiles sorted
  among the h's. A `0` sorts before letters and before every number so written, which starts
  with 1 to 9. A collation that puts "B" before "a" (C, C.UTF-8) keeps the old order exactly:
  bytes with ASCII case folded. The key is made on the worker for lists that are sorted
  (`ReadOptions::sort_keys`: folder listings, the trash after it renames an entry, an archive's
  folder when it is opened, the archive preview's first entries), kept in `Entry::sort_key`, and
  made at each comparison when it is missing. `set_collation` never frees a collation it made,
  since a worker may still be using it. Under pl_PL.UTF-8 a key costs about 0.2 µs and 147
  bytes per entry for camera-like names, and sorting 10k entries is quicker (1.94 → 1.50 ms).
  The CI's Void container now has pl_PL, de_DE and fr_FR for the tests, which skip a locale
  that is missing.
- #57: a window takes 2 inotify instances instead of 13. Every `core::FileWatcher` of a loop
  now shares one instance (`FileWatcher::Shared`, found through a registry keyed by the loop
  and held weakly, so it goes with the loop's last watcher), and the watchers of files in one
  directory share its watch: `inotify_add_watch` gives the same descriptor for a directory
  already watched, so each is counted and removed with its last watcher. A watcher joining a
  watched directory first has the queue read and handed to those already there, so it does not
  hear of older changes; a watch the kernel dropped (`IN_IGNORED`) is let go at once, since its
  number can come back for another directory. One queue means an overflow now reloads every
  watcher of the window, which only reads a file again. The public API is the same and no call
  site changed. `fs::DirectoryWatcher` keeps its own instance, as its mask
  differs. Measured in a Fedora 45 container under a headless Weston, three windows of each
  build, with a GTK 4 theme of `gtk.css` and five imports plus `gtk-3.0/gtk.css`
  (`anon_inode:inotify` in `/proc/PID/fd`): 13 per window before, 2 after; 6 and 2 in an empty
  home. With the kernel's 128 per user, and about 41 held by the rest of a Hyprland session as
  in the issue, that is room for about 43 windows instead of 6.
- #57, the other half: with no inotify instance left at all, Nordend still opens its window
  instead of exiting with "inotify_init1: Too many open files" (which a launcher shows
  nowhere). `FileWatcher::Shared` and `fs::DirectoryWatcher` then stay without an instance and
  say so once in the log, naming `fs.inotify.max_user_instances`; a file watcher is quiet, and
  `DirectoryWatcher::watch()` answers `EMFILE`, which the folder views take as the watch limit
  already was: the folder is shown, without live updates. A watcher whose folder must exist
  still refuses a missing one, and `watch()` checks the path first, as the kernel would, so
  an archive (`ENOTDIR`) still opens as a folder. Each tries `inotify_init1` again at its next
  watch and says when it follows things again.
- #69, the part left over: `Helpers::read_archive_entry()` (Quick Look on a file inside an
  archive) handed the helper a memfd to write to and then gave the helper back to the pool, as
  extraction did before 0.10.1, so a helper could keep a copy of the descriptor and change the
  entry after it was checked. `run()` takes `end`, and this read ends its helper once it has
  answered, as a sequence does; the memfd is then checked against the count the helper gave.
  The cost is a new helper for the next request, about 2 ms (measured for #78), and one more:
  a helper used to keep a tar.gz's inflate stream between two reads, so Quick Look going down
  the entries of a large .tar.gz read each from where the last stopped; now each is inflated
  from the archive's start again. Safety first; keeping the stream in Nordend instead is left
  for the archives work of 0.14.
- #65: a program from an archive asks before it first runs. Extraction (Extract Here, Ctrl+V,
  and Enter on a file inside, which extracts to a private copy and opens it) gives every file
  with an execute bit `user.xdg.origin.url`: the archive's own value when a browser set one,
  else `nordend:extracted`, which says nothing about where the archive is. The bits stay as
  packed, so a terminal still runs the tool; Enter shows the "Allow and Run" card, and allowing
  it there removes the attribute after the bits are set. Where it cannot be removed (someone
  else's program, a read-only disk), Enter keeps asking and the program still runs after the
  yes; an undo of an allow gives back the bits, not the attribute. Where it cannot be written
  (vfat, exFAT), the execute bits go instead. A copy, and a move between disks, carry it with
  the same fallback. The check at Enter is one `fgetxattr` on the descriptor `check_program()`
  already opens; nothing is read while browsing. `forget_origin()` looks before it removes,
  since removing a user attribute needs write permission even when there is none, and a
  read-only file of one's own may still be allowed to run; a marked one (tarballs pack
  programs 0555) gets `u+w` for the moment, as its owner could give it with chmod anyway,
  unless it has setuid or setgid, which that chmod could drop.
- #65, a second look: a marked program that the user may already run without owning it (a
  group's program, `0750` in a shared folder, downloaded by a browser) stopped at Allow and
  Run, because `set_running()` tried to add `u+x` and the chmod failed. A program that
  `access(X_OK)` already lets run, and that is not the user's, gets no chmod; only its mark
  goes, where it can. A mark that stays is said ("it will keep asking before it runs"), and
  Allow and Run decides by what the file is afterwards, so the program still starts.
  `forget_origin()` now opens the file once and works on the descriptor (`fgetxattr`,
  `fremovexattr`, `fstat`, `fchmod`), so a path swapped for a link between two steps cannot
  turn the temporary `u+w` onto another file; its only error is a chmod back that failed,
  which `set_running()` reports. The card says "it has not been allowed to run yet", true of a
  program with its execute bit too.
- #66: a disk's trash entry can no longer reach outside the disk. A relative `Path=` that
  `..` takes out of the folder it is relative to ("../../home/…" in `.Trash-1000` on a data
  disk) is marked `TrashInfo::outside` by `parse_trash_info()`: listed, so Delete and Empty
  Trash still reach it, shown "off its disk" in the info pane, refused by Restore with its own
  message. An absolute path is not judged by its text, since a disk can be reached by more than
  one name (`/mnt` is a link to `/var/mnt` on Fedora Atomic). Instead, before `make_folders()`,
  Restore checks with `statx(STATX_MNT_ID)` that the nearest folder that exists, links
  followed, is on the same mount as the trash's `files/`, the condition under which the rename
  can work (two mounts of one file system do not share it). A restore that can only fail with
  "on another disk" therefore makes no folder, including through a link the disk itself holds;
  any other error on the way ("Not a directory") is said as it is.
- #19: the RPM is built in the COPR project `0rgl0/nordend` for the Fedora releases supported
  now (x86_64, Packit's `fedora-stable`), so Fedora users install with `dnf copr enable` and
  update with `dnf upgrade`. Packit's `copr_build` job with `trigger: release` builds it from
  the release's tag (`.packit.yaml`): it makes the archive from the tag as
  `nordend-fm-VERSION.tar.gz`, which unpacks where `%autosetup -n nordend-fm-%{version}` looks,
  and keeps the spec's `Release: 1%{?dist}` (`update_release: false`). Checked with
  `packit srpm` on v0.10.1 in a Fedora 45 container: the SRPM holds that archive and the spec,
  and `%prep` unpacks it. 0.10.1 itself went in by hand, as an SRPM from its tag. The COPR
  project follows Fedora's branching; rpm.yml keeps building the spec on every push.
- #70: the preview helper's cage refuses executable memory. `mmap` and `mprotect` left
  `kAllowed` for a rule of their own, like the `newfstatat` one: `PROT_EXEC` in the third
  argument gets the filter's action for unexpected calls (the helper is killed; with
  `NORDEND_SANDBOX_REPORT=1` reported, `ENOSYS`), anything else is allowed. `mremap` keeps a
  mapping's protection, `pkey_mprotect` was never allowed. Sanitizer builds keep both open.
  `READ_IMPLIES_EXEC`, which `setarch -X` passes on to children and which makes the kernel add
  `PROT_EXEC` to readable memory without it showing in the arguments, is cleared before the
  filter goes in.
  The whole suite, which runs the real helper on every sample file, reported no call with
  `NORDEND_SANDBOX_REPORT=1`: no decoder asks for executable memory after the cage closes. The
  sandbox probe gained `mmap-exec` and `mprotect-exec`, both ended with `SIGSYS`.

**Measured** (Release, in a `void-glibc-full` container with Void's GCC 14.2.1, as the README's
numbers): nordend 5.57 MiB (4.62 stripped; 0.10.1: 5.40 / 4.47), nordend-preview 1.24 (1.11),
nordend-portal 0.44 (0.35); on Fedora 45 with GCC 16, 6.42 / 5.49. About 71 100 lines of C++20
and 30 600 of tests, 748 test cases, green in the four builds. Every fuzz target for 15 minutes
on the release's tree, about 110 million runs in all (dng 51.8 million, ljpeg 39.1, text 10.7,
camera 3.8, archive 2.5, tiff 1.6, picture 0.2; fewer than for 0.10.1, as a build shared the
CPU): nothing found.

**After the release**
- Packit did not build 0.10.2 in COPR: `targets: fedora-stable` meant Fedora 43, 44 and 45, the
  project had only 44 and 45, and adding a chroot needs admin rights Packit does not have, so the
  build stopped at "Copr project update failed". Fedora 43 was added to the project by hand; a
  re-run of Packit's checks from GitHub reached nothing, so 0.10.2 was built by hand as 0.10.1
  was (an SRPM from the tag, `copr-cli build`, all three chroots green, installed and run in
  clean Fedora 43 and 45 containers). The project now has every target Packit asks for: the
  next release should build by itself.
- Escape during a drag on Hyprland: tried by hand, it ends the drag.

---

## 2026-11-26 — 0.10.1, and a new maintainer

**Done**
- pankaspe handed the repository over: it is now 0rgl/nordend-fm, and he stays a collaborator.
  Before the move he merged #59, #83, #84, #85 and #86 by rebase after his four builds. The
  links in nordend-setup, the packaging and the README point at the new address (#87); the old
  ones redirect, and nordend-setup's `git ls-remote` follows the redirect, so installs made
  before the move still update. `main` is protected by a ruleset: pull requests only, rebase
  only, the 13 checks required, no force push or deletion.
- #69 (#88): the preview helper's answers checked before any room is made for them. A picture
  bounded by the size asked for, without a wrap; the memfd's size and seals read before the
  vector; a text bounded by what max_bytes of a file can become (each byte at most
  max(tab_width, 4) bytes: about 1 MiB with the defaults, against 52 GB before); an extracted
  file checked with fstat, and the helper ended after an extraction since it could keep a copy
  of a file's descriptor, each file then checked again before the links are.
- #72 (#89): a copy keeps & 0777 (a folder & 01777, and the setgid it takes from a group's
  folder); a move between disks chowns to the source's owner and keeps every bit only when that
  works, as mv. Checked against cp in a Fedora 45 container: cp drops setuid and setgid and keeps
  a folder's sticky bit. The test skips where setuid cannot be set (Nix's build sandbox).
- #74 (#90): write_file_atomically() takes WriteOptions. The state files are 0600 in a 0700
  folder, tightened at the next save; missing folders are made 0700 (XDG); a link is written
  through to its target and put back by a rename, so inotify in its folder hears of it; a
  dangling or read-only link is an error; the app icon is never written through a link.
- #91: "quick look: a log opens at its end" failed now and then in Release builds on Fedora. A
  glide 40 000 pixels down moves in float steps of about 0.004, and with offscreen frames tens of
  microseconds apart the last pixel's share rounded to nothing, so the glide stopped short and
  never ended. A step that does not move the offset now keeps its frame's time.

**Measured** (Release, in a `void-glibc-full` container with Void's GCC 14.2.1, as the README's
numbers): nordend 5.40 MiB (4.47 stripped; 0.10.0 measured the same way: 5.33 / 4.41),
nordend-preview 1.24 (1.11), nordend-portal 0.44 (0.35). The same trees on Fedora 45 with GCC 16
give 6.23 / 5.32 and 6.17 / 5.27: the compiler, not the code. 720 test cases, green in the four
builds. Every fuzz target for 15 minutes on `main`, about 326 million runs in all (dng 174 million,
ljpeg 124, text 12, tiff 5.7, archive 5.0, camera 4.8, picture 0.9): nothing found.

**Open**
- #66 next (decided: an entry pointing off its disk is shown and its Restore refused; an
  absolute path inside the same disk is read). `read_archive_entry()` keeps its helper after
  writing to a descriptor, as the sequence did before #69: a separate change.

---

## 2026-11-23 — Chooser and menu slips

**Done**
- 0rgl's #53 (Ctrl+S, select by pattern, for #37) merged by rebase: four builds green, the author
  has not tried it by hand yet.
- #52 (slutsaint, the chooser's Open doing nothing at random): when the cursor's file vanishes
  from the folder the cursor is dropped but the selection stays; Open and Enter looked at the
  cursor and gave up. `open_selection` now takes the selected files when there is no cursor
  (`f3250bf`; the test removes the cursor's file and fails without the fix).
- #52, the promised follow-up: selected folders only, without `--folders`, now say "Folders cannot
  be chosen here, only files" instead of "Choose files" (`5882e91`, with a test).
- The menu no longer offers Compress and Create Link inside an archive (the commands did nothing
  there). Read-only folders left alone on purpose: knowing needs an `access()` on the main thread
  at each menu, which a stuck network mount could hang; with #7.
- Answers on 0rgl's #54 (sidebar hide/reorder: keys read from `config.toml` first, the menu later
  and into a state file, never writing `config.toml`) and #55 (click on the breadcrumb's last step
  opens the path field, caret at the end).

---

## 2026-11-20 — Toward 0.10.0: links, typing a path, the sidebar tree

**Done**
- 0rgl's three pull requests for 0.10.0 read one at a time, safety first, then put together on a
  local branch (`release/0.10.0`) over today's `main`: none was based on it.
  - #46 (#32), symbolic links: "Create Link" in the menu and Ctrl+K, `fs::run_link` on the
    transfer queue. Read for safety: the destination opened once and everything relative to its
    descriptor; free names through `symlinkat()`, which never replaces (a name taken meanwhile
    takes the next number, at most 10 000 tries); Replace only from the conflict card, through a
    hidden temporary and an atomic `renameat`, never over a folder, nothing left on failure (not
    reachable yet: it is for Link Here); the items never opened, one `stat()` to number a link to
    a folder as a folder; undo trashes the links through `lstat`/`rename`, never following them.
    Conflict with `main`: one list in `command_palette_test.cpp`.
  - #51 (#35), Ctrl+L: `PathEntry` over a `ui::TextField` in the breadcrumb's place; listings on
    a worker once per folder typed (archives through the engine, as `DirectoryModel`), so no key
    waits on the disk; `file://` from another host refused (`path_from_uri`). Conflict with
    `main` in `Browser::draw` (since 633958e back and forward sit in the path row in both header
    modes): the row from `forward_` and `path_rect`, the field or the breadcrumb in it.
  - #50 (#33), the sidebar tree: `fs::read_subfolders` (one `readdir` pass, `d_type`, stat only
    for links and unknown types, 2048 names), `views::FolderTree` (levels by place and folder,
    watched from before they are read, changes stat'ed after a 30 ms settle, loops caught by
    device and inode against the levels above). Unwatching from inside a watcher callback is
    safe: the watcher copies its subscribers before calling them. Applied cleanly.
- Comments on the three pull requests: rebase on `main` (with the resolutions above), clang-tidy
  to clean (#51: redundant member initializers in `PathEntry::Listing`, a static member through
  an instance; #50: `*row.place` unchecked in `Sidebar::toggle` and `choose(const Row&)`). #50's
  "Closes #33" made "For #33".
- #37 (selecting by a name pattern) settled with the author and answered on the issue: Ctrl+S,
  except while the file chooser saves (nothing there, the status bar says why, no Ctrl+K entry);
  the palette's card in Ctrl+F's mode; case always ignored (`FNM_CASEFOLD`, as the filters);
  replace by default, "Add N to the Selection" second; the C locale's limits kept, as the
  filters'. 0rgl's pull request to come.
- README reorganised (the author's choice among four drafts, "A with D's diagram"): under the film
  a "Fast and safe, measured" table (five measured numbers against five guarantees) replaces "Why
  Nordend"; "Numbers" became "Speed" (`<a id="numbers">` kept for old links); a new "Safety"
  section with a mermaid diagram of the process split (files → caged `nordend-preview` → sealed
  memory → `nordend`; the portal beside) and how each guarantee is kept; "Setting it up" after
  it; a "fuzzed · 7 parsers" badge. The CI claim checked against `ci.yml` (GCC, clang, ASan +
  UBSan; TSan and clang-tidy by hand).
- 0.11.0 planned with the author (ROADMAP): never block the window first, then our own D-Bus
  client (sdbus-c++ and basu out: 17 → 15 libraries for nordend, 8 → 6 for the portal), then
  network bookmarks, then mounting through gvfs; no thumbnails on network shares by default, F5
  reloads a folder, the Samba server in the Void VM. dMopp's `network-shares` branch fetched as
  `refs/remotes/dmopp/network-shares`, read as a checklist only.
- Docs: features.md (links under "Working with files", the tree under the sidebar, typing a path
  after the breadcrumb, Create Link in the menu list, the tree in Settings), README's Features.

**Measured**: the three together on `main`: 691 test cases, Release and clang 690 passed and one
skipped, ASan and TSan 689 and two skipped, no sanitizer report; clang-format clean.

**Open**
- Wait for 0rgl's rebases, compare them with `release/0.10.0`, merge #46 → #51 → #50.
- "Create Link" and Compress show in the menu inside an archive or a read-only folder, where they
  do nothing (Ctrl+K hides them): to fix for both, ours.
- Before 0.11.0 (network): `FolderTree::unfold()` adds the inotify watch on the loop thread, as
  `DirectoryModel` does; a stuck network mount could block it. A level's read already running is
  not stopped by an unmount.
- Small: Enter on a text ending in `..` does nothing in the path field; a third copy of a UTF-8
  check (`path_entry.cpp`, besides `state.cpp` and the archive code) could live in `core`.

**Tested by the author** (2026-11-20, `release/0.10.0` installed in `~/.local`): links made twice
on a file and on a folder, Ctrl+Z; Ctrl+L with Tab, the cycle and its count, red on a missing
name, a file's path, a hidden folder after a dot; the tree with `[sidebar] tree = true` (a link
back to a parent, an unreadable folder, a folder made from a terminal, a click and F6); Ctrl+L
again with `title_bar = "compositor"`. "Works, everything."

---

## 2026-11-20 — Nordend 0.9.5

**Done**
- Release commit: CMake 0.9.5, `setup_version` 0.9.5, the RPM spec's `Version` 0.9.5 and a
  `%changelog` line, README (badges, note, Install, Numbers, Versions: 0.8.1 out, What's next:
  moving and organising first), CHANGELOG, features.md Next.
- No long fuzz run: no parser changed since 0.9.0's (the hour per target on 2026-11-16).

**Measured** (after rebuilding as 0.9.5): nordend 5.12 MiB (4.25 stripped, 4.245; 0.9.1: 5.03 /
4.17), nordend-preview 1.24 / 1.11, nordend-portal 0.44 / 0.35; `readelf -d | grep -c NEEDED`
17, 8, 8; about 66 700 lines of C++ and 26 300 of tests, 630 test cases (629 passed and one
skipped here); memory: no new rss log line since 14:59 (Nordend closed), 24.0-24.6 MB earlier
today, "about 25 MB" kept.

---

## 2026-11-20 — Toward 0.9.5: fixes and small comforts from the #28 issues

**Done**
- Decided with the author: two releases gathering issues, so he tests twice rather than once an
  issue. 0.9.5 = fixes and small comforts (the scripts folder of #26 moved in, at his choice);
  0.10.0 = links, Ctrl+L, selecting by a pattern, the sidebar tree; network shares to 0.11.0.
- 0rgl's pull requests merged (rebase; closing keywords taken out, the issues stay open until the
  release), each read, the four builds green with the others alongside:
  - #43: the helpers test stops a read once its first bytes are in a pipe nobody reads, not after
    200 ms (Fedora's zlib-ng inflated the 4 GiB before the stop).
  - #42 (#41): a drive udisks2 will not power off says udisks2's reason.
  - #44: a file's head read for its type with `O_NOATIME` (again without it on EPERM).
  - #45 (#36): Ctrl+Shift+I inverts the selection, in the three views and Ctrl+K.
  - #47 (#39): completions for bash, zsh and fish, installed by CMake (and in the RPM).
  - #48 (#40): back and forward before the path when the compositor keeps the title bar.
  - #49 (#38): Ctrl+Shift+T brings back the tab closed last (ten kept), with its view, zoom and
    history. Ours on top: `note_location(Pane&)` static (clang-tidy).
- "memory report" on Fedora's RPM builds: forcing the stores before the measurement (`asm`
  barrier) did not help: the next red run printed the process's anonymous memory the same to the
  byte before and after the 64 MB vector, swap 0. Most likely malloc handed out pages an earlier
  test had freed and kept (*to be verified*). Now the process is checked with a 64 MB mmap of the
  test's own; malloc's count stays checked with the vector, and a failure prints its arena and
  mmapped figures.

**Tested by the author** (2026-11-20): Ctrl+Shift+I, Ctrl+Shift+T with history, the access time
of a file typed by its content left at 2000-01-01, back and forward under Umbriel's title bar
(`--config` with `title_bar = "compositor"`), fish completing `nordend --ch` (checked with
`complete -C`; his first try ran the line with Enter). #42 covered by its tests only (no disk with
an unlocked LUKS partition at hand).

---

## 2026-11-20 — Scripts of your own (0.9.5, issue #26)

**Done**
- `fs/scripts`: `find_scripts(folder)` (worker) reads `$XDG_DATA_HOME/nordend/scripts` through
  descriptors (`openat`/`fstatat`, `O_NOFOLLOW` for subfolders): a folder only when it is the
  user's (or root's) and nobody else may write to it, a script only when it is a regular file of
  the same kind, executable; hidden names out; two levels of subfolders ("Photos › crop", the
  menu has one level of submenus); 200 scripts at most. A link is followed only to a file (the
  folder itself: to a folder) that passes the same checks, in a folder that does too: a link to
  Nautilus's scripts works, one into /tmp does not; links to folders inside are not followed (no
  loops). Every refusal is a line for the log and `--check-config`.
- What Nautilus gives a script, read in its source (`src/nautilus-files-view.c`): the selected
  files as arguments relative to the folder shown, `NAUTILUS_SCRIPT_SELECTED_FILE_PATHS` and
  `_URIS` (one a line, each line ended), `NAUTILUS_SCRIPT_CURRENT_URI`, started in the folder
  shown; `NAUTILUS_SCRIPT_WINDOW_GEOMETRY` is no longer set by Nautilus either.
  `script_arguments` / `script_environment`; `OpenPlan::Launch::env`; `Opener::run_script` (no
  shell, a quick failing exit reported).
- `fs::ScriptsWatcher`: read at start, again 30 ms after the folder appears or goes
  (`core::FileWatcher`) or anything in it or its subfolders changes (`DirectoryWatcher`).
- Browser: a "Scripts" submenu after a line, on the selection and on the empty space (no files
  then, as Nautilus); never in the trash, an archive or the file chooser.
- Decision: our reply on #26 said both "links leading outside the folder are skipped" and "link
  Nautilus's folder or single scripts"; the rule above keeps the second safely. To say on #26 at
  the release.

**Tests**: `scripts_test.cpp` (labels and order, notes and hidden names, folders and files others
may write to, too deep, links in and out and dangling, the folder itself a link, the 200 limit,
arguments and environment, the watcher following a folder made later and a subfolder);
`platform_test.cpp` (a script run: folder, arguments, the three variables, the empty space);
`context_menu_test.cpp` (the submenu on the selection and the space, none when taken away).

**Tested by the author** (2026-11-20): a scripts folder with a subfolder and a group-writable
script: `--check-config` and the log name the latter, left out; "mostra" on two files got
`a b.txt` and `c.txt` as arguments, both full paths and the folder's URI; "Foto › ritaglia" on the
empty space ran with no files; a script added while Nordend was open was read again at once.

---

## 2026-11-20 — Nordend 0.9.1

**Done**
- Release commit: CMake 0.9.1, `setup_version` 0.9.1, the RPM spec's `Version` 0.9.1 and a
  `%changelog` line, README (badges, note, Install, Numbers, Versions), CHANGELOG, features.md
  Next. A patch of fixes from issues: #23, #24 (1, 2), #25, #27.
- No long fuzz run: no parser changed since 0.9.0's (the hour per target on 2026-11-16).

**Measured** (after rebuilding as 0.9.1): nordend 5.03 MiB (4.17 stripped; 0.9.0: 5.00 /
4.14), nordend-preview 1.24 / 1.11, nordend-portal 0.44 / 0.35; `readelf -d | grep -c NEEDED`
17, 8, 8; about 65 900 lines of C++ and 25 600 of tests, 605 test cases; memory the rss log's
Anonymous, 24.0-24.6 MB (2026-11-20 14:39-14:59).

---

## 2026-11-20 — Toward 0.9.1: pull requests, AppImages

**Done**
- 0rgl's pull requests merged (rebase), each read, the four builds green before merging:
  - #31: the made-up nordend of "file manager: on the bus…" writes each record to a file of its
    own (bash, Fedora's `/bin/sh`, writes a record a line at a time: 10 mixed records in 500
    runs here with the old script, none with the new). Ours on top: the test's idle wait 1 s
    (the countdown starts at the last call, not when the scripts have written). Our own earlier
    fix of the same test, never committed, dropped.
  - #34: copy and move into (and out of) a folder reached through a link, slutsaint's #27: the
    two folders are `stat`ed, everything in them still `lstat`ed. Its tests fail without the
    fix (9 checks). #27 stays open until the release.
  - #29 and #30, slutsaint's #24 points 2 and 1: Ctrl+C and Ctrl+X in every text field, and a
    drag, Shift+click or double click selecting in all of them (the rename field could not
    drag, the save bar's name only placed the caret). Ours on top: F1's line and features.md.
- README and features.md say "at home on any Wayland desktop"; the line singling out Noctalia is
  gone (the author's choice). Noctalia stays where it is a fact (a theme source).
- Issue #23 (Evergaster): an AppImage marked runnable opened as a document. Its runtime is a
  static PIE, `ET_DYN` with no `PT_INTERP`, so `is_elf_program` took it for a library. Now an
  `ET_DYN` with the AppImage magic (`AI` and type 1 or 2 at byte 8) is a program; the exec bit
  and `noexec` rules are unchanged. Tests with synthetic headers (type 2, type 1, 32-bit; type 3,
  an object file and a core dump with the magic refused); the three AppImage cases fail without
  the fix. Checked on real files: appimagetool and Xournal++ 1.3.8 (static runtime, `DYN`, no
  `PT_INTERP`) are programs now, LocalSend 1.18.2 (old runtime, `EXEC`) and `libz.so` unchanged.

- Issue #25 (stradus64), Find Files:
  - Ranking: `FuzzyQuery::path_rank` gives a `PathRank` (tier, depth, fzy score) in place of a
    score with a name bonus. Tiers: the name is the query, starts with it, holds it as typed,
    holds its letters scattered, needs the folders; within a tier the shallower path, then fzy's
    score, then the shorter path. `match_paths` keeps its best 200 by the same order, so
    `/swapfile` is second for "swap" (after a file named `SWAP`) and first for "apfil" even
    behind 300 mingw `api-ms-win-core-file-*` names, his cases as tests.
  - Terms: spaces split the query, every term must match, in any order (fuzzel, orderless): the
    weakest term's tier counts, the scores add up, the positions are their union. The commands
    palette too ("pa co" finds Copy Path).
  - Space: in the finder a space while typing, Quick Look once ↑ ↓ Page Up/Down moved into the
    list; typing, Backspace, the arrows across the text, a paste or a click in the field go back
    (Shift or Ctrl alone do not); Shift+Space always types; the caret fades in the list. Quick
    Look itself unchanged (it goes to the file, the finder closes); one that follows the results
    over the finder is an idea for later. Commands: Space always types.
  - Long labels: `fit_label` (pure, tested with a width of one per character) keeps a path's
    name and as much of its start as fits, or a long name from its first match on, cut between
    characters; the matches stay lit (the `.webm` of his screenshot). Looked at in an offscreen
    snapshot.

**Measured** (`nordend-bench-find --runs 5 /usr`, 116 266 entries, runs 2-5, the whole list
matched again on the workers): swap 3.0 → 3.8 ms, apfil 2.8 → 3.8, x 3.0 → 3.8, "monte rosa"
3.0 → 7.0 (two terms, each tried in the name then the path). The timer rounds to about a
millisecond.

**Tested by the author** (2026-11-20): #29 and #30 by hand (rename field, Ctrl+K, the file
chooser from Firefox). #25 by hand with his cases (swap, apfil, "ga st", "monte rosa", the long
`.webm`, Space in the list and in the field, Shift+Space, Ctrl+K "pa co"): all as expected. #23:
LocalSend's AppImage asks, then starts; Xournal++'s now starts too
and exits 1, as it does from a terminal on his system (its bundled uim input module looks for
`/usr/share/uim`): Xournal++'s packaging, not Nordend.

**Open**
- "helpers: a sequence's read is stopped mid-entry" fails now and then on Fedora (zlib-ng
  inflates the 4 GiB of zeros before the 200 ms stop): 0rgl will send a fix (stop once the
  first bytes have arrived).
- Other static PIEs (some Go or Rust builds) are still not programs: telling them from libraries
  needs the dynamic section (`DF_1_PIE`). Not asked for yet.

---

## 2026-11-16 — Nordend 0.9.0

**Done**
- Release commit: CMake 0.9.0, `setup_version` 0.9.0, the RPM spec's `Version` 0.9.0 and a
  `%changelog` line (from this release on, bumped in the release commit), README (badge, note,
  Features: archives, Install, Numbers, Versions, What's next), CHANGELOG, features.md Next.
- 0rgl's pull request #22 merged (rebase): `packaging/rpm/nordend.spec`, `nordend.rpmlintrc`,
  `.github/workflows/rpm.yml` (Fedora 44 and 45, on every push and weekly).
- Its first run on main failed on Fedora 44 in a test of 0.7.6, not in the archives: "file
  manager: on the bus…" started the made-up `nordend` twice at once, and each wrote its lines one
  by one into the same file, mixed; and it checked the file once the last token was there, not
  every one. Now each start appends its record in one write, the test waits for three records
  and compares them in any order: 60 runs of 60 under the long fuzz run's load (29 of 30 with the
  first half of the fix only).

- The long fuzz run before the release: the seven targets for an hour each (`-fork=2`, nice
  19): archive 29.6 M executions, ljpeg 28.4 M, dng 17.7 M, tiff 17.1 M, picture 0.90 M, text
  0.67 M, camera 0.55 M; no crash, timeout or out-of-memory.

**Measured** (after rebuilding as 0.9.0): nordend 5.00 MiB (4.14 stripped; 0.8.1: 4.55 / 3.78),
nordend-preview 1.24 / 1.11, nordend-portal 0.44 / 0.35; `readelf -d | grep -c NEEDED` 17, 8, 8
(zlib was linked already); about 65 400 lines of C++ and 24 600 of tests, 584 test cases; memory
the rss log's Anonymous, 25.8 MB (2026-11-16 09:40).

---

## 2026-11-16 — Archives (0.9.0), step 5: making archives

**Done**
- "Compress to .zip" and "Compress to .tar.gz" in the menu of the selection (or the cursor's
  entry), not in the trash or inside an archive: one archive next to the items, named after the
  one item (a file without its extension) or "Archive", "x 2.zip" / "x 2.tar.gz" when taken
  (`archive_name_for`, the number before the whole ending). Renamed at once when it arrives, as a
  new folder is. Ctrl+Z sends it to the trash.
- `fs/compress` (`run_compress`, TransferKind::compress): runs in the transfer queue (progress
  "Compressing 5 files into “tree.zip” · …", Shift+Esc). Nordend writes it itself, zlib level 6:
  the files are the user's own, read as a copy reads them, nothing to parse, no engine.
  - Written into a hidden `.nordend-part-XXXXXXXX` in the destination, renamed with
    `RENAME_NOREPLACE` only when complete; stopped or failed, it goes.
  - Folders walked without following links (a stack, not recursion), in name order; symbolic
    links stored as links; devices, fifos, sockets left out and said; hard links stored as files.
  - Each file opened `O_NOFOLLOW | O_NONBLOCK`, checked with `fstat` against the walk (same
    device and inode, a regular file) and read to exactly the size seen: else the archive is not
    made ("changed while being compressed").
  - zip: deflate, data descriptors (sizes after the data: one pass), UTF-8 flag when the name is,
    Unix mode in the external attributes (made by Unix 6.3), the modification time in UTC
    (extended timestamp 0x5455) besides the DOS one; ZIP64 for files from 4 GiB minus 64 KiB, an
    offset or directory past 4 GiB, or 65535 entries and more.
  - tar.gz: ustar headers, pax records (`path`, `linkpath`, `size`, `mtime`) when they do not fit;
    uid/gid numbers kept, no user or group names; gzip by zlib.
- `nordend-transfer --zip NAME` / `--tar-gz NAME` (measurements).
- Tests (6 new, 1 changed: the context menu's items): the names proposed; a zip and a tar.gz of a tree (Unicode, a 120-character name, an
  empty folder, a link, 0755, a time) read back by the engine, extracted again by Nordend, checked
  by `unzip -tq` and extracted by GNU tar when installed; names taken ("tree 2.zip", "tree
  2.tar.gz", nothing replaced); a fifo left out and said; stopped: no archive, no temporary file;
  a name with '/' refused; 66000 entries make a ZIP64 directory read back whole (and `unzip -tq`);
  from the Browser, renamed at once.
- Snapshot checked: the menu with both items.

**Tested by the author** (2026-11-16): a folder with an accented name, a picture, an empty folder
and a link compressed to .zip and .tar.gz, "Trip 2.zip", Quick Look and browsing of the zip,
Ctrl+Z, `unzip -tq` and `tar tzf`: all as expected.

**Measured** (benchmarks.md "Archives"): /usr/include 0.96 s (zip) and 1.15 s (tar.gz) against
tar czf 0.98 s; firefox 318 MB 11.5 s either way against tar czf 11.0 s and 7-Zip (one thread)
25.0 s; sizes as tar's.

**Decisions**
- Deflate level 6, everything deflated (no "store if it does not shrink": one pass).
- No password, no choice of name or level before making it (rename after; config later if asked).

**Open**
- One thread: a zip's entries could be deflated on several at once.

---

## 2026-11-16 — Archives (0.9.0), step 4: extracting

**Done**
- A copy whose source folder is inside an archive extracts it (`fs/extract`, `run_extract`):
  TransferQueue sends such copies there (`find_archive` on its thread), so Ctrl+C inside an archive
  and Ctrl+V anywhere, a drag out of an archive into Nordend, and Ctrl+Z (the extracted items go to
  the trash) all work as for files. `TransferRequest::from_archive` only picks the words
  ("Extracting 3 files · …", "Extracted 3 files (5.1 kB)").
- How it is written, safety first:
  - the engine only reads; Nordend names and makes every file and folder, all inside a hidden
    folder of the destination (`.nordend-extract-XXXXXXXX`, 0700), each opened with `openat2`
    (`RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS | RESOLVE_NO_MAGICLINKS | RESOLVE_NO_XDEV`) one part at
    a time from its parent, files with `O_CREAT | O_EXCL | O_NOFOLLOW`: nothing leads out, not
    even a link made a moment before;
  - the names are the tree's (`ArchiveTree::each_under`): `..`, NUL, over-long names left out, a
    later entry winning as in tar, a folder winning over a file;
  - only when all is written are the items renamed into the destination with `RENAME_NOREPLACE`,
    a name taken getting "x 2" (`free_name`); nothing is ever replaced. Stopped (Shift+Esc):
    nothing is published and the hidden folder goes;
  - permissions the archive's without setuid, setgid or sticky, readable by the owner (folders
    also writable and searchable by the owner, set last, deepest first); modification times the
    archive's;
  - symbolic links only when relative and, followed from where they are, never above the top item
    (up and in again is refused too: above the top, the top may be another folder by then); hard
    links only to a file extracted in the same run (`linkat` without following);
  - encrypted entries, compressions not read yet, devices and fifos are left out and said;
  - an entry never yields more than the archive says (the engine's `max_bytes` = its size);
    refused before anything is written: more than the destination has free; asked (a
    `Conflict` with a `question`, shown on the confirm card): more than 1 GiB that is more than
    100 times the archive's size.
- The engine (`formats::archive::Sequence`): reads in a row go on from where the last stopped, so
  a tar.gz is inflated once when the entries come in its order (Nordend sorts files by locator);
  the archive is the same while its device, inode, size and time are (a copy of the descriptor is
  kept, let go of after a second without a read). No protocol change: the helper answers
  `archive_read` through it.
- Nordend's side (`archive::EntrySequence`, `open_entry_sequence`; `Helpers::open_sequence`): one
  helper is taken for the whole extraction; while a read waits, Shift+Esc is looked at every
  100 ms and stops the helper with it (a 4 GiB entry stops at once).
- Enter on files inside an archive: extracted into a new private folder (0700) under
  `$XDG_CACHE_HOME/nordend/opened`, then opened with their programs from there; folders there
  older than a day go at the next one. "Extracting “a.txt” to open it…" meanwhile.
- "Extract Here" in the menu of an archive (outside it): one item at its top comes out as it is;
  more go into a new folder named after the archive (".zip", ".tar.gz", ".tgz", ".tar", ".gz" taken
  off; "x 2" when taken). The menu inside an archive: Open, Copy, Sort By.
- Inside an archive, Ctrl+C offers other programs only the paths as text (no `text/uri-list`: the
  files are not on disk), and a drag does the same; Ctrl+X, Delete, F2 still say the archive is
  read-only.
- Kept trees: asked without a mime database, any kept tree does (extracting needs no types, and a
  tar.gz is not inflated again just to list it).
- The engine's time for a gzip file counts what it may inflate to (deflate's 1032:1 at most, found
  from its first two bytes): a 2 MB tar.gz of 2 GiB of zeros timed out listing at 3 s before.
- `nordend-transfer` extracts when its source is inside an archive (the engines as in Nordend).
- Fuzz target `nordend-fuzz-archive` also reads every entry through a `Sequence`; a short run
  (10 min, `-fork=3`): 18.2 M executions, no crash, timeout or out-of-memory.
- Tests (9 new, 2 changed): a whole zip into a named folder, "basic 2", "b 2.txt" next to a file of
  that name, into a folder reached through a link; tar.gz times and modes, setuid dropped, mode 0
  readable; links (inside kept, absolute, up-and-in, a link to a file not extracted, a file
  "through" a link made a folder) with nothing outside touched; encrypted left out; refused into an
  archive or from outside one; cancelled before it starts; Ctrl+C/Ctrl+V and Extract Here (a zip,
  a .gz) through the Browser; Enter opens from the private folder (0700); `Sequence` in any order
  and across archives; the real helper's sequence (one helper, given back) and its stop mid-entry
  (4 GiB of zeros, stopped within 2 s, the helper gone); a typed kept tree serves an untyped ask.
- Checked by hand: a 2 MB tar.gz of 2 GiB of zeros is asked about (`nordend-transfer` answers no:
  nothing written, no hidden folder left).
- Snapshots checked: "Extract Here" in a zip's menu, Open / Copy / Sort By inside one.

**Tested by the author** (2026-11-16): Extract Here (basic.zip twice, notes.txt.gz), Ctrl+C
inside and Ctrl+V outside with Ctrl+Z, a drag out of pax.tar.gz, Enter opening a file, aes.zip
said encrypted, the 2 GiB tar.gz asked about, cancelled, extracted and stopped with Shift+Esc,
nothing hidden left behind: all as expected.

**Measured** (benchmarks.md "Archives"): firefox.tar.gz 318 MB in 1.38 s (tar 1.05 s, gzip -dc
alone 1.00 s); firefox.zip 1.38 s (unzip 2.07 s); include.tar.gz 3691 files 0.39 s (tar 0.20 s).

**Decisions**
- Nordend leads the reads (it asks for entry N with a descriptor it made) rather than the engine
  asking where to put entry N: the same guarantee (the engine never names a file, never sees a
  path), no new messages, and a tar.gz still inflated once.
- A cancelled extraction publishes nothing (unlike a copy, where what is done stays done).
- "x 2" names always: an extraction never asks about a name taken and never replaces.

**Open**
- A .gz larger than 4 GiB once inflated cannot be extracted: its trailer gives the size modulo
  4 GiB, and an entry never yields more than its size.
- Dragging out of an archive into another program gives it the paths as text only (extracting
  first, as for Enter, may come later).
- Files opened from an archive are copies: saving them changes nothing in the archive.

---

## 2026-11-16 — Archives (0.9.0), step 3b: archives you can recognise

**Done**
- Path bar: inside an archive its step carries the `file-zip` icon (already in the Tabler subset:
  no new glyph) before its name, and a "read-only" pill in the palette's quiet colours follows the
  last step; its room is taken before the steps are fitted. The steps at and inside the archive no
  longer take a drop (`Breadcrumb::path_at`): before, a file dragged onto one went to the transfer
  and failed there.
- Status bar inside an archive: "zip archive · read-only · 3 items" (the selection and loading
  texts get the same start); no free space, nothing asked of `statvfs`.
- `ArchiveTree::totals()` (`fs::ArchiveTotals`): files (hard links included), folders (made-up ones
  included), symbolic links, others, bytes once read, encrypted, compressed in a way not read yet;
  counted over what the tree shows, so entries left out are not counted.
- `preview::Archive`, a fourth kind of Quick Look content (`Kind::archive`), made by the new
  `ArchiveProvider` for the families with `shows = "archive"`: format, failure and its words,
  totals, entries left out, and the first 12 entries at the top (folders first, natural order).
  `preview::read_archive` uses the same kept tree as browsing.
- The kept trees now remember the mime database they were typed with: a tree listed untyped (no
  database) is never handed to a caller that wants icons, and the other way round.
- Quick Look of an archive from outside: a card with its icon, name and type, then Size (the file),
  Contains, Unpacked, Encrypted, Not readable yet, Modified; what is wrong in red (the same words
  as inside: "damaged: …", "2 entries with unsafe names left out"); under a line its first entries
  with icons and sizes, as many as the window has room for, then "and N more". An archive inside an
  archive gets the information card (it is not read into memory to be listed).
- Info pane of an archive file: Contains, Unpacked, Encrypted, Not readable yet under its Size,
  the problem under the details (`views/src/archive_text` words both the same way).
- Tests (5 new, 1 changed): the totals over a made-up listing (left out not counted), kept trees
  per mime database, `read_archive` and the info pane's summary on `basic.zip` (order, types,
  counts), `aes.zip` counted as encrypted, a fake zip said; Quick Look's archive page and the
  status bar inside from the Browser; the breadcrumb's steps inside an archive refuse drops (drawn
  offscreen). The preview test's `.zip` now expects the archive page.
- Snapshots checked: Quick Look of a zip of two folders, `aes.zip`, the info pane, inside the zip
  (archive icon, "read-only", status bar).

**Tested by the author** (2026-11-16): Quick Look of basic.zip, aes.zip, bzip2.zip and a fake
zip, the info pane, the path bar and status bar inside, a drop onto the archive's step refused:
all as expected.

---

## 2026-11-15 — Archives (0.9.0), step 3: browsing an archive, Quick Look inside it

**Done**
- Enter (or a double click) on a zip, tar, tar.gz or .gz opens it as a folder:
  `…/photos.zip/docs` in the path bar, Backspace and the crumbs lead out. `Browser::opens_as_folder`
  asks the engines' registry (a family with `shows = "archive"`); in the file chooser Enter still
  chooses the archive itself.
- `fs/archive_folder`: `find_archive` (the longest leading part of a path that is a regular file;
  on a worker), `clean_inner_path` (`./` and empty parts dropped, a leading `/` dropped as tar does,
  `..`, NUL and names over 255 bytes refused), `ArchiveTree` (folders made up from the names under
  them, a later entry wins as in tar, a folder wins over a file of the same name; what is refused
  is counted), and a cache of the last four trees, kept while the file is unchanged (device, inode,
  size, mtime).
- `DirectoryModel`: a watch that fails with ENOTDIR loads the archive's folder on a worker instead;
  `is_archive()`, `archive_entry(name)`, `problem()` (the archive's own words: "not an archive
  Nordend reads", "no such folder in the archive", "damaged: …", "2 entries with unsafe names left
  out"; the views show it instead of the error's message, the status bar after the count). Entries
  get their types from their names only, never by reading.
- Read-only inside: rename, new folder, cut, paste, trash, delete, drag, drop, the context menu,
  running programs, a terminal, saving and choosing in the file chooser all say so; Ctrl+C says
  copying out is not ready yet; Enter on a file says Space shows it.
- Quick Look: the entry is read by the engine into a memfd (256 MiB at most) and the usual provider
  opens it as `/proc/self/fd/N`; folders and other types get the information card from what the
  archive says (permissions, link target; "it is encrypted"). Nothing is written to disk: no
  thumbnails inside archives (the cache names files by path), no folder sizes walked, no summary
  read; the info pane adds the compressed size.
- Tests (8): clean paths, the tree (made-up folders, `..` left out, clashes, a later entry), where a
  path enters an archive, the model in an archive and out again, the problems said, a hostile and a
  damaged tar shown in part, the Browser entering read-only with Enter, Quick Look's text and
  picture from inside zips (`tests/data/archive/pictures.zip`, from the image fixtures). The
  fixture script now makes the pax archives the same every time.
- Snapshots checked: `basic.zip` entered (crumbs, types, info pane), a PNG in Quick Look from
  inside `pictures.zip`; no thumbnail written.

**Tested by the author** (2026-11-15): basic.zip (folders, Quick Look of a text, Backspace out),
pictures.zip (photos in Quick Look), aes.zip ("it is encrypted"), the read-only keys and the
context menu, pax.tar.gz, a tar.gz of docs/, notes.txt.gz: all as expected.

**Open**
- An archive changed while shown is not read again until it is opened again (not watched).
- Opening an entry with another program, copying out and dragging out come with extracting.

---

## 2026-11-15 — Archives (0.9.0), step 2: the engine reads zip, tar, tar.gz and .gz

**Done**
- `src/archive` (Nordend's side): plain data only (`Entry`, `Listing`, `Failure`, `Limits`) and
  the hooks `list_archive` / `read_archive_entry`, set by `isolate::use_engines`. Nordend never
  reads an archive itself.
- `src/formats/archive` (the engine, in the cage): the format from the first bytes.
  - zip: the end record (ZIP64 too; a self-extractor's prefix found from where the directory
    really is), the central directory read whole (512 MiB at most) and each entry's local header
    checked against it (same name); entries that share bytes ("better zip bomb"), or reach into
    the directory, refuse the archive; stored and deflated entries read, their size and CRC-32
    checked (a deflated entry giving more than it says is damaged); encrypted (flag, AES method
    99) and other methods listed as such, never read; Unix modes and symlinks (targets read, 4
    KiB at most); times from the Unix extra field, NTFS's, else DOS; names in UTF-8, Info-ZIP's
    Unicode extra field, else CP437 converted; `\` as `/` for DOS/NTFS hosts.
  - tar: ustar (prefix), GNU long names (`L`, `K`), pax (`path`, `linkpath`, `size`, `mtime`;
    GNU sparse → other), base-256 numbers, either checksum; damage keeps the entries before it.
  - tar.gz: the same reader over the inflater (gzip members one after the other); a single .gz
    is one entry, named from its header (only the last part of the name) or, without one, the
    archive's name without `.gz`.
  - Every read goes to a sink that refuses more than allowed; zlib inflates.
- Protocol 5 (`engines::kProtocol`, `base.toml`): `archive_list` (limits in, entries back in a
  sealed memfd, each checked: types, lengths, limits, nothing left over) and `archive_read` (the
  archive's descriptor and one to write to; the entry back by its locator). `shows = "archive"`
  in manifests; the base engine's archive family: `application/zip`, `application/x-tar`,
  `application/x-compressed-tar`, `application/gzip`. A request's time grows with the archive:
  3 s and a second per 40 MB read, an hour at most.
- Tests (16): archives made by GNU tar 1.35, gzip, 7-Zip and Python
  (`tests/data/archive/make-fixtures.sh` makes them again); hostile ones made byte by byte
  (shared bytes, a lying size, a wrong CRC, cut at every 7th byte, a broken tar header, a 4 GiB
  claim, limits); the real helper in its cage against this process, entry by entry; the payload
  and read request both ways and refused when wrong.
- Fuzzing: one target, `nordend-fuzz-archive` (lists, then reads every entry, 1 MiB each), seeds
  `tests/data/archive`: 10 minutes, 22.9 million runs, no crash, timeout or leak.

**Decisions**
- Encrypted archives are recognised and said, never opened: no password, no cryptography of our
  own (ROADMAP "Da decidere").
- One fuzz target instead of three: the format is chosen from the content, and the seeds reach
  every reader.

---

## 2026-11-15 — Archives (0.9.0), step 1: `.iso` mounted through udisks2

**Done**
- Enter or a double click on an `.iso` (`application/vnd.efi.iso`, or its older names
  `application/x-cd-image`, `application/x-iso9660-image`; the name's type while the content's
  is not known yet) mounts it: `Udisks::mount_image` opens the file read-only in
  Nordend (`O_RDONLY|O_CLOEXEC|O_NONBLOCK`, after `canonical`) and passes the fd to `Manager.LoopSetup` (`read-only`,
  `no-part-scan`: a hybrid ISO's partition table is not scanned, the whole device is the
  iso9660), then `Filesystem.Mount` on the new loop, tried every 100 ms (40 times) while
  udisks2 probes it; mounted, `Loop.SetAutoclear(true)` so the loop goes with the mount
  whatever unmounts it. Any failure deletes the loop ("no file system Nordend can open").
- `UdisksObject` reads the `Loop` interface (`BackingFile`); a loop with a backing file is a
  `Volume` with `image` set, shown as external (it ejects) with the `disc` icon, named by its
  label or else its file. An image already set up (same canonical file) is not set up again:
  its folder opens, or it is mounted.
- Ejecting an image: unmounted, then `Loop.Delete` (an error there is only logged: autoclear may
  have taken it); the message says "unmounted", not "can be unplugged now".
- Tests (3): volumes from loop objects (named, unnamed, cleared), the sidebar's disc places,
  Enter on an `.iso` against a fake `Devices` (mounted and opened, refused, a text file opened as
  ever), the eject message.

**Measured / checked**
- On the author's Void, udisks2 sets up and mounts a user's loop device without a password
  (`udisksctl --no-user-interaction`; `HintSystem` is true for loops, but the device set up by the
  caller mounts as the user's own).

**Tested by the author** (2026-11-15): NixOS minimal 26.05 ISO, with Enter and with a double
click: mounted read-only and opened, a second Enter opened the same folder, eject unmounted it and
no loop device was left (`lsblk`).

---

## 2026-11-15 — Nordend 0.8.1

**Done**
- Release 0.8.1, a patch: 0rgl's pull request #18 (`c1e06fa`, merged as is). With a zoom that
  is not exact in binary (`[font] size` 15 → 15/13) or a fractional output, a width measured by
  `FontSystem::layout()` and given back as the limit came back a few ULPs short, and the text was
  cut (`Dow…oads`). `layout()` now cuts only when the text is wider by more than one 26.6 unit
  (1/64 px), which covers the breadcrumb, the chooser's buttons, the context menu and Quick
  Look's caption. A new breadcrumb test over sizes 8-32 and scales 1-2 fails without the fix (74
  of 600 combinations cut; checked here too).

**Measured** (after rebuilding as 0.8.1): binaries as in 0.8.0 (`nordend` 4.59 / 3.81 MiB
stripped, helper 1.15 / 1.03, portal 0.44 / 0.35; NEEDED 17, 8, 8); 59 836 + 22 604 lines, 541
test cases.

**Tested by the author** (2026-11-15): `[font] size = 15` and `20`, `~/Downloads` whole in the
path bar and in the file chooser.

---

## 2026-11-15 — Nordend 0.8.0

**Done**
- Release 0.8.0, copy speed (ROADMAP 0.8.0): the 128 KiB buffer between disks, a copied
  folder's files under their own names and sources never followed, a folder's files and loose
  files on eight copiers; merging folders asks about each taken file and its undo takes away
  only what was made; Shift+Escape stops a transfer; nordend-setup without the tag warning.
- The README gains two charts (static SVGs, light and dark, `scripts/readme-charts.py`): copying
  against cp, fcp and xcp, and a raw photo's thumbnail against exiv2.
- No long fuzzing run: no new parser in this release.

**Measured** (after rebuilding as 0.8.0): `nordend` 4.59 / 3.81 MiB stripped, `nordend-preview`
1.15 / 1.03, `nordend-portal` 0.44 / 0.35; `readelf -d` NEEDED 17, 8 and 8; 59 835 + 22 577
lines, 540 test cases; the memory log's Anonymous 24.7-25.5 MB for fresh windows.

---

## 2026-11-15 — Copying (0.8.0): Shift+Escape stops a transfer

**Done**
- Shift+Escape stops the copy, move or delete on its way, as the status bar's × does (in the
  views and in Quick Look; "Stop the Transfer" in the Ctrl+K palette while one runs). With
  nothing running it says "Nothing is being copied, moved or deleted". The status bar shows
  "Shift+Esc" quietly left of the × while a transfer runs (snapshot checked).
- Not Escape alone: it already gives up a selection, a menu, Quick Look; one pressed for those
  would stop a long copy, and a stopped move leaves part of the files moved.
- Test: with nothing running, the message; a copy held on a question (the card put away
  unanswered) stopped by the key, nothing replaced. The keys test presses it in every view.

**Tested by the author**
- The mixed tree copied into home and stopped with Shift+Escape: nothing left behind.

---

## 2026-11-15 — Copying (0.8.0): merging two folders asks about each taken file

**Done**
- Two folders meeting are merged only when asked (the card's button now says "Merge" for them),
  and inside the merge every file whose name is taken there is asked on the same card (Skip,
  Replace, Keep both, for the rest), instead of being replaced without a word. Folders inside
  are merged without a question: the merge was already chosen. A "for the rest" given on a
  folder's card merges the next folders but never answers for files.
- The merge reuses the loop of the items picked (`Engine::group` + `Engine::place_all`, one
  place for both): a photo keeps its sidecars there too ("P1 2.ORF" with "P1 2.ORF.xmp"), the
  names are claimed at once, and its loose files go to the copiers (before: one by one).
- Undo after a merge took away the whole merged folder, the files that were there before
  included (to the trash: nothing lost, but wrong), and after a move it would have moved them
  all back. Now a transfer's items are what it put there that was not there: inside a merged
  folder its new files and folders, never the folder. A replaced file is not an item (its old
  contents are gone): `TransferResult::replaced` counts them, and the undo says "1 replaced
  file cannot be brought back" (alone when nothing else can be undone). An undone move makes
  the folder it came from again when the merge emptied it (`TransferRequest::make_destination`).
- Tests (each fails on the code before, checked): a merge asks each taken file, keeps sidecars
  with their photo, merges folders inside silently, lists only what it made (1 and 8 threads,
  a copy and a move between disks); undo after a copy merge and after a move merge (partial and
  whole); replaced files said by the undo; Merge for the rest. `nordend-snapshot --conflict`
  asks as two folders when NAME is a folder there (the card checked with "Merge   R").

**Tested by the author**
- A copy merged into a folder that was there (Merge, Keep both on a photo, Replace on a file in
  a subfolder), its undo (the new files to the trash, the folder and its own files kept), a
  move merged with Skip for the rest and its undo (the files back where they came from).

---

## 2026-11-15 — nordend-setup: no warning for a release's tag, a refused portal copy told

**Done**
- The source is fetched with `git init` + `fetch --depth 1 URL REF` + `checkout FETCH_HEAD`
  instead of `clone --depth 1 --branch`, which printed "refs/tags/vX ... is not a commit!" for
  an annotated tag (every release's). Checked with `NORDEND_SETUP_REPO` on v0.7.6 and on `main`:
  the same commit, no warning.
- A failed copy of `nordend.portal` (sudo refused) said "Nothing was installed" although
  `cmake --install` had already put Nordend in the prefix, and wrote no record, so `uninstall`
  could not remove it. Now Nordend stays installed, the record is written, and the end says the
  portal was not copied and how to copy it. Checked in a scratch HOME with a `sudo` that refuses.

---

## 2026-11-15 — Copy speed (0.8.0): eight copiers

**Measured** (benchmarks.md, "Copying", evening; NVMe rested: `cp` of the mixed tree 6.6 s at
both ends of the sitting)
- Threads 2/4/8/16 against the one-thread step before, with cp/fcp/xcp: small files warm 0.96 →
  0.57 s at 8 (fcp 0.50), cold 4.01 → 1.26 s at 8, 1.05 s at 16 (fcp 1.09); the mixed tree warm
  6.49 → 3.49 s at 8 (fcp 3.40, xcp 4.00, cp 6.6). Since 0.7.6: 2.5× on small files, 1.9× on
  the mixed tree.

**Decisions**
- `kCopiers` 4 → 8: level with 16 when warm, close to it cold, less CPU; fewer parallel reads
  for disks not measured (spinning, USB). Adapting the count to the disk: later, if measured.

**Tested by the author**
- Copying in Nordend with 8 copiers: the 10 000 small files from the data disk into home; five
  loose photos with their sidecars (a darktable duplicate's `_01.ORF.xmp` too); the same again
  with Keep Both ("x 2" with their sidecars), then Ctrl+Z (the copies to the trash); the mixed
  tree cancelled halfway with the panel's X (nothing left behind).

---

## 2026-11-15 — Copy speed (0.8.0): loose files copied at once too

**Done**
- Files selected loose (500 photos picked in a folder) go to the copiers as well: each job is a
  file and then its sidecars, the sidecars only once the file arrived. Conflicts are still asked
  one at a time on the transfer's thread while the copiers work. A folder, a link or a rename
  first waits for the loose files before it, so its errors come after theirs.
- The names given are claimed at once: a file still being copied as "x 2" is not on the disk
  yet, so a second one that wants "x 2" sees it taken and becomes "x 2 2" (without the claim the
  two met at the rename and one failed: the new test catches that). `placed` and `items` keep
  the order asked, whatever order the copies end in.
- Checked: 120 photos with 40 sidecars copied with 8 threads (contents, order, sidecars), the
  name test, TSan and ASan three runs each, 1000 real loose files (identical).

---

## 2026-11-15 — Copy speed (0.8.0): a folder's files copied by several threads

**Done**
- A copied folder is walked on the transfer's thread (folders and links made at once, under
  their own names inside the hidden folder) and its files are handed to copiers: threads of the
  transfer's own, started at the first file, stopped at the end (not the worker pool: thumbnails
  and previews keep theirs). At most 256 files wait for them, so the walk stays a little ahead.
  `TransferRequest::threads` (0 = Nordend's choice, 8 since the evening's measurements) and `nordend-transfer --threads N`
  for measurements.
- Once every file has arrived, the folders are finished from the deepest out (permissions,
  dates; on a move the emptied source folders removed), then the outermost is renamed. A file
  that did not arrive marks its folder and every folder around it incomplete: on a move they
  stay where they were, with it. Cancelling stops the copiers, waits for them, removes the hidden
  folder whole. Progress, errors and the callbacks are taken one at a time (a mutex): the
  callbacks are not thread-safe.
- Checked: the mixed tree copied with 1, 4 and 16 threads, contents and every folder's mode and
  dates equal to the source's; a move of the 10 000 small files between two file systems; TSan
  and ASan on the transfer tests (three runs each) and on a real copy. A new test moves a folder
  between disks with an unreadable file deep inside, with 1 and 8 threads: the other 42 files
  arrive, the file stays with its folders, one clear error.

**Open**
- Measured tonight on the NVMe (it had tired after ~100 GB written that day): threads 2/4/8/16,
  then the default.
- Loose files selected at the top level still go one by one (next: a photo and its sidecars as
  one job, conflict questions still one at a time). Done the same day, entry above.

---

## 2026-11-15 — Copy speed (0.8.0): less work per file, sources never followed

**Done**
- Inside a folder being copied (built under a hidden name, renamed once complete), files, links
  and subfolders are created under their own names at once (`O_CREAT|O_EXCL`): no temporary name
  looked up, no rename. A cancelled copy still leaves nothing (the hidden folder goes whole: a
  new test cancels inside a nested file and checks it, then a whole copy has no hidden name left
  and keeps a nested folder's date). A single file, a merge into a folder that is there and a
  move between disks keep their temporary and `fsync` as before.
- A source file is opened with `O_NOFOLLOW | O_NONBLOCK` and checked with `fstat` against what
  `lstat` saw (regular, same device and inode): replaced meanwhile → "changed while being
  copied". Before, a file swapped for a link between the two calls was followed: checked with an
  `LD_PRELOAD` shim that swaps the file for a link to `/etc/hostname` just before the open (0.7.6
  copied the host name in; now refused, the rest of the folder copied).

**Measured** (benchmarks.md): 10 000 small files into `/home`, warm, 1.30 → 0.96 s; cold
4.13 → 3.78 s; the mixed tree unchanged (large files rule it).

---

## 2026-11-15 — Copy speed (0.8.0), first measurements and the read/write buffer

**Done**
- Measured where copying stands against `cp`, fcp and xcp (benchmarks.md, "Copying"): small
  files are the weak spot (3-4 times fcp, behind `cp`), mixed trees 2 times fcp when warm; cold
  copies of large data are bound by the data disk.
- The read/write fallback (between file systems, where `copy_file_range` answers EXDEV) reads
  128 KiB at a time instead of 1 MiB: the 4 GiB file into `/home` from 6.62 to 5.52 s, level with
  `cp` (5.57). A test copies into `/dev/shm` (its own tmpfs: EXDEV) and checks every byte; the
  fallback had no test before.

**Decisions** (with the author)
- 0.8.0 in three steps, each measured: the buffer (done), less work per file inside a copied
  folder (the folder is already built under a hidden name: its files can be written under their
  own names with `O_EXCL`; the source opened with `O_NOFOLLOW`), then files copied in parallel
  on threads of the transfer's own, not the worker pool. No guarantee lost: a cancelled copy
  leaves nothing visible, folders keep their dates, undo and sidecars stay.
- Copy benchmarks write to `/home` only: the data disk (SPCC SATA, DRAM-less) collapses after
  30-40 GB written in a row (10 s → 60-110 s for the same copy).

**Open**
- Why writes over 128 KiB cost 20 % more into the compressed btrfs: *to be verified*.
- Same-file-system copies on btrfs (reflinks) not measured yet.

---

## 2026-11-15 — Nordend 0.7.6

**Done**
- Release 0.7.6, a patch with small features asked for in issues: programs and AppImages
  started safely, "Allow Running as Program", the "may run" dot (#17); "Show in Folder" through
  org.freedesktop.FileManager1, `nordend --reveal`, the activation token read at start (#16).

**Measured** (after rebuilding as 0.7.6): `nordend` 4.55 / 3.78 MiB stripped, `nordend-preview`
1.15 / 1.03, `nordend-portal` 0.44 / 0.35; `readelf -d` NEEDED 17, 8 and 8; 59 362 + 22 176
lines, 529 test cases.

---

## 2026-11-15 — "Show in Folder": org.freedesktop.FileManager1 (issue #16)

**Done** (0rgl's issue #16, shape agreed on the issue)
- `nordend --reveal PATH...` / `--properties PATH...` (and `--` before paths that start with
  "-"): `Browser::show_items` groups the items by folder in their order, the first folder in the
  tab shown, each other in a tab after it, the items selected (`Folder::expect_names`), a folder
  selected in its parent, a folder that is gone left out; `--properties` shows the info pane with
  "More details".
- The activation token: `take_activation_token()` reads `XDG_ACTIVATION_TOKEN` (else
  `DESKTOP_STARTUP_ID`) at start and unsets both; `ui::Activation::activate` hands it to
  xdg-activation once the first frame is committed (posted after the first draw).
- `portal::FileManager` (`nordend-portal --file-manager1`): ShowFolders, ShowItems and
  ShowItemProperties `(as uris, s startup_id)`; each answers at once, then (posted) starts nordend
  through `platform::Launcher` with `show_arguments` (local `file://` URIs only, `--` before the
  paths) and the token as `XDG_ACTIVATION_TOKEN` and `DESKTOP_STARTUP_ID`; gone after 30 s idle.
  No new binary.
- `core::path_from_uri` (moved from views, which keeps a wrapper): the portal needs it.
- `nordend --set-file-manager` / `--unset-file-manager` (`platform/file_manager_config`): the
  service file in the first data dir's `dbus-1/services`, marked as Nordend's (first line), its
  Exec the `nordend-portal` beside this program (`portal_program()`: libexec for an installed
  bin, else the build tree); another program's file is left alone either way; the owner of the
  bus name now (NameHasOwner, GetConnectionUnixProcessID, `/proc/PID/comm`) and the
  `inode/directory` default are said.
- Tests: `file_manager_test.cpp` (the arguments, the three methods on a private bus with a
  made-up nordend writing its arguments and token, the idle exit, the service file set and unset,
  `path_from_uri`), `show_items` in `tabs_test.cpp`.

**Decisions**
- No tab in an already open window yet: Nordend instances do not talk to each other (later).
- The service file only in the user's data dir, on request; never in `/usr/share`.
- `--set-file-manager` does not change `inode/directory`: it says so, `nordend-setup configure`
  does it.

**Tested by the author** (Umbriel, nothing else owning the name): `--set-file-manager` wrote the
file and said nothing more (no other owner, folders already Nordend's); `nordend --reveal`; the
three methods through `gdbus call` (one item, two folders in two tabs, the properties' details,
a folder); the service still there within 30 s; "all works", Firefox's "Show in Folder"
included as he reported.

---

## 2026-11-15 — The "may run" dot (issue #17, the author's idea)

**Done**
- `Folder::type_runs` (a regular file of a type that runs: `application/x-executable` and its
  subclasses, `x-sharedlib`, or not known yet) and `Folder::runs_as_program` (that, and `u+x`,
  never in the trash); `Browser::running_targets` uses `type_runs` too.
- `draw_run_mark` (`draw_helpers`): a dot at the icon's bottom right, a quarter of itself inside
  the corner, 32 % of the icon clamped to 6-12 px, ringed 1.5 px in the colour under it; the
  theme's primary, the icon's colour on a filled (selected) row. Drawn in the columns, the
  details and the grid (icons only: programs have no thumbnails).
- The info pane: "Runs as program: Yes/No" for a file of a type that runs.
- It follows the bit live (inotify's `IN_ATTRIB` reloads the entry): Allow, Stop and Ctrl+Z
  show it at once.

**Decisions** (with the author)
- "May run", not "running": Nordend does not follow the programs it starts.
- A dot or nothing, never red against green (about 8 % of men tell them apart badly), and the
  same said in words in the info pane.
- Only on types that run: files from a FAT stick (all 0777) would otherwise all wear one; no dot
  on folders (their execute bit means "can be entered").

**Tested by the author** (Umbriel): the dot on a script with its bit, none on the AppImage
without it nor on a text file with 755; Allow showed it at once, Ctrl+Z and Ctrl+Shift+Z took it
away and back; the same in the grid and the columns; "Runs as program" in the info pane.

---

## 2026-11-15 — Programs: allowed to run, and started (issue #17)

**Done** (Evergaster's issue #17, shape agreed on the issue, safety first)
- `fs::Entry::mode`: the permission bits, read with the rest of the entry (a link: its target's).
- `fs/permissions`: `running_mode` (`u+x` to allow, `a-x` to stop, other bits kept),
  `set_running` (regular files only, through links as chmod, the changes and errors listed),
  `restore_modes` (undo and redo, a file changed since left alone and named).
- The context menu and the command palette: "Allow Running as Program" / "Stop Running as
  Program" (`Browser::running_targets`): offered when a file may run already, or every target is
  of a type that runs (`application/x-executable` and its subclasses: AppImages, sh, fish,
  python, perl, ruby, lua, js…, `x-sharedlib`) or not known yet; never with a folder, in the
  trash or the file chooser. On a worker; recorded as `FileOperation::Kind::permissions`
  (Ctrl+Z, Ctrl+Shift+Z): "“Tool.AppImage” can run as a program".
- `platform/program`: `is_elf_program` (our minimal ELF header reader: EXEC, or DYN with a
  PT_INTERP program header = a PIE; a shared library, an object, a core are not; 512 headers at
  most, every read bounded), `check_program` (that, `access(X_OK)`, `fstatvfs` `ST_NOEXEC`).
- `Opener::open`: before looking for an application, a file whose type may be a program
  (`may_be_program`: x-executable or x-sharedlib by name, then content) and that is an ELF
  program starts by itself in its folder ("Starting Tool.AppImage…"), with an activation token;
  without its execute bit it is not started: `set_ask_to_run` hands it to the Browser's card
  ("Allow “Tool.AppImage” to run?" — "Allow and Run"), and `allow_and_run` gives it `u+x` and
  starts it; on a `noexec` disk it is reported. `[open] programs = false` turns it all off,
  live.
- Tests: `permissions_test.cpp`, `program_test.cpp` (made-up ELF headers, a copy of `true(1)` run
  for real, never the test binary; asked, allowed, a program named `invoice.pdf` never started,
  a script never run, programs off), the menu and the card in `context_menu_test.cpp`, the
  config key.

**Decisions** (with the author: "la sicurezza al primo posto, sempre")
- A program is started only when its type says so: an ELF renamed `invoice.pdf` with its bit
  set opens as a PDF, never runs (added while writing it, beyond the shape on the issue).
- Scripts never start on Enter, even with their bit set; no automatic running anywhere; `noexec`
  respected; no sandbox for other people's programs (a weak cage would only look safe).
- The undo of "Allow and Run" is not recorded: the program has started by then.
- The info pane stays read-only.

**Tested by the author** (Umbriel, a copy of foot named `Foot-test-x86_64.AppImage`): Enter asked,
Escape ran nothing, Allow and Run started it, Enter again started it at once; Stop Running from the
menu, Ctrl+Z, the palette entry; `invoice.pdf` (foot inside) opened in zathura and never ran;
`test.sh` with its bit opened in Helix and never ran; `[open] programs = false` gave "No
application opens application/vnd.appimage".

---

## 2026-11-15 — Nordend 0.7.5

**Done**
- Release 0.7.5, a minor: the text size (`[font] size`, #15), actions of your own (`[[action]]`,
  #14), a folder's size in the info pane and the size of several selected.

**Measured** (after rebuilding as 0.7.5): `nordend` 4.43 / 3.68 MiB stripped, `nordend-preview`
1.15 / 1.03, `nordend-portal` 0.36 / 0.29; `readelf -d` NEEDED 17, 8 and 8; 58 139 + 21 489
lines, 514 test cases.

---

## 2026-11-15 — The size of several selected (0.7.5)

**Done**
- Several entries selected with at least one folder: the info pane adds them all up as it does
  one folder (`InfoPane::measure` takes the roots and a key: the folder and the names selected),
  one `Measurer` for all, so a file hard-linked from two of them counts once. "Size" replaces
  "Size of the files"; files only keep their listed sizes, at once, no worker.
- The pane test covers two folders, then a file added to them, then files only.

**Tested by the author** (Umbriel): two folders, a file added to them, files only, back to one folder.

---

## 2026-11-15 — A folder's size in the info pane (0.7.5)

**Done**
- `fs::measure` / `fs::Measurer` (`fs/measure.{hpp,cpp}`): adds up a tree without recursion (one
  open folder per level): files, folders, others, bytes (`st_size`, a hard link once), folders
  unreadable and not entered; progress told at most every 150 ms, polled every 256 entries;
  cancelled between entries. Options: one file system (on), a depth of 64, remote file systems
  skipped, a root link followed. `plan_erase` and `run_erase` count with it (everything: other
  file systems, any depth, no link followed, as before); erase's own `Counter` is gone.
- `fs::is_remote`: `statfs`'s type (NFS, SMB, CIFS, SMB2, 9P, Ceph, AFS, Coda, NCP) and FUSE
  unless the mount is `fuseblk` (from `/proc/self/mountinfo`, by the device's major:minor).
- The info pane (`InfoPane::measure`): a single folder selected and the cursor resting on it for
  250 ms (`kMeasureDelay`, a loop timer) starts the count on the worker pool (`nearby`, streaming):
  "Counting… 1.2 GB" while it grows, then "Size" ("at least" when something was left out) and
  "Contains" (files, folders under it). Another entry, a file or several selected cancel it; the
  key is the path and its mtime. `InfoPane` takes the `EventLoop`; its `loading()` includes the
  count (snapshots wait for it).
- `nordend-bench-size [--runs N] DIR...`.
- Tests: `measure_test.cpp` (8: links, hard links across trees, depth, unreadable, cancel,
  progress, a file root, the remote decision) and an info pane test (no count before the delay,
  a count cancelled by moving, the sum, a file stops it), through `ui::Offscreen`.

**Decisions** (proposed and agreed on 2026-11-15)
- Only for a single selected folder in this step (several selected came the same day, above);
  the folder shown with nothing selected shows its items. No cache: a folder is counted again when the
  cursor comes back.
- The files' own sizes (as Nautilus and the rows), not the blocks on disk: btrfs reflinks and
  compression count in full.
- Network and FUSE folders are not counted at all, not even with a time limit: a stuck server
  would hold a worker. NTFS/exFAT disks through `fuseblk` are local.
- btrfs subvolumes have their own device number, so `/home` is not entered when `/` is counted,
  as `du -x` does; the size then says "at least".

**Measured**: see `docs/benchmarks.md`, "A folder's size".

**Tested by the author** (Umbriel): Size and Contains on Documents (the bytes `find` sums), no
count while holding Down, files and two folders selected as before, "at least" on `/home` from
`/`, DATA (264.6 GB), the permanent delete card still counting.

**Open**
- `statfs` on a stuck network mount itself may block the worker that asks (as the item count of
  `read_info` already may); the real answer comes with network shares (0.10.0).

---

## 2026-11-14 — Actions of your own in the context menu (0.7.5, issue #14)

**Done**
- `[[action]]` in `config.toml` (0rgl's issue #14, Thunar's custom actions): `name`, `exec`,
  `kinds`, `patterns`, `mime`, `min`, `max`, `background`, `submenu`, `terminal`. Shown after
  Open With when every selected entry fits (a mixed selection never sends a command files it was
  not meant for); those of one submenu grouped where the first is; on the empty space the ones
  with `background`, run on the folder shown. Never in the trash or the file chooser. Followed
  live.
- `exec` as a line: the Exec quoting (`core::split_command_line`, moved from
  `platform::split_exec`, which calls it) and codes `%f %F %u %U %d %%`; as a list: the words as
  written, a code only as a whole word, so a `sh -c` script's text never receives a path. No
  shell of Nordend's own. `platform::expand_action` shares `expand_exec`'s expansion
  (`expand_words`), with `%d` the folder shown.
- `views::action_fits`: kinds, how many, then patterns (`fnmatch` with `FNM_CASEFOLD`, the whole
  name: `*.tar.gz` is not `*.gz`; hidden names too) or types (`MimeDatabase::is_a`); in `views`,
  which does not link `platform`.
- `Opener::run_action`: the program from the same PATH as applications, in the terminal when
  asked, started as applications are (activation token, a failing exit within 2 s reported);
  "Extract Here: photos.zip…" in the status bar.
- The config: an action with any problem (a key misspelt included: a filter lost would offer
  the command for everything) is left out, said after its problems; `--check-config` reports
  them. `nordend-snapshot --actions CONFIG`.
- Tests: the keys and every problem, `expand_action`, `action_fits`, the menu (ids, groups,
  separators, mixed selections, the empty space, taken away), `run_action` with scripts
  (arguments, folder, missing program, quick failure, terminal).

**Decisions**
- First version without `mime` wildcards, Ctrl+K entries, keyboard shortcuts and icons (our menu
  has none: `icon` is an unknown key), as agreed on #14.
- The menu uses the types known when it opens (the name's, or a sniffed one): an extension-less
  file not sniffed yet does not fit a `mime` filter on the first click; patterns always work.

**Tested by the author** (Umbriel): Extract Here on a `.tar.gz` (GNU tar), a Tools submenu,
Copy Paths through `wl-copy` with a file and a folder selected, Read It in foot, Folder Size on
the empty space, Broken reported in the status bar, nothing in the trash; a misspelt key reported
by `--check-config` and the action gone live.

---

## 2026-11-14 — The text size in config.toml (0.7.5, issue #15)

**Done**
- `[font] size` (logical pixels, 8 to 32, decimals allowed, 13 by default): the usual text size;
  the whole interface follows it in proportion. Asked by 0rgl in #15 (a 4K monitor at scale 1).
- One factor in one place, `size / 13`, as a zoom of the window's content: `Window::set_zoom`
  draws the content with the renderer's scale × zoom (`Renderer::set_zoom`) in bounds 1/zoom as
  large, so every view, text, row, padding, icon, the sidebar and Quick Look grow together and
  the glyphs are rasterized at their real size (sharp, as at a fractional scale). The frame's
  margin, corners and shadow keep the output's scale. The window's minimum size grows with it.
- `ui::ContentMap` turns surface positions into content positions and back (the frame's margin,
  then the zoom): pointer events (position and touchpad scroll; wheel notches stay notches),
  drops, the resize band, the compositor's window menu. `content_offset()` is gone.
- Followed live: a change in `config.toml` redraws at the new size.
- `nordend-snapshot --font-size PX`.
- The `"Inter:size=11"` example in `config.hpp` is gone: a size in the fontconfig pattern only
  picks the face, the text is drawn at Nordend's sizes.
- Tests: the key (range, decimals, wrong types), `ContentMap`, and the renderer's zoom (the
  content twice as large, the frame's pixels the very same).

**Decisions**
- A zoom of the whole content rather than the ~144 size constants of the views one by one: no
  view changes, nothing left at the old size in a corner, icons in proportion with the text.
  At 13 the zoom is 1 and every path is the one before.

**Tested by the author** (Umbriel, 2560x1440 at scale 1): `size = 16` applied live to the whole
interface, the frame and shadow unchanged; clicks, rubber band, drag, wheel and touchpad scroll,
Ctrl+K, the context menu, F1, Quick Look on a photo and on a `.cpp`, the window menu where it was
asked, resizing from the edge; `size = 40` reported by `--check-config` and the default kept;
`size = 11` smaller and sharp; the file chooser over Firefox at the same size.

---

## 2026-11-14 — Nordend 0.7.4

**Done**
- Release 0.7.4: the small fixes below (the developer tools' options, the compositor hang-up
  logged as `info`), a patch release.

**Measured** (after rebuilding as 0.7.4): `nordend` 4.34 / 3.61 MiB stripped, `nordend-preview`
1.15 / 1.03, `nordend-portal` 0.36 / 0.29; `readelf -d` NEEDED 17, 8 and 8; 56 985 + 20 807
lines, 493 test cases.

---

## 2026-11-14 — Small fixes for 0.7.4

**Done**
- `nordend-snapshot --help` and `nordend-decode --help` (or `-h`) print their usage on stdout and
  exit 0; an unknown option is refused with the usage (exit 2) instead of being taken for the
  output file (the snapshot once wrote a PPM called "--help") or for a picture (the decoder
  crashed: `file_size` threw on a missing file, now a plain failure line).
- `nordend-decode` sends every raw `load()` recognises through it, not only those with the TIFF
  magic: ORF, RW2, RAF, CR3 show their preview ("camera raw, its preview"), X3F/CRW/MRW say
  Nordend has no reader; before, they were "unknown".
- The compositor going away (an ordinary logout) is logged as `info`, not as an error; a
  protocol error (`EPROTO`) stays an error.
- Tests: `tools_test.cpp` (4) runs both tools in a temporary folder: `--help`, an unknown
  option, a missing file, a cut ORF header.

**Decisions**
- The devlog entry of 0.7.0 said Umbriel offers no `zxdg_importer_v2`: wrong. Umbriel has
  offered it all along (`WAYLAND_DEBUG=1 wl-paste -l` lists `zxdg_importer_v2` and
  `xdg_wm_dialog_v1`), and attaches a modal dialog parented through xdg-foreign to its parent
  (`[general] attach_modal_dialogs`, on by default). Tested by the author on Umbriel with Firefox
  (`NORDEND_LOG=debug`: "a parent", "pick: over the application's window"): the picker covers
  Firefox's tile like a dialog; Super+T floats it. No Umbriel bug to report.

---

## 2026-11-14 — A film at the top of the README

**Done**
- `nordend-snapshot --record SCRIPT --frames DIR`: after the keys, a short film; SCRIPT is
  comma-separated steps (a key, `type=TEXT` for a word in one frame, `wait=MS`); a frame every
  1/30 s of real time (animations as on screen, workers' results between frames), written as
  PPMs; `write_ppm` now writes a frame in one call (30 a second, 0 late at 1280x720).
- `docs/images/readme-demo.webp`: 15.2 s, 1280x720, 2.33 MB (animated WebP, ffmpeg
  `libwebp_anim` quality 85): the author's Olympus raws from Valle Antrona in the columns, the
  grid and Quick Look; the command palette to the details; Quick Look on a long C++ file; the
  shortcuts card; in the author's Noctalia colours (`--gtk ~/.config/gtk-4.0/gtk.css`), a demo
  home in the scratchpad (no bookmarks of his). It replaces every screenshot in the README; the
  six `readme-*.webp` screenshots are removed.

**Measured**
- The same film at quality 75, 20 fps, in the default dark palette: 0.56 MB; the light theme
  and the code page compress worse (2.33 MB at quality 85, 30 fps).

---

## 2026-11-14 — Nordend 0.7.3

**Done**
- Release 0.7.3: the draggable scrollbars and the scrolling shortcuts card (below), a patch
  release as the fix of an issue.

**Measured** (after rebuilding as 0.7.3): `nordend` 4.34 / 3.61 MiB stripped, `nordend-preview`
1.15 / 1.03, `nordend-portal` 0.36 / 0.29; `readelf -d` NEEDED 17, 8 and 8; 56 900 + 20 700
lines, 489 test cases.

---

## 2026-11-14 — Scrollbars to drag; the shortcuts card scrolls (#12)

**Done**
- `views::ScrollBar` (`scroll_bar.{hpp,cpp}`): one scrollbar for a `ui::Scroller` along one
  axis, replacing the six copies of the drawing code (columns, the columns' strip, grid,
  details, Quick Look's text both ways). 4 px at rest, 8 px under the pointer or while dragged
  (and a stronger colour); the pointer finds it 14 px in from the edge. A press on the thumb
  drags it, held where it was taken (`jump_to` at every motion); a press on the track glides so
  the thumb's middle comes under the pointer, and the drag goes on from there.
- The views offer a left press to their bars after their edges (a column's divider, the info
  pane's edge) and before the entries; `hit()` says nothing over a bar, so the Browser starts no
  rubber band and no file drag there; rows are not hovered under a bar. The bars of the columns
  and the file views sit 5 px in from the edge, clear of the 4 px edge grabs.
- The shortcuts card (#12, from llego): in a window too low for every group, the groups scroll
  under the title with the wheel, the touchpad, Up/Down (66 px), Page Up/Down, Home/End and a
  scrollbar; it opens at the top; a press on its scrollbar keeps it open, anywhere else still
  closes it.
- Tests (489): the bar's geometry, reach, widening, thumb and track drags, the horizontal axis;
  the details' bar dragged through the Browser without selecting; the shortcuts card in a
  400 px window by keys, wheel and scrollbar (offscreen).

**Decisions**
- The bar widens at once, without an animation: nothing new to keep drawing for.

**Tested by the author** (2026-11-14): the bars widen and drag in columns, grid, details, the
columns' strip and Quick Look's text both ways; a click on the track; the shortcuts card in a
low window by wheel, keys and its bar; the dividers and the info pane's edge as before.

---

## 2026-11-14 — Nordend 0.7.2

**Done**
- Release 0.7.2: nordend-setup (below). The README's install opens with it ("download, read,
  run", the script fetched from the tag); "From source", "Then" and the file chooser point to
  it.
- CI `setup.yml` green on all five distributions (4-6 minutes a job, two builds each): install
  from a container with only git, check, update, uninstall with all 11 files gone. The first
  run failed in the workflow's own check (it looked in `/root`; GitHub's containers have
  `HOME=/github/home`), fixed in `e902bb0`.
- The `distro-check` branch and its `distros.yml` removed: `setup.yml` does their work.

**Decisions**
- The Arch VM and a PKGBUILD wait (packages for other distributions later); the author moves
  his own Void to nordend-setup in `~/.local` from 0.7.2, so it is tried every day.

---

## 2026-11-14 — nordend-setup (ROADMAP 4¼)

**Done**
- `scripts/nordend-setup`: one POSIX sh script (shellcheck clean; tried under dash and
  `bash --posix`) with `install`, `update`, `check`, `configure`, `status`, `uninstall`, and a
  guided menu without a command. Options `--yes`, `--dry-run`, `--no-color`, `--prefix DIR`,
  `--ref REF` (a branch or tag instead of the newest release, for testing); `NORDEND_SETUP_REPO`
  and `NORDEND_SETUP_OS_RELEASE` point it at a local repository and another os-release, for
  testing.
- The system: os-release read with sed (never sourced); package manager from `ID` then
  `ID_LIKE`; releases known too old stopped with the reason (Ubuntu before 26.04, and its
  derivatives on focal/jammy/noble such as Mint 22: sdbus-c++ 1.x; Debian before 13: GCC 12);
  checks for GCC 13+ (clang 21+, older clang warned, not stopped), CMake 3.20+, Ninja, Git,
  pkg-config and the 17 modules with sdbus-c++ 2.1+; the install command for what is missing,
  zypper's `pkgconfig(...)` names quoted so the line pastes; pacman with `-Syu`.
- `status`: every `nordend` on PATH by its real path (`/bin` → `/usr/bin` once), its version
  and who installed it (any package database present, Nix, nordend-setup or by hand); a
  different version further down PATH is warned about; the file chooser and the folder opener.
- `install`: stops when a package or Nix installed Nordend; the newest release by
  `git ls-remote --tags` (0.7.2 and newer); `git clone --depth 1 --branch vX.Y.Z` over HTTPS
  into `~/.cache/nordend-setup`, CMake Release build, `cmake --install --strip` into
  `/usr/local` (recommended) or `~/.local`; `nordend.portal` copied to `/usr/share` on request;
  `PREFIX/share/nordend/install-record` (version, ref, commit, source, prefix, portal, date) and
  `installed-files`; the cache emptied. sudo only where the folder is not the user's, asked once
  per run, every command shown.
- `uninstall` removes only the listed files under the prefix and the portal file its record
  names, then Nordend's empty folders; settings first (below).
- `configure`: `nordend --set-file-chooser`, or `--unset-file-chooser` for every
  `*-portals.conf` of the user that names Nordend (each with its desktop); folders through
  `xdg-mime`, the opener before kept in `~/.local/state/nordend-setup/settings` and given back;
  where to set a key, by desktop. `install` offers it at the end; refused through sudo.
- `check` and `update`: the installed version from the record against the newest tag;
  `update` builds it with the same prefix and portal choice and removes the files the new
  version no longer has. The script runs from a copy of itself in `/tmp`, so `update` can
  replace it.
- CMake: `NORDEND_INSTALL_SETUP` (off; on only for nordend-setup's builds) installs the script
  beside `nordend`; the D-Bus service file, written by `install(CODE)`, now goes into
  `install_manifest.txt` too (it was missing, so removing by the manifest left it).
- CI `.github/workflows/setup.yml`: shellcheck, and on Debian 13, Ubuntu 26.04, Fedora 43, Arch
  and Tumbleweed (containers with only git): install with `--yes` from this commit, status,
  check, update, uninstall, and every listed file gone; weekly too.

**Measured**
- CMake 4.2's `cmake --install` unlinks a file before writing it (strace), so a running script
  would survive; older CMake not checked: hence the copy.
- Install in the Void VM (6 vCPUs), clone to installed: 135 s.

**Decisions**
- Source by `git clone` of the tag over HTTPS (TLS and git's hashes; the commit in the record);
  signed tags maybe later. Default prefix `/usr/local`, `nordend.portal` in `/usr/share`.
- A Nordend from a package is the package manager's: nordend-setup stops rather than installing
  a second copy.

**Tested by the author** (Void VM, Plasma): `status`, the colours, the menu; install into
`/usr/local` and uninstall from the menu; the file chooser from `/usr/local` with Firefox;
`configure` (folders to Nordend and back to Dolphin); `check` and `update` from 0.7.2 to 0.7.3
(made-up tags in a local repository).

**Open**
- Not tried by hand yet on the other distributions (the Arch VM is next, 4¼f).
- xdg-mime prints "qtpaths: not found" on Void's Plasma 6: its own noise, the change is made.

---

## 2026-11-14 — Building on other distributions (toward nordend-setup, ROADMAP 4¼)

**Measured** (a CI workflow on the `distro-check` branch: each distribution's own packages,
Release build without tests, `nordend --version`)

| Distribution | Compiler | sdbus-c++ | wayland-protocols | Result |
|---|---|---|---|---|
| Debian 13 | GCC 14.2 | 2.1.0 | 1.44 | builds |
| Ubuntu 26.04 LTS | GCC 15.2 | 2.2.1 | 1.47 | builds |
| Fedora 43 | GCC 15.3 | 2.1.0 | 1.49 | builds |
| Arch | GCC 16.2 | 2.3.1 | 1.50 | builds |
| openSUSE Tumbleweed | GCC 16.2 | 2.3.1 | 1.50 | builds |
| Ubuntu 24.04 LTS | GCC 13.3 | 1.4.0 | 1.45 | no: sdbus-c++ 1.x |

No compiler warning on any of them. Nordend needs GCC 13 (`std::format`) and sdbus-c++ 2.1;
Ubuntu 24.04 (and Mint 22) is left out (the author's call): nordend-setup will say so.
Packages: by name with apt and pacman; by pkg-config name (`'pkgconfig(egl)'`) with dnf and
zypper, plus `Mesa-libGLESv3-devel` on openSUSE (its `glesv2` brings no GLES 3 headers).

**Fixed** (found by those builds)
- `wl_pointer_listener` has a `warp` member only from libwayland 1.25 (Debian 13 and Ubuntu
  26.04 have 1.23 and 1.24): set only when the header knows it. We bind `wl_seat` v8, so the
  event (v11) is never sent.
- Landlock's ABI 5 and 6 (`LANDLOCK_ACCESS_FS_IOCTL_DEV`, the `scoped` field) are only in kernel
  headers from 6.10 and 6.12 (Ubuntu 24.04 has 6.8's): the ruleset and those rights are now
  Nordend's own, with the kernel's ABI values, checked against the headers wherever they have
  them. A first try also checked the struct's size: newer headers (Fedora 43, Arch, openSUSE)
  make it 48 bytes, so that check broke their builds; a kernel takes a shorter struct, so only
  the fields' offsets are checked now. Which rights a kernel takes is still asked at run time.

---

## 2026-11-14 — Nordend 0.7.1

A patch release: Quick Look of an ORF from 144 to 110 ms on screen (median about 102) (the scaler rewritten,
portraits fitted), and issue #10 (bookmarks renamed, pointed elsewhere, reordered). CMake
version, README (badge, note, At a glance, install note, Versions, What's next, the "Light"
figure) and features say so. At a glance: nordend 4.33 MB / 3.61 stripped, the helper 1.15 /
1.03, `nordend-portal` 0.36 / 0.29, `readelf -d` NEEDED 17, 8 and 8, 56 400 + 20 300 lines, 482
tests (doctest: 481 passed + 1 skipped); memory not re-measured. Engine protocol still 4; the
scaler is no parser, so no fuzz run.

---

## 2026-11-14 — Bookmarks renamed, pointed elsewhere and reordered (issue #10)

**Tested by the author** (2026-11-14, `build/nordend`, his own GTK bookmarks backed up first):
the menu (Move Up dimmed on the first, Move Down on the last), Rename… and F2 (Enter, Escape, an
empty name giving the folder's back, a click in the view keeping the name), Alt+↑/↓ with the
cursor following, F2 off a bookmark doing nothing, Choose Folder… (a folder chosen; Escape
changing nothing); the result seen in another program's chooser.

**Done**
- `fs::rename_bookmark` (the URI kept byte for byte, the label after it; empty or the folder's
  own name: none; newlines and tabs made spaces), `fs::repoint_bookmark` (the URI as GLib writes
  it, the label and place kept), `fs::move_bookmark` (swapped with the shown bookmark before or
  after; `sftp://` and blank lines stay put). Every other line unchanged.
- The Browser's bookmark queue (`BookmarkChange`) takes rename, repoint and move: one change at
  a time on a worker, written atomically. A repoint to a folder with a bookmark already, or to
  something not a folder, is refused with the add's messages; the sidebar's cursor follows a
  repointed bookmark (`Sidebar::set_cursor_to`), and a moved one by its path as before.
- The bookmark's menu: Rename…, Choose Folder… (only with a folder chooser), Move Up, Move Down
  (dimmed at the ends), Remove from Sidebar.
- `Sidebar`: a `ui::TextField` on the bookmark's row (`start_rename`, `rename_key`,
  `rename_pointer`, `paste`), drawn on a quiet row instead of the cursor's colour; `edit_key`:
  F2 and Alt+↑/↓ while the keyboard is in the sidebar, taken even off a bookmark so they never
  reach the view (F2 is the view's rename there; Alt+↑ the parent folder, but only in the
  views). The shortcuts table lists both for the sidebar (F1, the command palette).
- Choose Folder…: `Browser::set_folder_chooser`, which `main` sets (not in a picker) to run this
  very program, `nordend --pick --folders --title "Choose Folder" START`, one at a time.
  `platform::ProgramOutput` is `portal::Picker`'s process code moved out unchanged (spawn with
  stdout on a pipe, pidfd, SIGTERM then SIGKILL after 3 s, done(output, status)); the portal's
  `Picker` now wraps it, and its tests pass as before.
- Tests (482): the three bookmark edits (labels with spaces and non-ASCII, no final newline,
  remote lines kept, ends refused), the Browser (F2, paste, Enter, Escape, Alt+arrows and the
  cursor, F2 off a bookmark, repoint and its refusals, an empty label), the menu with and
  without a folder chooser, Choose Folder… through a fake chooser; the old "F2 in the sidebar
  does nothing" test now expects the key taken and still no view rename.

**Open**
- The Choose Folder window is not set over Nordend's (that needs exporting our window through
  xdg-foreign); dragging a bookmark to reorder it.

---

## 2026-11-14 — Quick Look of an ORF: where the time went, a faster scaler, portraits fitted

**Tested by the author** (2026-11-14, on screen, Umbriel, `build/nordend` with
`NORDEND_LOG=trace`): before, `_4230010.ORF` 144.1 ms with its stages traced; after, a full-screen
window, 18 photos by Space and the arrows: every one upright and sharp, 80.1-116.8 ms (median
about 102), `_4230010.ORF` 109.5 ms.

**Measured** (details and method in benchmarks.md, "Quick Look of an ORF, stage by stage")
- Before, on screen: preview 1.4, decode 45.2, **scale 38.8**, turn 7.3, memfd 5.7 (helper 98.4),
  pixels copied 10.3, waited to be drawn 12.9, **uploaded 13.5**, shown 2.2. Neither the queue
  (0.0) nor the neighbours (offscreen, with and without) cost anything measurable.
- The scaler built without hardening: 33 ms instead of 44 (`_GLIBCXX_ASSERTIONS` in its indexed
  loops).
- The 2026-11-07 "1920x1440 ORF in 64 ms" was a landscape photo with scale and turn counted in
  "decode": not comparable.

**Done**
- Trace timings, kept: `picture::Loaded::Stages` (filled by `image::load`), written by
  `nordend-preview` on stderr with `NORDEND_LOG=trace`; `Helpers::run` logs the wait for a helper,
  the round trip and the reading at trace; Quick Look writes one debug line when the frame with a
  sharp picture is shown (`QuickLook::frame_shown`, from the window's frame callback, now hooked
  whenever debug is on), stage by stage; a neighbour made in advance says only that it was ready.
  `NORDEND_QUICK_LOOK_NEIGHBOURS=0` leaves the neighbours out, for measurements.
- `picture::scale_to_fit` rewritten for speed, same bytes: `Taps` (one table of weights),
  pointer loops, SSE2 for a pixel's four channels and for the final conversion (with the plain
  loops on other processors), opaque halving by `(s + 2) / 4`. 3200x2400 to 1920x1440 43.7 ->
  20.8 ms; thumbnails 20.5 -> 12-14 ms.
- `image::load` turns the box with the picture: orientations 5-8 are scaled into the box's
  height by width, so the upright picture fits it (a portrait ORF was made 1440x1920 for a
  2560x1440 box, now 1080x1440).
- Tests (478): `tests/scale_test.cpp` (the old scaler kept as the reference, 18 cases, opaque and
  not, halving and plain area, byte for byte), a quarter-turned JPEG fitting its box upright.

**Open**
- On screen it is about the 100 ms target, not under it every time. Left for later: uploading
  on arrival (0-16 ms waiting for the next draw), uploading from the memfd without a copy (about
  5 ms), scaling straight into the memfd.
- `nordend-decode` crashes on `--help` (an unknown file name thrown out of `file_size`), and says
  "unknown" for an ORF although its comment says raw files show their preview: a development
  tool's slips, to fix.
- A portrait DNG is developed into the box as stored before `load` turns it; the final scale now
  fits it, but the development may make more pixels than needed (*to be verified*).

---

## 2026-11-14 — Nordend 0.7.0

A minor release with ROADMAP step 4: Nordend as the file chooser of other applications
(`nordend-portal` + `nordend --pick`: opening, folders, filters, saving, choices, the parent
window through xdg-foreign; `nordend --set-file-chooser`). CMake version, README (badges, note,
Features, At a glance, install note, Versions, What's next) and features say so. At a glance:
nordend 4.26 MB / 3.55 stripped, the helper 1.15 / 1.03, `nordend-portal` 0.35 / 0.28,
`readelf -d` NEEDED 17, 8 and 8, 55 600 + 19 900 lines, 476 tests (doctest: 475 passed + 1
skipped); memory not re-measured (nothing new at start). Engine protocol still 4; no file
format parser added in step 4, so no fuzz run.

---

## 2026-11-14 — The chooser on GNOME and Plasma, and `--set-file-chooser` (ROADMAP 4, 4d)

**Tested by the author** (2026-11-14, VM `nordend-void`, Nordend installed under `/usr`, the
user's `<desktop>-portals.conf` naming it): on GNOME, zenity (one file; several with two filters
and a starting folder), gnome-text-editor (the chooser over its window and staying there,
Escape, Cancel, the editor killed under an open chooser closes it, Save and Save As over an
existing file with the question), Firefox (Open File, Save Page, a site's upload button), kate
through `QT_QPA_PLATFORMTHEME=xdgdesktopportal` (open, save); on Plasma, kate (Plasma's colours,
the chooser over kate, Escape, replacing a file) and zenity's save. Then `--set-file-chooser` and
`--unset-file-chooser` on the host against a scratch `XDG_CONFIG_HOME`: the desktop's file
copied, "already", another chooser's line commented and brought back exactly, "not the file
chooser", the warning about `nordend.portal`.

**Measured / verified**
- xdg-desktop-portal 1.22.1 (GNOME and Plasma, `--verbose`): a `<desktop>-portals.conf` in
  `~/.config` does **not** replace the system one. The interfaces it names come from it
  ("interface specific config"), every other one from the desktop's file ("default config").
  The man page says nothing of it, and older versions (1.18 in Ubuntu 24.04) may read one file
  only: so a new file starts as a copy of the desktop's.
- xdg-desktop-portal looks for `.portal` files only in its datadir
  (`/usr/share/xdg-desktop-portal/portals`) or `$XDG_DESKTOP_PORTAL_DIR` (strings of the
  binary): an install in `~/.local` or `/usr/local` cannot be chosen.
- Seen on the bus with `dbus-monitor`, the applications' own, not ours: Firefox proposes
  `features.md.md` for a local `features.md`; zenity's save sends only `current_name` (no folder,
  so the chooser opens where it was last); kate's filters include "Unknown" and "All Files "
  with a trailing space.

**Done**
- `platform::portal_config`: `names_nordend`, `with_file_chooser` (our line first in
  `[preferred]`, the group added when missing, another `FileChooser` line kept as a
  `# Replaced by nordend --set-file-chooser:` comment), `without_file_chooser` (the exact
  reverse); `set_file_chooser` edits the first of xdg-desktop-portal's names that exists in the
  user's folder (each desktop of `XDG_CURRENT_DESKTOP`, then `portals.conf`), else writes
  `<desktop>-portals.conf` from the system file it would read (`XDG_CONFIG_DIRS`, `/etc`,
  `XDG_DATA_HOME`, `XDG_DATA_DIRS`, `/usr/share`) under a two-line header; warns when
  `nordend.portal` is missing. `unset_file_chooser` removes a file it wrote that is still the
  desktop's copy, else writes the rest back. Duplicate keys: the last counts, as GKeyFile reads.
- `nordend --set-file-chooser` / `--unset-file-chooser` (exit 1 on a file that cannot be read
  or written). README: "As the file chooser of other applications"; features: the chooser's
  section.
- Tests (476): the line added, replaced and brought back, the group added, only `[preferred]`'s
  last line counting, the copy made and removed, a changed copy kept, the user's own
  `portals.conf` edited in place and never removed, the warning.

**Open**
- Flatpak applications not tried (none in the VM). Older xdg-desktop-portal versions not tried.

---

## 2026-11-13 — Saving through the chooser (ROADMAP 4c)

**Tested by the author** (2026-11-13, `~/.local`, Umbriel): `--save` with the stem selected,
replace asked and answered both ways, Tab and the name lent by the cursor, New Folder, the
choices (`choice:enc=latin1`, `choice:bom=true`), several files with one question; then zenity
(`GDK_DEBUG=portals`) and Firefox's Ctrl+S through the portal started by hand, reported working.

**Done**
- `SaveFile` and `SaveFiles` are real: async like `OpenFile` (one `start()` for the three), the
  picker saving. `save_file_request`: `current_name`, else `current_file`'s name, proposed (a
  path in it keeps its last part: `../../etc/passwd` → `passwd`); `current_file`'s folder unless
  `current_folder` says another. `save_files_request`: the names of `files` (`aay`, each cut to
  its last part; empty, `.`, `..` left out). The application writes the files: we answer URIs.
- `choices` (`a(ssa(ss)s)`) for the three methods, both ways: `--choice ID LABEL DEFAULT` with
  `--option ID LABEL` after it to the picker, `choice:ID=VALUE` back, answered as `a(ss)` with
  only the application's own ids.
- `PickBar` rewritten: at the left the name field (`ui::TextField`, the stem selected so typing
  keeps the extension, its own keyboard; Tab goes to the view and back; a click in the view
  takes the keyboard there; Ctrl+V pastes the first line), then items (the filter, the choices:
  a list "Encoding: UTF-8" or a checkbox) whose room comes first, the field giving way down to
  120 px; at the right New Folder (saving only), Cancel, the application's word ("Save").
- Saving in the Browser (`Pick::save`, `Pick::name`, `Pick::files`): Enter or Save puts the name
  into the folder shown; a folder's name opens it; an existing name asks "Replace “a.jpg”?"
  (`ConfirmDialog` takes a note line now: "The application writes its file over it."); empty,
  `.`, `..` and `/` refused with a word; nothing saved in the trash. Enter on a file in the view
  saves over it (after asking); a file the cursor moves to inside the same folder lends its
  name (`follow_pick_cursor`, from draw; opening a folder never takes the name typed away).
  `Pick::files`: folders only, the folder chosen as with `--folders`, one question for the
  names already there ("Replace 2 files?").
- `Browser::Picked` (paths, filter, choices) replaces 4b's two arguments; `set_pick_choice`.
- `nordend --pick --save [--name NAME] [--file NAME]... [--choice …]`; windows titled "Save
  File" / "Save Files". `nordend-snapshot --pick "save:NAME,filters…"`.
- Tests (468): saving (stem, Enter, replace asked and answered both ways, a folder's name,
  refused names), Tab and the name lent by the cursor, choices (unknown default unchecked,
  list and checkbox, answered), several files (one question, a folder without them asks none);
  the service's SaveFile/SaveFiles options and arguments, `choice:` lines, the answer keeping
  only known ids. Nix build checked locally (sdbus-c++ 2.2) before pushing.

---

## 2026-11-13 — Choosing files for real (ROADMAP 4b)

**Tested by the author** (2026-11-13, `~/.local`, Umbriel): `--pick` with two filters on
`docs` (the list from the bar, `filter:1` after the URI), Cancel printing nothing, `--folders`
choosing a folder; Firefox through the portal started by hand: its own filters (in Italian, as
Firefox sends its labels), a photo uploaded to a hosting site with only images listed, the
download folder chosen with Select.

**Fixed**
- 4a's CI failed in the Nix job: sdbus-c++ 2.2.1 (Nix) tells a reply's error from its values by
  the parameter's exact type, so the test's `Close` callback must take `std::optional<Error>` by
  value (a clang-tidy tidy-up had made it a `const&`, fine with 2.3.1 here). Checked with
  `nix build .#checks.x86_64-linux.nordend --rebuild`.

**Done**
- Filters: `fs::FileFilter` (label, globs, MIME types) and `fs::FileFilterMatch`: globs without
  case (`fnmatch` with `FNM_CASEFOLD`, as GTK 4 matches patterns), exact types with their
  subtypes (`MimeDatabase::is_a`: `text/plain` takes source code and `README`), `image/*` by
  media through the subclasses chain (64 types at most), `*` and `*/*` for everything. The
  type is the name's alone (the loader's `mime`, else `name_guess`, else octet-stream), as a
  GTK chooser knows it: no file is read to filter.
- `fs::Listing::set_only` (a predicate beside the hidden-files rule, `keep` still wins),
  `DirectoryModel::set_only`, `Folder::set_only` (a cursor on an entry left out moves to the
  nearest one shown, the code shared with `set_show_hidden`), `set_only` on the three views and
  every pane (new tabs too). The status bar says "3 filtered out" instead of "3 hidden".
- `Browser::set_pick(Pick, Chosen, cancel)` replaces 4a's cancel handler: Enter or a double
  click on a file chooses it (the selection with `multiple`, else "Choose one file"),
  Ctrl+Enter and the bar's button choose (on a folder in file mode: into it), Escape and Cancel
  cancel. Folders (`Pick::folders`): only folders listed, Ctrl+Enter / "Select" choose the
  cursor's folder (the selected ones with `multiple`), else the folder shown.
- `PickBar` over the status bar: the filter in use with a chevron (the list opens in the context
  menu, radio items), Cancel, and the application's word (`accept_label`, its `_` mnemonic
  taken out; else "Open", "Select" for folders).
- The picker keeps its own `picker.toml` beside `state.toml` (folder, tabs, view, window): the
  first time it opens in the grid; `current_folder` still wins.
- `nordend --pick` takes `--folders`, `--accept-label`, `--filter LABEL` with `--glob` and
  `--mime` after it, `--current-filter N`, `--parent wayland:HANDLE`; with filters it prints
  `filter:N` after the URIs. The service reads `filters` (`a(sa(us))`), `current_filter` (its
  place in the list; alone when there is no list; left out when not in it), `accept_label`,
  `directory` (no longer refused) and a `wayland:` `parent_window`, and answers
  `current_filter` with the filter as the application sent it.
- xdg-foreign v2 and xdg-dialog v1 bound by `ui::Display` (optional); `Window::set_parent`
  imports the application's window, sets ours over it and modal. ~~Umbriel offers neither
  importer~~ Wrong, corrected on 2026-11-14 (entry "Small fixes for 0.7.4"): Umbriel offers
  `zxdg_importer_v2` and attaches the picker over the application like a dialog.
- `nordend-snapshot --pick "Images=*.jpg;image/*,Text=text/plain"` (or `folders`).
- Tests (463): the matcher (globs, case, subtypes, `image/*` for an ORF, unknown types),
  `Listing::set_only`, the Browser choosing files, several, folders, Ctrl+Enter into a folder,
  the bar's word; the service's options (filters, rule kinds left out, `current_filter` alone
  or not in the list, X11 parents left out), arguments, `filter:N`, `current_filter` on the
  bus, folders through the picker.

**Open**
- `choices` (an application's extra checkboxes and lists) wait for 4c with saving.
- A file whose name says nothing is application/octet-stream to the filters (as for GTK).

---

## 2026-11-13 — The file chooser service (ROADMAP 4a)

**Tested by the author** (2026-11-13, `~/.local`, Umbriel): `nordend --pick` alone (one file,
three with `--multiple` in listing order, `tre%20con%20spazi.txt`, "Choose one file" keeping the
window open, Escape → status 0 and nothing printed; the title, seen with Super+W, "Choose a
File"); `gdbus call … OpenFile` on the session bus, the service started by D-Bus (a choice →
response 0 with the URI, Escape → 1), gone after 30 s. Then Firefox (`widget.use-xdg-desktop-
portal.file-picker = 1`) with xdg-desktop-portal 1.22.1 started by hand on a folder holding
`nordend.portal` and links to `gtk.portal` and `umbriel.portal`: Ctrl+O opened Nordend as the
chooser and the file chosen opened in Firefox; its log said "Using nordend.portal for
org.freedesktop.impl.portal.FileChooser (interface specific config)".

**Done**
- `nordend-portal` (libexec, 0.23 MiB stripped): the FileChooser backend for
  xdg-desktop-portal. It owns `org.freedesktop.impl.portal.desktop.nordend` on the session bus
  and exports `org.freedesktop.impl.portal.FileChooser` at `/org/freedesktop/portal/desktop`,
  on our `EventLoop` through `BusLoop` (sdbus-c++, no thread of its own). `OpenFile` answers
  asynchronously: it exports `org.freedesktop.impl.portal.Request` at the call's handle
  (`Close` stops the picker) and starts one `nordend --pick` per request. `SaveFile`,
  `SaveFiles` and `directory` (choosing folders) answer 2 ("other") for now: 4c and 4b. The
  service closes after 30 s without a request, or when the bus goes away
  (`BusLoop::set_lost_handler`, new).
- `src/portal/` (`nordend::portal`): `open_file_request` (multiple, directory,
  `current_folder` as a NUL-ended `ay`, options of another type left out), `picker_arguments`,
  `pick_result`, `Picker` (posix_spawn with a clean signal mask, stdout on a pipe read as it
  comes, the end followed by a pidfd so a program the picker started cannot hold the answer;
  SIGTERM on Close, SIGKILL 3 s later), `FileChooser`, `default_picker()`
  (`<prefix>/libexec/nordend/` → `<prefix>/bin/nordend`; the build tree's `nordend` beside it).
- `nordend --pick [--multiple] [--title TEXT] [DIR]`: Enter (or a double click) on a file prints
  its `file://` URI on stdout and closes; with `--multiple` the selection, one URI a line;
  without it, two or more selected say "Choose one file". Escape cancels: status 0 and nothing
  printed (1 stays nordend's error, which the service answers as "other"). The window is titled
  after the request ("Choose a File" / "Choose Files" without one); the picker opens one tab on
  DIR (else home) and never writes `state.toml`. `Browser::set_cancel_handler`: Escape cancels
  once nothing on screen takes it (menu, dialog, Quick Look, shortcuts).
- Installed: `share/xdg-desktop-portal/portals/nordend.portal` and the bus's service file
  `share/dbus-1/services/org.freedesktop.impl.portal.desktop.nordend.service`, written at
  install time so `Exec=` follows `--prefix` (and DESTDIR for packages).
- `BusLoop`'s header is public now (`nordend/platform/bus_loop.hpp`); the tests' private
  dbus-daemon moved to `tests/private_bus.hpp`.
- Tests (457): the options and the picker's output/status; on a private bus with a shell script
  as the picker, a choice (arguments checked, idle after), Escape, a crash, no program, Close
  (answered within 2 s, by SIGTERM), folders/SaveFile/SaveFiles; Escape with and without a
  cancel handler. Tried by hand: `build/nordend-portal` on a private bus answered `gdbus call
  … OpenFile` with `(uint32 0, {'uris': <['file:///tmp/foto%20uno.ORF']>})`.

**Decisions**
- A separate process per request (crash isolation, nothing in memory when idle), as approved.
- A picker's URIs count only with a clean exit; stray stdout lines that are not `file://` are
  left out.

**Open**
- xdg-desktop-portal 1.22 looks for `.portal` files in its data dir only: an install in
  `~/.local` is not found by it, so daily use needs the package (`/usr`). With
  `XDG_DESKTOP_PORTAL_DIR` set, both the `.portal` files and `<desktop>-portals.conf` are read
  from that folder alone (checked: `~/.config/xdg-desktop-portal` was ignored then, and every
  interface fell back to gtk "as a last resort" until the conf sat beside the `.portal` files).
- No parent window yet (xdg-foreign), no filters shown, no folders: 4b.

---

## 2026-11-13 — Nordend 0.6.2

A patch release with issue #9 (Evergaster): Ctrl+Shift+C copies the shown folder's path, and
`[terminal]` in `config.toml` picks the terminal. CMake version, README (badges, note, install
note, Versions, What's next, Features, At a glance) and features say so. At a glance: nordend
4.11 MB / 3.42 stripped, the helper 1.15 / 1.03, `readelf -d` NEEDED 17 and 8, 52 900 + 18 900
lines, 453 tests (doctest: 452 passed + 1 skipped); memory not re-measured (nothing new at
start). Engine protocol still 4; no parser changed, so no fuzz run. CI: `dbus` in the Void
jobs, for `bus loop`.

---

## 2026-11-13 — The terminal in config.toml (0.6.2, issue #9, part 2)

**Tested by the author** (2026-11-13, `~/.local`, Umbriel; foot is his only terminal and
`$TERMINAL` is unset): `program = "foot"` with `args = ["--font=monospace:size=20"]`, then
`size=8`, then the section removed: F4 followed each change live. A missing program (`kitty`,
`nonesiste`) logged the warning and opened foot from the known list; `program = 3` reported by
`--check-config`.

**Done**
- `[terminal] program` and `args` (a list of strings) in `config.toml`, read live: tried before
  `$TERMINAL` for Open in Terminal (F4, the menus) and Terminal=true applications.
  `Config::Terminal`, `Reader::read_strings`, `Environment::configured_terminal` (program then
  options; `from_environment()` leaves it empty), `Opener::set_terminal` (a new copy of the
  environment: workers planning keep theirs). In `main.cpp` the opener is declared before the
  config's watcher, which changes it.
- `find_terminal`: the configured program first, by name or path; a known terminal keeps its
  form with the options before it (`foot --app-id=work -- hx`), `xdg-terminal-exec` takes the
  command as it is (its options too now), any other gets `-e`; not found → `log::warn` and the
  usual order.
- "No terminal found" now says `set terminal.program in config.toml` instead of `$TERMINAL`.
- Tests: config (every key, wrong types, empty program, a list with a non-string), exec (order,
  path, known form, xdg-terminal-exec, missing), the opener switching terminal live.
  `config.example.toml` has the section commented out (no default).

---

## 2026-11-13 — Copy the folder's path (0.6.2, issue #9, part 1)

**Tested by the author** (2026-11-13, installed in `~/.local`, Umbriel): the key with a
selection, the columns' active column, the empty-space menu, the palette, F1, and Ctrl+V
after Ctrl+Shift+C ("The clipboard holds no files"): all as expected.

**Done**
- Ctrl+Shift+C (`Command::copy_path`, in the Files group of the shortcuts): the path of the folder
  shown (the one with the keyboard; in the columns, the active column) as text on the clipboard
  (`UTF8_STRING`, `text/plain;charset=utf-8`, `text/plain`), "Copied /home/…" in the status bar.
  Also "Copy Path" in the empty-space menu (after Open in Terminal) and in the command palette;
  it works in Quick Look and in the trash too.
- `Browser::copy_text(text, message)`: the status bar's message can be given; empty keeps
  "Copied N characters/lines".
- Tests: `clipboard: Ctrl+Shift+C copies the shown folder's path…` (selection kept, no file
  formats offered, an empty folder, the Caps Lock keysym); the palette and empty-space menu
  lists gain `copy_path`.

**Decisions**
- Always the folder, never the selection (the author, 2026-11-13). The issue asked for the
  selection's paths when there is one, else the folder; but in Nordend the cursor's entry is
  the selection (arrows select), so "nothing selected" happens only in an empty folder and the
  key would almost never copy the folder. The entries' paths already come as text with Ctrl+C.
  Said on #9.
- CI: the Void jobs install `dbus`, so `bus loop` (a private dbus-daemon) runs there instead of
  being skipped.

---

## 2026-11-13 — Nordend 0.6.1

A patch release on 0.6.0's header: rounded corners and a shadow as GTK draws them, square
corners on request (`[window] corner_radius`), a see-through background (`[window]
background_opacity`, barrulus's PR #3), a clean exit at logout with the session saved, and
`eject`'s callback. CMake version, README (badges, note, install note, Versions, What's next,
At a glance) and features say so. At a glance: nordend 4.09 MB / 3.42 stripped, the helper
1.15 / 1.03, `readelf -d` NEEDED 17 and 8, 52 800 + 18 800 lines, 450 tests (doctest: 449
passed + 1 skipped); memory not re-measured (nothing in this release allocates at start). The
engine protocol is still 4; no parser changed, so no new fuzz run. Also: the three clang-tidy
style warnings in PR #3's tests fixed.

---

## 2026-11-13 — A see-through background, by barrulus (0.6.1)

**Tested by the author** (2026-11-13, PR #3 installed from its branch, Umbriel): 0.7 live,
text, icons and thumbnails solid; Quick Look, Ctrl+K and the context menu readable; maximize
and restore; an out-of-range value reported and opaque again. GNOME and Plasma not tried (the
author's call: the last commit only renamed the key and fixed tests).

**Merged** PR #3 from barrulus (`e04921f`, a merge commit; his four commits keep him as their
author), after a rebase on the window frame and one round of review: the clang job's
`-Wdouble-promotion` in five test `Approx`, the key moved to `[window] background_opacity`, the
README paragraph moved into `config.example.toml`'s comment.

**What it does**
- `[window] background_opacity` (0-1, finite, 1 by default, live): the content's clear and the
  panels' backgrounds take it; text, icons, thumbnails and overlays stay solid.
- `Renderer::fill_background(rect, colour)`: a scissored `glClear` that replaces what is under the
  panel, so panels over the clear do not add up their alpha; used by the header, the sidebar (and
  its top beside the header), the tab bar and the compositor-side title bar.
- The frame: while drawing outline and shadows, the box shader drops what falls inside the
  rounded content (`u_frame_content`, `u_frame_radius`), so a translucent window does not show
  its own shadow through it.
- `Window::update_surface_regions()`: an empty opaque region below 1.

**Measured** (`nordend-snapshot --bench 2000`, framed, 2560x1440): median 0.33 ms a frame on
`main` and on the PR, at 1.0 and at 0.7: no measurable cost.

---

## 2026-11-13 — Square corners on request (0.6.1)

**Tested by the author** (2026-11-13, installed build, Umbriel): the key read live and an
out-of-range value reported (`'window.corner_radius' must be between 0 and 24, got 30; using
12`). The corners themselves cannot be seen there: Umbriel rounds the window by itself. GNOME in
the VM was not reached (the VM hung); left to the users, with the pixel tests and the snapshot.

**Decision** (with the author, after a Discord ask from a Noctalia user who keeps every corner
square): `[window] corner_radius`, 0-24 logical pixels, 12 by default; 0 keeps the corners square
with the same outline and shadow, as GTK does for a square window. Only the window's corners: the
radii inside Nordend (tabs, palette, Quick Look) stay. Kept on a branch until barrulus's PR #3
(opacity) is merged: both touch the window's regions, `main.cpp` and the config.

**Done**
- `Config::Window::corner_radius`, read with `read_int` (0-24); followed live through
  `Window::set_corner_radius()` (a redraw).
- `WindowFrame::draw(renderer, activated, radius)` (12 by default); `Renderer::frame_window`
  already skipped the corner cut at 0. The opaque region leaves out the corners by the radius in
  use, whole pixels: all of the window at 0. `regions_for_` holds the radius too, so a change is
  sent to the compositor.
- `nordend-snapshot --csd normal,framed,square`.
- Tests: `window_frame_test.cpp` (radius 0: every corner pixel of the content stays opaque,
  outline along the edge, shadow past the corner, the buffer's corner clear), `config_test.cpp`
  (0, 1, 24 read; -1, 25, 12.5, a string, a bool reported and 12 kept; the window keys in "every
  key is read").

---

## 2026-11-13 — A lost bus is let go (0.6.1)

**Tested by the author** (2026-11-13, VM `nordend-void`, GNOME 48): Nordend open with two tabs
(one in the grid), logout without closing it. The log: `portal: Failed to process bus requests
(Connection reset by peer)`, then `portal: the bus went away (Failed to get bus poll data
(Transport endpoint is not connected)); no longer following it`, then the compositor's end;
`state.toml` written at the logout with both tabs and the grid.

**Done**
- At logout GNOME's session bus went before the window: `BusLoop::pump()` caught the bus's
  error, but `watch()` then asked for the socket again outside the `try`, and ENOTCONN left the
  loop through main's last `catch`, before `StateKeeper::flush()`: the session's tabs and views
  were not saved. Now a failing `watch()` stops the `BusLoop` for good (`lost()`): its socket,
  event fd and timer leave the loop, one line in the log, `pump()` does nothing after. The
  portal keeps the last colours it had; `Udisks::available()` is false once its bus is lost
  (mount, unmount and eject answer "udisks2 is not running"), and a read asked for just before
  does not start.
- `Udisks::eject` takes its callback by value, as `mount` and `unmount` (a clang-tidy warning in
  `main.cpp`: the `std::move` there moved nothing).
- Test: `bus_loop_test.cpp` starts a private `dbus-daemon`, kills it and runs the loop: no
  exception, `lost()`, under 50 ms of CPU in 200 ms after (no spinning on the closed socket);
  skipped without `dbus-daemon`. Against the old `BusLoop` it fails with the VM's ENOTCONN.

**Open**
- The compositor's end is logged as an error (`lost the connection to the compositor`), also at
  an ordinary logout.

---

## 2026-11-13 — Rounded corners and a shadow (0.6.1)

**Tested by the author** (2026-11-13, installed build): on Umbriel "funziona tutto" (one
shadow: Umbriel adds none), and in the VM `nordend-void` on GNOME 48 and Plasma 6.7 (KWin adds
none either): corners and shadow, a lighter shadow in the back, resizing from the shadow, clicks
through the outer shadow to the desktop, none when maximized or tiled (Super+←) and back after.

**Decision** (with the author, after the GNOME/Plasma check of 0.6.0: "non ha angoli smussati
né ombra, si può fixare?"): Nordend draws them itself where it draws its decorations, as GTK
does; radius 12 px, no setting unless Umbriel turns out to add its own. Before barrulus's PR #3
(opacity), which needs the alpha surface too and will be rebased on this.

**Done**
- EGL configs with 8 bits of alpha (ARGB8888 surfaces, the drag image too, cleared opaque).
- `Renderer::begin_frame(..., margin)`: the buffer cleared transparent, the content cleared to
  the background; draws and clips go to a view (`set_view`: viewport + scissor offset), so every
  view keeps drawing from (0, 0) and nothing else changed. `Renderer::frame_window(radius,
  shadows, outline)`: the four corners cut by multiplying the destination by a rounded box's
  coverage (`GL_ZERO, GL_SRC_ALPHA`, one scissored corner square at a time), then outline and
  shadows behind the content (`GL_ONE_MINUS_DST_ALPHA, GL_ONE`), scissored to four bands.
- `ui::WindowFrame`: `margin(state, client_decorations, wanted)` (24 px, 0 when maximized,
  fullscreen, tiled on any side or under server-side decorations), `draw(renderer, activated)`
  (a near and a wide shadow, lighter when inactive; a 1 px outline at 18 % black).
- `Window`: `WindowOptions::frame`; the buffer and the viewport's destination include the margin;
  `xdg_surface.set_window_geometry` around the window; the input region is the window plus the
  10 px band, the opaque region the window but its corners (both only resent when size or margin
  change); `content_offset()` (the margin as last drawn) and `resize_band()`. The margin follows
  every configure (state and size) and the decoration's answer.
- `main.cpp`: pointer and drop positions moved by `content_offset()`, the window menu's back;
  `TitleBar::set_outside_band(window.resize_band())`: edges and corners reach the band outside.
- `nordend-snapshot --csd normal,framed` (or `inactive,framed`): the frame over a grey backdrop.
- Tests: `window_frame_test.cpp` (when there is a margin; offscreen pixels: content moved by the
  margin, clips too, the corner cut, outline and shadow outside, deeper below, the buffer's
  corner clear; nothing without a margin), `title_bar_test.cpp` (the outside band: edges,
  corners, beyond it nothing, none when maximized, not from a tiled edge). 441 test cases.

**Measured**: 0.142 → 0.151 ms a frame at 2560x1440 ([benchmarks](benchmarks.md)); the banded
shadow gives the same pixels as the whole-window one.

**Open**: at logout the session bus goes before the window: Nordend ends with "Failed to get
bus poll data (Transport endpoint is not connected)" from the portal's `BusLoop` instead of a
clean exit (seen in the VM's GNOME log; older than the frame). Harmless, to tidy: a lost bus
should only stop following the portal.

---

## 2026-11-13 — Nordend 0.6.0

A minor release for ROADMAP 3½ and 3⅞: the colours of the user's GTK theme, read live with
nothing to set up, and one integrated header. CMake version, README (badge, note, install note,
Versions, What's next), features and compatibility say so. At a glance unchanged since the
header's commit: nordend 4.09 MB / 3.41 stripped, the helper 1.15 / 1.03, `readelf -d` NEEDED
17 and 8, 52 300 + 18 300 lines, 438 tests. The engine protocol is still 4; no parser changed,
so no new fuzz run.

**Tested by the author** (2026-11-13, VM `nordend-void`, the tree at `0b199b0` installed in
`~/.local`): on GNOME 48 the header is Nordend's (no xdg-decoration); on Plasma KWin offers
xdg-decoration and grants client-side, so no KWin bar: moving, double click, the buttons and
resizing work on both. A `core` file in the VM's home was Xwayland's (GNOME starts it with
`-core`), written when the author logged out; Nordend had closed cleanly.

**Open**: with Nordend's header the window has square corners and no shadow on GNOME and Plasma
(GTK apps draw both themselves). For 0.6.1: an alpha surface with a transparent margin for the
shadow, `xdg_surface.set_window_geometry` around the window itself, rounded corners, resizing
from the shadow as GTK does, none of it when maximized, tiled or fullscreen; together with
barrulus's PR #3 (opacity), which needs the alpha surface too. To check on Umbriel: no second
shadow from the compositor.

---

## 2026-11-13 — One header, as a modern file manager (ROADMAP 3⅞)

**Tested by the author** (2026-11-13, installed build, on Umbriel): "funziona tutto": the log
says "decorations: Nordend's own (client-side)", no Umbriel bar, the sidebar to the top, moving
from the header and the sidebar's top, double click, back and forward, the buttons, tabs under
the header; with `title_bar = "compositor"` Umbriel's bar again ("the compositor's title bar
(server-side)"), and back without it. His screenshot of it is the README's new one (the window
only, metadata stripped).

**Decision** (with the author, after his screenshot: Umbriel's title bar above Nordend "does not
convince"; a sketch made from real snapshots approved with its four details): Nordend asks every
compositor to leave the title bar to it and draws one header, as GNOME Files and Finder do. The
header's colour is the theme's header bar, not the sidebar's: a full-width strip in the sidebar's
colour would bring back the band the author did not like, and GTK themes say where the header
goes (`headerbar_bg_color`: the content's colour in Noctalia's and Adwaita's). Default for
everyone; `[window] title_bar = "compositor"` for the compositor's bar.

**Done**
- `TitleBar::set_integrated(drag_area)`: no bar, no title; the buttons centred in the content's
  40 px header row at the right; `buttons_width()` for the room they need; a press moves the
  window only where `drag_area` says, so everything else in the row stays the content's;
  `content()` is the whole window. The old separate bar stays for the test scene.
- `Browser::set_window_header(reserve)`: the sidebar runs to the top (its colour and its divider
  beside the header), the header row on top (in `palette.header`, a hairline under it), then the
  tabs, then the view; back and forward (`chevron-left`, added to the icon subset: 48 icons;
  `chevron-right`) before the path, dimmed when there is nowhere to go, acting on release over
  them; the path between them and the buttons' room. `window_drag_at(x, y)`: the header's free
  space and the sidebar's top, never on a step of the path, a button, or while a menu, a dialog,
  the palette or Quick Look is open.
- `Palette::header`: GTK's `headerbar_bg_color` (no longer a fallback for the sidebar), the
  desktop palette's surface, optional `header` in `colors.toml` (else its surface).
- `[window] title_bar = "integrated" | "compositor"` (read at start); `Window` logs the
  compositor's answer once per change ("decorations: Nordend's own (client-side)" or "the
  compositor's title bar (server-side)"). `nordend-snapshot --csd` draws the integrated header.
- Tests (`tests/header_test.cpp`, 6 cases): what moves the window and what does not, the path
  never under the buttons, back and forward (and a press released elsewhere), a card open, the
  integrated title bar's buttons and hits, the config key, the header colour from colors.toml
  and GTK.

**Open**: GNOME and Plasma in the VM (KWin may keep its own bar for a client that asks for
client-side: to be verified).

---

## 2026-11-13 — Colours from the user's theme, by themselves (ROADMAP 3½)

**Tested by the author** (2026-11-13, installed build, the `nordend` user template taken out of
his Noctalia config and his old `colors.toml` moved aside): "funziona tutto, cambia colore insieme
al tema"; the sidebar follows too, no `colors.toml` written again. With `NORDEND_FORCE_CSD=1`
Umbriel leaves the decoration to Nordend (its own bar, no minimize: Umbriel offers none), so an
integrated header is possible there (next).

**Decision** (with the author, in place of the `nordend` template and a pull request to
Noctalia's community templates): Nordend follows the user's theme with nothing to set up, as GTK
apps do. Thunar and Strata (GTK4) follow Noctalia only because GTK loads the user's `gtk.css`,
where Noctalia's GTK theming writes its colours; Nordend now reads the same file. No code knows a
desktop by name: Noctalia, Stylix, matugen and a hand-written `gtk.css` all work. The template
(`data/noctalia/nordend`, installed in `share/nordend/noctalia/`) and the README's "On Noctalia"
are gone; `colors.toml` stays as the override for exact colours (in `config.example.toml`).

**Done**
- `theme/gtk.{hpp,cpp}`: `parse_gtk_css` (the `@define-color` and `@import` statements, rules,
  blocks, comments and strings skipped), `parse_gtk_color` (`#rgb`, `#rgba`, `#rrggbb`,
  `#rrggbbaa`, `rgb()`/`rgba()` in numbers or percentages, `transparent`, `white`, `black`,
  `@references`; computed values such as `shade()` and `alpha()` left out), `load_gtk_colors`
  (`$XDG_CONFIG_HOME/gtk-4.0/gtk.css`, else `gtk-3.0/gtk.css`, the first that defines a colour;
  imports in order, relative to their file, a later definition winning, references looked up
  at the end; bounded: 1 MiB a file, 32 files, 8 levels of imports, 16 of references, cycles
  ended), `gtk_palette` (below).
- The mapping: the view's background (else the window's) is the surface; the sidebar's (else the
  header bar's) the sidebar, tabs and title bar; the card's the info pane and Quick Look; the
  popover's (else the dialog's) the menus and dialogs; the view's text (else the window's) the
  text, with the secondary text and outlines mixed toward the background but kept readable
  (4.5 and 3 to 1); the accent and its text; the error colour and its text. Translucent colours
  (Adwaita's dark card) are drawn over the window. Dark or light from the background's
  lightness. The levels GTK does not name come from the desktop palette, moved by as much as the
  real background is from the derived one, in its hue. An accent alone still gives a palette
  (light or dark from the portal); a background without its text gives none.
- `Theme`: colors.toml, then GTK's colours, then the portal's look, then the default palette;
  `reload_gtk()` on any change of `gtk.css` or a file it imports (Noctalia rewrites
  `noctalia.css` by a rename), the watchers rebuilt when the imports change. `FileWatcher` got
  `Directory::existing`: GTK's folders are watched only when they exist, never created.
- `nordend-snapshot --gtk FILE` draws with a `gtk.css`'s colours.
- Tests (`tests/gtk_colors_test.cpp`, 9 cases, and one in `file_watcher_test.cpp`): parsing,
  values, imports and their order, gtk-4.0 before gtk-3.0, cycles, Noctalia's and Adwaita's
  colours on their roles with contrast checks, an accent alone, the order of the sources, a
  live change through a rename of an imported file.

**Measured**: reading the author's GTK colours (gtk.css, noctalia.css, noctalia-extensions.css:
37 colours) 68 µs and making the palette 9 µs (2 000 runs each, Release). The first version took
1.5 ms: each file was read into a 1 MiB buffer whatever its size (mine; now its own size).
Snapshots: the author's colours from GTK look like his colors.toml (the same greys, accent and
sidebar), Adwaita's light colours like GNOME Files.

**Corrected**: the 2026-11-10 note that a `colors.toml` written after start into a new
`~/.config/nordend` was seen only at the next start was wrong: the watcher has created that
folder since the first commit (`eda590a`), checked under a headless weston today.

---

## 2026-11-13 — Nordend 0.5.1

A patch release of what `main` gained since 0.5.0, before the file chooser: grid thumbnails up
to 512 px (barrulus's PR #2), hardened builds (the quality step: FORTIFY=3, stack protection,
full RELRO, the standard library's index checks), sorting by type for names with several types,
and the Nix flake. No parser changed since 0.5.0, so no new fuzz run. CMake version, README
(badge, note, install notes, Versions, What's next now with the file chooser first, At a glance:
nordend 4.01 MB / 3.35 stripped, the helper 1.15 / 1.03, `readelf -d` NEEDED 17 and 8 as before,
51 400 + 17 600 lines, 422 tests; memory unchanged at 25 MB) and features say so. The engine
protocol is still 4.

---

## 2026-11-13 — A Nix package, with a flake

**Done.** Nordend has a second package of its own, after Void's: `flake.nix` at the top and the
package in `packaging/nix/package.nix`, written in nixpkgs' style so it could go there one day.
It builds the tree the flake sits in with the libraries of the nixpkgs in `flake.lock`
(nixos-unstable), runs the whole test suite in Nix's build sandbox (no network, no GPU, no D-Bus:
the tests that need them skip), and wraps `nordend` so it finds shared-mime-info's database and
the hicolor icon theme wherever the system keeps them. The version comes from `CMakeLists.txt`,
so a release has one number less to change. x86_64 Linux only, the one built and tried. The
overlay (`overlays.default`) puts `nordend` into a NixOS configuration's packages. The CI gained
a `nix` job, `nix flake check` on the runner itself (`cachix/install-nix-action`, pinned to
v31.11.3's commit). README: "On NixOS and with Nix".

**Measured.** The package with everything it needs takes 141 MiB in the Nix store (a closure of
its own, not shared with a desktop's). `nordend` is 4.6 MiB there: Nix strips debug data but
keeps the symbols (3.28 MiB with CMake's `--strip`).

**Tested by the author** on a new VM, `nordend-nixos` (NixOS 26.05, GNOME on Wayland), installed
from the flake into the user's profile: it starts, `--about`, thumbnails of every image format
(the helpers run caged from `/nix/store`: `Seccomp: 2`), icons, Quick Look on Markdown, sorting
by type, the app in GNOME's grid. One difference: Nix's wrapper renames the real program
`.nordend-wrapped`, so the memory report there is `pkill -USR1 -f bin/.nordend-wrapped`.

**Decisions.** Two packages of our own, Void and Nix; CMake for every other system. The VMs are
one per distro, `nordend-<distro>` (`nordend-dev` became `nordend-void`).

---

## 2026-11-13 — Sorting by type when the name gives several types; tests that pass in Nix's sandbox

**Done.** shared-mime-info 2.5 (NixOS has it, Void still 2.4) also gives `*.md` to Sega ROMs
(`application/x-genesis-rom`, `x-sega-pico-rom`, weight 10, against Markdown's 50). A name with
several types is not decided by the name alone, as in GLib: the content is sniffed when the row
is drawn, and opening a file checks it again, so icons and opening were right. Sorting by type
was not: it only knew the types the name decides, so such files went after the unknown ones,
even once sniffed. Entries now keep the name's best guess (`Entry::name_guess`, the highest
weight) and sorting by type uses it; `Entry` stays 64 bytes.

Two tests depended on the system they ran on, found by building a Nix package in Nix's build
sandbox (with its tests): the Enter test checked a type nothing had sniffed (tests do not draw;
it now asks as a draw would), and the landlock probe opened `/etc/hostname`, which the sandbox
does not have (it now opens the probe itself). The Enter test and the sort test were two of the
failures reported on NixOS on 2026-11-12: reading the MIME database found at build time had not
been enough.

---

## 2026-11-12 — CI on every push and pull request, and clang (quality step, Q3 and Q4)

**Q3, clang 21.** The whole tree (Nordend, the helper, the tools, the tests) builds with clang 21
and the same warnings as GCC with `-Werror`: none at all. The suite passes (420 test cases).
Only the tests' link needed something: LibRaw's pkg-config asks for `-fopenmp`, which clang
turns into LLVM's OpenMP (`libomp-devel`). The binaries come out smaller: `nordend` 2.74 MiB
stripped against GCC's 3.34, the helper 0.78 against 1.04 (speed not compared yet). A
`build-clang` joins the checks before every commit.

**Q4, CI.** `.github/workflows/ci.yml` runs on every push to `main` and every pull request, in
Void's official container (`ghcr.io/void-linux/void-glibc-full`), with the libraries Nordend is
made with: clang-format; GCC and clang Release builds with `-Werror` and the tests; GCC with
ASan and UBSan, failing on any sanitizer report. The tests run as a plain user, with Mesa's
software renderer, so those that draw run instead of skipping; the container runs without
Docker's seccomp filter, so the helper's cage (seccomp and landlock) is set up and tested there
too. Read-only token, no secrets: a pull request from a fork cannot change anything. TSan and
clang-tidy stay manual (too slow), and the tests that need the author's raw samples skip
themselves, as before. The CI does not approve anything: every pull request is still read,
tried and decided here.

The first run found two things: the ASan job missed the sanitizers' runtime
(`libsanitizer-devel`), and `memory_test` failed with Mesa's software renderer. The latter was
the test's fault: it measured the whole process's memory, which other threads left by earlier
tests could grow meanwhile; it now checks malloc's own counters (reproduced here with
`LIBGL_ALWAYS_SOFTWARE=1`; the new checks still fail without `give_back_large_blocks()`).
Skipped in CI, as they should be: the tests that need a session or system bus (the portal,
udisks2).

---

## 2026-11-12 — Grid thumbnails up to 512 px (PR #2 by barrulus)

The first outside contribution merged: barrulus's #2 adds 384 and 512 px to the grid's sizes
(Ctrl+plus, Ctrl+wheel, kept per tab in `state.toml`). The thumbnails come from the
freedesktop cache size that covers the cell in physical pixels: x-large (512) at scale 1,
xx-large (1024) at scale 2, so they stay sharp. In a window too narrow for the cell, the cell
fits the width and the hit areas follow what is drawn. Folders and files without a thumbnail
stay at most 256 px, centred (asked in review: at 512 they looked clumsy). The grid's sizes are
defined once (`grid_size.hpp`), as the lists' are.

**Reviewed:** built and tested on its own and merged with current `main` (with
`_GLIBCXX_ASSERTIONS` and the other hardening): Release, ASan/UBSan and TSan green, clang-tidy
clean, snapshots at 256 and 512 px, scale 1 and 2. Asked in review and done: icons capped, the
README paragraph left out, `value_or` after `REQUIRE` and the test's positions from the layout
constants (seven of them now public in `GridView`).

**Measured** (10 OM-1 ORFs, `nordend-thumb --make`, mean): large (256) 49 ms and 84 KiB,
x-large (512) 57 ms and 303 KiB, xx-large (1024) 92 ms and 1078 KiB a thumbnail. The larger
caches cost disk only when chosen: about 1 MB a photo at 512 px on a HiDPI screen.

**Tested by the author** (2026-11-12, the first version, from the PR's build): sizes to 512,
sharp thumbnails, narrow window, hit areas, Ctrl+I, the size kept after a restart.

---

## 2026-11-12 — The standard library checks its indexes (quality step, Q2)

`NORDEND_HARDENING` now also defines `_GLIBCXX_ASSERTIONS`, in every build: an index past the
end of a `vector`, `array`, `span` or `string` aborts instead of reading or writing beyond it. In
the preview engine that turns a parser's mistake on a hostile file into "Preview unavailable"
instead of undefined behaviour inside the cage; in tests and sanitizer builds it finds such
mistakes earlier.

It cost the DNG development 4-14 % (its per-pixel loops read tables and sums through
`operator[]`). Those loops now check once a row instead: the tone and sRGB tables are spans of
their fixed size (an index from `index_of` cannot leave them, so the compiler drops the check),
the gain maps' per-column values and the row's gains are read through pointers taken once a
row, the CFA sites are masked with `& 3`. Found by resolving every remaining check in
`develop.o` to its line with `addr2line -i`.

**Measured** (benchmarks, "Hardening"): the development is a little quicker than before, checks
included (DJI in the 2560x1440 box 136.9-138.2 ms against 138.7; half size 380 against 389-392);
pictures identical to the bit on five DNGs. Thumbnails unchanged; reading and colouring text
2-9 % slower, at most about 80 µs a file, left as it is.

---

## 2026-11-12 — Hardened builds everywhere (quality step, Q2)

Void's package builds add hardening flags, and Void's GCC turns some on by default; a build
from source elsewhere got whatever its compiler did. `NORDEND_HARDENING` (on by default) now
asks for them in CMake, for every target, wuffs included: `-fstack-protector-strong`,
`-fstack-clash-protection`, `-fcf-protection` (where the compiler has it), PIE, full RELRO
(`-z relro -z now`) and `_FORTIFY_SOURCE=3`. The last only in optimised builds without
sanitizers (glibc warns at `-O0`, an error under `NORDEND_WERROR`; ASan replaces the same
calls), and after `-U_FORTIFY_SOURCE`, since a distro may pass its own level.

**Measured** (benchmarks, "Hardening"): binaries 2 % larger; JPEG, TIFF, folder loading,
scrolling and start-up unchanged. Of the flags tried, only `_GLIBCXX_ASSERTIONS` costs: the DNG
development 4-14 % slower, from bounds checks in its per-pixel loops. It is left for the next
commit, which makes those loops check a row at a time.

**Checked:** the Release binaries have `BIND_NOW`, glibc's `_chk` calls and are PIE; every
compile command has `-fPIE` or `-fPIC`; the whole tree builds with `-Werror` under
`_FORTIFY_SOURCE=3`; the suite passes in Release, ASan and TSan, the caged helper included.

---

## 2026-11-12 — Builds and tests that hold on other systems (quality step, Q1)

The first outside pull requests built Nordend on NixOS with GCC 16, and found what our own runs
could not: everything here is built the same way, on the same system. Fixed, each reproduced
here first:

- **Unchecked `write()` and `ftruncate()`** in the sandbox's report handler and two test helpers
  (reported by dMopp in #6 and barrulus in #5). With `_FORTIFY_SOURCE`, glibc marks them
  `warn_unused_result`, and GCC (14 too, not only 16) does not accept a cast to `void` as
  using the result, so `NORDEND_WERROR=ON` broke the build. The handler now keeps the result
  in a variable (nothing to do about a failed write there); the test helpers check it and exit
  with an error. Checked: the five files build with `-O2 -D_FORTIFY_SOURCE=3 -Werror`, and
  the old `sandbox.cpp` fails that same check at the line fixed.
- **`memcpy` from a null pointer** in the text response (an empty detail or language) and in
  the text payload (an empty line): an empty `string_view` may have a null `data()`, and
  `memcpy` from null is undefined even for zero bytes. UBSan reported both; `std::ranges::copy`
  of the bytes instead. The ASan/UBSan run is now free of `runtime error` lines.
- **Tests read the system's MIME database.** With an empty `$XDG_DATA_DIRS` (NixOS keeps
  shared-mime-info outside `/usr/share`) eleven tests failed. CMake now finds shared-mime-info
  with pkg-config and stops with a clear message without it; the tests point `$XDG_DATA_DIRS`
  at it, so they read the same database whatever the environment says.
- **A 1 PiB sparse file** in the "not enough space" test: ext4 refuses files over 16 TiB
  ("File too large"), tmpfs does not. The file is now 1 GiB larger than the free space.

**Measured:** the suite passes with `XDG_DATA_DIRS` empty, and the transfer tests with `TMPDIR`
on ext4. Also seen: Void moved libraw to `.so.25`, so test builds older than that no longer
start (libraw is only a test dependency; Nordend does not link it).

---

## 2026-11-10 — The Noctalia template ships with Nordend

A user on Noctalia saw no Noctalia colours: `colors.toml` is written by a Noctalia user template
that only existed in the author's own configuration, so on any other Noctalia Nordend fell back
to the portal (where it gets nothing under Noctalia, *to be verified*) or its default palette,
while the README promised the Noctalia theme. The template is now in `data/noctalia/nordend`
(the author's, unchanged), installed to `share/nordend/noctalia/`, and the README's "On
Noctalia" says how to enable it (two steps); README and features no longer promise it without.

**Open:** propose `nordend` as a Noctalia community template (one switch for users, with
`requires_path = "~/.config/nordend"`), with the author's OK. The theme watcher watches
`~/.config/nordend`: when that folder is missing at start, a `colors.toml` written later is seen
only at the next start (hence the `mkdir` in the README).

---

## 2026-11-09 — Nordend 0.5.0

Step 3 (text previews and the engines) closed and released as 0.5.0: 3a (the image helper became
the first engine, with its manifest), 3b-1 (text read in the base engine), 3b-2 (syntax colours
for every language planned, plus ignore files and `.gitattributes`), 3b-3 (selecting and copying),
3b-4 (sideways, page keys, the caption, minified files, logs from their end), all tested by the
author; the long fuzz run of all six targets clean (an hour), a short text run after 3b-4 clean.
CMake version, README (badge, note, install note, Versions, What's next, At a glance: nordend
3.95 MB / 3.28 stripped, the helper 1.13 / 1.01, `readelf -d` NEEDED 17 and 8 as before,
51 300 + 17 400 lines, 420 tests; memory left at 25 MB: the author's log shows 23.5-24 MB
anonymous today, as before) and features say so. The engine protocol is 4: Nordend 0.5.0's
helper and manifest go together, installed by the same package.

Released: tag `v0.5.0` on `0bc58c8` and the GitHub release by the author. Void template on it
(here and in void-noctalia): sha256 `ba1c06d2…bdaffd7` of the tag's archive (fetched twice, the
same); `nordend-0.5.0_1` builds with no error or warning, the same run dependencies as 0.4.0, the
engine's manifest at `/usr/share/nordend/engines/base.toml`.

---

## 2026-11-09 — Text pages: sideways, keys, caption, minified files, logs (ROADMAP 3b-4)

**Tested by the author** (2026-11-09, installed in `~/.local`, the test plan: a 6000-line log,
a minified JavaScript, a Windows-1252 file with CRLF, `browser.cpp`, a photo's Home/End):
"approvato, funziona". Step 3 is done.

**Done**: the last part of step 3, as proposed and agreed (Home/End/PgUp/PgDn and logs' ends
confirmed by the author). **Sideways**: lines are drawn whole (no ellipsis) at the text's left
less a second `ui::Scroller` (`text_sideways_`), clipped to the text's area, the line numbers in
their own clip, so only the text moves; the extent is the widest line in characters (counted once
per text) and one more; Shift+wheel and a touchpad's or tilting wheel's x move it; a thin thumb
under the text; selecting past the text's left or right scrolls that way as past its top or
bottom; the next file starts at the left again. **Keys** (`QuickLook::text_key`, before the view
gets them): Home and End glide to the top and the bottom, Page Up and Page Down by the lines shown
less one; the arrows still walk the folder; on a picture nothing changes. F1 lists them under Quick
Look. **Caption**: `name   C++   UTF-8   CRLF   3449 lines   120 kB` (the language when known,
"(minified)" after it, CRLF only when present, "first N lines" or "last N lines" when cut).
**Minified**: `nordend::text::looks_minified` (lines over `kMinifiedLineBytes` = 500 on average);
`highlight` then names the language and leaves every line plain. **Logs**: `text::Limits::tail`
asks for the file's end; `formats::text::read` then `fstat`s the file (the cage allows `fstat` on
a descriptor) and, when it is larger than `max_bytes`, `read_tail` reads its last `max_bytes`
from the first line starting in them (one long line: from a character's start), `truncated` and
`text::Text::tail` set; the text provider asks so for `text/x-log`; Quick Look opens such a text
at its bottom and draws no line numbers (they would count from where the reading started: the real
ones need the whole file read). The head read and the tail read share `read_at`. The protocol
carries `tail` both ways (the request's new last byte, the response's former `reserved` one),
checked to be 0 or 1: **protocol 4** (`engines::kProtocol`, `base.toml`), 3 having never been
released.

**Tests**: a log's end from a line's start, a file within the limit read whole, one long line cut
at a character; `looks_minified`; a minified JavaScript keeps its language without spans; `tail`
through the request and refused when 2; the helper reads tails the same as this process (inside
its cage, `fstat` included); offscreen, a 4000-line log over 256 KiB opens at its bottom with its
last line, Home, Page Down and End move the page (End within a pixel: a glide stops there), the
keys leave the folder's cursor alone, Shift+wheel scrolls sideways, the next file starts at the
left. 420 tests.

**Checked**: offscreen snapshots in the author's palette of a 915 kB log (newest lines at the
bottom, the sideways thumb, "last 1714 lines"; the first take had line numbers 1672-1714, wrong
for a file of 6000 lines: removed), a minified JavaScript ("JavaScript (minified)", plain), a
Windows-1252 file with CRLF ("Latin-1   CRLF").

**Fuzzing** (short run): `nordend-fuzz-text` with a fourth name, `fuzz.log`, read with
`Limits::tail` (its small limits reach the tail path), 10 minutes, 3 processes at the lowest
priority, the long run's corpus plus two log seeds: 0.30 million inputs, coverage 2599 → 2625
edges, no crash, timeout or out-of-memory.

**Open**: a minified file's single line is cut at 1024 bytes on reading (`max_line_bytes`), so
sideways scrolling ends there.

---

## 2026-11-09 — Selecting and copying text in Quick Look (ROADMAP 3b-3)

**Tested by the author** (2026-11-09, installed in `~/.local`, the test plan on `browser.cpp`:
dragging, scrolling past the page's bottom, double and triple click, Shift+click, Ctrl+A,
Ctrl+C pasted elsewhere, arrows, a click beside the page, Ctrl+C with nothing selected, F1):
"tutti i test passati, funziona".

**Done**: `views::TextSelection` (`text_selection.{hpp,cpp}`, no drawing, no pointer: points as
line and byte) keeps a selection by characters, words or lines: a press (one click a place, two
the word, three the line with its break), a drag reaching out from what the press took by the
same unit (a drag after a double click goes by words), Shift+click extending (from the last
press when nothing is selected), select all, the text joined by `\n`. Words are letters, digits,
`_` and any byte beyond ASCII (so `caffè_1` is one); a run of spaces is one; punctuation goes one
character at a time. Columns and bytes are converted counting UTF-8 characters
(`byte_at_column`, `column_at_byte`): the page is monospace and tabs are expanded on reading.
`QuickLook` keeps the page's layout from the last draw (page, lines area, where text starts, a
character's width) and turns pointer positions into points (half way through a character is
after it; above the lines the first line's start, below the last line's end); a left press on
the page selects and is taken (`pointer` now says so), a press elsewhere still closes Quick Look;
while the button is down above or below the lines the page scrolls, 12 px/s for each pixel
beyond (at most 4000 px/s), as an animation (so it goes on with the pointer still), the selection
following. The selection is drawn behind the text in `secondary_container`, the colour text
fields select with, a character's room for each selected line break. Walking to another file,
closing or reopening drops it. `Browser`: on a text page Ctrl+A selects its text and Ctrl+C puts
it on the clipboard (`text/plain;charset=utf-8`, `UTF8_STRING`, `text/plain`) with a message
("Copied 12 lines", "Copied 7 characters"); Nordend's own file clipboard is emptied then, so
Ctrl+V has nothing to paste; with nothing selected Ctrl+C copies the file as before. F1 lists both
under Quick Look. The snapshot tool now waits after each key for what it loaded, so
`--keys "space,Ctrl+a"` shows the selection.

**Tests**: `tests/text_selection_test.cpp` (columns and bytes with a two-byte `è`; drags over
lines and back past the press; words, spaces, punctuation, lines, dragging by words and lines, the
last line without a break; Shift+click, select all, clear, a point inside a character, no text);
in `quick_look_test.cpp` Ctrl+A/Ctrl+C through the browser with a fake clipboard (the file first
when nothing is selected, then the text; walking drops the selection), and an offscreen-drawn
page: a double click in its middle takes one word and keeps Quick Look open, a drag three lines
down selects across them, a click beside the page closes it.

**Checked**: offscreen snapshot of a C++ file with Ctrl+A, in the default palette (a saturated
blue) and in the author's Noctalia colours (a muted grey-green, the text readable on it): kept,
as text fields use the same colour.

**Fuzzing, the long run for step 3's parsers** (2026-11-09, started once the last lexer was in:
3b-3 and 3b-4 add none; an hour, the six targets side by side, 3 processes each, at the lowest
priority while the author was out): `nordend-fuzz-camera` 1.3 million inputs (coverage 1745 →
1806), `-picture` 2.2 million (4299 → 4310), `-tiff` 31.7 million (1382 → 1383), `-dng` 27.4
million (2891 → 2894), `-ljpeg` 36.0 million (368), `-text` 0.9 million (2539 → 2611); no crash,
timeout or out-of-memory. 416 tests, green in `build`, `build-asan`, `build-tsan` after it.

**Open**: wide characters (CJK, emoji) take two columns on screen but count one, so on such lines
a selection made with the pointer may be one character off (Ctrl+A and Ctrl+C stay exact).
clang-tidy's `bugprone-forward-declaration-namespace` on `isolate/helpers.hpp` (`Request`), seen
through `snapshot.cpp`, predates this step.

---

## 2026-11-09 — Markdown and diffs (ROADMAP 3b-2b, fourth group)

**Tested by the author** (2026-11-09, installed in `~/.local`, the test plan: this `README.md`,
`docs/devlog.md`, a `git format-patch` of the last commit): "ok funziona". 3b-2 is done.

**Done**: the last two languages of 3b-2, each a line lexer of its own on `Dedicated`.
**Markdown**, highlighted and not rendered: headings (`#` to `######` and a space) as keywords,
`===` and `---` as keywords when they underline a paragraph's line (the lexer's state keeps
`after_text`), else `---`/`***`/`___` rules as comments; `>` quotes and `<!-- -->` comments (over
lines) as comments; list markers (`-`, `*`, `+`, `1.`, `2)`) and task boxes (`[ ]`, `[x]`) as
numbers, at any indentation; emphasis `*a*`, `**a**`, `***a***`, `_a_` (not inside words:
`snake_case`), `~~a~~` as types; code spans of any number of backticks as strings; links'
addresses (`[text](url)`, `[label]: url`, `<https://…>`, `<a@b>`, bare `http(s)://` stopping at
quotes and brackets, trailing punctuation left out as GitHub does) as functions; `\` escapes.
Each kind of opener that found no closer is not looked for again past where it failed, so a line
of a thousand `*` stays linear. **Fenced code** (```` ``` ```` or `~~~`, three or more, closed by
a fence as long; at any indentation, so in lists too) is coloured in the language its fence names
(`cpp`, `rust`, `py`, `sh`, `json`, `yaml`, `diff`… a `fence_names` list per language, any case,
`{.python}` too), the language's own state carried across the block's lines in an inner `State`;
an unknown or missing name leaves the block a string. Markdown has no fence names, so fences
never nest (the recursion is one level). **Front matter**: `---` (YAML) or `+++` (TOML) on the
first line opens a block in that language up to the same line (`...` too for YAML). **Diffs**
(`text/x-patch`, `text/x-diff`, `text/x-reject`; `.diff .patch .rej`): `+` lines `added`, `-`
lines `removed`, `@@ -a,b +c,d @@` as a function with its counts kept so that inside a hunk
`--- x` is a removed line and after it a header again; headers (`diff`, `index`, `---`, `+++`,
modes, renames, copies, `Binary files`, `Only in`) as keywords; `\ No newline at end of file` as
a comment; combined diffs' `@@@` coloured, not counted. Git's patch mails: `From <hash>` starts a
mail (each of a series), `From:`/`Subject:`/`Date:`/`To:`/`Cc:` as keys, the message's `-` and
`+` lines left alone up to the first header or hunk, `---` before the files' list a keyword, the
`-- ` signature plain. Without a mail, `+`/`-` lines outside hunks are changes (fragments,
Markdown's diff fences).

**Tests**: eight new cases (detection; Markdown blocks, underlines, lists and tasks, link
definitions; inline emphasis, look-alikes, code spans, links and URLs, comments over lines;
fences in C++, an unknown language, `~~~ {.python}`, in a list, a language's state across lines,
a fence never closed; front matter in YAML and TOML, only on the first line; diffs with headers
and hunks, `---` inside and after a hunk, fragments without headers; patch mails, a series).
410 tests.

**Checked**: offscreen snapshots of this `README.md` (HTML attributes' URLs stopped at the
quote, a slip found there and fixed), a `git format-patch` of the last commit, and a Markdown
page with front matter, `fish`/`toml`/`diff` fences (the `diff` one first showed no colours: the
mail rule applied to every file; now only to mails). Tests green in `build`, `build-asan`,
`build-tsan`; clang-tidy clean (the one-level recursion marked as such).

**Fuzzing** (short run): `nordend-fuzz-text` with sixteen types (`text/markdown` and
`text/x-patch` added; the ignore files' seeds moved to their new first byte), 10 minutes, 3
processes at the lowest priority, the previous corpus plus six seeds (this README, the Markdown
page above, the patch, Markdown and diff edge cases): 0.37 million inputs, coverage 2385 → 2547
edges, no crash, timeout or out-of-memory. The fuzzer was built before clang-tidy's last
rewrites (De Morgan, parentheses, a nested conditional), which change no behaviour.

**Measured** (`docs/benchmarks.md`): `docs/devlog.md` (308 kB, 4730 lines) 1302 µs, `README.md`
37 µs, a 1137-line patch 23 µs.

**Checked with the author**: the `added` green, pale in the snapshots' default palette (its
lightness is the accent's, chosen in 3b-2a), reads well in his Noctalia palette: kept.

---

## 2026-11-09 — JSON, TOML, YAML, INI, ignore files (ROADMAP 3b-2b, third group)

**Tested by the author** (2026-11-09, installed in `~/.local`, the two test plans: this
repository's YAML, TOML, desktop entry and `.gitignore`, `/usr/share/applications`,
`.gitconfig`, a JSON with comments, void-noctalia's `.gitignore`): "funziona tutto perfetto",
then "ok perfetto" for the ignore files.

**Done**: four languages for data and configuration files, the same colours in all of them:
keys as keywords, section headers as types, strings, numbers and constants, comments; in YAML
anchors and aliases as functions, tags as types, `---`/`...` as keywords. In `Syntax`:
`Keys::json` (a string, or JSON5's bare name, before `:`, where a key may start: line start,
after `{`, a comma or a block comment), `Keys::toml` (bare, quoted and dotted keys before `=`,
inline tables too; `[table]` and `[[array]]` alone on a line, `[1, 2]` in a value is none),
`Keys::ini` (`key=` and `key:` at a line's start, `Name[it]=`, keys with spaces; `[section]`;
`;` and `#` comments only on their own line, so `Exec=x # y` keeps its `#`), `literal_quotes`
(TOML's `'...'` and `'''...'''` without escapes), `dates` (`1979-05-27T07:32:00-08:00` one
number). JSON reads JSONC and JSON5 too (comments, single quotes, names, `NaN`/`Infinity`):
plain JSON has none of them, so one syntax serves all three. YAML has its own line lexer
(`Dedicated::yaml`): keys before `: ` (also after `- `, quoted, inside flows), `#` a comment only
at a line's start or after a space (`http://x/#top` is a value), plain values coloured only when
a number, a date or a constant (YAML 1.1's `yes`/`off` included, `~`), `'it''s'` and `"\""`
quoted strings going on over lines, block scalars `|`/`>` with their indicators: the lines after
are a string while indented more than their key (under a list item, the key's column, not the
dash's), blank lines included; `%YAML` directives. Detection: `application/json` (and `json5`,
`geo+json`, `ld+json`, `schema+json`, `x-ipynb+json`, `manifest+json`), `application/toml`,
`application/yaml`, `application/x-desktop`, `text/x-dbus-service`; `.jsonc .json5 .jsonl
.geojson .webmanifest .ipynb .toml .yaml .yml .ini .desktop .directory .flatpakref
.flatpakrepo` and systemd units (`.service .socket .timer .mount .automount .path .target
.slice .network .netdev`); names `flake.lock`, `deno.lock`, `Cargo.lock`, `Pipfile`,
`poetry.lock`, `uv.lock`, `.clang-format`, `.clang-tidy`, `.clangd`, `.yamllint`,
`.editorconfig`, `.gitconfig`, `.gitmodules`, `mimeapps.list`. Not `.conf` nor `.cfg`: too many
languages behind them (agreed with the author).

Then, asked by the author once the four worked: ignore files, by name (`.gitignore`,
`.dockerignore`, `.ignore`, `.rgignore`, `.fdignore`, `.npmignore`, `.prettierignore`,
`.eslintignore`, `.stignore`; all `text/plain` here), and `.gitattributes`, each a line lexer of
its own (`Dedicated::ignore`, `Dedicated::attributes`, no state between lines): `#` comments
at a line's start only (`\#` is a name), a leading `!` as a keyword, wildcards `*`, `**`, `?`,
`[a-z]` (with `[!a]` and `[]x]`) as functions, a leading `/` (from the root) and a trailing one
(folders only) as types, `\` escaping, trailing spaces not counted; in `.gitattributes` the
pattern (quoted when it holds spaces) then attributes as keys (`text`, `-diff`, `!merge`) with
values after `=` as strings. `.git/info/exclude` is left out: its name alone says nothing.

**Tests**: six new cases in `tests/syntax_test.cpp` (detection, `.conf`/`.cfg` left plain;
JSON keys with escaped quotes, JSONC/JSON5; TOML headers, dotted and quoted keys, inline
tables, dates, literal and triple-quoted strings; YAML keys, URLs, quoted keys, anchors, tags,
flows, lists; block scalars, their end, a `|` inside a value, quoted strings over lines; INI
desktop entries, `.gitconfig`, systemd lines), and one for ignore files and `.gitattributes`.
Failing checks now print the marked lines. 403 tests (the README said 395 after the second
group: it was 396). The fuzz target picks a file name too (`fuzz`, `.gitignore`,
`.gitattributes`) from its first byte, for the languages found by name only.

**Checked**: offscreen snapshots of a CI workflow (YAML), `docs/config.example.toml`,
`data/nordend.desktop`, Rust's `target-spec-json-schema.json`, the `.gitignore` of this
repository and of void-noctalia, a `.gitattributes` with LFS lines. Tests green in `build`,
`build-asan`, `build-tsan`; clang-tidy clean.

**Fuzzing** (short run): `nordend-fuzz-text` with fourteen types (the four new ones added), 10
minutes, 3 processes at the lowest priority, the previous corpus plus seven seeds (the YAML
workflow, `config.example.toml`, the JSON schema, a desktop entry, a D-Bus service, JSON5, TOML
and YAML edge cases): 0.64 million inputs, coverage 1864 → 2003 edges, no crash, timeout or
out-of-memory. A second run once ignore files came, the same way, with the file name picked too
and three more seeds (this `.gitignore`, ignore edge cases, a `.gitattributes`): 0.60 million
inputs, coverage 2138 → 2160 edges, no crash, timeout or out-of-memory.

**Measured** (`docs/benchmarks.md`): `compile_commands.json` (311 kB) 258 µs, 3300 lines of YAML
194 µs, 3220 of TOML 130 µs; `browser.cpp` 685 µs (662 before, within the noise).

---

## 2026-11-08 — Shell, fish, CMake, Makefiles (ROADMAP 3b-2b, second group)

**Tested by the author** (2026-11-08, installed in `~/.local`: a Makefile, a script found by its
`#!`, the Void `template`, his `config.fish`, this `CMakeLists.txt`): "funziona tutto".

**Done**: four languages and what they need in `Syntax`: `#` comments only where a word may
start (`a#b` and `$#` are no comments in shell); `$` variables written three ways
(`Variables::shell`: `$name`, `${…}`, `$1`, `$@ $# $?…`, `$(…)` lexed as code; `make`:
`$(NAME)`/`${NAME}`, `$@ $< $^…`, `$(shell …)` naming a function; `cmake`: `${…}` nested,
`$ENV{…}`, `$CACHE{…}`, `$<generator:expressions>`); heredocs (`<<EOF`, `<<-EOF` with tabs
before the closing word, `<<'EOF'`, `<< "EOF"`; `<<<` and `1 << 2` are not), carried in the
lexer's state from the line after the operator to the closing word alone on its line; a list of
builtins coloured as functions (`echo`, `printf`, `set`…); shell assignments `NAME=value` where
a command starts (line start, after `; | & ( {`, after `export`/`local`/`readonly`/`declare`/
`typeset`: `echo a=b` stays an argument; a second assignment on one command is not told apart);
Makefile lines (`target:` a function, `NAME =`/`:=`/`?=`/`+=`/`!=`/`::=` a variable, recipes
lexed as code); Lua's long brackets generalised (`long_comment` "--" or "#", `long_strings`) so
CMake gets `#[[ ]]` comments and `[[ ]]` arguments. Detection: `application/x-shellscript`,
`application/x-fishscript`, `text/x-cmake`, `text/x-makefile` (all `text/plain` subtypes here);
`.sh .bash .zsh .ksh .fish .cmake .mk .mak`; names `.bashrc`, `.profile`, `.zshrc`, `.envrc`,
`PKGBUILD`, `APKBUILD`, xbps-src's `template`, `CMakeLists.txt`, `Makefile`, `GNUmakefile`;
interpreters `sh bash dash zsh ksh mksh ash busybox fish make`.

**Tests**: `tests/syntax_test.cpp` grew to 23 cases (detection; shell words, variables,
comments in words, strings over lines, assignments; heredocs and their look-alikes; fish; CMake
commands, variables, generator expressions, bracket comments and arguments; Makefile targets,
variables, functions, directives). 395 tests.

**Checked**: offscreen snapshots of void-noctalia's `build-package.sh` and this repository's
`CMakeLists.txt`; dumps of the Void `template` and the author's `config.fish`. A `then` that
looked half coloured in the shrunken snapshot was whole at full size.
Tests green in `build`, `build-asan`, `build-tsan`.

**Fuzzing** (short run): `nordend-fuzz-text` with ten types (the four new ones added), 10
minutes, 3 processes at the lowest priority, the previous corpus plus six seeds (a build script,
heredocs and expansions, `config.fish`, this `CMakeLists.txt`, CMake brackets and generator
expressions, a Makefile): 0.8 million inputs, coverage 1211 → 1550 edges, no crash, timeout or
out-of-memory.

**Measured**: colouring `browser.cpp` 662 µs (622 µs before this group: the checks for long
comments, variables and heredocs in every step).

---

## 2026-11-08 — Rust, Python, JavaScript/TypeScript, Lua/Luau (ROADMAP 3b-2b, first group)

**Tested by the author** (2026-11-08, installed in `~/.local`, on his own files: a Rust crate,
a Python script, a Svelte project's `vite.config.ts` and `eslint.config.js`, swayimg's
`init.lua`): "tutto perfetto".

**Done**: the languages' tables moved out of the lexer into `formats/text/src/languages.{hpp,cpp}`
(word lists kept out of clang-format); the lexer grew what these languages need, each a field of
`Syntax`: nested block comments (Rust), Lua's long brackets (`--[==[ ]==]` comments, `[[ ]]`
strings, any number of `=`), strings that go on over lines (Rust's, JavaScript's template
literals; a backslash at a line's end in any string with escapes), Python's triple quotes,
string prefixes as a list (C++ `u8 u U L`, Rust `b c`, Python's `r b f u t` and their
combinations in any case, those with an `r` raw), Rust raw strings `r#"…"#` with any number of
`#`, decorators (`@name.attr`, Python and TypeScript), Rust attributes `#[…]`/`#![…]` and
`name!` macros (not `!=`), Rust lifetimes (`'a`, `'static`) told from characters (`'x'`, `'é'`,
`'\''`), ranges (`0..10`) ending a number, capitals as constants (Python, Rust, JS, Lua) or
macros (C). Language detection gained extensions, tried after the MIME type and file names:
`.ts` is Qt Linguist and `.tsx` Tiled for shared-mime-info, `.jsx` and `.luau` plain text; a
`.ts` whose first line starts with `<` stays XML. MIME types as this system names them:
`text/rust`, `text/x-python3`/`text/x-python`, `text/javascript`, `text/x-lua`. Interpreters:
`python`, `pypy`, `node`, `deno`, `bun`, `lua`, `luajit`, `luau`, with a version after the name
(`python3.12`, `lua5.4`).

**Tests**: `tests/syntax_test.cpp` grew to 17 cases: detection by extension and interpreter
(the Qt Linguist and Tiled cases, `env -S`, versions, a hidden `.rs`), and one case per language
(Rust: macros, attributes, lifetimes against characters, raw/byte strings, strings over lines,
nested comments, ranges; Python: decorators, every prefix, triple quotes, an unclosed string
ending with its line; JS/TS: templates over lines, types, decorators; Lua/Luau: long comments
and strings with levels, `nil`, Luau types). 389 tests.

**Checked**: offscreen snapshots of a Rust demo and of `tests/fuzz/make_dng_seeds.py` (a real
Python file: its docstring, constants in capitals, calls, the shebang as a comment).
Tests green in `build`, `build-asan`, `build-tsan`.

**Fuzzing** (short run): `nordend-fuzz-text`, the first byte now choosing among plain text, C++,
Rust, Python, JavaScript and Lua; 10 minutes, 3 processes at the lowest priority, 3b-2a's corpus
plus six seeds for the new languages: 1.15 million inputs, coverage 963 → 1211 edges, no crash,
timeout or out-of-memory.

**Measured**: the general lexer first coloured `browser.cpp` in 1073 µs against 780 µs for
3b-2a's (both rebuilt the same way, measured side by side); a 256-entry table of quotes instead
of `quotes.find()` after every word (−90 µs) and trying words first in each step (nothing that
starts a comment starts with a letter) took it to 622 µs, quicker than before. Quick Look on
`browser.cpp` through the helper: 1.44 ms (1.62 at 3b-2a).

---

## 2026-11-08 — Syntax colours, C and C++ first (ROADMAP 3b-2a)

**Tested by the author** (2026-11-08, installed in `~/.local`): C and C++ files coloured in
Quick Look and the info pane with Noctalia's colours, plain text as before: "va tutto bene".

**Decided with the author** (2026-11-08): eight styles (keyword, type, string, number/constant,
comment, function/macro, and a diff's added and removed lines), their colours made from the
palette, readable on the page (WCAG AA); colours in the info pane's lines too; no colours in
`config.toml` yet. 3b-2 split in two: 3b-2a the whole path with C and C++ only, 3b-2b the other
languages.

**Done**: `text::Style`, `text::Span` (start, length, style), `Text::language` and
`Text::spans` (one list per line, none without a language). In the text family, `syntax.{hpp,cpp}`:
`language_for(name, mime, first_line)` (MIME, then file names, then the interpreter of a `#!`
line, `env` and its options skipped, a version after the name allowed), `highlight`, `colour`;
one lexer driven by a table per language (line and block comments, quotes and escapes, C++ raw
strings `R"delim(…)delim"` with their prefixes, `u8""`/`L''`, digit separators, hexadecimal
floats, the preprocessor's directives with `<header>` as a string, keywords/types/constants,
`_t` names and CamelCase as types, capitals as macros, a name before `(` as a function), with
a state carried between lines for block comments and raw strings. C (`text/x-csrc`,
`text/x-chdr`) and C++ (`text/x-c++src`, `text/x-c++hdr`) share it. Protocol 3: the text answer
carries the language's name and the spans after the lines in the memfd (three 32-bit numbers
each); Nordend checks every span (inside its line, after the previous one, a known style)
before taking them. `ui::Renderer::draw_text_runs`: one shaping per line, each glyph coloured
by the run holding its byte (HarfBuzz's cluster). `theme::syntax_colors(palette)`: keyword
primary, type tertiary, string secondary, comment on_surface_variant, removed error, number
between primary and error, function between secondary and tertiary, added a green at the
primary's lightness (OKLCH), each moved in lightness until it reads on `surface_container`.
Quick Look and the info pane draw with them. The fuzz target's first byte picks the language
too.

**Tests**: `tests/syntax_test.cpp` (8 cases: languages, C++ words, numbers, strings, raw strings
over lines, comments over lines, the preprocessor, odd lines); `syntax_colors_test.cpp` (4: one
colour per style, Noctalia's colours kept as they are and apart, readable on every desktop
palette dark and light, a palette whose colours do not read mended);
`renderer_runs_test.cpp` (pixels: "MMMM" white, "éééé" red, by bytes); `helpers_test.cpp`: the
helper colours a C++ file as this process does, a payload travels whole and spans out of place
are refused (past the line, overlapping, out of order, unknown style, empty). 384 tests.

**Checked**: offscreen snapshots of a C++ demo file in Quick Look (desktop palette dark and
light) and the info pane's lines: every style as meant; the lexer's own source in Quick Look.
Tests green in `build`, `build-asan`, `build-tsan`.

**Fuzzing** (short run after the new lexer): `nordend-fuzz-text`, 10 minutes, 3 processes at the
lowest priority, the 3b-1 corpus plus three C/C++ seeds (the lexer's source, its tests, raw
strings and directives): 2.4 million inputs, coverage 278 → 963 edges, no crash, timeout or
out-of-memory.

**Measured** (`docs/benchmarks.md`): `browser.cpp` (131 KiB, 3449 lines) in Quick Look through
the helper 1.62 ms (0.81 ms without colours; colouring alone 0.76 ms in the process). Two fixes
on the way: a 256-entry table of the characters that may open something and one hash table of
words per language took colouring from 1.78 to 0.76 ms; `Helpers::load_text` returned its
result through a conditional expression, which copied every line: now moved (−120 µs without
colours, −540 µs with).

---

## 2026-11-08 — Text read by the base engine (ROADMAP 3b-1)

**Tested by the author** (2026-11-08, installed in `~/.local`, the old `image.toml` removed):
only `base.toml`, `--about` without warnings; Windows-1252 and UTF-16 files read as written, a
binary file gets the card, `browser.cpp` as before; photos, thumbnails and EXIF as before.

**Decided with the author** (2026-11-08): the image engine becomes the **base** engine
(`data/engines/base.toml`, the same `nordend-preview`), with a second family, `text`
(`shows = "text"`, `text/plain` and its subtypes). Bytes that are not UTF-8 are read as
Windows-1252, the superset of Latin-1 that browsers read "Latin-1" as (the author asked whether
the name clashed with Nordend's philosophy: no, it is a 32-entry table of our own, and Nordend
calls it "Latin-1").

**Done**: Nordend no longer reads text files. A new module `text/` (the `Text` type, `Limits`,
`Loaded` with `none`/`binary`/`unreadable`/`unavailable`, the loader, `encoding_name`), like
`picture/` for images; the text family in `formats/text/` (helper only): `decode` finds the
encoding from the bytes (UTF-8 BOM dropped; UTF-16 LE/BE after their BOM, surrogate pairs joined,
a lone one U+FFFD; valid UTF-8 kept, strict: no overlong forms, surrogates or code points past
U+10FFFF, a character cut at the end U+FFFD or, when the file goes on, left for later; anything
else Windows-1252 as the WHATWG Encoding Standard reads it), NUL means binary, then lines as
before (tabs, long lines cut on a character boundary, the last incomplete line left out) plus
`max_lines` and whether a line ended in CRLF. Protocol 2 (`engines::kProtocol`): a text request
(limits, the file's name and MIME type for 3b-2's languages, never its path) answered with the
lines joined by `\n` in a sealed memfd; Nordend checks the count, every line's length and the
seals before taking them; the helper refuses limits of zero or past 16 MiB / 64 KiB / tab 16.
`preview::read_text` is gone: Quick Look and the info pane (`summarize`, now with the MIME type)
ask `text::load_text`; `isolate::use_engines` sets the text loader to the first engine with a
text family (one set of helpers per engine). Without a text engine, text files get the
information card. A fuzz target, `nordend-fuzz-text`.

**Tests**: `tests/text_test.cpp` (8 cases: lines and tabs, CRLF, UTF-8 with its cuts,
Windows-1252 byte for byte from 0x80 to 0xFF against the WHATWG table, what UTF-8 never holds,
UTF-16 both ways with surrogates and cuts, binary, limits, files, no loader);
`helpers_test.cpp`: the helper reads the same texts as this process (eight files, three sets of
limits), a text request travels whole and too much is refused, a helper lying about a text (a
line short) is let go of; the engines' test now checks the base manifest's two families (text:
`text/x-csrc`, Python, JSON, TOML, Markdown, SVG, shell scripts). 370 tests.

**Checked**: offscreen snapshots: a Windows-1252 file with CRLF ("Il caffè costa 3€", “quotes”)
in Quick Look, a UTF-16 file's lines in the info pane (before: the card), a source file as
before. Tests green in `build`, `build-asan`, `build-tsan`.

**Fuzzing** (short run after a new parser): `nordend-fuzz-text`, 10 minutes, 3 processes at the
lowest priority, 8 seeds (UTF-8, Windows-1252, UTF-16 both ways, a BOM, cuts, binary, a source
file): 11 million inputs, coverage flat at 278 edges after the first minutes, no crash, timeout
or out-of-memory.

**Measured** (`docs/benchmarks.md`): reading `browser.cpp` (131 KiB, 3449 lines) in this
process 545 µs (517 before, in Nordend), through the helper 810 µs; the info pane's 40 lines 45
µs through the helper. An ASCII fast path (8 bytes at a time) in the UTF-8 check and `memchr`
for NUL took the in-process time from 678 to 545 µs.

---

## 2026-11-08 — Engines and their manifests (ROADMAP 3a)

**Tested by the author** (2026-11-08, installed in `~/.local`): the manifest installed and found
by `--about`; protocol 2 refused with its line and "none in …"; restored and found again;
thumbnails, Quick Look on raw files and the info pane's EXIF as before; text as before.

**Decided with the author** (2026-11-08): step 3 starts by making the image helper the first
*engine*, described by a manifest on disk rather than a list compiled into Nordend, so that an
engine packaged apart (step 8, Void subpackages) adds itself by installing a manifest. MIME types
match exactly unless a family asks for its subtypes (`subclasses = true`, for text). No cage field
yet: today the engine builds its own cage and a manifest could neither widen nor check it; it
comes with the Luau plugins (8a), where Nordend applies the cage. Text stays where it is until
3b-1.

**Done**: a new module `engines/` (no file parser): `parse_manifest` (strict: an unknown key, a
value of the wrong type, another protocol, a program given as a path, a type listed twice: the
manifest is refused, with its file and line), `Registry` (`load` reads every `*.toml` of a
directory in name order, skipping with a warning a broken manifest, a missing program, or an
engine showing a type an earlier one shows; `find(mime, type)`; `engine_of`), `default_directory`
(`engines/` next to the program in the build tree, else `../share/nordend/engines/`),
`locate_program` (next to the program, else `../libexec/nordend/`; a file name only) and the
registry in use (`set_installed`/`installed`). `data/engines/image.toml` lists the 30 types of
the old `picture::may_show`, which is gone: Quick Look and the info pane (`preview::provider_for`)
and the grid's thumbnails ask the registry (`thumbnails = true`). `isolate::use_engines` replaces
`default_program`: the helpers start the program the manifest names, and the photo information
goes to an engine with `info = true`. `nordend --about` lists the engines and their programs
("Engines: image (/usr/libexec/nordend/nordend-preview)", or "none in DIR"). CMake copies the
manifests next to `nordend` in the build tree and installs them. The tests load the shipped
manifest from the source tree (`tests/main.cpp`).

**Tests**: `tests/engines_test.cpp`, 7 cases: the shipped manifest shows exactly the 30 types of
before (and not SVG, text, PDF), a full manifest read, 18 ways a manifest is refused (with the
line), exact types against subtypes (an exact type wins over a family of subtypes), first engine
wins, a directory with good, broken and uninstalled engines, `locate_program` refusing paths.
361 tests.

**Checked**: offscreen snapshots before and after (`nordend-snapshot`, a folder with PNG, JPEG,
WebP, JXL, TIFF, a DNG and a RAF): the grid's thumbnails, Quick Look on the DNG and the info
pane's EXIF identical (one glyph of the free space in the status bar differs, `/tmp` changing).
Without any manifest, and with one speaking protocol 2: Quick Look shows the information card,
`--about` says why, Nordend carries on. Installed in a scratch prefix: the manifest in
`share/nordend/engines/`, found by `--about`; the Void template needs no change.

**Measured**: reading the manifests (`Registry::load` on the build tree's, one engine, warm
cache, 200 runs): median 54 µs.

**Open**: when two engines make pictures, `picture::load_picture` names no type to choose by, so
the first is used (logged); to settle when a second picture engine exists (8c).

---

## 2026-11-08 — Nordend 0.4.0

Step 2 (image previews) closed and released as 0.4.0, the author's choice ("tanto ci lavoriamo
molto bene fino alla versione 1"): CR3 and PEF previews and more DNGs (Pentax, an editor's
export) come in a 0.4.x when samples arrive. CMake version, README (badge, note, Versions, What's
next, At a glance: nordend 3.85 MB / 3.20 stripped, the helper 0.97 / 0.87, 46 600 + 15 700
lines, 355 tests) and features say so. The README's helper size had been written in decimal MB
at 2e-5 (1.02 / 0.91): now in MiB like the rest.

The site is taken down until its SvelteKit version (the author, the same day: "lasciamo solo
readme e basta"): `site/`, the Pages workflow and `tests/site_test.cpp` removed, GitHub Pages
switched off, the repository's homepage cleared; the README points to the repository's own
documents (features, benchmarks, the example config, F1 for the shortcuts); the Void template's
homepage is the GitHub repository.

Released: tag `v0.4.0` on `450edb1` and the GitHub release by the author. Void template on it
(here and in void-noctalia, which also dropped `exiv2-devel` and the site as homepage):
`nordend-0.4.0_1` builds clean, its run dependencies without libexiv2.

---

## 2026-11-08 — exiv2 out of Nordend (ROADMAP 2e-5)

**Tested by the author** (2026-11-08, installed build, fresh cache): "funziona tutto".

**Done**: exiv2 no longer a dependency: out of the top CMakeLists (the tests find it quietly,
for the reference comparison and `nordend-bench-previews` only), out of `formats/image`'s link,
`FdIo` (exiv2's input adapter) removed from `fd_file`; the Void template and the build
instructions (README, site) no longer ask for `exiv2-devel`.

**Measured** (`docs/benchmarks.md`): the preview helper `nordend-preview` 9 -> 8 direct
libraries, 21 -> 17 loaded (`libexiv2` 4.1 MB, `libexpat`, `libinih`, `libINIReader` gone;
brotli stays, libjxl's); after its warm-up RSS 10.3 -> 7.8 MB, PSS 5.8 -> 3.4 MB, anonymous 1.2
-> 0.65 MB (each helper; up to 8 run); from spawn to its cage closed 4.4 -> 3.3 ms (median of
40). Binary size unchanged (exiv2 was a shared library). Tests green in `build`, `build-asan`,
`build-tsan` (356).

**Fuzzing, the long run closing 2e** (2026-11-08, an hour, the five targets side by side, 3
processes each, at the lowest priority while the author played): `nordend-fuzz-camera` 1.6
million inputs, `-picture` 3.2 million, `-tiff` 37.2 million, `-dng` 31.9 million, `-ljpeg` 41.9
million; no crash, timeout or out-of-memory.

**Open**: the cage could now refuse mapping files (only exiv2 asked for it): to be proposed.

---

## 2026-11-08 — No more sidecar ratings (ROADMAP 2e-4)

**Tested by the author** (2026-11-08): EXIF as before, no stars row; an ORF renamed and the
rename undone, its sidecar following.

**Decision** (the author, 2026-11-08, in place of reading `xmp:Rating` ourselves): Nordend
shows its own ratings only (ROADMAP 5, in extended attributes); editors' sidecars (darktable,
Lightroom, Capture One...) become a plugin (8c). So the stars from `FILE.xmp` leave the info
pane until step 5 (the author's sidecars in "piramide vincent" all said 0). Moving, renaming and
trashing a photo's darktable sidecars along with it stays: that is file handling, not reading.

**Done**: `read_photo_info(fd)` and `formats::photo_info(fd)` without a sidecar; Nordend no
longer opens `FILE.xmp`, the helper gets one descriptor for a photo's information; the warm-up
no longer reads a sidecar (`shot.jpg.xmp` out of it); `PhotoInfo::rating` kept, empty, for step
5. exiv2 is no longer called by Nordend's code: only linked, and its input adapter (`FdIo`)
unused, until 2e-5.

---

## 2026-11-08 — TIFFs whose data cannot fill them refused at once (2c follow-up)

**Found** by the 10-minute fuzz after 2e-3 (`nordend-fuzz-picture`, 2 timeouts, both real in the
release build): 3 kB TIFFs of one uncompressed strip with no byte count, claiming 172 MP and
151 MP; the decoder filled the missing data with zeros: 2.9 s and 0.9 s of work, 170 MB
allocated. The same kind of work amplification closed in the DNG reader at 2d-3.

**Done**: before allocating, the strips' or tiles' bytes present in the file must be able to
fill the picture: uncompressed at least half (a file cut short still shows its top, as before),
compressed at most the scheme's largest expansion (PackBits 64, Deflate 1100, LZW 2800, JPEG
8192). Both files kept as `tests/data/image/tiff/broken-huge-none{,-2}.tif` (refused, under 200
ms). The 13 real TIFFs of the author's folder decode as before.

---

## 2026-11-08 — The info pane's EXIF read by Nordend (ROADMAP 2e-3)

**Done**
- `src/formats/image/src/camera/info.{hpp,cpp}`: the info pane's fields without exiv2, each
  written as exiv2 0.28 printed it (its printing rules read in its source, the code ours):
  ExposureTime ("1/250 s" when it reduces to a fraction of 1, else the seconds as C++ prints a
  float: "2.5 s"; "(a/b)" for zero or a signed type), FNumber ("F" and two significant digits),
  ISO (first value), FocalLength (one decimal, "mm"), ExposureBias (reduced, signed, "0 EV"),
  the program, metering, flash and white balance tables ("(n)" for a value not in them), date,
  make and model (`camera_of` as before), software and lens as text (no lens database).
  Where they are looked for, as exiv2 merged them: the raw's IFD0 and EXIF IFD, then its
  JPEG's (RW2's IFD0 holds Panasonic's own tags: the camera's name only in the JPEG of tag 0x2E;
  RAF all in its JPEG). The size: per format as for the previews; PNG, GIF and WebP (VP8, VP8L,
  VP8X) from their headers; JPEG XL stays unknown, as with exiv2.
- `camera::read(file, false)`: type, size and orientation only, no previews walked.
- `photo.cpp`: the fields from the new reader; only the sidecar's rating still through exiv2
  (2e-4).
- The exiv2 comparison gained TIFFs made in the test with every way a value is written (long
  exposures, odd and zero fractions, signed types, values not in the tables, trailing spaces).

**Tested by the author** (2026-11-08): "funziona tutto" (info pane on his ORFs and the samples).

**Measured** (`docs/benchmarks.md`): the same information as exiv2 on every fixture, sample and
the author's 30 ORFs, and on 7 made-up TIFFs; reading it 7 to 100 times quicker (ORF 3.05 ->
0.03 ms), 30 -> 28 system calls per ORF.

---

## 2026-11-08 — Raw previews found by Nordend's own reader (ROADMAP 2e-2)

**Tested by the author** (2026-11-08, installed build, fresh cache): "funziona tutto" (the sample
folder in the grid and Quick Look, his ORFs, the info pane).

**Done**
- `src/formats/image/src/camera/previews.{hpp,cpp}`: the previews of a camera file without
  exiv2. TIFF-like files (TIFF, NEF, CR2, ARW, ORF, RW2, SRW, DNG, 3FR, ERF): every IFD of the
  chain, its SubIFDs and theirs; a JPEG by `JPEGInterchangeFormat` or as an old-style JPEG strip
  (CR2's IFD0), a reduced 8-bit RGB/YCbCr image as a TIFF preview (not in CR2: sensor-like);
  sensor data never (CFA, LinearRaw, CR2's slices). Maker notes: Olympus / OM System (thumbnail,
  CameraSettings preview), Nikon (PreviewIFD), Samsung (PreviewIFD), each read through a window
  of the file as long as the note (no longer read whole: an ORF's is 1.8 MB, holding its
  preview). RAF: the JPEG in its header and that JPEG's EXIF thumbnail; RW2: the JPEG of tag
  0x2E and its thumbnail; a JPEG: its EXIF thumbnail and Olympus maker-note preview. The main
  image's size as exiv2 gave it per format (TIFF: the first full-resolution IFD of IFD0 and its
  SubIFDs not holding a JPEG; CR2: PixelX/YDimension; RW2: SensorWidth/Height; ORF: IFD0; RAF:
  record 0x100 of its raw header) and the EXIF orientation.
- `tiff::extract`: one IFD's image copied out as a TIFF of its own (the decoder and the
  JPEG-in-TIFF check read TIFFs); `tiff::Source` over a window of the file,
  `Container::headless` for a structure without its header (Olympus's note).
- `preview.cpp`: the same choice as before (shapes, order, broken ones passed over, the
  Panasonic crop), its candidates from the reader; exiv2 no longer used for previews. CRW and
  MRW get the plain message (decided with the author).
- Caught by the comparison with the exiv2 reference before the author saw anything: CR2's
  sensor IFD (a lossless JPEG, compression 6) taken for a preview; RAF's JPEG size beyond the
  first 64 kB read (now up to 256 kB when needed); and, after the note window, a Nikon Coolscan
  note's preview IFD pointing past the note (the window is now as long as the note, as exiv2
  reads it).
- `nordend-fuzz-camera` (seeds: the first 96 kB of the sample raws, kept locally);
  `nordend-bench-previews ours|exiv2 RUNS SIDE FILE...` (built with the exiv2 reference).

**Measured** (`docs/benchmarks.md`): the same previews as exiv2 on the fixtures, the 33 readable
samples and 30 of the author's ORFs (3 379 checks); finding the preview 3 to 100 times quicker
(ORF 3.5 -> 0.03 ms for the thumbnail, 4.2 -> 0.7 ms for the 3200x2400 one with its bytes); 35 ->
22 system calls per ORF. Fuzzing: an hour, 5.7 million inputs, clean (before the note window), then 20 minutes, 1.3
million, clean. Tests green in `build`, `build-asan`, `build-tsan` (355).

**Open**: Pentax maker-note previews (no PEF sample yet), CR3 (no sample yet), old-style
Olympus maker notes ("OLYMP\0", E-1 era: none in the samples).

---

## 2026-11-08 — A scanner's TIFF shows its scan, not its thumbnail (2c follow-up)

**Found** on a sample the author added (Nikon Coolscan IV ED): IFD0 is a 320x218 reduced image
(NewSubfileType 1) and the 869x593 scan sits in IFD0's SubIFD; the decoder looked for a
full-resolution image in the main chain only, so it showed the thumbnail. The 2c comparison
with libtiff could not see it (it compared first images too).

**Done**: the first full-resolution image of the chain, else of the SubIFDs, else the first
image; only IFDs with a width, and never sensor data (CFA, LinearRaw). A test builds such a
TIFF (fails without the change); `nordend-fuzz-tiff` 10 minutes on 4 processes, 6.1 million
inputs, clean. **Tested by the author** (2026-11-08): the scan shown, in its thumbnail and in
Quick Look.

---

## 2026-11-08 — exiv2 as a reference only (ROADMAP 2e-1)

**Decisions** (with the author): the lens only from what the file writes as text (no lens
database: `Exif.Photo.LensModel`, as today); CRW and MRW get the plain message; one commit a
sub-step (2e-1 reference, 2e-2 raw previews, 2e-3 EXIF, 2e-4 XMP rating, 2e-5 exiv2 out). The
author fetches CR2, CR3, PEF and a recent NEF from raw.pixls.us.

**Done**
- `tests/exiv2_reference.{hpp,cpp}`: Nordend's exiv2 code as it was at `b27367a`
  (`preview.cpp`, `photo.cpp`, exiv2's input over a descriptor), moved into the tests under
  `nordend::formats::image::reference`, unchanged.
- `tests/exiv2_reference_test.cpp`, built only when pkg-config finds exiv2: for every fixture,
  every file of `NORDEND_RAW_SAMPLES` and of the folders in `NORDEND_EXTRA_SAMPLES`
  (colon-separated: the author's photos, never in the repository), the embedded preview at 160,
  1600 and 4000 px (bytes, size, crop, orientation, full size) and the photo information equal
  to the reference's.

**Measured**: green on the 15 fixtures, the 28 samples and 30 of the author's ORFs (with their
darktable sidecars): 2 949 checks in 1.4 s.

**Tested by the author** (2026-11-08): 3 213 checks green with the samples he added the same
day (Nikon Z 6II, Z 7II, Z 8; Canon EOS 5DS, 1D X, 600D, 70D, M3, 40D, 5D Mark III; two
"CR2" that are CHDK sensor dumps without metadata or preview, and a PowerShot CRW: not read, as
decided). Committed as `38647f8`.

---

## 2026-11-08 — DNG opcodes: gain maps and lens warp (ROADMAP 2d-4)

**Tested by the author** (2026-11-08, installed build, fresh cache): test plan passed (DJI's
corners as bright as the rest, no lines, straight shores; the other DNGs as before);
`nordend-decode`: DJI in a 2560x1440 box 109.1 ms without opcodes, 141.0 ms with them.

**Done**
- `src/formats/image/src/dng/opcodes.{hpp,cpp}`: OpcodeList1/2/3 read big-endian (whatever the
  file's order), sizes and values checked before allocating (grids up to 2^20 points, gains
  0-16, finite numbers). `GainMap` in lists 2 and 3 (maps of ones dropped), `WarpRectilinear` in
  list 3 (green's coefficients when there are three planes: the planes differ by under half a
  pixel at the sizes developed). FixBadPixelsConstant/List skipped (a site is averaged with
  three others at least); opcodes flagged optional or skippable for previews skipped; anything
  else the file requires (or a gain map after the warp, or on a pitch other than 1 or 2) stops
  the development and `load()` shows the previews, as the DNG specification asks.
- `develop()`: gain maps applied to the averaged values per output pixel (the maps are smooth
  and the averaging linear): list 3 per colour; list 2 per site of the 2x2 block (pitch 2 picks
  one site: red, blue, or one green whose gain is averaged with the other's). The warp is a last
  pass over the developed picture (bilinear, SSE2 with a portable fallback).
  `DevelopOptions::opcodes` (default on) lets the LibRaw comparison leave them out (LibRaw
  applies none of list 3).
- `nordend-decode --raw` times the development at half size and in a 2560x1440 box, with and
  without opcodes. Fuzz seeds with every opcode shape (`cfa16-opcodes`, `linear-opcodes`).
- **Fixed, a slip of mine in 2d-3** (`719a942`, seen in this step's Quick Look snapshot): thin
  lines across a developed DNG reduced to fit (the DJI in Quick Look: pairs of lines a few
  hundred pixels apart, both ways). `shares()` worked out the output pixel a block starts in as
  `i / ratio`, which in doubles can come out just under an output's edge (block 1025 of 4000 into
  1920: just under 492); that block then went whole into the pixel before, one pixel too bright
  and the next too dark. Now moved on to the right pixel; checked for every size up to 600
  blocks (every output gets exactly its share), and a test (18 blocks into 14).
- Fixed too (the author's OK): a DNG with DefaultCropSize but no DefaultCropOrigin (or the other
  way round) lost its crop; the missing one now takes the specification's default (origin 0, 0;
  size the rest of the area). None of the samples is affected (all have both).

**Measured** (`docs/benchmarks.md`): DJI in a 2560x1440 box 108.6 -> about 137 ms (gain map
about 8, warp about 18); the other samples unchanged (the S22's four maps are all ones).
Fuzzing an hour on 4 processes with the new seeds: `nordend-fuzz-dng` 70.5 million inputs, no
crash, timeout or out-of-memory. Tests green in `build`, `build-asan`, `build-tsan`.

**Decisions** (with the author): unknown required opcodes fall back to the preview; bad pixel
fixes are skipped.

**Open**: the warp's geometry checked by tests and by the author's eye only (the DJI's preview
is framed differently).

---

## 2026-11-07 — DNG fuzzing and timings (ROADMAP 2d-3)

**Tested by the author** (2026-11-07, installed build, fresh cache): "funziona tutto". In his
Quick Look (about 1200 px) the M240 took 183 ms (it was 274-323), the Canon 105 ms; the other raws
as before.

**Decisions** (with the author): the "sharp at 100 %" of 2d's "done when" moved to step 6, with
the zoom (a full-resolution demosaic there).

**Done**
- A work limit found before fuzzing, by reading: the lossless JPEG decoder filled data that
  ended early with zeros, so a 1 kB DNG could claim a 200 MP strip (200 million values decoded
  from nothing, and up to 200 MB allocated by `develop()` before reading a byte). Now every value
  costs at least a bit, as in any lossless JPEG: `find_raw` refuses a compressed strip or tile
  under a byte per 8 values, an uncompressed one shorter than its rows, and any not in the file,
  before anything is allocated; `decode_lossless` refuses a stream too short for its frame.
- Fuzz targets `nordend-fuzz-dng` (container, levels, colour, sensor data, development to a
  64x64 box) and `nordend-fuzz-ljpeg`; seeds from `tests/fuzz/make_dng_seeds.py` (six small
  DNGs: 16-bit and packed 12-bit strips, 8-bit with a linearization table, lossless JPEG strip
  and tiles, linear raw with a tone curve) and the 12 lossless JPEG fixtures.
- Quicker (`docs/benchmarks.md`): developed straight to the size shown (half-size blocks
  averaged by area on linear light into the box: no picture in between, no `scale_to_fit`; a
  straight path when nothing is reduced), Huffman tables of 12 kB (canonical decoding for codes
  over 11 bits) instead of 140 kB, the colour loop without branches on the data (tone curve as
  one line through the largest and smallest colour, `maxss`/`minss`, indexes limited as
  integers).

**Measured**: fuzzing an hour on 2 processes each: `nordend-fuzz-dng` 30.9 million inputs,
`nordend-fuzz-ljpeg` 60.7 million (plus a 5-minute run of each before, 1.9 million each): no
crash, timeout or out-of-memory. Quick Look (offscreen, 2560x1440): DJI 249 -> 169-187 ms, Canon
110 ms, M240 296 -> 256-262 ms with its thumbnail cached (aimed at: 250; its lossless JPEG,
one stream, is 100 ms of it).

**Open**: the M240 a few ms over 250 in Quick Look; the 70 ms from `load()` to the screen are
the same for every format (the memfd-per-helper proposal would cut ~10 of them).

---

## 2026-11-07 — DNGs developed to look at (ROADMAP 2d-2)

**Tested by the author** (2026-11-07, installed build, fresh cache): "tutto perfetto". His
Quick Look asked about 1200 px, so the DJI (960) and the Canon (1024) kept their previews by the
4/3 rule; the M240 developed in 274-323 ms (its thumbnail 172 ms the first time), the M8 in 90
ms; the Samsung S22 and the GX20 on their full previews; the other raws as before.

**Decisions** (with the author)
- Developed only when the previews are too small: when the largest would be stretched more than
  4/3 to fill the box asked (either way round). Quick Look at 2560x1440 develops the DJI, the
  Canon, the M240 and the M8; the Samsung S22 and the GX20 keep their full-size previews; the DJI
  (960) and the Canon (1024) keep theirs for thumbnails, the M240 (160) is developed for them.
- The look: the file's ProfileToneCurve when it has one, else a light curve of ours; no exposure
  of our own beyond BaselineExposure ("stiamo leggeri": the author, looking at the DJI next to its
  preview and darktable, which adds about +0.7 EV by default).
- Tone curves applied as Adobe's DNG SDK does (RefBaselineRGBTone: the largest and smallest
  colour through the curve, the middle one kept between them), not colour by colour, which made
  the DJI's sky an inky blue. In linear sRGB (Adobe works in ProPhoto): a difference noted.

**Done**
- `src/formats/image/src/dng/colour.{hpp,cpp}`: the DNG specification's colour (chapter 6): the
  neutral (AsShotNeutral, else AsShotWhiteXY, else D65), its temperature found by iterating
  (McCamy's CCT), ColorMatrix/CameraCalibration/ForwardMatrix of the two illuminants mixed by
  inverse temperature (the DNG SDK's temperatures for the EXIF light sources), AnalogBalance;
  forward matrix when there is one, else the inverse colour matrix and a Bradford adaptation to
  D50; then XYZ (D50) to linear sRGB. BaselineExposure + BaselineExposureOffset (clamped to +-4
  EV); ProfileToneCurve read and checked.
- `src/formats/image/src/dng/develop.{hpp,cpp}`: `develop()`: Bayer 2x2 blocks (or 2x2 linear
  raw pixels) averaged into one pixel, m x m blocks into one when the box asked is small (only
  the thumbnails so far: at 2560x1440 m stays 1); black with its repeat and its per-row and
  per-column deltas, scaled to the white level as the specification says; white balance with
  every colour clipped at 1 (a sensor full in every colour stays white); one matrix with the
  neutral and the exposure in it; the tone curve; sRGB through a table; default crop; IFD0's
  orientation. Rows two at a time from the bands of 2d-1. A usual-case path for Bayer files
  whose black repeats in 2x2 (all six samples), the general one otherwise; `minss`/`maxss`
  through SSE intrinsics (GCC makes std::min/max of floats into a dozen instructions).
- `load()`: a DNG whose previews are not enough is developed; when that fails for any reason
  the previews are used as before. `nordend-decode --raw` also times the development.
- `tiff::Source::read_into` (a kept buffer: no zeroing, no allocation per band); 16-bit
  samples in the machine's byte order copied with memcpy.
- Tests: colour (a camera seeing linear sRGB gives the identity through both the colour and
  the forward matrix; a neutral is white; two illuminants pick the nearer; exposure; no matrix),
  development of DNGs built in the test (18 % grey gives 118 at every pixel; the look keeps it
  grey; a full sensor stays white; black per row; active area and default crop; m x m blocks;
  what is refused), `load()` developing a DNG whose 16x16 preview is too small for 64 and
  keeping it for 16, and the six real DNGs developed without the look next to LibRaw's
  `dcraw_process` (half size, camera white balance, sRGB, no automatic brightness, clipped): a
  16x12 grid of mean colours, mean difference 0.1-1.7 levels, worst cell 14.

**Measured** (`docs/benchmarks.md`): Quick Look (offscreen, helpers caged, 2560x1440) from
Space to the sharp picture: DJI 249 ms, Canon 110, M240 296 (its thumbnail was being developed
at the same time). In one process: `load()` M240 216 ms, DJI 195, of which the final
`scale_to_fit` 27-43 ms.

**Slips** (mine): two tests wrong at first, not the code (the per-row black scaled against a
fixed range, the specification wants white minus the whole black; the test's signed fractions
over 10^7 overflowed past 214); `std::clamp` and an unsigned 64-bit conversion cost three
times what they should in the colour loop; the per-colour tone curve (above).

**Open**: M240 in Quick Look above the 250 ms aimed at: the final scaling (27-43 ms) could be
folded into the development, and the colour stage vectorised (to be proposed). The DJI's
corners are dark: its GainMap is 2d-4. The light curve itself was looked at on four files next
to darktable and kept as it is.

---

## 2026-11-07 — DNG sensor data, our own reader (ROADMAP 2d-1)

**Tested by the author** (2026-11-07): the three DNGs moved into `raw_test_photo_new`; the
`dng:*` tests (LibRaw comparison included) and the whole suite green; `nordend-decode --raw` on
every DNG as expected.

**Decisions** (with the author)
- 2d as proposed, updated after the author's three new DNGs (Samsung S22 Ultra, DJI Mavic Air 2,
  Canon 350D through Adobe's converter): the Samsung carries a full-size JPEG preview and will
  never need developing; the DJI (960x720 preview of 48 MP) and the Canon (1024x683) will, like
  the M240 (160 px) and the M8 (320 px). Added to the plan: the DJI's OpcodeList3 (GainMap +
  WarpRectilinear) as 2d-4 right after 2d-3; ProfileToneCurve when the file has one;
  CameraCalibration in the colour chain; linear raw (3 samples) read too.
- LibRaw (`libraw-devel`, installed by the author) is the reference for the tests only: found
  by pkg-config (`libraw_r`), linked into `nordend-tests` when present, never into Nordend or
  the helper.
- The author's DNGs go in one folder with the other raws (`NORDEND_RAW_SAMPLES`); the LibRaw
  test reads every `.dng` there, whatever its name.

**Done**
- `src/formats/image/src/dng/ljpeg.{hpp,cpp}`: lossless JPEG (SOF3) of our own: 2-16 bits, 1-4
  components 1x1, one interleaved scan, predictors 1-7, point transform, restart intervals of
  whole lines (others refused), byte stuffing; tables and lengths checked; data that ends early
  decodes as zeros; lines given one at a time to a callback. Huffman: an 11-bit table that
  gives the decoded difference directly when code and extra bits fit, an 11-bit table of codes,
  a 16-bit one for the long codes, on the heap.
- `src/formats/image/src/dng/raw.{hpp,cpp}`: `find_raw` (the main IFD: NewSubfileType 0, CFA
  or LinearRaw, the largest, in IFD0's chain and its SubIFDs), `Raw` (size, samples, bits,
  compression, CFA pattern through CFAPlaneColor, linearization table, black level with its
  repeat and deltas, white level, ActiveArea, DefaultCrop), `read_rows` (bands: 64 rows of a
  taller strip, a strip, a row of tiles; uncompressed strips read by pread a band at a time,
  lossless JPEG strips decoded straight into bands, so a sensor is never whole in memory),
  `read_all` for tests and tools. Uncompressed 8 and 16 bits in the file's byte order, other
  depths packed highest bit first, rows on whole bytes. Not read (reason given, the preview
  stays): Deflate, JPEG XL, lossy JPEG, floats, more than 16 bits, planes, non-rectangular CFAs.
- `tiff::Ifd::reals` (integers, RATIONAL, SRATIONAL, FLOAT, DOUBLE) and the DNG tags.
- `nordend-decode`: a camera raw now shows what `load()` shows (its largest preview), not the
  first image of its TIFF structure (it showed the DJI's 160x120 thumbnail); `--raw OUT.pnm`
  reads a DNG's sensor data, prints the time and writes the stored values as 16-bit PNM.
- Tests (`tests/dng_test.cpp`): 12 lossless JPEGs made by libjpeg-turbo 3 (`tests/data/image/
  dng/make.sh`: grey 8/12/16 bits, predictors 1-7, point transform, restarts, RGB 14 bits) equal
  to djpeg's decoding; cut and byte-flipped streams; DNGs built in the test (8/10/12/14/16-bit
  strips, linearization and levels, lossless JPEG tiles cut at the edges, linear raw in two
  strips, a reader that stops, what is refused, a file cut anywhere). `tests/dng_libraw_test.cpp`:
  the six DNGs (M240, M8, GX20, DJI, Canon, Samsung) equal LibRaw's values at every site.

**Measured** (`docs/benchmarks.md`): sensor data read 2-4 times faster than LibRaw's `unpack`;
M240 134 ms, Samsung 179, Canon 46, DJI 74, M8 18, GX20 38. The decoder alone on the M240's
strip went from 191 to 99 ms with the tables above.

**Slips** (mine, fixed before the tests ran): the first Huffman tables lived inside the headers
struct, four of 140 kB on the stack; a negative difference divided by 256 rounded the wrong way
in the throwaway benchmark (the checksum showed it at once).

**Open**: nothing is shown differently yet: development comes in 2d-2.

---

## 2026-11-07 — A home page, the documentation under /docs, a new message

**Decisions** (with the author)
- Nordend's message: "A native file manager for Wayland: fast, light and safe. No GTK, no Qt,
  no GLib: C++20 straight on Wayland and OpenGL ES." ("without dependencies", the author's first
  wording, would not be true: 17 libraries; "no toolkit" is.) "Made for photographers" is gone
  from the README and the site; photos stay as one feature among others.
- The README says once, plainly, that TIFF, PGM and PPM are read by Nordend's own code (checked
  against libtiff, fuzzed) and that files are read in a caged helper.

**Done**
- `site/index.html` (+ `home.css`, `home.js`): a home page: the message, Install / Read the
  docs / GitHub, the screenshot, three cards Fast / Light / Safe with their figures, "Its own
  readers" with the formats as tags, six features, "At home on any desktop, right at home on
  Noctalia", a footer. The alpine hero (contours, the ridge at dusk) as in the documentation.
- `site/docs/` (moved with git mv): the documentation as it was, with `../images/` and
  `../nordend.svg`, "Docs" beside the brand (which leads home), its opening text with the new
  message. `site/tokens.css`: the colours and type shared by both.
- Old one-page links (`…/nordend-fm/#install/source`, in the README and maybe elsewhere) are
  sent on to `docs/` by a few lines in the home page (checked with bun on seven addresses); the
  README links straight to `docs/`. The Pages workflow copies the folder (`cp -r`); the shortcut
  test reads `site/docs/index.html`.
- Looked at with headless Firefox: home dark and light at 1440 px, home at 390 px, the guide in
  `docs/` with its pictures.

---

## 2026-11-07 — Our own TIFF reader (ROADMAP 2c)

**Open** (the author checks it as he uses Nordend): Quick Look neighbours made in advance that
took 4.5-4.7 s while the fuzzers and a game held the CPU; to look at again on an idle machine
(Space and the arrows in a folder of ORFs, the "made in advance" lines with NORDEND_LOG=debug).

**Tested by the author** (2026-11-07): the 12 TIFFs of `fotografia/tiff_test_pictures` in the
grid and Quick Look (21 ms for 707x397 to 553 ms for 5600x4200; the JPEG one too), the caged
helpers on; ORFs as before (75-98 ms asked directly). Two neighbours made in advance arrived
after 4.5-4.7 s while the fuzzers held 6 cores: *to be checked again on an idle machine*.

**Decisions** (with the author)
- Our own reader rather than libtiff (a table of pros and cons, discussed): libtiff would add
  about 1.7 MB of libraries to every helper (libtiff 594 KB, zstd 817 KB, libjpeg 666 KB, lzma
  199 KB, jbig 54 KB) and a dozen codecs we do not need, with a long CVE history; and the DNG
  reader (2d) and exiv2's replacement (2e) need a TIFF container of ours anyway, so with libtiff
  we would have had two TIFF codebases. The risk of new code is met with exact comparisons
  against libtiff, fuzzing from day one, and the cage.
- Scope: classic TIFF and BigTIFF, both byte orders; strips and tiles; chunky and planar; no
  compression, LZW, Deflate (zlib), PackBits; predictors 2 and 3; 1/2/4/8/16-bit integers and
  16/32/64-bit floats; grey (either way), RGB, palette, CMYK (naive), associated and unassociated
  alpha; the first full-resolution image; Orientation. Then, the same day, JPEG inside TIFF
  (one of the author's 12 sample TIFFs used it): each strip or tile is spliced with the shared
  JPEGTables and decoded by wuffs (RGB, YCbCr 4:2:0/4:4:4, grey; strips and tiles), no new
  library. Not yet: the old "style 6" JPEG, CCITT G3/G4, ICC profiles (sRGB assumed).

**Done**
- `src/formats/image/src/tiff/`: `container` (Source over a file with pread or bytes in
  memory; IFDs with every offset and count checked; next-IFD pointer optional, as small EXIF
  blocks end right after their entries; loops and long chains stopped), `codecs` (PackBits and
  TIFF LZW ours, early change, the pre-1991 LZW refused; Deflate through zlib; every decompressor
  writes at most the expected size, short data padded as libtiff does), `decode` (layout checks
  before any allocation: sides up to 2^20, 8 samples a pixel, strips/tiles up to 2^22, 1 GiB a
  chunk, the picture limit; then chunk by chunk, read with pread, never the whole file).
- The old `TiffReader` and `decode_tiff_rgb8` are gone: EXIF orientation, the Panasonic crop
  (RW2's own magic: `any_magic`), the DNG JPEG-in-TIFF previews and the raws' small TIFF
  previews all go through the new container and decoder.
- Routing: a file with TIFF's magic is a camera raw when an IFD or SubIFD holds a CFA or
  LinearRaw image, a 10/12/14-bit one (Samsung SRW leaves out the CFA tag: found when every raw
  sample was compared, before the author saw it), a DNGVersion tag, or is a CR2; raws keep their
  embedded previews. Anything else is a plain TIFF, decoded by us without exiv2; one that does
  not decode still tries the stored previews (a raw we failed to recognise keeps its preview),
  and keeps the TIFF's reason when there is none.
- Fixtures: `tests/data/image/tiff/make.sh` (ImageMagick 7 with libtiff, and libtiff's tiffcp
  for LZW and Deflate without a predictor, which ImageMagick adds on its own) writes 30 TIFFs of
  37x29 (odd, so strips and tiles end short) with ImageMagick's own decoding of each as PNG; 280
  KB in all.
- Fuzzing: `NORDEND_FUZZ=ON` (clang only, `build-fuzz`): `nordend-fuzz-tiff` (the reader from
  memory, 4 MP cap) and `nordend-fuzz-picture` (the whole family through the registry, from a
  memfd, as the helper runs it).

**Measured**
- The author's 12 TIFFs (`fotografia/tiff_test_pictures`, found online: 512x512 to 5600x4200,
  uncompressed, Deflate, LZW, JPEG YCbCr, associated and unassociated alpha, ICC profiles, a
  "CMYK" sample that is RGB inside): **12 of 12 identical to libtiff** (ImageMagick 7 with
  libtiff 4.7.1), difference 0 on every channel; 2 ms (512x512) to 480 ms (5600x4200).
- 36 of the 36 valid fixtures (29 + 7 JPEG ones, generated with ImageMagick and tiffcp) decode
  identical to libtiff's decoding, pixel for pixel
  (difference 0 on every channel), BigTIFF, floats, CMYK, palette, planar and tiled included;
  the palette needed libtiff's rounding (v*255/65535) instead of a shift.
- Every byte of an LZW TIFF set to 0xFF in turn (a few thousand files): a picture or a plain
  reason each time, no crash (test).
- Fuzzing, first run (`nordend-fuzz-tiff`, 4 processes, 41 minutes, 11.7 million inputs, a
  corpus of 583): **no crash, 8 timeouts**. All the same story: a TileWidth tag slipped into a
  TIFF of strips (6 KB, 37x29) made the reader expect tiles of up to 1 GB each, allocated and
  zero-filled: 1.2 to 4.6 s per file in the release build. Fixed with two general limits: tiles
  never larger than the image rounded up to 16 a side, and all chunks together decompressing
  to at most four times the picture's own size (64 MB at least). The 16 slow and timed-out
  inputs are now refused in 0 ms; one is kept as `tests/data/image/tiff/broken-tile-tag.tif`
  (test: damaged in under 200 ms). The author's 12 TIFFs stay identical to libtiff.
- Fuzzing the whole image family (`nordend-fuzz-picture`, 2 processes): **a crash after 7
  minutes**, not in our reader: a file with TIFF's magic that our reader refuses goes on to
  exiv2 for stored previews, and exiv2's safe arithmetic throws `std::overflow_error`
  ("Overflow in addition"), which our `catch (const Exiv2::Error&)` did not catch: terminate.
  In Nordend it would have cost one helper ("Preview unavailable"); still ours to fix. Every
  call into exiv2 now catches `std::exception`. The file is kept as
  `tests/data/image/tiff/broken-exiv2-overflow.tif` (test: a plain reason, no exception).
- After both fixes: `nordend-fuzz-tiff` one hour, 4 processes, timeout 2 s: **33.5 million
  inputs, 0 crash, 0 timeout, 0 out of memory** (corpus 732, coverage 1295 edges);
  `nordend-fuzz-picture` 30 minutes, 2 processes: **1.24 million inputs, 0/0/0** (corpus 839).
  In all, about 1 h 40 min and 45 million inputs on the TIFF reader, 37 minutes on the whole
  family.
- All raw samples, both thumbnail sizes: same source, size and pixels (md5) as before the
  reader; the 60 TIFF pictures through the caged helper in report mode: identical, no system
  call reported.

---

## 2026-11-07 — Parsers out of Nordend, a modular layout for previews (ROADMAP 2b-3)

**Tested by the author** (2026-11-07): the info pane shows camera, lens, exposure and the
darktable stars as before; `/proc/PID/maps` of the running Nordend: 0 lines of exiv2, libjxl,
libwebp. `nordend-bench-start -n 10` in `fotografia`: main 3.4 ms (4.8 in 7.6), first frame
shown 68.7 ms median (64.5 in 7.6, but another folder and possibly another Mesa: a same-day
comparison with v0.3.1 is still to do). The helper check raced again with the 30 s idle close
(no Space pressed before it): my test plan's fault.

**Decisions** (the author: "creiamo una struttura modulare, intelligente": images now, then
text, video and the rest)
- `src/picture/` (`nordend::picture`): what Nordend does with a picture whatever its source: the
  `Image` type, `apply_orientation`, `scale_to_fit`, the thumbnail cache's PNG (`encode_png`,
  `png_text`, and `decode_png`, PNG only, through wuffs), wuffs itself (`decode_wuffs` returns
  the raw EXIF block; the orientation is read by whoever knows EXIF), and how a picture is asked
  for: `LoadRequest`, `Loaded`, `Failure`, `set_loader`/`load_picture`,
  `set_info_loader`/`load_photo_info`, `may_show`, the `PhotoInfo` struct. Linked by Nordend.
- `src/formats/<family>/`: the parsers, one module per family, linked into the helper (and
  tests and development tools), **never into Nordend: the linker enforces it**. Today
  `formats/image` (`nordend::formats::image`: decoders, raw previews, EXIF/XMP through exiv2,
  `recognises(head)`); text, video and the others will be siblings.
- `src/formats/` registry (`nordend::formats`): `make_picture(fd, w, h)` and
  `photo_info(fd, sidecar_fd)` ask each family in order whether the first 64 bytes are its own
  (never the name); unclaimed files go to the image family (camera raws by MIME). A new family:
  its module, one line in the registry.
- `src/isolate/`: transport and cage only, knows no format. Protocol: `Request::kind`
  (`picture`, `photo_info`), up to two descriptors (the file, its `.xmp` sidecar), the
  information packet (`kInfoMagic`, numbers, 13 text fields of at most 255 bytes;
  `encode_info`/`decode_info`), packets up to 8 KiB. The client's exchange is one generic
  `exchange` + `run` with an `accept` callback; `Helpers::photo_info(path)` opens the file and
  `path.xmp` itself (regular files only) and sends both.

**Done**
- Moved with `git mv` (history kept): `src/image` -> `src/formats/image`; `scale`, `png` and
  the wuffs files -> `src/picture`. Every user updated; the info pane reads EXIF through
  `picture::load_photo_info`, i.e. the helpers (main and the snapshot set both loaders; tests
  and `nordend-thumb` set the image family in-process).
- `formats::image::read_photo_info(fd, sidecar_fd)`: EXIF and the sidecar's rating through
  `FdIo`. The warm-up now also reads one photo's information with its sidecar (shot.jpg +
  shot.jpg.xmp added to the generated warm-up files).
- One slip of mine: extracting `struct Image` and `struct PhotoInfo` with a search for `};`
  cut them at `width{0};`; rebuilt from git before compiling.

**Measured**
- `nordend` against v0.3.1 (built in a worktree): NEEDED 21 -> 17 (libexiv2, libjxl, libwebp,
  libwebpdemux gone), shared objects loaded (`ldd`) 40 -> 29 (also libhwy, liblcms2,
  libjxl_cms, libinih, libbrotlienc gone; expat and brotlidec stay: fontconfig and freetype use
  them); stripped binary 3 374 008 -> 3 357 336 bytes. `nordend --version` (loading every
  library, then exit), 50 runs: median 5.8 -> 3.4 ms.
- The 55 sample and fixture files' information through the caged helper (report mode on):
  identical to the in-process reading, no unexpected call; 165 pictures unchanged (2b-2).

---

## 2026-11-07 — The helper's cage (ROADMAP 2b-2)

**Tested by the author** (2026-11-07): the raw sample folder in Quick Look; every helper logged
"seccomp on, landlock ABI 7, limits set"; `/proc/PID/status` of a live helper: NoNewPrivs 1,
Seccomp 2, Seccomp_filters 1; `/proc/PID/limits`: 32 open files, 4294967296 bytes of address
space. (A first try failed on my test plan: an expected value in parentheses after a fish
command, and a helper closed by the reaper between pgrep and grep; `pgrep -n` since.)

**Done** (proposal approved by the author: 4 GiB, EACCES for open, probe for tests only,
`NORDEND_SANDBOX_REPORT`)
- `src/isolate/src/sandbox.{hpp,cpp}`, our own code, no library. In order, once the helper has
  decoded its warm-up pictures:
  - resource limits: no core dumps, 32 descriptors, 4 GiB of address space (not under the
    sanitizers, whose shadow memory is terabytes);
  - `PR_SET_NO_NEW_PRIVS`, then landlock with no rule: no file system (every access right of the
    running ABI), no TCP bind/connect (ABI 4+), no abstract unix sockets or signals outward (ABI
    6+); the attribute's size follows the kernel's ABI. This machine: ABI 7 (we use up to 6);
  - seccomp, a BPF filter written here: other architectures' calls and x32 killed; allowed:
    read, pread64, write, recvmsg, sendmsg, ppoll/poll, lseek, close, fcntl, fstat, mmap, munmap,
    mremap, mprotect, brk, madvise, memfd_create, ftruncate, futex, getrandom, clock_gettime,
    rt_sigreturn, rt_sigprocmask, exit, exit_group; newfstatat only with AT_EMPTY_PATH (glibc's
    fstat, never a path); open/openat/openat2 fail with EACCES; anything else kills the process
    (SIGSYS). The syscall list came from strace on JPEG, PNG, WebP, JPEG XL, ORF and DNG: no
    decoder starts a thread (libjxl without a runner, libwebp with use_threads = 0).
- Warm-up: nine tiny fixture pictures (PNG, GIF, two JPEGs with EXIF, WebP still and animated,
  JPEG XL, the TIFF preview; 24 KB) generated into the helper at configure time by pure CMake
  (`file(READ … HEX)`), decoded from memfds before the cage closes.
- A helper that cannot build its cage exits with status 3 (`kSandboxFailedExit`); Nordend reads
  it when it reaps the helper: "the preview helper could not set up its sandbox". Landlock missing
  is not fatal (seccomp alone already forbids opening files); with `NORDEND_LOG=debug` each helper
  says "seccomp on, landlock ABI N, limits set".
- `NORDEND_SANDBOX_REPORT=1`: the filter traps instead of killing; the handler writes the call's
  number to stderr and makes it fail with ENOSYS (checked: "system call not allowed: 41" for a
  socket).
- ASan builds: LeakSanitizer checks at exit with a tracer (clone + ptrace), which the cage
  forbids; `__lsan_is_turned_off()` returns 1 in the caged processes only. A few extra calls are
  allowed in sanitizer builds only (sigaltstack, gettid, …, and pipe2 and ioctl: ASan checks
  whether memory is readable through a pipe; an ASan snapshot showed "Preview unavailable"
  everywhere until `NORDEND_SANDBOX_REPORT=1` named them, 16 and 293). The helpers' timeout is
  five times longer in sanitizer builds (a TSan snapshot timed out on the ORF).
- One slip of mine caught before running: the debug line asked `getpid()` after the cage closed
  (not allowed, the helper would have died); the pid is now read before.
- Tests: `tests/sandbox_test.cpp` with `tests/sandbox_probe.cpp` (`nordend-sandbox-probe`, not
  installed): what a picture needs works; open and stat of a path give EACCES; socket, exec and
  fork die with SIGSYS; 5 GiB are refused; landlock alone refuses a file and a TCP connection.
  `helpers: a helper without its cage never works` (fake helper "no-sandbox").

**Measured**
- All 165 pictures (the raw sample folder, the demo ORFs and the fixtures, at 128, 1024 and
  2880 px) through the caged helper with `NORDEND_SANDBOX_REPORT=1`: identical to the in-process
  pictures, no call reported.
- Starting a helper: 5.3-5.6 ms to the first tiny picture (3.6-4.1 before the warm-up and the
  cage); a 1920x1440 ORF through a running helper 64-65 ms (unchanged); 16 ORF thumbnails on 8
  helpers 185-187 ms (unchanged).

---

## 2026-11-07 — Pictures made in a helper process (ROADMAP 2b-1)

**Done**
- `nordend-preview` (`src/isolate/src/helper_main.cpp`), installed in `libexec/nordend/`, built
  next to `nordend` in the build tree: it reads files only through descriptors Nordend sends,
  runs `image::load(fd, w, h)`, and answers with the pixels in a sealed memfd (shrink, grow, write
  and seal sealed). No sandbox yet (2b-2).
- Protocol (`src/isolate/src/protocol.{hpp,cpp}`): SOCK_SEQPACKET socketpair, the helper's end
  on descriptor 3; request = 12-byte header + the file's descriptor (SCM_RIGHTS); response =
  header (failure, from_preview, sizes, detail length) + detail (≤ 1 KiB) + the memfd; a goodbye
  packet when a helper leaves after its idle time.
- `isolate::Helpers` (`nordend/isolate/helpers.hpp`), the client: helpers spawned with
  posix_spawn when a picture is first asked for, at most `max_helpers`, reused, waited for with a
  condition variable; each request has a timeout (3 s) after which the helper is killed; a helper
  that crashes or talks nonsense is killed and waited for; a goodbye or a dead socket before the
  request was taken gets one retry in a new helper. Nordend opens the file itself (O_NONBLOCK, a
  FIFO named like a photo cannot hang a worker; only regular files go); the helper never gets a
  path. `default_program()` finds the helper next to the running program or in
  `../libexec/nordend/`.
- `image::load(int fd, …)`, `embedded_preview(int fd, …)`: everything reads through a
  descriptor (`detail::FdFile`, pread); exiv2 gets `detail::FdIo`, an `Exiv2::BasicIo` over it
  (with a custom input, exiv2 answers an unknown type with a null image instead of an exception:
  the 7z sample crashed the first version, found by the raw test).
- `image::set_loader` / `image::load_picture`: thumbnails and Quick Look ask for pictures through
  the loader; Nordend and `nordend-snapshot` set it to the helpers at start (a warning when
  `nordend-preview` is missing: then no pictures, never parsed in Nordend). Tests and
  `nordend-thumb` keep the in-process `image::load`. New failure `unavailable`, "Preview
  unavailable".
- The helper gives its memory back (`malloc_trim`) after one second without work. Not
  `PR_SET_PDEATHSIG`: it follows the *thread* that spawned the helper; with `std::async` threads in
  the test, helpers died under the client. It leaves when Nordend closes the socket.
- Idle helpers are closed by Nordend: a reaper thread in `Helpers` (asleep on a condition
  variable until the oldest idle helper's deadline, so no CPU while idle) closes the socket,
  kills and **waits for** a helper idle for 30 s. The first version let the helper leave by itself
  after 30 s (goodbye first): the author's test showed the four helpers left as `<defunct>`
  zombies until the next request swept them. The helper's own idle exit stays as a fallback, at
  twice Nordend's time plus 1 s.
- 8 helpers at most (one per worker), decided by the author after the measurements below
  ("la sicurezza viene prima delle iper performance").
- Tests `tests/helpers_test.cpp`: the helper's pictures equal the in-process ones byte for byte
  (10 fixtures); 12 concurrent requests on 2 helpers all answered, never more than 2; a helper
  leaving after 50 ms idle is replaced unseen; a fake helper (`tests/fake_preview_helper.cpp`) that
  crashes, hangs, answers garbage or lies about the size gives "unavailable" within 2 s and is
  reaped; a missing program gives "unavailable" and nothing parsed in-process; a FIFO, a folder and
  a missing file are refused before any helper starts; `load_picture` follows the loader.

**Measured** (benchmarks.md "Pictures in a helper")
- Starting the helper: 3.7 ms (a binary with the image libraries, 22 shared objects, against
  5.7 ms and 40 for `nordend`).
- A 1920x1440 ORF picture: 54 ms in process, 64-65 ms through a running helper; the 10 ms are
  the pixels: 5.3 ms writing the memfd in the helper, 2.5 ms reading it into Nordend (page faults
  of 11 MB each side). A populated shared mapping in the helper made it worse (70 ms).
- 16 ORF thumbnails (256 px) on 8 threads: 185-215 ms in process; 4 helpers 219-235 ms (+15-20 %),
  8 helpers 184-191 ms.
- An idle helper after 16 Quick Look sized ORFs: 54 MB anonymous kept by malloc; trimming after
  each picture brings it to 1.4 MB but costs 20 ms a picture (64 -> 85 ms); trimming after one
  quiet second keeps both (1.4 MB idle, 65 ms).
- Quick Look of an ORF in `nordend-snapshot` (offscreen, a fresh process, so a cold helper):
  105 ms in process, 120-136 ms with 4 helpers, 121 ms with 8 (the variance was the main picture
  waiting for a helper busy with its neighbours).

**Tested by the author** (2026-11-07): thumbnails, Quick Look, the raw sample folder; four
helpers while browsing, none after 30 s (zombies in the first version, fixed and checked: 8
helpers after work, 0 processes left after the idle time).

**Open**
- The 10 ms of the pixels' trip: a memfd kept per helper (no new pages per picture) and an upload
  to the GPU straight from the mapping would remove most of it; not done.

---

## 2026-11-07 — One path for every picture (ROADMAP 2a)

**Tested by the author** (2026-11-07): thumbnails and Quick Look on the raw sample folder and the
author's ORF and JPEG folders, the plain reasons, a PNG named `.jpg`.

**Done**
- `image::load(LoadRequest) -> Loaded` (`nordend/image/load.hpp`) is the only way a file becomes a
  picture: thumbnails (`thumbs::Cache::make`) and Quick Look (the image provider) both call it.
  `image::load_to_fit` / `Fitted` and the copy of the same steps in `Cache::make` are gone
  (`fit.cpp` deleted). The request and the result are plain data, ready to cross a process
  boundary in 2b.
- The format comes from the first bytes (64 KiB read once), not the name: PNG, GIF, WebP, JPEG
  XL, PGM/PPM are decoded whole and **never reach exiv2**; a JPEG asks exiv2 for a stored preview
  only when it has EXIF (a camera's); TIFF and the raw formats built like it (ORF, RW2, old
  Panasonic RAW), RAF, CR3, CRW and MRW use stored previews only, no pointless whole-file decode;
  Sigma X3F is refused at once (exiv2 does not read it); anything else that a raw MIME type led
  here still goes to exiv2.
- Failures are a type, `image::Failure` (unknown_format, no_readable_preview, too_large, damaged,
  unreadable), each with one sentence (`failure_message`) shown the same everywhere; the
  technical reason stays in `Loaded::detail` and goes to the log (`NORDEND_LOG=debug`,
  "preview: …"). Decoders now report `Decoded::problem`, and the four spellings of "too large"
  became one (`detail::kTooLarge`).
- `thumbs::can_make` became `image::may_show` (the list lives with the image code).
- Tests: `tests/load_test.cpp` (every fixture through `load` gives the same pixels as its
  thumbnail; a PNG named .jpg, a JPEG named .png, a WebP named .orf all show; empty, noise, huge,
  cut short, missing and X3F files give their own failure; exiv2 is not called for PNG, GIF, WebP,
  JPEG XL, PGM/PPM or a JPEG without EXIF, counted by `embedded_preview_reads()`).

**Measured** (benchmarks.md "One path for every picture")
- Thumbnails at 128 px, median of 7: unchanged within noise (PNG 2400x1600 177.3 → 175.5 ms, the
  exiv2 open saved; ORF 7.6 → 7.8 ms, the 64 KiB head read). Quick Look of an ORF in the
  offscreen snapshot (2560x1440, scale 1): 105-107 ms before, 103-105 ms after.
- The gain of this step is fewer parser runs on outside files (safety) and one place for the
  logic, not speed.

**Refactors** (asked by the author after the test)
- The preview choice in `preview.cpp` is one list in order of preference
  (`order_by_preference`: JPEGs large enough smallest first, TIFFs large enough smallest first,
  then the largest, a JPEG before a TIFF of the same size; stable, so ties keep the file's order),
  tried until one is usable. The two-pass `choose()` and its retry loop are gone (17 lines in, 42
  out). Checked: `nordend-thumb` at the four sizes on the 55 sample and fixture files picks the
  same preview at the same size as before; only the failure sentences differ (2a).
- One reading of the file per picture: **measured, not done**. `strace` on one ORF thumbnail: 7
  opens, about 130 system calls on the file, of which ours are 2 opens (the 64 KiB head and the
  Olympus preview); the rest is exiv2 (lseek, reads, an mmap of the whole file). Sharing one
  buffer among our own steps saves well under 0.2 ms of 7.8; feeding exiv2 from memory would mean
  reading or mapping the whole raw (a mapped file cut short while read kills the process with
  SIGBUS). Moved into 2e: our own reader opens the file once, with pread.

---

## 2026-11-07 — Nordend 0.3.1

**Done**
- Release 0.3.1 (fixes only): the raw previews of the step below. CMake version, README (badge,
  note, install note, Versions, What's next), site (badge, notice, install note, roadmap),
  features.md Next.
- Tagged `v0.3.1` on `183a2b0` by the author, GitHub release published by the author; the
  template (void-noctalia and `packaging/void`) on the tag's tarball (sha256 `6f5a7e45…094ac1`),
  built with xbps-src: `nordend-0.3.1_1` (no `=> ERROR` in the log; /usr/bin/nordend, the
  desktop entry, the icon, the licence). The site shows v0.3.1 (Pages run green in 23 s).

**Decisions** (with the author, the same evening)
- Nordend's philosophy, stated by the author: a native C++ file manager made for Noctalia Shell,
  no GTK or Qt; very light, safe and fast. Everything else is a feature on top. README and site
  "What's next" say so.
- The roadmap reordered: previews first, one family at a time. Images (a universal path for
  every format, the isolated helper, our own TIFF decoder, then DNG on top of it; raw files keep
  the embedded JPEG, one without a readable preview is not read), then text (syntax highlighting,
  selecting, copying), then other formats one at a time (heavy ones like video and PDF discussed
  when we get there). Then labels and ratings, Quick Look for photographers, the dual pane.
- Measured for that choice: a plain `.tif` file is not decoded today ("not an image format
  Nordend decodes"): only the small TIFF previews inside raw files are read.

---

## 2026-11-07 — Raw previews of the new sample folder (ROADMAP 1, 0.3.1)

**Tested by the author** (2026-11-07): thumbnails and Quick Look on the new sample folder and on
the author's ORFs, all as expected.

**Done**
- DNG previews stored as a JPEG inside a TIFF (compression 7, or 6 when the one strip is a whole
  JPEG) are taken out and read as JPEGs (`detail::jpeg_in_tiff`): Leica M240 (160x120, its only
  preview) and Samsung GX20 (4672x3104, full size) failed before, both show now.
- A chosen JPEG preview must be whole (`detail::whole_jpeg` follows the segments and the scan's
  markers to the EOI; bytes after it are fine, Panasonic pads its previews), else the next
  candidate is chosen: Samsung EX2F's 640x360 preview stops before its end, so small thumbnails
  of that SRW failed; they now come from the 4000x2248 one.
- Binary PGM and PPM (P5, P6, 8 and 16 bits) decoded by our own `decode_pnm` (`Format::pnm`;
  `image/x-portable-graymap`, `image/x-portable-pixmap` get thumbnails and Quick Look): the
  Hasselblad CFV sample is a PPM.
- Raw formats exiv2 does not read (Sigma X3F, Panasonic `.RAW` of the DMC-FZ8, LX1, Leica D-LUX 3)
  say "No preview Nordend can show in this file" in Quick Look instead of the decoder's "not an
  image format Nordend decodes".
- The raw-sample test rewritten for `fotografia/raw_test_photo_new`: every sample with a preview at
  four sizes, plus the special cases above; the GX8 crop checks moved to their own test, skipped
  until the folder has rawsamples.ch's GX8 files. New test "image: PGM and PPM".

**Measured** (see benchmarks.md "Raw previews")
- Previews at 1024 px: 68-117 ms for NEF, RAF, RW2, ARW, SRW; GX20 DNG 177 ms (it decodes the
  full-size JPEG even for small thumbnails: the 160x120 TIFF thumbnail is 4:3, the photo 3:2).
- What newer bodies carry: Nikon (8280 px wide) and the 7168 px Sony a full-size JPEG; Fuji X-T2,
  X-A2, X-Pro1 1920x1280 only; older Sony 1616x1080; the OM-1 3200x2400.
- `whole_jpeg` costs 0.39 ms on a 969 kB ORF preview.

**Open**
- Thumbnails of the GX20's DNG decode its 4672x3104 JPEG (177 ms); a scaled JPEG decode would
  help, *not planned*.
- GX8 samples for the crop test (rawsamples.ch `RAW_PANASONIC_GX8_{11,169,43}.RW2`).

---

## 2026-11-07 — A new roadmap after 0.3.0

**Decisions** (with the author)
- Nordend depends on no raw editor: darktable, Lightroom, Capture One, ART and the new editors are
  equal guests. Stars and colour labels are Nordend's own, in the file's extended attributes
  (`user.baloo.rating` 0-10 as Dolphin/KDE writes it, `user.nordend.label`), on files and
  folders alike; XMP sidecars of any editor are a bridge (read when the file has no attributes,
  written only when asked in `config.toml`). Colour labels as on macOS: right click, the row takes
  the colour.
- The roadmap starts again: 0.3.1 raw fixes, 0.4.0 labels and ratings, 0.5.0 Quick Look for
  photographers (100 % zoom, EXIF overlay, histogram, rating from Quick Look, compare), then
  isolated previews (a pre-started helper under seccomp + landlock, no network; LibRaw only in
  there), then dual pane, operations queue and batch rename. DESIGN's post-MVP list follows.
- Later the same day: **no raw decoding beyond the embedded JPEG** (no LibRaw, no camera
  database); a raw's 100 % zoom is the preview's 100 %, said in Quick Look. **DNG is decoded by
  our own C++ decoder** (bounded reader, checked arithmetic, fuzzing), born inside the isolated
  helper. Nordend is a file manager for creators: Quick Look gains syntax highlighting and text
  selection, a video/audio player (libmpv render API the candidate, loaded with `dlopen` on the
  first video), then HEIC/AVIF, SVG, PDF, fonts, PSD one at a time. New order: 0.3.1 raw fixes,
  labels and ratings, Quick Look for photographers, isolated previews, DNG decoder, Quick Look for
  creators, dual pane, then translations, portal, Luau, helix.
- Measured for that choice: the OM-1 ORF embeds a 3200×2400 JPEG of a 5220 px wide photo.
- Prompted by Strata (Rust + GTK4, Miller columns, Ctrl+K, previews parsed out of process in
  Bubblewrap, no colour labels or ratings).

**Measured**
- New raw folder `fotografia/raw_test_photo_new` with `nordend-thumb --size xx-large`: NEF ×2,
  RAF ×3, LX7 RW2, SRW, ARW ×3 give 1024 px previews in 68-117 ms; Epson ERF (160×120),
  Hasselblad 3FR ×2 (320, 290) and Leica M8 DNG (320×240) only carry tiny previews; **Leica M240
  and Samsung GX20 DNG fail** (exiv2 lists a 160×120 big-endian TIFF and a "4672×3104 TIFF"),
  Panasonic `.RAW` ×3 and Sigma X3F are unknown to exiv2, the Hasselblad CFV is a plain PPM (not
  decoded). The old raw test expects the rawsamples.ch names of the previous folder: to rewrite.
- `user.*` extended attributes work on the DATA disk (ext4); our transfers do not copy them yet.

---

## 2026-11-06 — The site, as documentation

**Done** (asked by the author: "più carino", full-width with a sidebar, Nordend's colours, easier
to read, like browsing documentation)
- Layout: a top bar (menu on narrow screens, brand, version, GitHub, theme), a full-height
  sidebar with the pages in four groups (Get started, Use it, Under the hood, Project) and, under
  the page shown, its sections; the page in a 52rem column; "On this page" at the right from
  1360 px, following the reading (IntersectionObserver); previous and next at the bottom; a "#"
  link beside every section title. Below 960 px the sidebar is a drawer behind "Menu".
- Search at the top of the sidebar: every word typed must start a word of the page or section
  (`raw` finds "raw files", not "draw"); `/` focuses it, Enter goes to the first hit, Escape
  clears; `?q=…` in the address opens the site with that search (a search to share).
- Colours: the "Nordend" palette the author made for Noctalia (void-noctalia
  `config/noctalia/palettes/Nordend.json`): dark page `#1a1918`, sidebar `#232322`, ice
  `#7fc0ea`; light page `#eeeceb`, sidebar `#e3e1df`, `#256292`. The alpenglow
  (`mTertiary`) only in the hero's kicker and glow.
- Pictures: the author's six new shots (WebP, 12-102 kB, metadata stripped; no people's names,
  no bar): the overview's grid (dark) and a tour gallery (columns dark, details light, Quick Look
  of a raw, F1), the palette in the guide, F1 on the shortcuts page. The old
  `screenshot-columns.webp` and `screenshot-quick-look-text.webp` removed. The 16 guide pictures
  made again with the Nordend palette: `noctalia theme --theme-json Nordend.json --default-mode
  dark|light -r ~/.config/noctalia/templates/nordend:OUT` renders Nordend's colors.toml for each
  mode (the light one is byte for byte the author's live file), then the usual snapshot recipe.
  NB the demo's state now has the info pane visible: `Ctrl+2` gives the grid with the pane,
  `Ctrl+2,Ctrl+I` without (names swapped accordingly).
- Looked at in headless Firefox: overview (dark), guide (light, the gallery loaded), shortcuts
  (dark), 420 px wide, three searches. The shortcut data block is unchanged (site test green).
  `firefox --screenshot` with a `#page/section` address renders from the document's top while the
  sticky bars follow the scroll: not a site bug.

---

## 2026-11-06 — 0.3.0

**Done**
- Version 0.3.0: the command palette (8a), finding files (8b), the icon in the accent (9.2). The
  README's Versions table, badge and notice, the site's badge, notice, install note and roadmap,
  and features.md say so. The tag goes on this commit; the Void template moves to it in the next
  one, as for 0.1.0 and 0.2.0.
- Tagged `v0.3.0` on `653d4db` by the author, GitHub release published by the author; the
  template (void-noctalia and `packaging/void`) on the tag's tarball (sha256 `5a08c204…74c1b8`),
  built with xbps-src: `nordend-0.3.0_1` (no `=> ERROR` in the log; /usr/bin/nordend, the
  desktop entry, the icon, the licence).

---

## 2026-11-06 — 8b: finding files (Ctrl+F)

**Done**
- `fs::walk`: breadth first with `openat`/`fdopendir`/`readdir` and `d_type` (one `fstatat` per
  folder, for its device), relative paths in `PathBatch` (one buffer and an end offset per path,
  shrunk to fit before it is handed over), links listed but never followed, other file systems
  not entered, dotfiles left out unless asked, cancellable between folders. Limits: 300 000
  entries (truncated, said in the status), depth 64.
- `views::FileFinder`: the walk streamed from a worker (`submit_streaming`), batches kept as
  `shared_ptr<const PathBatch>`; a query is matched on all the workers (the batches dealt out in
  shares), each share keeping its best 200 in a heap, merged on the loop; new batches are matched
  as they come; a new query cancels the old jobs (generation). Nothing typed: the first 200
  entries, the nearest. `status()`: "Searching… N items", "N items", "Stopped at N items".
- `FuzzyQuery` (prepared once per job): spaces in a query are dropped (so Space can stay Quick
  Look, the ROADMAP's choice, and "monte rosa" still finds Monte Rosa); `path_score` ranks a match
  in the name above any that needs the folders; `path_positions` highlights the name when it
  matches there.
- `CommandPalette::open_external` / `set_results` / status line / close handler; path items are
  shortened in the middle; Space runs `quick_look`, Shift+Enter `open`; the highlight follows the
  item it was moved to while results keep coming.
- `Browser`: Ctrl+F (`Command::find_files`, also "Find Files…" in the palette), Ctrl+F again
  closes, Ctrl+K switches and back. `show_found`: in the columns `reveal` from the first column
  when the file is inside it (the way stays), else from the folder searched; in the grid and the
  details the file's folder opens with the cursor on it. Quick Look and Open wait for the cursor
  to land (`settle_found`, run by `draw()`), and a key or a click meanwhile forgets them. The
  finder goes when the card closes, then `core::give_back_free_memory()` (`malloc_trim`). Not in
  the trash. `loading()` counts the finder; the memory report has a line for it.
- New tool `nordend-bench-find`; 9 new tests (316). ASan and TSan clean (the finder tests five
  times under TSan, the benchmark and a snapshot under both).

**Measured** (`benchmarks.md`)
- `DATA/dev`, 273 187 entries: first results 8 ms, whole listing 0.44 s, a new query over all of
  them 6-14 ms; 23 MB of paths; anonymous memory back to 2.9 MB after closing (30.3 with them).
- Snapshots looked at, dark (nothing typed: folders first, the nearest) and light ("vinc17").

**Tested by the author** (2026-11-06): everything works.

**Open**
- Cold-cache numbers: the author's run.
- Results do not follow changes on disk while the card is open (listed once).

---

## 2026-11-06 — 8a: the command palette (Ctrl+K)

**Decisions** (with the author, the same day)
- ROADMAP 8 split: 8a the command palette (Ctrl+K), 8b finding files under the folder (Ctrl+F);
  together they make 0.3.0. Ctrl+K holds commands, places and tabs; the recently used (ten) are
  remembered in `state.toml`.
- fzy 1.1 vendored in `third_party/fzy` (the author's OK): the matcher only, unmodified, compiled
  as C without our warnings; listed in `THIRD_PARTY.md` with sha256. Noctalia's launcher uses the
  same release.

**Done**
- `views::fuzzy_score` / `fuzzy_positions` over fzy: case-insensitive (the query lowercased, as
  Noctalia does, since fzy widens only lowercase), bytes as they are for UTF-8, infinities made
  finite so they sort.
- `views::CommandPalette`: a card at the top centre (600 px, up to ten rows, fewer in a short
  window), a `TextField`, the list re-scored on every edit and stable-sorted (equal scores keep
  the items' order); with nothing typed, the recent first. Matched letters in `primary`; the
  highlighted row in `hover`/`on_hover` like the context menu. Keys: arrows, Page Up/Down, Enter,
  Escape; Tab swallowed; Ctrl+V pastes (first line, no control characters). Pointer: the row
  under it highlighted, a click runs, the wheel scrolls, a click outside closes. The pointer
  shape: text over the field, a hand over the rows.
- `Browser::palette_items()` (new `browser_palette.cpp`): commands through `run(Command)`, the
  keys the views handle themselves (zoom, Select All, parent) as the same key sent to the view,
  the menus' actions (Sort by…, New Empty File, Restore, Empty Trash, Open in New Tab, Eject or
  Unmount), places as "Go to …", other tabs as "Tab N: …" (not remembered), Quit (main gives a
  handler). Only what can be used now: no Paste without something to paste, no Rename… for two
  entries, no "Show Grid" in the grid, labels that say what happens ("Hide Hidden Files").
  "Open With…" fills the palette again with the applications, found as the menu finds them.
- Ctrl+K in the shortcut table (General), on the site's shortcut list; the palette takes every
  key and click while open, after the conflict and confirm cards, before the context menu (which
  it closes). `State::palette_recent` → `[palette] recent = [...]`.
- 9 new tests (307): fzy ranking, the widget's keys and filter, the browser (Ctrl+K, every
  command offered somewhere, items doing what their keys do, recent through state.toml). Tests
  pressing every key close the palette in their reset. ASan and TSan clean, snapshot too.

**Measured**
- Filtering 500 items: 0.10-0.15 ms a key (Release), target < 1 ms (`benchmarks.md`).
- Snapshots looked at, dark and light, empty and with "new" and "godo" typed.

**Tested by the author** (2026-11-06): everything works ("molto utile").

**Slip**
- I overwrote `tests/palette_test.cpp` (the colour palette's tests) with the new tests; restored
  from git at once (no difference left), the new tests are in `command_palette_test.cpp`.

**Open**
- "New File" from a template is not in the palette (the templates are looked for on a worker;
  the context menu has them).
- No icon before the items (the Tabler subset has no generic command icons; adding some means
  rebuilding the font subset).

---

## 2026-11-06 — 9.2: the icon follows the accent

**Done**
- `theme::app_icon_tones(accent)`: the three tones in OKLCH. Each keeps the ice icon's lightness
  (front 0.767, tab 0.617, mountain 0.508) and its small steps of chroma and hue from the front;
  hue and chroma come from the accent, chroma held to 0.16 (GNOME's orange would glow). The ice
  front as accent gives back `#6dbdf0`, `#3f8cc4`, `#2a6a9e` exactly; the snow stays white.
- `app_icon_svg(nullopt)` is `data/nordend.svg` byte for byte (tested against the file); with an
  accent the comment says "written by Nordend", which is how Nordend tells its own file.
- `sync_app_icon(place, accent)` on a worker (`AppIconKeeper`: one job at a time, the latest
  accent wins): writes `$XDG_DATA_HOME/icons/hicolor/scalable/apps/nordend.svg` atomically, only
  when its text changes; without an accent takes Nordend's copy away; never touches an icon that is
  not Nordend's. When the running binary's prefix holds its icon at that same path (the author's
  `cmake --install --prefix ~/.local`), the ice icon is written back instead of removed, and that
  file may be overwritten.
- `Theme::accent()`: colors.toml's primary, else the portal's accent; none with the default
  palette or a desktop without an accent (the ice icon then). Followed at start, on every theme
  change and on a config.toml reload.
- `config.toml`: `[icon] follow_accent = true` (new `read_bool`); example, site and features
  updated. OKLCH conversions moved from `desktop.cpp` to a private `oklch.hpp/.cpp`.
- 9 new tests (298); ASan and TSan clean; clang-tidy and clang-format clean.

**Measured**
- Noctalia (source at `f90f230`): `IconThemePollSource` watches the icon folders with inotify
  (`IN_CLOSE_WRITE`/`IN_MOVED_TO` of an `.svg`), invalidates the resolver after 100 ms and
  rebuilds the dock's items, which reload the image: the dock should change without a restart.
  *To be verified live.* GNOME Shell and Plasma: *to be verified in the VM* (Plasma's icon cache
  may need a restart).
- Ten accents rendered and looked at: every one keeps the icon's contrast; Noctalia's default
  yellow becomes olive (`#c0b65d`), as yellow cannot stay bright at the front's lightness.

**Tested by the author** (2026-11-06): everything works; Noctalia's dock changes the icon live
when the colour scheme changes, `follow_accent = false` puts the ice icon back and `true` brings
the accent back. GNOME and Plasma still to be tried in the VM.

The README now opens with a single screenshot of the author's (`readme-screenshot.webp`: the
columns in a folder of darktable exports, the context menu, the info pane), three folder names
with people's names blurred; the two earlier README images removed.

**Open**
- An icon left in `~/.local/share/icons` after the Void package is removed (until
  `follow_accent = false` with Nordend running, or by hand).

---

## 2026-11-06 — 0.2.0

**Done**
- Version 0.2.0: Sort By in the context menu (8.0), tabs (9.1a-d), zoom in the lists and a zoom
  per tab (8.1, 8.1b), with the new screenshots. The README's Versions table and badge, the
  site's badge, notice, install note and roadmap say so. The tag goes on this commit; the Void
  template moves to it in the next one, as for 0.1.0.
- Tagged `v0.2.0` on `ed8f10a` by the author; the template (void-noctalia and `packaging/void`)
  on the tag's tarball, built with xbps-src: `nordend-0.2.0_1`.

---

## 2026-11-06 — New screenshots for the README and the site

**Done**
- From the author's five new desktop shots (Noctalia's Nord, 2560x1440, with tabs): the README
  opens with the grid on raw photos (light) and the columns deep in a source tree (dark); the
  site's overview shows the columns on a folder of photos and Quick Look on a source file. WebP:
  66-142 kB each. The details on `node_modules` left out.
- Blurred before anything left the machine: the media title and the Wi-Fi name in the bar (all
  five), a folder named after a person in the columns shot.
- The old `screenshot-columns.png`, `screenshot-quick-look.png` and `readme-desktop-light.webp`
  removed; the Pages workflow copies only `docs/images/*.webp` now (with no PNG left, `cp *.png`
  would have failed the deploy).

---

## 2026-11-06 — 8.1b: a zoom per tab

**Done**
- The zoom is the tab's (the author's choice, after 8.1): a view's zoom goes to its own pane only
  (the two lists together, the grid apart). A new tab starts with the zoom of the tab it comes
  from (`add_pane` copies from the tab shown).
- `State::Tab` has `list_size` and `grid_icon`, both optional: written for every tab; a tab read
  without them (written before) takes the window's `[view]` values, which stay for a start with
  one tab. `restore_tabs` gives each tab its own; `Browser::grid_index(pixels)`.
- `set_list_size` / `set_grid_size` now set the tab shown's.
- Tests: a zoom in one tab leaving the other as it was, the grid apart, each tab's sizes in the
  state and back in a new browser; a tab without sizes taking the window's. 289 tests, ASan and
  TSan clean.

**Tested by the author** (2026-11-06): a zoom per tab, a new tab starting with the zoom of the
one it comes from, Ctrl+0 in one tab only, two grids of different sizes, each tab's zoom back
after a restart.

---

## 2026-11-06 — 8.1: zoom in the lists

**Done**
- `views::ListSize`, five sizes (`kListSizes`: row 24-52 px, icon 16-36, name 13-17, the other
  cells 12-15; index 1 the usual, as before). `Column` and `DetailsView` take their row, icon and
  text from it instead of constants (`kRowHeight` stays as the usual size, for the benchmarks).
- Ctrl+plus, Ctrl+minus, Ctrl+wheel and Ctrl+0 in the columns and the details, as in the grid;
  the shortcuts' "Grid" group is now "Zoom", listed for every view. A zoom keeps the cursor's
  row at the same height on screen, the whole row in sight (else the first rows scale).
- The details' fixed columns (size, modified, type) grow with the text: widths are kept at the
  usual size and shown times the text's scale; a dragged edge is converted back, so a zoom
  scales it too. At the largest size dates no longer end in "…".
- One size for the lists and one for the grid, the window's: the views report a zoom
  (`set_zoom_handler`), `Browser::set_list_size` / `set_grid_size` give it to every tab, a new
  tab takes it. Both remembered in `state.toml` (`view.list_size` "small" … "largest",
  `view.grid_icon` 48-256); the grid's size was not remembered before, nor shared between tabs.
- Tests: keys and Ctrl+wheel in the details and the columns, the size shared between tabs and
  the two views, Ctrl+0, the smallest as a floor, the cursor's row kept on screen, the grid apart;
  state read and written, bad values reported. Snapshots at the smallest, the largest (details)
  and a larger size (columns). 288 tests, ASan and TSan clean.

**Tested by the author** (2026-11-06): keys and Ctrl+wheel in both lists, dates whole at the
largest size, Ctrl+0 and the smallest floor, the grid apart, a new tab with the same sizes, a
dragged column scaling, the sizes back after a restart.

---

## 2026-11-06 — 9.1d: tabs remembered

**Done**
- `State::tabs` (with two tabs or more; one tab writes none, so Super+E still opens Home):
  `[[tab]]` tables with `folder`, `mode`, `root` (the columns' first folder) and `cursor` (the
  name under the cursor), `shown = true` on the tab that was shown. At most 64.
- Written as TOML basic strings (quotes, backslashes, control characters escaped); TOML holds
  only UTF-8, so a tab on a name that is not well-formed UTF-8 is not written (`valid_utf8`:
  no stray, overlong or surrogate sequences).
- Read back with each problem said where it is and the tab left out: a folder or root not
  absolute, an unknown mode, a cursor with a slash, a tab that is not a table.
- `Browser::state()` lists the tabs; `restore_tabs(tabs, shown)` opens them as they were: the
  columns unfold from their root down to the cursor (the focus where it was), the grid and the
  details put the cursor back; folders gone meanwhile (an unplugged disk) are left out; false when
  none is left. `main` calls it only at a start without a folder, after `apply()`; with a folder
  (xdg-open, "Show in folder") one tab on it, as decided with the author.
- `StateKeeper` moves the state it is given (clang-tidy, now that it holds a list).
- Tests: written and read back with odd names (quotes, backslash, a tab, "città", a cursor with
  quotes); a name not UTF-8 left out; four bad tabs reported at their lines; the browser's tabs
  through the file into a new browser, the columns unfolded to the same focus, a folder gone left
  out, nothing left giving false. 286 tests, ASan and TSan clean.

**Tested by the author** (2026-11-06): three tabs (columns two levels down, grid with the cursor
on a photo, details), the middle one shown, back after a restart with Super+E as they were; a
folder given opening alone; one tab starting at Home.

---

## 2026-11-06 — 9.1c: folders into tabs, behind the one shown

**Done**
- A middle click on a folder in any view opens it in a new tab right after the one shown, which
  stays shown, with a message; on a file, or in the trash, nothing (the views take no middle
  clicks). On a folder of the selection it opens every selected folder, as the menu does (the
  author found it opening only the one clicked, 2026-11-06); files in the selection are left out.
- The context menu of folders: "Open in New Tab", "Open in New Tabs" for several, opened behind
  in their order (`open_tabs`), with "Opened N folders in new tabs".
- `open_tab_behind` apart from `open_tab(…, true)`: opening behind never moves the pointer to
  another view, so the pointer's path does not loop back through `enter_pane` (clang-tidy's
  misc-no-recursion).
- Tests: the menu item on a file (none), a folder, two folders; a middle click on a file, on a
  folder, and on a folder of a selection with a file in the details drawn offscreen. 283 tests,
  ASan and TSan clean.

**Tested by the author** (2026-11-06): middle clicks on folders and files in the three views,
Open in New Tab(s) from the menu; after the fix, a middle click on one of three selected folders
opening all three.

---

## 2026-11-06 — 9.1b: the tab bar and its keys

**Done**
- `views::TabBar`: above the path while there are two tabs or more; the tabs share the width
  (90-240 px), named after their folder (Home, Trash, / for the root), the one shown in the view's
  colour and open onto the path below. A click shows a tab, its × (on the tab shown and the one
  under the pointer) or a middle click closes it, the + after the last opens one (two bars: the
  icon font has no plus).
- `Browser`: `new_tab` (Ctrl+T: the folder shown, the same view, shown at once), `open_tab(dir,
  show)` (right after the tab shown; behind it, with a message, for 9.1c), `close_tab` (Ctrl+W:
  nothing on the last tab; the one after takes the place of the tab shown, or the one before),
  `select_tab` (Ctrl+Tab, Ctrl+Shift+Tab round, Alt+1…9), `tab_titles`, `folder_of(pane)`.
  Before another pane shows, `leave_pane` closes Quick Look and a menu, confirms a name being
  edited (as a click elsewhere), drops a press or a band and the view's hover; `enter_pane` gives
  the new view the pointer. The bar takes the pointer before the path (`Target::tabs`) and shows
  a hand on what a click acts on.
- Shortcuts: a "Tabs" group (overlay: the second of two columns, the third of three; the site's
  table from the same data). Alt+1…9 needs the digit: `take_key` turns it into the index.
- `~ColumnView` unhooks its folders' cursor handler: a folder can outlive its columns now that a
  tab closes while the app runs (held by a rename on its way). A test moves the cursor of a folder
  kept past its tab: without the unhook ASan reports a heap-use-after-free in
  `ColumnView::on_cursor_changed`.
- Tests (`tabs_test.cpp`, 5): the keys and the last tab staying, a view and a history per tab with
  the window's order and hidden files, tabs opened behind, closing the tab shown or another, a tab
  closed during a rename, the bar drawn offscreen (clicks, ×, middle click, +, the hand, the path
  below it). Snapshot of three tabs, Nord light and dark. 282 tests, ASan and TSan clean.

**Decisions**
- Ctrl+W while a name is edited is the field's, as every key then; the tab's × closes it, keeping
  the name typed.
- No reordering of tabs by dragging yet; not in the step.

**Tested by the author** (2026-11-06): Ctrl+T, the titles following the folder, Ctrl+Tab,
Ctrl+Shift+Tab, Alt+1/2, a view and a history per tab, +, ×, middle click, Ctrl+W (not the
last), Sort By and Ctrl+H in every tab, Quick Look and the menu let go on a switch, a rename kept
when its tab's × closes it.

---

## 2026-11-06 — 9.1a: a pane, ready for tabs

**Done**
- `views::Pane` (`pane.hpp`): the column view, the grid and the details of one place, which is
  shown (`ViewMode`) and its history (`HistoryStep`, `here`). The browser keeps a list of panes and
  shows one (`pane()`, `active_`); everything else stays the window's: the sidebar, the info pane,
  the status bar, Quick Look, the dialogs, the transfers, undo. `Browser::Mode` and
  `Browser::Step` are now names for `ViewMode` and `HistoryStep`, so callers and tests are
  unchanged.
- `Browser::add_pane()` makes a pane and wires its views to the window (open, edit slot, menu,
  drop and cut marks), with the window's order, hidden files, info pane and column widths.
  `set_sort`, `set_show_hidden`, `set_info_visible` and `apply(State)` go over every pane; a click
  on a title of the details sorts every pane. `panes_` sits where the views were, so the order in
  which things are destroyed is the same (the transfers' thread stops first).
- `update_band` and `scroll_band` keep a reference to the band once checked (clang-tidy could not
  see it stay set across the calls to `pane()`).

**Measured**: nothing to measure; the same 277 tests pass (also under ASan and TSan), and
snapshots of the columns, the grid, the details and Quick Look match this morning's to the pixel
but for the free space in the status bar.

**Tested by the author** (2026-11-06): everything as before (views, history, Sort By, hidden
files, info pane, rubber band, copy, paste, undo, state at the next start).

---

## 2026-11-06 — 8.0: Sort By in the context menu

**Done**
- The context menu, on an entry and on empty space, ends with a **Sort By** submenu: Name, Size,
  Modified, Type, then Ascending, Descending; a dot on the order in use. Choosing a field keeps
  the direction.
- One order for the window (`Browser::set_sort`, `sort_order()`): the details view owned it and
  applied it only to the folder it showed; now `ColumnView` and `GridView` keep it too and give it
  to every folder they open or are handed, so a folder opened in the grid or the columns is sorted
  the same. A click on a title of the details tells the browser (`DetailsView::set_sort_handler`),
  which sorts the other views. `state.toml` as before (`sort`, `descending`).
- `fs::SortOrder` has `==`; `Folder::set_order` does nothing (no re-sort, no jump) when the order
  is the same.
- `MenuItem::radio` / `checked`: a panel with radio items keeps room before the labels and draws a
  dot on the checked ones.
- Tests: the submenu's items and dots, Size then Descending by keyboard and by action, the grid's
  folder re-sorted, a folder opened later in the columns sorted so, a title click of the details
  sorting the grid. Snapshot of the submenu in Nord light and dark. 277 tests.
- `memory_test`: under the sanitizers the 64 MB block is checked to show by half at least. ASan's
  allocator gives memory back on its own between the two reads; after the whole suite (some
  500 MB held) it passed by 90 kB, and this change was enough to tip it.

**Tested by the author** (2026-11-06): Sort By from empty space and from a photo in the grid,
Modified descending, another folder in the columns sorted so, a title click in the details
carried to the grid, the keyboard through the submenu, the order back after a restart.

---

## 2026-11-06 — 7.8c: 0.1.0

**Done**
- Version 0.1.0 (`nordend --version`). The README's and the site's pre-release notices now say
  0.1.0 is the first release, young software used every day by its author; the README badge
  and the site's header badge link to the release. "Now" in the README and the site's roadmap:
  tabs. The site's Umbriel bind uses the current syntax (`spawn nordend`; `spawn:nordend` is
  dropped silently by today's Umbriel) and says the install puts the icon in place too.

**Decisions**
- The tag goes on this commit; a public copy of the Void template, pinned to the tag's tarball,
  comes in the next one (it cannot be part of the commit it checksums).
- The README opens with the author's desktop screenshot (Noctalia's Nord light, the grid on raw
  files), the media title and the Wi-Fi name in the bar blurred:
  `docs/images/readme-desktop-light.webp`. A dark/light split was tried and set aside; a video
  (GIF) may come later. The guide
  badge takes the site's colours.
- After the tag (`v0.1.0` on `a21057a`): `packaging/void/nordend/template`, the same as
  void-noctalia's, on the tag's tarball; the site's install page shows how to build it with
  void-packages. Built from the tag with xbps-src: `nordend-0.1.0_1`.

---

## 2026-11-06 — Pictures in the guide

**Done**
- Eight pictures on the site's Guide page, each in Noctalia's Nord light and dark: the shortcuts
  overlay, the three views side by side, the sidebar, the info pane, Quick Look, a copy in
  progress. The site shows the ones for its own theme (`.themed`, `.for-dark` / `.for-light`);
  a click opens one full size. WebP, 1600 px wide, 15-106 kB each (1.1 MB for all sixteen);
  `loading="lazy"` but the first, so the other theme's are never fetched.
- Drawn with `nordend-snapshot` (1600x1000 at scale 1.5) on a demo home with neutral names and
  sixteen OM-1 raw files from the Piramide Vincent (Monte Rosa), checked first: mountains only, no
  GPS coordinates, and the info pane shows no serial numbers. The demo lives on DATA so the status
  bar shows a real disk. The Pages workflow copies `docs/images/*.webp` too.

---

## 2026-11-06 — 7.8b: a Void package

**Done**
- An xbps-src template `nordend` in void-noctalia (`packages/srcpkgs/nordend`, next to noctalia
  and umbriel): `build_style=cmake`, tests off, `/usr/bin/nordend`, the desktop entry, the icon
  and the licence; depends on `shared-mime-info` and `hicolor-icon-theme`, the libraries found by
  xbps-src. 1.1 MB package, 2.6 MB installed.
- `NORDEND_WERROR` (CMake option, ON by default): the package turns it off, so that a newer
  compiler's new warning cannot break it.
- The first package build failed: xbps-src builds with `-D_FORTIFY_SOURCE=2`, which marks
  `fchmodat` `warn_unused_result`, and `Eraser::empty_folder` ignored its result. Now kept in a
  `[[maybe_unused]]` local: a failure still shows as the open's error just after. The whole tree
  built with xbps-src's flags and `-Werror`: no other case. 276 tests.

**Decisions**
- The short way (the author, 2026-11-06): a Void package only; elsewhere, build from source. A
  portable Zed-style tarball, an AUR package: later. Flatpak, Snap, AppImage: no (a sandbox
  works against a file manager).

**Tested by the author** (2026-11-06): installed with `xbps-install`, the `~/.local` copy moved
aside: Super+E, the launcher with the icon, a folder opened from another app, raw thumbnails,
Quick Look, a copy, a deletion to the trash.

---

## 2026-11-06 — The site's own look

**Done**
- `site/style.css`: alpine colours taken from the icon instead of Noctalia's palette: night at
  altitude (`#0e1519`, granite surfaces) and snow (`#f7fafb`), ice as the accent (`#6dbdf0` /
  `#2a6a9e`), a warm alpenglow (`#f2906b` / `#c2562e`) only on the badge, the kicker and the
  glow behind the summit. The active page in the navigation is a bar of ice, not a filled block.
- The overview opens with faint contour lines, a kicker "Nordend · 4609 m" and, under the
  buttons, a ridge in two planes with a snowy summit (inline SVG, colours from the theme). The
  numbers "At a glance" read like an altimeter: big tabular monospace digits.
- Words: Nordend is its own project, at home on any desktop and right at home on Noctalia; "part
  of the Noctalia family" is gone from the site, the README and features. The footer says where
  the name comes from.

- Sharper corners (asked by the author): 4 px for boxes, cards, tables and screenshots, 3 px for
  buttons, navigation, code, keys and the badge (were 6-12 px and a pill).
- Accessibility: every text pair at 4.5:1 or more (the light theme's alpenglow was 4.29, now
  `#b04a24` at 5.2); button and key borders at 3:1 or more (`--outline-strong` was 2.3 dark,
  1.9 light); a focus ring on everything that takes focus; a "Skip to content" link (focuses
  `main` without touching the hash, which chooses the page); choosing a page focuses its title;
  the header buttons at least 36 px high; the badge and stat labels a little larger; the active
  page outlined in forced-colours mode; `prefers-reduced-motion` honoured.

**Decisions**
- The author asked for a site with a soul of its own, away from Noctalia's colours. Alpine (from
  the icon and the name) chosen over a darkroom look (18 % grey, safelight red). Still only system
  fonts, no CDN.

**Tested by the author** (2026-11-06): both themes from the screenshots, before committing.

---

## 2026-11-06 — 7.8a: Nordend's own icon

**Done**
- `data/nordend.svg`: a folder with the Nordend's summit on its front, in one hue ("ice":
  `#6dbdf0` front, `#3f8cc4` tab, `#2a6a9e` mountain, white snow), no background tile.
  Installed as `share/icons/hicolor/scalable/apps/nordend.svg`; the desktop entry says
  `Icon=nordend` (was `folder`). `desktop-file-validate` clean.
- The site: favicon and the brand mark in the header are the icon (the two squares are gone);
  the Pages workflow copies it from `data/`. The README shows it above the title.

**Decisions**
- Three concepts drawn (folder with summit, ridge under a moon, two folders as the site's mark);
  the author chose the folder with the summit. On a Noctalia-blue tile first; the author asked
  for none: Nordend works well with Noctalia but is its own project. Four hues tried on dark and
  light backgrounds at 200/48/24 px; a graphite mountain vanished on dark backgrounds, so the
  mountain is the hue's dark tone. The author chose "ice".
- An icon that follows the desktop's accent is not possible with an installed icon (docks read
  the file themselves; only `-symbolic` icons are recoloured, in one colour): ROADMAP 9.2, after
  0.1.0, Nordend writing a recoloured copy into `~/.local/share/icons` (whether docks reload it
  *to be verified*).

**Tested by the author** (2026-11-06): after reinstalling, the icon shows in Noctalia's launcher.

---

## 2026-11-06 — 7.7: a week of daily use, closed

**Done**
- The author used Nordend as the file manager from 2026-11-01 to 2026-11-06 (Super+E, default
  for folders), with 7.7a (terminal in a folder) and 7.7b (rubber band) added along the way.
  No bugs found.

**Measured** (`~/nordend-rss.log`, `smaps_rollup` of each `nordend` every 10 minutes, 112 lines,
about 15 sessions, some 20 hours open)
- Anonymous memory 23.7-26.6 MB per session, flat: the longest session (2026-11-04, 5 hours)
  stayed at 26 512 kB to the byte; short sessions grow 0.1-1 MB in the first minutes (thumbnails,
  glyphs), then stop. Two windows at once behave like two single sessions.
- One step: 2026-11-05 11:40-11:50, 24.7 → 48.9 MB anonymous (RSS 108.8 → 135.3 MB), then flat
  to the end (49.8 MB). The author was scrolling Quick Look through a folder of Olympus ORFs, then
  opened one and closed it. `QuickLook::close()` drops every slot; what stays is memory malloc
  keeps in the workers' arenas after the decode buffers under the 16 MB mmap threshold are freed:
  the same residue as 6.3c (111 → 143 MB after Quick Look in the author's run). A step, not a
  slope: not a leak. `malloc_trim(0)` was already measured to give little back after Quick Look
  (6.3b): not added.

**Decisions**
- The memory logger (`~/.local/bin/nordend-rss-log`, user service `~/.config/service/nordend-rss`)
  stays on through development, so every installed version is watched (the author's choice).

**Tested by the author** (2026-11-06): the whole week; the log read together.

---

## 2026-11-04 — 7.7b: rubber-band selection with the mouse

**Done**
- A press on empty space moved past 6 px (the drag threshold) draws a band; what it touches is
  selected, with Ctrl added to what was selected. Empty space: below the entries, a row away
  from its icon and name (8 px past the name still count as the name), in the grid a cell away
  from its icon and name, the margins. A press on the icon or name drags as before; a click
  (no move) anywhere on a row still selects it.
- Views: `ViewHit::on_item` (each view notes at draw where each visible row's name ends, from
  `draw_text`'s width; the grid notes each cell's name width), `band_lane()` (the entries' area
  and scroll), `band_entries()` (the rows a band touches: `rows_touched()` for the lists, the
  cells' highlight boxes for the grid), `band_scroll()`. `Folder::select_band(base, rows)`
  leaves the cursor where it is.
- `Browser`: the band is kept in content coordinates, so it stays anchored while the list
  scrolls; beyond the top or bottom of its list a 16 ms timer scrolls it (2-40 px a tick, a pixel
  per 4 px beyond) and selects as it goes; the timer exists only then (idle stays 0 CPU). In
  the column view the band stays in the column it started in. The band is drawn in the text's
  colour (12 % fill, 85 % border): over the selection it makes, the accent would vanish.
- Ends on release, on leaving the window, on any press, and when an overlay takes the pointer.
- `nordend-snapshot --band X1,Y1,X2,Y2`.
- Tests (drawn with `Offscreen`): in all three views, from empty space, from beside a name,
  Ctrl adding, a click beside a name; scrolling a list of 80 by holding below it. The drag
  tests now press on the name. 276 tests, ASan and TSan clean.

**Decisions**
- A click beside a name keeps selecting the row (as before): only a drag from there draws a
  band, so nothing the author is used to changes.
- No cursor move during the band: in the column view a cursor on a folder would open columns
  while dragging.

**Tested by the author** (2026-11-04): all three views, from empty space and beside a name,
Ctrl, scrolling past the bottom, a drag from a name and a click beside one as before.

**Open**
- After a band from empty space there is no cursor: arrows start from the first entry.

---

## 2026-11-04 — 7.7a: open a folder in a terminal, Open With on folders

The week of daily use so far: the memory log has 9 lines (Nordend was rarely open for 10
minutes in a row); two windows for half an hour on 11-02 stayed at 24.7 MB anonymous (+40 kB):
no sign of a leak, too little to call it. The author asked for three comforts: 7.7a (this), 7.7b
(rubber-band selection), and tabs, agreed as 9.1, the first step after 0.1.0 (the DESIGN keeps
them out of the MVP).

**Done**
- `F4` (views and Quick Look) opens a terminal in the cursor's folder when the cursor is on one,
  else in the folder shown. Context menu: "Open in Terminal" on a folder and on empty space.
- `platform::terminal_alone()`: the terminal `in_terminal()` would use (`$TERMINAL` with its own
  options, `xdg-terminal-exec`, the known ones), with nothing to run; the shell starts in the
  folder through the launcher's working directory. `Opener::open_terminal()` works it out on a
  worker and reports "Opening sub with foot…" or "No terminal found: set $TERMINAL".
- Open With on folders too: the selected entries of the cursor's kind (folders with a folder,
  files with a file); `Opener::open` keeps folders when an application is chosen.
- Tests: `terminal_alone` against fake programs; the opener starts a fake foot that writes `pwd`;
  F4, the menu items and Open With on a folder in `context_menu_test`. 274 tests.

**Decisions**
- The cursor's folder wins over the folder shown, as agreed: in the column view the cursor on
  `Documents` already shows its contents next to it.
- No new key for the terminal program: `$TERMINAL` stays the way to choose it.

**Tested by the author** (2026-11-04): F4 on a folder and on a file, both menu items, Open With
on a folder, the message without a terminal.

**Open**
- Terminals other than foot not tried here (kitty, ghostty, gnome-terminal...): they should
  start in the working directory they are given, *to be verified*.
- Open With on a folder lists Nordend itself first (the default for `inode/directory`): a second
  window on that folder.

---

## 2026-11-01 — The site, and a shorter README

**Done**
- `site/`: Nordend's site for GitHub Pages, `https://pankaspe.github.io/nordend-fm/`. One HTML
  page with nine tabs (Overview, Install, Guide, Shortcuts, Configuration, Performance,
  Compatibility, Architecture, Roadmap), chosen by the address (`#guide`, `#guide/quick-look`:
  every section has a link to share); plain HTML, CSS and about 140 lines of JavaScript, no
  framework, no web fonts, nothing loaded from other servers. Dark and light themes from
  Noctalia's default palette, the system's choice unless the visitor picks one. Without
  JavaScript every page shows, one after the other. Narrow screens get the tabs as a row.
- The shortcuts page is drawn from JSON data in the page; `site_test.cpp` checks that the data is
  exactly `views::shortcuts()` (and prints what it should be when it is not).
- `.github/workflows/pages.yml`: on a push touching `site/` or `docs/images/`, assembles the
  site with the two screenshots and deploys it (actions/checkout v7, configure-pages v6,
  upload-pages-artifact v5, deploy-pages v5: the latest releases today).
- README: a "Read the guide" button under the pre-release notice; the benchmarks down to the
  four targets; the long feature list and the shortcut table moved to the site (one place to
  keep them); building in a few lines with `cmake --install`; 224 lines instead of 384.
  Numbers brought up to date: 0.7 ms (not 0.8) for the first entries, Quick Look "under 100 ms"
  (the "about 50 ms" was the decoding alone), 272 tests.

**Measured**
- A clean Release build: 54 s for everything, 33 s for `nordend` alone (Ryzen 7 5700G, 16
  threads): "about a minute on an 8-core CPU".
- The site looked at in headless Firefox (own profile, no window): overview, shortcuts and
  performance at 1440 px, the guide and overview at 420 px, dark and light.

**Decisions**
- No Alpine (the author's choice): a few lines of JavaScript do the tabs.
- The site carries what users need; the markdown in `docs/` stays the detailed record, linked
  from the site.

**Open**
- The site states facts checked today (keys, files, numbers); the shortcuts are tested, the rest
  is kept by hand.

---

## 2026-11-01 — Installed for daily use (ROADMAP 7.7)

**Done**
- `data/nordend.desktop` (app id `nordend`, `Exec=nordend %f`, `MimeType=inode/directory`,
  category FileManager), installed by `cmake --install` into `share/applications`. Valid for
  `desktop-file-validate`. Icon `folder` (Adwaita) until Nordend has its own (7.8).
- On the author's machine: `cmake --install build --prefix ~/.local --strip`; Super+E starts
  Nordend in Umbriel (Super+Shift+E stays nnn), and folders open in Nordend
  (`inode/directory=nordend.desktop`: `xdg-mime`, `gio mime` and `nordend-open --default` agree).
- Memory log for the week: a turnstile user service runs a fish loop writing `Rss` and
  `Anonymous` of each `nordend` every 10 minutes into `~/nordend-rss.log`.

---

## 2026-11-01 — Every DESIGN target measured (ROADMAP 7.6)

**Done**
- `nordend-bench-start [-n RUNS] [--keep-open] -- COMMAND...` (development tool, not
  installed): runs `nordend` RUNS times with `NORDEND_STARTUP_NS` (steady clock before the exec)
  and `NORDEND_STARTUP_QUIT`; prints each run's steps and their median, min and max. A run
  silent for 10 s is stopped. Nordend's info lines are not echoed, its warnings are.
- `nordend`: with `NORDEND_STARTUP_NS` set, prints `startup: STEP MS` after `main`, `display`,
  `egl`, `fonts`, `portal`, `window`, at the first draw, when the compositor shows the first
  frame and when it shows the first frame drawn with the folder loaded; with
  `NORDEND_STARTUP_QUIT` it then closes. Without the variable nothing changes.
- `ui::Window::set_frame_shown_handler`: called on each frame callback.
- Quick Look logs at debug level how long an entry's thumbnail and sharp image took from the
  request to the frame that uploads them ("made in advance" for a neighbour).
- `nordend-snapshot` reads `NORDEND_LOG` (it did not), so those timings show offscreen too.

**Measured** (details in `benchmarks.md`, "DESIGN targets")
- Cold start to the first frame on screen: 128.3 ms median of 5 after `drop_caches` (target
  < 150); warm 64.5 ms. EGL and radeonsi are the largest step (27 ms warm, 46 ms cold).
- Started inside a 10k folder: first frame 69 ms, the whole list on screen 86 ms after exec.
  Directory benchmark again: first chunk 0.68 ms, complete 16.6 ms (19.5 on 2026-10-26).
- Quick Look of an OM-1 ORF, Space to the sharp image: 82-96 ms offscreen (median 86, 15 runs),
  92 ms on screen. Target < 100: met, with the smallest margin of the four.
- Scrolling at 2560x1440 in every view, all selected included: worst frame 3.7 ms of a 13.3 ms
  frame (75 Hz).
- Binary 3 668 120 bytes (3 062 648 stripped), 21 libraries; 271 tests.

**Decisions**
- "Cold" means `sync; echo 3 > /proc/sys/vm/drop_caches` before each run; the cache directory
  is on disk (`/var/tmp`), so Mesa's shader cache is dropped too, as after a reboot.
- The scrolling target is judged on the offscreen benchmark, as DESIGN words it; dropped frames
  on screen are not counted.
- Headless weston (llvmpipe) numbers are kept only for comparison: software rendering.

**Open**
- Quick Look's 30 ms over the 2026-10-27 `load_to_fit` time: the neighbours decoded at the same
  time are the suspect, *to be verified* (e.g. `nearby` jobs started after the current one).
- Once, headless weston stopped sending frame callbacks to every client until restarted; not
  seen again in about 30 runs.

**Tested by the author** on Umbriel (2026-11-01): `nordend-bench-start` warm (home and the 10k
folder), five cold runs, and Quick Look with `NORDEND_LOG=debug`.

---

## 2026-10-31 — No settings panel; `nordend --about`

**Done**
- The author decided Nordend should be ready as it starts, with the system's fonts and the
  desktop's colours, and the few settings in `~/.config/nordend/config.toml`: the settings
  panel (7.5c), its font list (7.5c-bis), the gear in the status bar and Ctrl+, are gone. Not a
  `git revert` (later commits touched the same files): every file the panel touched and nothing
  after it is back to its state before `dd60141`; `Browser` is byte-identical to it.
- Removed with it: `core::set_config_value`/`config_problem`/`toml_string` (config_edit.cpp),
  `ui::installed_font_families`, `Theme::from_file()`/`desktop()`, `Window::gl_renderer()`,
  `Browser::copy_text()`, the "settings" icon (the outline subset is 47 icons again, sha256 as
  before the panel).
- Kept: `config.toml` followed while Nordend runs (the double click at once, the fonts at the
  next start), `--check-config`, `platform::system_about()` with its tests, `NORDEND_COMMIT`.
- `nordend --about` prints "Label: value" lines, aligned: Nordend's version and commit,
  distribution, kernel, desktop, Noctalia and Umbriel when they run, and the GPU, read from a
  surfaceless OpenGL ES context (`ui::Offscreen`, 1x1) since there is no window.

**Measured**
- Binary 3 663 616 bytes (3 058 552 stripped); the README said 3.64/3.04 MB; 21 libraries.
- 271 tests (14 fewer: the panel's, config_edit's and one pointer-shape test), passing in
  `build`, `build-asan` and `build-tsan`.

**Decisions**
- The file keeps its name, `config.toml` (DESIGN, and the author's existing file).
- DESIGN's MVP line now says "no settings panel" (consequence of the author's decision).

**Open**
- How to explain config.toml to users (what each key does, where it lives): later, as agreed.
- `--about` on GNOME and Plasma: at the next VM session.

**Tested by the author** on Umbriel (2026-10-31): no gear, Ctrl+, does nothing, no "Settings"
line in the shortcuts overlay, `--about` and `--check-config` print as expected, an edited
config.toml is reloaded.

---

## 2026-10-31 — "About", in the settings (ROADMAP 7.5d)

**Done**
- The settings panel has two pages, "Settings" and "About": Left and Right or a click on the
  titles turn them; it always opens on "Settings".
- "About": Nordend's version and commit, distribution, kernel, desktop, Noctalia's and
  Umbriel's versions when they run, and the GPU; lines whose value is not known are left out.
  Enter or "Copy" puts "Label: value" lines on the clipboard (the text types Nordend offers),
  "Copied: paste it into a bug report" beside the button. MIT license and the repository's
  address at the bottom.
- `platform::system_about()` with `distribution_name` (os-release's PRETTY_NAME, else NAME),
  `version_from` ("noctalia v5.4.0" -> "5.4.0"), `running(name)` (a process of this user by
  /proc/PID/comm, its /proc/PID/exe) and `version_of(program)` (posix_spawn, stdout through a
  pipe, nothing else inherited, 1 s at most, killed past it). Called on a worker the first time
  the panel opens, like the font families.
- Noctalia and Umbriel are asked through /proc/PID/exe of the process running: never another
  copy, which with `--version` might do something else. Their sources were read first (5.4.0
  and the pinned Umbriel commit): `--version` prints and exits in both.
- The commit comes from git when CMake configures (`NORDEND_COMMIT`), configured again after
  every commit (`.git/logs/HEAD` is a configure dependency); none outside a checkout.
- `Window::gl_renderer()`; `Browser::copy_text()` empties Nordend's own file clipboard, since the
  clipboard holds text now.
- Tests (285): os-release, version lines, the test's own process found by name, `version_of`
  with a good, a failing, a missing and a slow program (killed in time); the pages, the lines
  read on a worker, the copy offered as every text type; the drawn test looks for a value's hand
  right of the page titles.

**Measured**
- `noctalia --version` and `umbriel --version` together: 31 ms (on a worker).
- Binary 3.64 MB, 3.04 MB stripped (+50 KB).

**Decisions**
- Two pages rather than one long card: everything on one would not fit a 640 px window.
- No "+" for uncommitted changes after the commit: it would only be as fresh as the last
  configure.

**Tested by the author** (2026-10-31, Umbriel): the lines right (version and commit, Void Linux,
the kernel, umbriel, Noctalia 5.4.0, Umbriel 0.1.0, the GPU), the pages turned by keys and by
clicks, "Copy" pasted elsewhere, Ctrl+V in a view then finds nothing of Nordend's to paste.

**Open**
- "About" on GNOME and Plasma (no Noctalia or Umbriel lines) to look at in the VM.
- `core::read_text_file` reads by the size the file states: /proc's files read empty with it
  (comm is read with a stream instead).

---

## 2026-10-31 — Choosing a font from the installed ones (ROADMAP 7.5c-bis)

**Done**
- `ui::installed_font_families()`: fontconfig's list (family, spacing), one entry per name (case
  aside), fixed-width when one of its fonts is (`FC_MONO`, `FC_CHARCELL`), sorted by name.
- `views::font_suggestions()`: the families whose name holds what is typed before any ':', case
  aside; "sans-serif", "serif", "monospace" first (tagged "default"), then for the monospace font
  the fixed-width ones (tagged "mono"), names starting with the text before those holding it.
  `views::font_known()`: installed, generic, or a pattern with properties.
- The panel: while a font is changed, up to 8 suggestions under the field (every family until
  something is typed), a scroll bar when there are more, the wheel scrolls them; Down and Up pick
  (above the first: back to the text), Enter or a click keeps the one picked. Enter on a name
  not installed is refused ("not installed: choose one from the list"); "No installed font
  matches" when nothing does. Numbers get no list.
- `Browser` reads the families on a worker the first time the panel opens (`Settings::families`,
  guarded by `alive_`).
- Tests (280): ordering, filtering, patterns, `font_known`, the panel's list, picking, refusing,
  a pattern kept, no list for numbers.

**Measured**
- `fc-list : family spacing` (the same fontconfig call), 317 families, warm cache: 6-7 ms.
- Binary 3.58 MB, 2.99 MB stripped (+60 KB).

**Decisions**
- Suggestions while typing rather than a plain drop-down: 317 families are too many to scroll,
  and a fontconfig pattern can still be written.
- Until the families are read (a few milliseconds after the panel opens) any name is accepted:
  there is nothing to check it against. Seen in a snapshot, whose keys arrive all at once.

**Tested by the author** (2026-10-31, Umbriel, on a copy of the config): the list, filtering,
picking with the arrows and with a click, the fixed-width families first for the monospace font,
a name not installed refused, "No installed font matches", the font chosen in use after a
restart.

**Open**
- Families are listed by name only, not drawn in their own font (the renderer has one family).

---

## 2026-10-31 — The settings panel (ROADMAP 7.5c)

**Done**
- `views::SettingsPanel`: a card over the window (Ctrl+, or the new gear in the status bar, right
  of "?") with the fonts (interface, monospace), the double click (time, distance) and where the
  colours come from (read-only). Up, Down and Tab choose, Enter, F2 or a click change a value in
  a `TextField` (Ctrl+V pastes its first line), Enter keeps and Escape drops; Escape, Ctrl+, or a
  click outside the card close it. A refused value stays in a red field with the reason under
  it; a font that differs from the one in use says "Fonts change at the next start".
- What it reads and writes goes through `views::Settings`, a struct of functions wired by main
  and faked in tests, like `Devices`.
- `core::set_config_value`: config.toml edited as text, only the value on its line (indentation,
  spacing, a comment after it kept; literal, multi-line and escaped strings, quoted and dotted
  keys; a missing key at the end of its section, a missing section at the end).
  `core::toml_string`; `core::config_problem` gives the parser's own message for a key ("must be
  between 100 and 2000, got 5").
- main: a change is applied to the file's text, parsed, refused with that message (a file that
  no longer parses is never overwritten), else written atomically on the loop thread (a small
  file, one write per Enter, in order) and applied. config.toml is watched (`core::FileWatcher`)
  and reloaded when edited by hand: the double click changes at once (`Seat::set_multi_click`),
  the fonts stay until the next start.
- `Theme::from_file()`/`desktop()` for the colours' line; the icon `settings` added to the Tabler
  subset (`icons.txt`, `scripts/make-icon-font.sh`, sha256 in THIRD_PARTY.md, 14 KB now);
  `Command::settings` in the one key table, README's table too.
- Snapshot: the panel over a config.toml in memory (keys "Ctrl+comma,...").
- Tests (277): editing kept comments, spacing and other keys, missing keys and sections, dotted,
  quoted, escaped and multi-line values, `toml_string`, `config_problem`; the panel's keys
  (opening, closing, choosing around the ends, changing, a refused value, a non-number, Escape),
  paste; drawn: the gear opens it, hands on its values, the text cursor in the one changed. The
  every-key test's reset closes the panel too.

**Measured**
- Binary 3.51 MB, 2.93 MB stripped (+50 KB).

**Decisions**
- Fonts at the next start: changing them live would rebuild the font system, the glyph atlas,
  the icon set and every view's text; the panel says so.
- Writing on the loop thread, not a worker: one small file per Enter, in order, and its error
  reaches the panel at once.

**Tested by the author** (2026-10-31, Umbriel, on a copy of the config with `--config`): the gear
and Ctrl+, open the panel; 5 refused with its reason, 800 kept and the double click slower;
"DejaVu Serif" kept with the note, and in use after a restart; the comments still in the file; a
hand edit reloaded at once; a broken file kept the settings in use, with its line in the log.
The author asked for help choosing fonts: 7.5c-bis.

---

## 2026-10-31 — Pointer shapes: a hand and a text cursor (ROADMAP 7.5b)

**Done**
- `Browser` decides the pointer's shape in one place: `cursor_at(x, y)` asks what is under the
  pointer, in the order `take_pointer()` hands events out (the conflict and confirm cards first,
  the menu, Quick Look and the shortcuts give an arrow, the name field, then the sidebar, the
  path, the status bar, the info pane). A hand on what a click acts on: the status bar's view
  buttons, "?" and a transfer's ×, the path's crumbs except the folder shown, a disk's eject icon,
  "More details", the cards' buttons and the conflict's "for the rest" checkbox. The text cursor
  over a name being edited (rename, new folder). The context menu's rows stay arrows, as menus
  are.
- The views' and the sidebar's resize arrows come through `Browser` now and win over the shape
  under the pointer; a shape is sent to the seat only when it changes, and sent again after the
  pointer left (the title bar, another window may have set one meanwhile).
- `clickable_at(x, y)` on `StatusBar`, `Breadcrumb`, `Sidebar` (with `eject_at`, shared with its
  hover), `InfoPane`, `ConflictDialog`, `ConfirmDialog`; `InfoPane::forget_layout()` at each
  frame so a hidden pane has no "More details" left; `ui::Rect::contains`.
- Tests (267), drawn offscreen: hands and arrows found zone by zone (status bar, path, sidebar
  with a mounted external disk, "More details" once read), the text cursor over the field, a
  card taking the pointer, the menu's arrows, shapes sent only on a change, the resize arrow
  first, sent again after leaving.

**Measured**
- Binary 3.46 MB (+9 KB).

**Decisions**
- No hand on the title bar's buttons (Nordend's own, client-side): title bars keep the arrow, as
  GTK's and KWin's do; no hand on the sidebar's places and the views' entries, which are lists.

**Tested by the author** (2026-10-31, Umbriel, with cursor-shape-v1 and with
`NORDEND_FORCE_XCURSOR=1`): the hand, the text cursor and the arrows where expected, the same in
both.

---

## 2026-10-31 — Remembering how Nordend was left (ROADMAP 7.5a)

**Done**
- ROADMAP: 7.5 split into four steps (7.5a state, 7.5b pointer shapes, 7.5c settings panel on
  Ctrl+, and a gear button in the status bar, 7.5d About), approved by the author; DESIGN's
  "portal" out of the MVP now says "portal FileChooser".
- `views::State`: the view, hidden files, the sidebar (shown, width), the info pane (shown,
  width, "More details"), the details' order and the widths of size, modified and type, the
  window's size and whether it was maximized. `parse_state`/`format_state`/`load_state` in
  `$XDG_STATE_HOME/nordend/state.toml` (`~/.local/state`): a value of the wrong type or out of
  range keeps its default with a problem line, unknown keys are fine (a newer Nordend), a broken
  file is the defaults.
- `views::StateKeeper`: writes a second after the last change (a dragged edge writes once), on a
  worker, one write at a time; `flush()` at exit. Writes carry a generation and go through a
  mutex, so a worker's write still running at exit cannot land after the final one.
- `Browser::state()`/`apply()` (before `open()` the view comes up in the remembered mode);
  `DetailsView::set_sort`/`widths`/`set_widths` (each column keeps its minimum);
  `WindowOptions::maximized` (asked before the first commit).
- main: the state is read before the window opens and noted after every frame drawn (every change
  shows in a frame, and nothing is drawn at rest, so idle stays at 0 CPU). The window's size is
  taken only when it is neither maximized, fullscreen nor tiled, so a maximized window comes back
  to its own size.
- Tests (263): written and read back, defaults, bad values with their lines, a broken file,
  unknown keys, the path under `XDG_STATE_HOME`, the browser giving back what it was given (and
  the columns' minimum), the keeper writing once after two changes and flushing at exit.
  `tests/main.cpp` points `XDG_STATE_HOME` into the test root too.

**Measured**
- Binary 3.45 MB, 2.88 MB stripped (+30 KB).

**Decisions**
- Not remembered: the last folder (Home or the folder given, as Nautilus and Dolphin) and the
  back/forward history (decided with the author).
- State, not configuration: its own file under `XDG_STATE_HOME`, never mixed into `config.toml`.

**Tested by the author** (2026-10-31, Umbriel, `XDG_STATE_HOME` in /tmp): details sorted by
date, hidden files, the sidebar's and the info pane's widths and "More details" come back after a
restart; a broken file gives the defaults with one warning line. The window is tiled on Umbriel,
so its size is the compositor's and is not taken, as meant. Maximizing there does not reach any
client as the xdg maximized state (not Nordend, Firefox nor foot), so "maximized" could not be
tried on Umbriel (*to be verified* in Umbriel's code; a buglog candidate, upstream only with the
author's OK).

**Open**
- "Maximized" untried: on a floating window in the VM (GNOME, Plasma) with 7.5b or 7.5c.
- ~~Two Nordend windows: the last one to write wins (one window per process today).~~ Each
  writes only what it changed, since 0.10.2.

---

## 2026-10-31 — The desktop's colours without Noctalia (ROADMAP 7.4, last item)

**Done**
- `theme::desktop_palette(Desktop)`: a palette from light/dark and an accent colour, in OKLCH.
  Neutral surfaces (a trace of the accent's hue, chroma 0.005) around GNOME's grey in dark mode
  and near white in light mode; the accent for `primary` (selection, icons, links, the context
  menu's row), its lightness kept in a band and pushed further until it reads on
  `surface_container_high` (4.5:1); `on_*` colours chosen light or dark by contrast; error roles
  a fixed red. No accent: GNOME's blue `#3584e4`.
- `theme::Theme::set_desktop()`: `colors.toml` wins; without it the desktop's palette, otherwise
  the default one. Removing the file falls back to the latest desktop look.
- `platform::DesktopPortal`: the freedesktop portal's Settings on the session bus, namespace
  `org.freedesktop.appearance` (`color-scheme`, `accent-color`), read before the window opens
  (synchronous, 300 ms at most; later, the answer comes through the loop) and followed through
  `SettingChanged`. `appearance_from()` checks the values: color-scheme 0 (no preference) reads as
  light, as GTK and Qt apps read it; an accent outside 0..1 is the portal's "unset".
- `platform::BusLoop`: the D-Bus connection served by the event loop, moved out of `Udisks` so
  the portal uses it too.
- `ui::Color` gains `operator==`. Snapshot: `--desktop dark|light[,#rrggbb]`.
- Tests (256): contrast of every text/fill pair for 15 accents (GNOME's nine, Plasma's blue,
  white, black, grey, pure yellow, pure blue) in both modes; surfaces step the right way; the
  accent's hue; the portal's values; Theme's rules (file wins, back to the desktop, nothing to
  redraw on the same look); a read-only test against the real portal (here: dark, no accent).

**Measured**
- Reading the portal at start: about 1 ms (`docs/benchmarks.md`).
- Binary 3.41 MB, 2.85 MB stripped (+70 KB); no new library.
- Snapshots looked at: dark and light with GNOME's blue, dark orange, light green, light purple
  and red, with the title bar, the context menu and the rename field.

**Decisions**
- Selection, icons and the context menu's row take the accent, as GNOME and Plasma show them.
- The first test showed brownish dark surfaces with an orange accent: the tint went from 0.008 to
  0.005 chroma.

**Tested by the author** (2026-10-31, the VM): on GNOME 48.7 light/dark and the accent change
Nordend at once (screenshot: light, orange accent); on Plasma 6.7.5 too, Breeze and Breeze Dark and
the accent (screenshot: dark, the wallpaper's salmon accent, the same KWin shows), so
xdg-desktop-portal-kde gives `accent-color`. On Umbriel, with `colors.toml`: Noctalia's colours
as before. In the VM, GNOME Settings stays dark in light mode because of the Noctalia
`~/.config/gtk-4.0/gtk.css` there, not Nordend's business.

**Open**
- Plasma's colour schemes (Breeze's own greys and their many roles) are not read: only light/dark
  and the accent, through the portal.

---

## 2026-10-31 — Nordend on GNOME, Plasma, niri and Umbriel (ROADMAP 7.4, the author's tests)

**Done**
- The checklist of `docs/compatibility.md` on four desktops, results in its table.
- VM: the Void VM `nordend-dev` instead of an Arch one (decided with the author): GNOME 48.7 and
  Plasma 6.7.5 installed in it, Nordend built and tested there over SSH (copied with
  `git archive`). Snapshot `before-7.4` taken before the install.
- niri 26.04 nested in Umbriel on the host (in the VM niri needs virgl, which BUG-017 of
  void-noctalia rules out), with a minimal config without `prefer-no-csd`; removed afterwards.

**Measured**
- 249 tests pass in the VM (1 skipped: udisks2), Release build with GCC 14.2.

**Decisions**
- New item in 7.4, asked by the author before going public: without `colors.toml`, follow the
  desktop's light/dark and accent colour through the freedesktop portal.

**Tested by the author** (2026-10-31): every point of the checklist on GNOME (Nordend's title
bar; fractional scale after enabling `scale-monitor-framebuffer`), Plasma (KWin's bar), niri
(Nordend's bar; scale not tried, nested) and Umbriel (Umbriel's bar). Files opened in the apps of
each `mimeapps.list`, focused.

**Open**
- The definition of `nordend-dev` had virgl on again (`accel3d='yes'`, SPICE GL), although
  BUG-017 records it as removed; every older snapshot carries it. It booted with virgl for a few
  seconds before it was noticed and forced off; no amdgpu fault in the host log (*to be verified*
  as root). The definition and `before-7.4` are now without 3D; reverting an older snapshot
  brings virgl back (to note in void-noctalia, with the author's OK).
- KWin shows the generic Wayland icon: no desktop entry for the app id `nordend` (with the 0.1.0
  package, 7.8).
- Colours follow only Noctalia's palette (the new 7.4 item).

---

## 2026-10-30 — A title bar of its own where the compositor draws none (ROADMAP 7.4, third part)

**Done**
- `ui::Window`: client-side decorations when the compositor has no xdg-decoration, when it
  configures client-side mode, or with `NORDEND_FORCE_CSD=1` (then no decoration object is made,
  which tells the compositor the client decorates). `client_decorations()`, `state()` (maximized,
  fullscreen, activated, tiled per edge from configure; minimize, maximize and window menu from
  `wm_capabilities`, all assumed without it), and `move`, `resize(Edge)`, `minimize`,
  `toggle_maximized`, `show_window_menu`, `close`.
- `views::TitleBar`: the bar (36 px, `surface_container_low` like the sidebar, a hairline under
  it), the title centered on the window and never under the buttons, minimize / maximize
  (restore, `squares`, when maximized) / close at the right, close red under the pointer;
  buttons act on release over them; a press on the title moves the window, a double click
  maximizes, a right click opens the compositor's window menu; a 5 px band inside the window's
  edges (16 px at the corners) resizes it, not when maximized or fullscreen nor on a tiled edge.
  The actions go through `WindowControls`, a struct of functions wired by main (faked in tests).
  Fullscreen: no bar.
- `CursorShape` gains the eight edge and corner arrows (cursor-shape-v1 and xcursor names).
- main: the bar is drawn above the Browser, which gets the rest; the bar sees the pointer first,
  except while a press that started in the content is held; the Browser hears a leave when the
  bar takes the pointer.
- Snapshot: `--csd STATE` (`normal`, `maximized`, `inactive`, `no-minimize`, `hover-close`,
  `hover-maximize`, `press-close`).
- `docs/compatibility.md`: what depends on the compositor, what each desktop should give, the
  checklist for the author's sessions, and a results table.
- Tests (250): what is where (title, buttons, every edge and corner, content), maximized, tiled,
  fullscreen and no minimize; buttons act on release over them only, holding the pointer while
  pressed; drag, double click, right click, resize; the edges' cursors and back to the arrow.

**Measured**
- Headless weston 15 (`--renderer=pixman --debug`), screenshot by `weston-screenshooter`: the
  window with Nordend's bar, the title dimmed (weston activates no window without a seat), the
  three buttons, the Browser below unchanged. Snapshots in every state at scale 1 and 1.5 sharp.
- Binary 3.34 MB, 2.78 MB stripped.

**Decisions**
- The resize band is inside the window: GTK puts it outside, in an invisible margin, which needs
  extra surfaces (or a transparent margin around the buffer) and an offset window geometry.
  Inside, 5 px of the window's edge resize instead of reaching what is there.
- The move starts on the press (as weston's own clients do), not after a few pixels of drag.

**Tested by the author** (2026-10-30, Umbriel, `NORDEND_FORCE_CSD=1`, also with
`NORDEND_FORCE_XCURSOR=1`): move, double click, the buttons, the window menu, the edges and
their arrows, the clicks under the bar, and nothing changed without the variables. But Umbriel
drew its own title bar too (two bars): `NORDEND_FORCE_CSD` then made no decoration object, and
Umbriel decorates such windows anyway, although the protocol says that without a negotiation
"clients continue to self-decorate as they see fit" (a candidate for `buglog.md`, *to be
verified* in Umbriel's code, upstream only with the author's OK). Fixed on our side the same
day: the variable now asks for client-side mode through xdg-decoration and the compositor's
answer decides, so there can never be two bars. Tried again by the author: Umbriel answers
client-side and only Nordend's bar shows; without the variable, only Umbriel's. Umbriel's
behaviour is NB-003 in `buglog.md`.

**Open**
- No rounded corners, no shadow.
- The title is always "Nordend" (the folder shown could go in it).
- Umbriel decorates windows that make no decoration object (NB-003, suspected).

---

## 2026-10-30 — A cursor of its own without cursor-shape-v1 (ROADMAP 7.4, second part)

**Done**
- `ui::XcursorFallback` (`ui/xcursor.hpp`): when the compositor has no cursor-shape-v1 (GNOME,
  weston), the pointer's image comes from the xcursor theme through `libwayland-cursor`:
  `XCURSOR_THEME` (its "default" without it), `XCURSOR_SIZE` (24 unless a number from 1 to 256),
  loaded at the window's scale rounded up and reloaded when it changes, on a surface of
  Nordend's own set with `wl_pointer.set_cursor` on every enter and every shape change.
- Size: with viewporter the surface gets the image's logical size whatever size the theme has
  (Adwaita has no 72 px cursor for 24 px at scale 3); without it the buffer scale is used only
  when it divides the image, else the image shows at scale 1 (too large, but no protocol error).
- Names: each shape tries the cursor spec's CSS name first, then the X11 names older themes use
  (`pointer`, `hand2`, `hand1`...). Animated cursors (`wait`, `progress`) show their first frame.
- `Display` binds `wl_shm`; `Seat` picks cursor-shape-v1 or the fallback when the pointer
  appears, and takes the window's scale from main's draw handler (`set_cursor_scale`).
  `NORDEND_FORCE_XCURSOR=1` uses the fallback even with cursor-shape-v1, to try it on Umbriel.
- Links `wayland-cursor` (part of `wayland-devel`, same package as `wayland-client`).
- Tests (245): every shape has a CSS name then an X11 one, `XCURSOR_SIZE` parsing, every
  shape's first name present in the installed Adwaita theme.

**Measured**
- Binary 3.32 MB, 2.76 MB stripped (+15 KB); 21 direct libraries (+ `libwayland-cursor`).
- Headless weston (`--backend=headless`) offers no `wl_seat`: no pointer, so the fallback cannot
  be exercised there. Verified by the build, the tests and, for the author, on Umbriel with
  `NORDEND_FORCE_XCURSOR=1`.

- Under headless weston the ASan build reports a 128-byte leak in an unloaded module (no
  symbols; most likely Mesa's software driver, as EGL finds no device there). The commit before
  this step, built the same way, leaks the same 128 bytes: not ours, not on Umbriel.

**Tested by the author** (2026-10-30, Umbriel with `NORDEND_FORCE_XCURSOR=1`): Adwaita at 24 px
and scale 1 in the log, the arrow, the double arrow on the column dividers, 48 px with
`XCURSOR_SIZE=48`, and the normal path unchanged without the variable. The test plan also asked
for a hand over buttons and a text cursor while renaming: a slip of the copilot's, Nordend never
asks for those shapes (only `standard` and `ew_resize`, with cursor-shape-v1 too).

**Open**
- The hand and text shapes exist in `CursorShape` but no view uses them (to propose).
- The busy cursors are not animated (first frame only).
- On integer scale without viewporter a theme without the exact size shows a larger cursor.

---

## 2026-10-30 — Nordend's own icon font (ROADMAP 7.4, first part)

The author approved vendoring a subset of the official Tabler Icons font and Arch as the VM
distro for the compatibility tests.

**Done**
- `third_party/tabler-icons/`: the official webfont (npm `@tabler/icons-webfont` 3.50.0, the
  same files as the GitHub release `v3.50.0`, which ships no font asset) cut down by
  `scripts/make-icon-font.sh` with `pyftsubset` to the glyphs in `icons.txt` (47 outline) and
  `icons-filled.txt` (1 filled: `trash`), glyph names kept, layout features dropped; the
  upstream `LICENSE` beside them. The script checks the tarball's sha256 and gives the same
  bytes on every run (checked twice).
- `cmake/embed.cmake` turns each font into a C++ array at build time (`nordend::embedded`), so
  the fonts are inside the program: no install path, no lookup, and dev runs, tests and the
  snapshot tool all use the same font.
- `FontSystem::add_font_data` loads a font from memory (`FT_New_Memory_Face`, a read-only
  harfbuzz blob); `add_font_file` goes through it.
- `IconSet` uses the two embedded fonts; a name ending in `-filled` is looked up in the filled
  font without the suffix (upstream calls it `trash`, Noctalia's merged font `trash-filled`). The
  XDG search and Noctalia's `noctalia-tabler.ttf` are gone: the embedded font is always there,
  so a fallback would only hide a missing name. An unknown name still draws `file` and is now
  logged once.
- Also kept for the title bar to come: `minus`, `square`, `squares`, `x`.
- Tests (242): the icon tests no longer skip without Noctalia; every name of the MIME table, the
  places and the views' own (sidebar, breadcrumb, status bar, info pane, title bar) is in the
  font, `trash-filled` too; `folder-filled` and `-filled` are not.

**Measured**
- Font: 13 432 bytes (outline) + 1 072 (filled), against Noctalia's 2 413 312.
- Binary: 3.30 MB, 2.75 MB stripped (+5 KB unstripped: the README's figures do not change).
- Snapshots of the columns, grid and details views (offscreen, also under ASan): the same icons
  as before, no warning about a missing name.

**Decisions**
- Embedded rather than installed under `share/nordend/fonts`: 14 KB is nothing, and the
  program then needs no data files at all.
- No fallback to Noctalia's font, as explained above (the plan said "ours first, Noctalia's
  as fallback"; the author is told).

**Tested by the author** (2026-10-30, on Umbriel): the icons everywhere as before, the full
Trash icon, `loaded font tabler-icons.ttf` in the log, no `no icon named`, and Noctalia's font
not open among the process's file descriptors.

**Open**
- A new icon means: add its name to `icons.txt`, run `scripts/make-icon-font.sh`, update the
  sha256 in `THIRD_PARTY.md`.
- Next in 7.4: the fallback cursor, then client-side decorations.

---

## 2026-10-30 — Removable disks through udisks2 (ROADMAP 7.3)

"Fatto quando" proposed and approved by the author the same day, with sdbus-c++ 2.3 as the
D-Bus library (a system library: `sdbus-c++-devel`, recorded in DESIGN and README), no automount,
LUKS after the MVP.

**Done**
- `platform/volumes`: plain data and pure functions. `UdisksObject` (Block, Filesystem, Drive
  properties), `volumes_from` (a Block with a Filesystem, usage "filesystem", not HintIgnore;
  the system's own only while mounted; external = removable, ejectable or on USB/SD/FireWire),
  `size_name` ("466 GB Volume"), `with_volumes` (mounted devices learn their volume and become
  ejectable with a USB icon; volumes not mounted are added without a path), `on_same_drive`.
- `platform::Udisks`: a system bus connection whose socket, event fd and timeout are watched by
  `core::EventLoop` (`getEventLoopPollData`/`processPendingEvent`, re-armed after every pump);
  `GetManagedObjects` read at start and 150 ms after any burst of udisks2 signals; `mount`,
  `unmount`, `eject` (every mounted file system of the drive unmounted in turn, then `PowerOff`,
  else `Eject`), all asynchronous; errors made readable ("in use", "not allowed", the text after
  udisks2's last ": "). Without a bus or udisks2: a warning, `available()` false.
- `fs::Place::Disk` (volume, mounted, ejectable). Sidebar: disks not mounted drawn quieter, an
  eject icon on external disks (its own click, hover), the place handed whole to the open
  handler; a disk not mounted is never a drop target and holds no folder.
- Browser: `set_devices`; a click on a disk not mounted mounts it, opens it, then checks on a
  worker whether it came read-only ("“kinetic” is read-only: it was not closed properly
  (Windows' chkdsk or ntfsfix -d fixes it)"); eject and unmount first take the view home when it
  shows that disk; messages for in use, errors, "can be unplugged now"; a disk's right click:
  Mount, Unmount, Eject.
- Fixed on the way (since 6.x): a right click that opened a menu left `button_held_` set (the
  release went to the menu), so the next click in the view still went to the sidebar.
- Snapshot: `--fake-disks`.
- Tests (242): which volumes show and their names, the author's machine as udisks2 describes it
  (USB Kinetic, internal DATA, the other system's partition hidden, swap/crypto/ignored left
  out); the places merged; the drive's file systems for eject; mount then open, a mount error;
  eject and unmount leaving the disk first, in use, unplugged, not allowed; the eject icon and
  the disk menu clicked for real (offscreen); a drop refused onto a disk not mounted; udisks2 on
  the real system bus listing the disks, read only (/boot/efi, DATA, the root here).

**Measured**
- The sidebar snapshot with a disk not mounted and one mounted, both ejectable. ASan and TSan
  clean, the real-bus test included.

**Open**
- LUKS volumes are not listed (after the MVP).

**Tested by the author**: the Kinetic plugged in shows up quieter without mounting, a click
mounts and opens it, eject from inside FOTOGRAFIA goes home and powers it off ("can be unplugged
now"), unplugged and plugged in again, "in use" while a terminal stood in it, and Unmount, Mount,
Eject from the right click.

---

## 2026-10-30 — Sidebar favourites (ROADMAP 7.2)

"Fatto quando" proposed and approved by the author the same day (a separate drop zone for
bookmarks; reordering and renaming after the MVP).

**Done**
- `core::write_file_atomically` (hidden temporary beside the file, fsync, rename; the folder
  made, the permissions kept, 0644 for a new file) and `core::file_uri`, moved from `thumbs`
  (`thumbs::file_uri` is now an alias) so `fs` writes URIs exactly as GLib does.
- `fs::bookmarks_file`, `fs::add_bookmark`, `fs::remove_bookmark`: text in, text out; the other
  lines (`sftp://`, labels, order, a missing final newline) stay; the same folder with or without
  a trailing slash is one bookmark. `PlacesWatcher::reload()` is public and starts watching a
  file whose folder appeared since (`gtk-3.0` made by the first bookmark).
- Browser: `add_to_sidebar`, `remove_from_sidebar`, applied one at a time on a worker (read,
  change, write), then the places are read again; messages "“Foto” added to the sidebar", "2
  folders added", "Already in the sidebar", "Only folders go in the sidebar", "“Foto” removed",
  "The sidebar could not be changed: …". Ctrl+D (the folder shown), "Add to Sidebar" in the menu
  of selected folders and of a folder's empty part, "Remove from Sidebar" on a bookmark's right
  click.
- Sidebar: `in_bookmark_zone` (the "BOOKMARKS" title, or the space below the last place) and a
  line where the bookmarks would go; dropping folders there adds them (Nordend's own drag only
  when every entry is a folder; another program's: whatever is not a folder is left out), and
  nothing moves. Dropping onto a place still moves into it.
- Tests (235): the text functions (GLib escaping with a space and "ï", duplicates, removal, other
  lines kept); the atomic write (folder made, permissions, nothing left beside it, an error);
  Ctrl+D twice, the menus, removal, a write error; folders dropped below the places and on the
  title, a file refused, the bookmark's menu.

**Measured**
- Snapshots: the insertion line in the sidebar, the menu with "Add to Sidebar  Ctrl+D", the
  three-column overlay with the new line. ASan and TSan clean.

**Decisions**
- Bookmarks are written by Nordend, not through GLib: the file format is a line per bookmark,
  and the URIs match GLib's byte for byte (`core::file_uri`, checked against gio in 5.x).

**Tested by the author**: Ctrl+D and "Already in the sidebar", "Add to Sidebar" on two folders,
folders dragged onto the "BOOKMARKS" title (the line after the last bookmark), a file refused
there and moved when dropped onto a bookmark, "Remove from Sidebar", the file's escaped name,
and the bookmarks in Firefox's Open dialog (Ctrl+O).

**My slip**
- The first full test run after adding Ctrl+D wrote three bookmarks of temporary test folders
  into the author's real `~/.config/gtk-3.0/bookmarks` (the test that presses every key pressed
  Ctrl+D, and tests read `$XDG_CONFIG_HOME`). The file did not exist before (the sidebar showed no
  bookmarks); removing it was left to the author. Fixed for good: the test runner points
  `XDG_CONFIG_HOME`, `XDG_DATA_HOME` and `XDG_CACHE_HOME` at its own temporary root before any
  test runs; a full run now leaves the real file byte for byte as it was (checked with `cmp`).

---

## 2026-10-30 — Drag and drop (ROADMAP 7.1)

"Fatto quando" proposed and approved by the author the same day (copy only towards other apps;
the sidebar's Trash trashes; a drag image; spring-loading after the MVP).

**Done**
- `ui::Clipboard` carries drag and drop on its `wl_data_device` (v3): `start_drag` (a second
  `wl_data_source`, offered for copy only, its own formats; `dnd_finished`/`cancelled` end it),
  `cancel_drag`; the drop side reports enter/motion/leave/drop (`DropEvent`), keeps the offer's
  `source_actions` and agreed `action`, `accept_drop` (accept + set_actions), `read_drop` (then
  `wl_data_offer_finish`) and `finish_drop` (Nordend's own drag, not read). A dropped offer
  survives the leave that may follow the drop.
- `ui::Window::make_drag_icon`: a second surface (viewport at fractional scales) drawn once with
  the window's renderer into its own EGL surface; `ui::Seat::modifiers()`.
- `ui::Offscreen` (surfaceless EGL + framebuffer), moved out of the snapshot tool, so tests can
  draw: the drag and drop tests lay the browser out for real and point at what it shows.
- Views: `hit(x, y)` (folder and entry under a point), a `DropMark` drawn as the target (an
  entry: primary container with a ring; a whole column or view: an outline); sidebar
  `place_under` and breadcrumb `path_at`, both with a marked drop target.
- `Folder::press`/`release_press`: a plain click on an entry selected with others keeps the
  selection until the button goes up, so the press can drag them all (as Finder and GTK do).
- Browser: a press on an entry moved 6 px starts a drag (the selection when the entry is in it;
  never from the trash); offered as `text/uri-list`, `text/plain;charset=utf-8` and `text/plain`
  (paths). Escape cancels. Over the window: the target is a folder entry, the empty part of a
  column or view (its folder), a breadcrumb step or a sidebar place; refused (not accepted, not
  marked) when it is the dragged folder or inside it, or where the items already are; from
  another program, only drags carrying `text/uri-list`. Drop: Nordend's own drag decides by
  itself (Ctrl copies, Shift moves, else a `stat` on a worker: same device moves, another
  copies); another program's follows the action agreed (copy unless the source allows move and
  the compositor chose it); the Trash place trashes; non-file URLs: "Only files can be
  dropped". Everything goes through `transfer_paths` (one batch: Ctrl+Z, sidecars, conflicts,
  progress). Near the top or bottom edge of the view (40 px) a timer scrolls it while the drag
  stays there.
- Snapshot: `--drag NAME` (the drag image drawn by the pointer), `--drop-over X,Y`.
- Tests (231): the drag of a selection (and a click that collapses it on release), the formats,
  Escape; drops in the columns moving and Ctrl copying, then Ctrl+Z; Shift onto a column's empty
  part; refusals into itself and where they are, leave clearing the mark; another program's file
  with a space and "ï" copied, a web URL refused, a drag without files ignored; the breadcrumb, a
  sidebar place, the trash.

**Measured**
- Snapshots with the author's palette: a folder row, a column, a breadcrumb step, the sidebar's
  Trash as targets, the drag image. ASan and TSan: tests and a drag snapshot clean.

**Decisions**
- Towards other programs only copy (the source offers `copy`): Nordend never deletes its files
  because another program says it took them. Inside Nordend the move is Nordend's own decision.
- *To be verified on Umbriel*: whether the keyboard's modifiers and Escape still reach Nordend
  during its drag (the compositor holds the pointer); whether the compositor applies Ctrl/Shift
  to the action of another program's drag.
- Fixed on the way: `drop_paths` read `paths.front()` in one lambda while another moved `paths`
  in the same call (argument order is unspecified): a crash under the first test.

**Open**
- Spring-loading (hovering a folder opens it) after the MVP, as agreed.
- Escape does not stop a drag on Umbriel: during the drag no key reaches Nordend, and Umbriel
  does not cancel by itself (buglog NB-002, suspected). Ctrl and Shift do reach it.

**Tested by the author**: moves and copies in the columns with Ctrl and Shift (sidecars along),
Ctrl+Z, a whole selection dragged, refusals into itself and where they are, the breadcrumb, the
sidebar and the Trash, a path dropped into a terminal, a photo into Firefox and a download from
Firefox into Nordend, a web image refused, auto-scroll near the edges. Escape did not stop a drag
(see Open).

---

## 2026-10-30 — Navigation history and hidden files (ROADMAP 7.0)

First step of phase 7; the "Fatto quando" proposed and approved by the author the same day.

**Done**
- `fs::Listing` leaves hidden entries (dotfiles) out on request: kept aside unsorted
  (`hidden()`), still updated by additions, replacements and removals, merged back in order when
  shown again; one name (`keep`) stays shown either way. `set_filter` returns the names that left
  and came. `DirectoryModel::set_filter` notifies them as removed and added, so the views and the
  selection follow with no new path; its trash diff and its known names count the hidden too.
- `Folder(…, show_hidden)` and `Folder::set_show_hidden(show, keep_cursor)`: left out, hidden
  names leave the selection (Ctrl+A then Delete never touches what is not seen); a cursor on one
  moves to the next entry shown, else the one before, the rest of the selection kept; with
  keep_cursor the entry stays (the columns before the focused one keep the way). `select_name`
  and `expect_name` keep a hidden name in sight: Backspace from `.config` opened from a bookmark,
  a reveal through it, a rename (F2) to ".name".
- The three views create their folders with the setting and apply it (`set_show_hidden`); the
  browser's Ctrl+H toggles it for all, with a message. Hidden by default; dotfiles shown are
  still dimmed. Status bar: "6 items, 5 hidden". The info pane counts a folder's items as it will
  show them (`preview::Info::hidden_items`).
- History in the browser: `note_location()` after every key, button press/release and
  open/go_to/reveal (and before every key and button, so the step left keeps its cursor); a new
  folder is a step (in the columns, the focused column's; not while a reveal is still unfolding),
  otherwise the step's cursor is updated. Alt+Left/Alt+Right and the mouse's side buttons
  (`travel`) go to the step with `go_to` and put the cursor back by name; a new step after going
  back drops the ones ahead; at most 100. A folder gone is found at once (opening it fails to
  watch: ENOENT), dropped from the history, the next one tried; nothing left: back where it was;
  "a no longer exists" / "2 folders no longer exist". The side buttons no longer go to the parent
  in the views (Backspace and Alt+Up still do).
- `ColumnView::sync_after` now drops a reveal whose way is lost (an entry not found), which
  otherwise stayed pending forever; `revealing()` tells the browser.
- Shortcuts: Ctrl+H "Hidden files" (General); "Alt+←  Alt+→" "Back, forward (mouse too)"
  (Moving), the second chord a line without keys (the overlay skips those).
- Tests (225): back and forward with the cursor in all three views, ends of the history; side
  buttons; steps ahead dropped; folders gone, skipped and none left; 100 steps; Ctrl+H in all
  views with status and selection; the cursor's nearest entry after and before; the way to a
  hidden folder kept in the columns; a rename to a hidden name; `Listing` filtering; the info
  count.

**Measured**
- Snapshots (columns, grid, details, hidden off and on; the overlay at 1400×800 and 1000×800)
  looked at. ASan and TSan: tests and a snapshot clean.

**Decisions**
- The filter lives in `fs::Listing`, not in the views: every view, count and selection reads the
  same `entries()`, so nothing can act on an entry it does not show.
- Existence is not checked on a worker before going back: opening a missing folder fails at once
  on the loop thread (the watch), the same syscall any open makes.

**Open**
- The two-column overlay (window narrower than 1200 px) now cuts Quick Look's lines at 800 px
  of height: two lines more than before (already an open point).
- Renaming the cursor's entry to a hidden name from another program loses the cursor (only F2
  keeps it).

**Tested by the author**: hidden files off at start with the count, Ctrl+H both ways, the
cursor moving off a dotfile, Ctrl+A leaving dotfiles out, `.config` kept in the column before;
back and forward with keys and the mouse's side buttons in all three views, cursor restored; a
folder deleted meanwhile skipped with its message; the overlay's new lines.

---

## 2026-10-30 — The README, ready to go public

Asked for by the author ("rendi il readme carino", the repository goes public soon).

**Done**
- The README opens with the name, a one-line pitch, the badges and a screenshot of the column
  view (the author's, `docs/images/screenshot-columns.png`), then "Why Nordend" (photos first,
  three views, measured speed, natural scrolling, care with files, keyboard), the status as a
  note, and the sections as before. The tests badge counts 215 under ASan and TSan. "Building"
  says plainly that the icons come from Noctalia's font for now.
- The screenshot showed people's names among the author's folders: three rows are blurred in the
  committed copy (`magick`, `-blur 0x7` over each row); the original was never committed.
- `docs/benchmarks.md` no longer names the author's photo folders by path.

---

## 2026-10-30 — Undo the last operation on files (ROADMAP 6.7)

Proposed after 6.6 and approved by the author, with two choices of theirs: an undone copy goes
to the trash (not deleted), and Ctrl+Shift+Z redoes.

**Done**
- `fs::TransferResult::items` (`PlacedItem{from, to}`): for each item placed, sidecars left out,
  where it was and where it is now: copies and moves (`to` with the name kept, "P1 2.ORF"), the
  trash (`to` in files/, `trash_item` now returns it), restores (`from` in files/).
- `views::FileOperation` (`undo.hpp`): kind (rename, create, copy, move, trash, restore, erase)
  and items; `describe()` for the status bar. Undoing one runs its inverse, and the inverse's
  own result is recorded as what Ctrl+Shift+Z undoes: rename ↔ rename back; move ↔ move back;
  trash ↔ restore; copy, create → trash (whose inverse, restore, is the redo). A permanent
  delete (and Empty Trash) is recorded as `erase`: "A permanent delete cannot be undone".
- Browser: every transfer goes through `submit(request, batch)`; a batch (`open_batch`) is one
  operation, possibly several transfers (a paste from two folders, a move back to two folders);
  when its last transfer is done, `record()` makes it what Ctrl+Z undoes (the user's: redo
  forgotten; an undo's: what Ctrl+Shift+Z redoes; a redo's: what Ctrl+Z undoes again). Renames
  (F2) and new folders/files are recorded when the worker answers. `undoing_` refuses another
  Ctrl+Z while one is on its way ("Still undoing the last one"). A new folder or file is taken
  away only if it is as it was made (an empty folder; a file as long as its template, or empty),
  checked on a worker.
- What changed meanwhile goes through the engines' own errors and messages ("Moved 0 files; 1
  could not be: P2.ORF: ..."); nothing undone, nothing to redo, and Ctrl+Z answers again.
- Shortcuts: Ctrl+Z "Undo the last operation", Ctrl+Shift+Z "Redo it" (views, Quick Look); the
  name's field keeps its own Ctrl+Z while editing. The two-column overlay moved Quick Look to the
  left column, the shorter one.
- The shortcuts test's reset now cancels a conflict card: pressing every key undoes a Delete,
  whose restore finds the name made again and asks.
- Tests (215): rename with sidecars undone, redone, undone again, "Nothing to undo/redo"; a move
  back and forth; a copy to the trash and restored by redo; Delete restored and trashed again; a
  permanent delete refused; a new folder kept while it holds a file, then trashed; a moved file
  removed meanwhile; the messages.

**Tested by the author**: a rename with its sidecar undone, "Nothing to undo", redone; a move
to DATA undone and redone; a copy undone into the trash (`trash-list` showed the copy and its
sidecar) and redone; a Delete undone; a new folder undone; a permanent delete refused.

**Decisions**
- Only the last operation, in memory: a history with a list is ROADMAP 9.
- An undo's undo is a redo by construction (the inverse of the inverse), so Ctrl+Shift+Z never
  needs its own engine.

**Open**
- A moved item that took another name ("P1 2.ORF", keep both) comes back under that name.
- An undone copy that had replaced a file (Replace on the card) cannot bring the replaced file
  back: only the copy goes to the trash.
- Ctrl+Z inside the trash folder works on the last operation, wherever it was.

---

## 2026-10-30 — Undo in the name's field (ROADMAP 6.6)

Asked for by the author after 6.5 ("premo Ctrl+Z e non torna indietro"); the order 6.6 (the
field), 6.7 (the last file operation), then phase 7 agreed with them.

**Done**
- `ui::TextField` keeps the states before each edit (text, caret, selection; up to 100) and
  those undone: Ctrl+Z restores the last, Ctrl+Shift+Z gives it back; any new edit forgets what
  could be redone, `set_text` forgets everything. Grouping: characters typed one after another
  are one edit, the selection they replaced included (F2, "Lake", one Ctrl+Z: the old name);
  characters removed one after another (Backspace, Delete) are one; a selection or a word
  removed (Ctrl+Backspace) is one; `insert` (a paste) is one; moving the caret or selecting ends
  the edit going on.
- The shortcuts list "Ctrl+Z — Renaming: undo (Shift: redo)" (`any_shift`).
- The shortcuts overlay had outgrown two columns: at 800 px of height Quick Look's lines were
  cut off since 6.5's Ctrl+V line (a slip of mine: I did not look at the overlay then). It now
  shows three columns when the window has 1 200 px for the card (General, Grid, Quick Look |
  Moving, Selecting, Sidebar | Files), two otherwise as before. Checked at 1280x800 and
  1100x900.
- Tests (208): grouping, the selection given back, redo, redo forgotten after a new edit, a
  paste undone; in the browser, F2, Ctrl+V of a text, Ctrl+Z gives the name back.

**Tested by the author**: F2 and "Lake" undone and redone, a pasted "Lago di Como" undone,
three Backspaces undone at once, the overlay in three columns and back to two when narrowed.

**Open**
- In a narrow, short window (two columns, under ~850 px of height) the overlay still cuts its
  last lines: it does not scroll.

---

## 2026-10-30 — The system clipboard (ROADMAP 6.5)

Proposed to the author with its "Fatto quando" and approved; Firefox is the other program to try.

**Done**
- `ui::Clipboard` on `wl_data_device` (manager bound up to v3): offers a `wl_data_source` with
  several types and writes each request to its pipe from the loop (non-blocking, `POLLOUT`, a
  slow reader never blocks the window); reads the selection's offer through a non-blocking pipe
  the loop watches, up to 64 MB, given up after 3 s; keeps every offer's types; drag offers are
  dropped when the drag leaves (drag and drop is not taken yet); `cancelled` on Nordend's source
  = another program copied: `set_lost_handler`. SIGPIPE is blocked with the other signals and
  ignored when it arrives (a reader that went away: the write fails with EPIPE); applications
  started from Nordend get an empty mask as before.
- `views/file_clipboard`: `uri_list` (CRLF, URIs from `thumbs::file_uri`, GLib's escaping),
  `gnome_copied_files`, `path_lines`; `path_from_uri` (file://, empty host or localhost,
  case-insensitive scheme, `%XX` undone, `?#` cut, a NUL refused, a trailing slash dropped),
  `parse_uri_list` (comments, CRLF or LF), `parse_gnome_copied_files`. `SystemClipboard`: the
  browser's view of it as functions (offer, clear, owned, types, read); the app wires the real
  one, tests a fake.
- Browser: Ctrl+C / Ctrl+X offer `x-special/gnome-copied-files`, `text/uri-list`,
  `text/plain;charset=utf-8`, `UTF8_STRING`, `text/plain` (paths), and
  `application/x-kde-cutselection` "1" for a cut. Ctrl+V: Nordend's own offer → the internal
  clipboard as before (a cut pasted once now also empties the system clipboard); another
  program's → its files (`gnome-copied-files` first, else `text/uri-list`, with KDE's cut type
  read first when there), one transfer per source folder, cut = move; text only → "The clipboard holds no files"; other hosts or schemes → "Only files
  on this computer can be pasted". Losing the clipboard forgets what Ctrl+C/X took and the cut
  marks. Ctrl+V in the name's field reads the first text type offered and inserts its first line
  without control characters (`NameEditor::paste`); listed in the shortcuts (`kEditor`).
- Another program's cut empties the clipboard only once something arrived, and only if the
  clipboard still holds it (`Clipboard::generation()`, changed by every new selection): every
  transfer goes through `Browser::submit`, which keeps, in the queue's order, the generation to
  empty after it. Found in the author's test: a cut of files that did not exist (a fish variable
  unset in the second terminal) had emptied the clipboard anyway.
- Tests (207 with the raw samples): URIs and lists both ways with odd names; what a list
  refuses; Ctrl+C/X offering the formats; Nordend's own cut pasted once and the clipboard
  emptied; losing it; another program's URI list from two folders (copied), GNOME's and KDE's
  cut (moved, sidecar along); a web URL refused; a cut that moved nothing, or a clipboard that
  changed meanwhile, not emptied; Ctrl+V in the name's field.

**Tested by the author** (the Wayland side: no headless compositor here): `wl-paste
--list-types` showed the five types, `wl-paste -t text/uri-list` the URIs of `a b%#?.txt` and
`caffè.txt` as written above, plain `wl-paste` the paths; Firefox pasted a file copied in
Nordend; a `wl-copy -t text/uri-list` of `P1.ORF` and `x.txt` was copied with the sidecar; a
GNOME cut of `z.txt` moved it; `wl-copy hello` ended the cut fading; Ctrl+V in the name's field;
0 CPU ticks in 30 s idle. After the GNOME cut, `wl-paste --list-types` listed text types
(`TEXT`, `STRING`, ...) that Nordend does not offer: likely a clipboard manager putting back its
last text entry (*to be verified*); there were no files on it. After the fix: a cut of a missing
file left `x-special/gnome-copied-files` on the clipboard; a cut of `w.txt` moved it and took it
off.

**Decisions**
- When Nordend owns the clipboard, Ctrl+V uses its own copy of what was taken, not a read
  through the compositor: no round trip, and "a cut is pasted once" stays exact.
- After pasting another program's cut, Nordend empties the clipboard, as GNOME's file manager
  does: the files are no longer where its URIs say.
- Text is offered as full paths, one per line (what a terminal wants), not names.

**Open**
- Images on the clipboard (`image/png`, a screenshot) are not pasted as new files yet.
- The clipboard dies with Nordend unless a clipboard manager keeps it (Wayland's way).
- Ctrl+C in the name's field does not copy text yet.

---

## 2026-10-30 — Empty Trash and Delete Permanently (ROADMAP 6.4d)

The half of 6.4c that deletes, as split with the author's OK.

**Done**
- `fs/erase` (`plan_erase`, `run_erase`; `TransferKind::erase` and `empty_trash`, run by the
  transfer queue): deletes for good, what a folder holds first, through folder descriptors
  (`openat` + `fstatat` + `unlinkat`), links never followed; a folder of the user's without
  u+rwx is opened up first (it is going anyway). A regular file takes its darktable sidecars; a
  photo that stays keeps them. Errors per entry ("Trip/x.txt: Permission denied"), cancellation
  between entries. Progress counts entries: a first walk adds them up.
- From the trash folder (`source` = `trash_path()`, names = paths in files/): each item's
  `.trashinfo` goes once the item is gone, the sidecars are those Restore would take along
  (`trashed_groups`, sharing `trashed_sidecars` with Restore), and `directorysizes` loses the
  folder's line (`prune_directory_sizes`; the file goes when empty). Empty Trash: every
  existing trash (home and disks, `existing_trashes`, found on the worker), everything in files/,
  then every `.trashinfo` whose item is gone (orphans too), then `directorysizes`.
- `views::ConfirmDialog`: a card like the conflict one: title, what goes, "Nothing goes to the
  trash: this cannot be undone.", Cancel (Escape) and a red Delete / Empty (Enter); it takes every
  key and click while open. It opens at once with "Adding up the size…"; `plan_erase` runs on a
  worker and fills in "With its darktable sidecar · 21.0 MB · 55 files and folders in all". Enter
  before the count arrives works: the delete is submitted when it does.
- Shift+Delete (views and Quick Look; `Command::erase`), Delete in the trash folder; menus:
  "Delete Permanently…" on entries (and on trashed ones, under Restore), "Empty Trash…" on the
  trash's empty space and on a right click on Trash in the sidebar (`Sidebar::set_menu_handler`,
  the sidebar's first menu; disabled while the trash is empty). Status bar: "Deleting 30 of 120
  files and folders", then "Deleted “P1.ORF” permanently (21.0 MB)" / "Emptied the trash: 12
  items deleted (412 MB)".
- Shortcut scopes are 16 bits now (`kConfirm` was the ninth); the overlay lists Shift+Delete and
  the card's keys. `nordend-transfer --erase` for measuring.
- Tests (201 with the raw samples): the engine (sidecars, a read-only folder, a hard link counted
  once, a link not followed, cancel, from the trash with `directorysizes`, Empty Trash over two
  trashes with an orphan `.trashinfo` and an item without one); the browser: Escape keeps
  everything, Enter before the count, the cursor goes on, every key listed for the card, Delete
  and Empty Trash in the trash folder, the icon back to empty, "The trash is empty already".

**Tested by the author**: on screen with the real trash (home, DATA and /tmp's): Shift+Delete
on a photo and on a folder holding a read-only one, Delete and Empty Trash in the trash folder,
Empty Trash from the sidebar's menu; afterwards `trash-list` showed nothing and the home's files/
and info/ and DATA's files/ were empty.

**Measured** (benchmarks): 10 101 entries in 0.20 s on ext4, `rm -rf` 0.17 s; on tmpfs 80 ms
against 54 ms. The difference is the counting walk.

**Decisions**
- Enter confirms (the Delete button is the default): the user already pressed Shift+Delete or
  chose the menu item on purpose; Escape and Cancel are the way out. Proposed to the author.
- Sizes are the files' sizes (`st_size`, what the views show), not blocks as in
  `directorysizes`.
- A sidecar selected along with its photo is counted as an item, not again as "with its
  sidecar".

**Open**
- No undo, by definition: the card is the only guard.
- The sidebar's menu has only the trash's item; other places have none yet.
- The progress bar counts entries, not bytes: one huge file is one step.

---

## 2026-10-29 — The trash in the sidebar, and Restore (ROADMAP 6.4c)

Asked for by the author after 6.4b ("manca l'icona del cestino?"); split in two with the author's
OK: this step only gives back, 6.4d (Empty Trash, Delete Permanently) is the one that deletes.

**Done**
- A "Trash" place after "File system", with Noctalia's `trash` icon, `trash-filled` while
  anything is in a trash (the Browser keeps a `DirectoryModel` on the trash for it).
- The trash folder, `fs::trash_path()` ("trash:///", not a real path): `DirectoryModel` lists it
  from every trash, the home trash and each mount point's `.Trash/uid` and `.Trash-uid`
  (`existing_trashes`), each item by its original name; when several share one, the oldest
  keeps it and the others are numbered as GLib numbers trashed names ("a.2.txt"). Items without
  a `.trashinfo`, and `.trashinfo` without an item, are left out (as `trash-list` does). The
  info/ folders are watched; any change reads the whole trash again on a worker and applies the
  differences. The home trash is made when missing, so it is watched from the start.
- `.trashinfo` parsing (`parse_trash_info`): `[Trash Info]` first, the first `Path` and
  `DeletionDate`, escapes undone, relative paths joined to the top directory (to
  `$XDG_DATA_HOME` for the home trash).
- `Folder::path_of(entry)`: where an entry really is. The ten places that joined the folder's
  path and the name (previews, thumbnails, Quick Look, the info pane, the columns, entering a
  folder, sniffing types) use it, so the trash folder shows previews, thumbnails and Quick Look
  like any other; a trashed folder can be entered (it is a real folder in files/).
- Read-only: Delete, F2, Ctrl+Shift+N, Ctrl+C/X/V say so; Enter on a file says "Restore it first
  to open it"; no menu on empty space. The breadcrumb shows the trash icon and "Trash". The info
  pane adds "Original location" and "Deleted".
- Restore (`TransferKind::restore`, `run_restore`), from the menu: each item goes back to its
  original path, the folder made again (0777 less the umask) if it is gone; a taken name asks on
  the conflict card (Skip, Keep both, Replace for a file over a file; a folder is never merged,
  `Conflict::merge` false hides Replace there); the `.trashinfo` is removed after the move; a
  photo takes along its sidecars trashed from the same folder (the newest of each name), renamed
  with it when kept both. The cursor goes on to the next entry, as Delete does.
- Slip, found in the author's first try (the DATA trash was missing from the view): the mount
  points were read with `core::read_text_file`, which reads as many bytes as a file reports, and
  `/proc` files report 0. `places` already had the right reader; it is now `fs::read_proc_file`,
  used by both, and a test reads the real `/proc/self/mountinfo` through `fs::mount_points`.
- Tests (194 with the raw samples): `.trashinfo` parsing; two trashes merged, names numbered,
  orphans left out; restore with a missing folder and sidecars; conflicts (skip, keep both with
  sidecars, replace, a folder not replaced); the model following an external trashing and a
  restore; the browser: what is refused, the menu's Restore, the icon full then empty. The test
  binary now sets its own trash (`tests/main.cpp`): no test reads or makes the user's.

**Tested by the author**: on screen with the real trash (items left by the day's tests, from
folders since deleted) and one on DATA. The view showed what `trash-list` showed (after the
mountinfo fix); `gio trash` from a terminal appeared at once; Restore brought `P1.ORF` back with
its sidecar into a folder made again, Keep both gave `uno 2.txt` next to the new `uno.txt`, five
items restored at once; `trash-list` afterwards: only the author's own item.

**Decisions**
- Original names, not the names in files/: what the user knows. The numbering only shows when
  the same name was trashed twice.
- One model for the trash rather than one folder per trash: the photos trashed on DATA show
  with the home's, as `trash-list` shows them.
- The sidebar's icon follows the trashes watched when the browser started: a trash made later
  on another disk (the first file ever trashed there) shows at the next start.

**Open**
- No sorting by deletion date, no "Original location" column in the details.
- A trash on a disk mounted after the trash folder was opened appears when it is opened again.

---

## 2026-10-29 — Context menu (ROADMAP 6.4b)

Asked for by the author after 6.4 ("manca il menu contestuale?"); added to DESIGN with the
author's OK.

**Done**
- `views::ContextMenu`: a menu drawn by Nordend over the window, in the theme's colors (panel
  `surface_container_high`, highlight `hover` / `on_hover` like Noctalia's menus), items with the
  shortcut at the right, separators, one level of submenus. Moved to stay whole: it opens to the
  left of the point near the right edge, a submenu to the left of its menu, both pushed up near
  the bottom. Keys: Up/Down over what can be chosen (wrapping), Home/End, Enter, Right into a
  submenu, Left and Escape out of it, Escape closes; every key is the menu's while it is open.
  Pointer: hovering highlights and opens a submenu, a click runs an item, a click outside only
  closes it.
- Right click (and two-finger tap, which libinput sends as the right button) in the three views:
  on an entry, selected first unless it already was (a right click inside a selection keeps it);
  on empty space, the selection cleared and the folder's own menu; on the info pane, the menu of
  what it shows. Menu and Shift+F10 open it from the keyboard, under the cursor's row or cell
  (`cursor_anchor()` in each view).
- On entries: Open (as Enter), Open With ▸, Copy, Cut, Paste, Rename… (one entry), Move to
  Trash. On a folder's empty space: New Folder, New File ▸, Paste. Paste is dimmed with nothing
  taken, Rename with several entries, Open With is left out for a folder. The keys shown come
  from the shortcuts table (`keys_for(Command)`).
- Open With: `Applications::all_for(type, parents)`, GLib's `g_app_info_get_all_for_type` /
  `_recommended_for_type` (read in `gdesktopappinfo.c` 2.88.3: added associations and cache
  entries dir by dir, removed ones blocked from then on, parents after). The menu lists the
  default first ("Darktable (default)"), then the rest once each; the chosen application opens
  every selected file (`plan_open(..., app_id)`, `Opener::open(..., app_id)`), folders left out.
  Found on a worker (`Opener::choices`); the submenu says "Looking for applications…" until then,
  "No applications" when there are none.
- New File: "Empty File" makes "New File" ("New File 2"...), a template makes a copy under its
  name ("Letter.txt", "Letter 2.txt"), with its permissions, created with `O_EXCL` (never over
  anything), removed if the copy fails; the name is edited at once, as for a new folder. The
  templates are the visible regular files of `XDG_TEMPLATES_DIR` (user-dirs.dirs), else
  `~/Templates` when there is no user-dirs.dirs (as the sidebar's user dirs); backups `~` left
  out. Looked for on a worker every time the menu opens.
- Empty files open as their name says (asked for after the author's test, where an "Empty
  File" renamed `Lettera.txt` answered "No application opens application/x-zerosize"):
  `MimeDatabase::to_open(mime, name)` turns `application/x-zerosize` (GLib's type for any empty
  file) into the name's type when it has one; opening, Open With and `nordend-open --dry-run`
  use it, and so do icons (which already followed the name). The type shown in the info pane is
  still GLib's. An empty file without a known extension still has no application. Nautilus does
  something similar for empty files: *to be verified*.
- `nordend-open --apps TYPE...` prints both lists; `nordend-snapshot` gets an Opener (lists only,
  nothing launched) so "Open With" can be checked offscreen.
- Tests (187 with the raw samples): the menu's keyboard (skipping, wrapping, submenus, a submenu
  filled while the keyboard waits in it, Escape twice, a click outside); the items for one entry,
  several, a folder, empty space, before and after Copy; Open With choosing an application and
  opening only the files; Move to Trash and Rename from the menu; New File empty and from a
  template twice (permissions kept); `make_file` numbering and failure; `templates_in`,
  `templates_dir`; `all_for` and `choices_for` against a fake system (added, cached, removed,
  parents, not installed).
- Slip found on the way, and fixed: `Environment::from_environment()` (6.1) looped over views
  into a temporary string (`split(env("XDG_CURRENT_DESKTOP"), ':')`): use after scope whenever
  `XDG_CURRENT_DESKTOP` is set (here: `umbriel`), so the desktop-specific `umbriel-mimeapps.list`
  could be read under a garbled name. ASan caught it in the new snapshot. No other loop does
  this.

**Tested by the author**: on screen, with a temporary config holding `XDG_TEMPLATES_DIR`. The
menu in the three views, Open With opening Darktable and Helix, New File from the template twice
("Lettera 2.txt", "Lettera 3.txt", both "Caro,"), an empty `Lettera.txt` opening in Helix after
the fix. The first try used empty test files (`touch`): GLib's `application/x-zerosize`, no
application, which led to the fix above. The theme did not follow Noctalia during the test only
because the temporary config had a copy of `colors.toml`; without it, "theme: reloaded".

**Measured** (see benchmarks): `nordend-open --apps` against `gio mime` on all 1 232 types and
aliases: 0 differences in both lists ("Registered" and "Recommended"); 564 types have
applications, 380 of them different lists with and without parents.

**Decisions**
- In the window, not an `xdg_popup`: simpler and like the conflict card; it cannot go past the
  window's edges. A real popup can come later.
- Activation on press, not release: the press that opens the menu never runs an item.

**Open**
- Snapshot keys reach the menu before the templates are found, so `--keys` cannot choose a
  template (the tests can).
- No icons in the menu (applications' icons would need their icon themes).
- Open With offers the cursor's file's applications even for a mixed selection.

---

## 2026-10-29 — Trash (ROADMAP 6.4)

**Done**
- `fs/trash`: the freedesktop Trash specification 1.0 (read from its source, `xdg-specs`
  `trash/index.rst`), with GLib's `g_local_file_trash` (2.88, `glocalfile.c`) as the reference
  for the details the spec leaves open.
  - Which trash: the home trash (`$XDG_DATA_HOME/Trash`, else `~/.local/share/Trash`, made 0700
    when missing) when the folder is on its device; else the top directory (`mount_top`: the
    highest ancestor on the same device) holds it: `$topdir/.Trash/$uid` when `.Trash` is a real
    folder with the sticky bit, else `$topdir/.Trash-$uid`, made when missing; either must be a
    folder owned by the user. Never copied between disks: no trash there, the item stays and the
    status bar says why.
  - Each item: `info/NAME.trashinfo` created with `O_EXCL` and written whole, then a rename into
    `files/` without replacing; a failed rename removes the info. Names as GLib numbers them
    (`P1.ORF`, `P1.2.ORF`; `Trip.2`); a name too long for `.trashinfo` is shortened from its
    front at a character boundary. `Path=` absolute in the home trash, relative to the top
    directory elsewhere, escaped like `g_uri_escape_string(path, "/")`; `DeletionDate` in local
    time.
  - Folders go to `directorysizes` (`du -B1`, a hard link counted once; the info file's mtime),
    rewritten through a temporary and a rename; lines of folders no longer in `files/` are
    dropped. gio does not keep this file; KDE reads it.
  - Not trashed again: what is in the trash (refused), the folder that holds it (an error).
  - Darktable sidecars go with their photo, each with its own `.trashinfo` (restored one by one
    by any trash program).
- `TransferKind::trash`: the transfer queue runs `run_trash` for it, so Delete waits behind a
  copy and shows its progress the same way ("Moving 3 of 120 items to the trash").
- Delete (and keypad Delete) in the views and Quick Look: the selection, or the cursor's entry.
  The cursor moves at once to the first entry after the last one trashed that stays (else the
  one before). Messages: "“P2.ORF” with 1 darktable sidecar moved to the trash", "3 items moved
  to the trash; 1 could not be: ...".
- `nordend-transfer --trash SOURCE_DIR NAME...` trashes from the command line (the real trash).
- Tests (179 with the raw samples): escaping, numbering, `.trashinfo`; the home trash with
  sidecars, a folder with a hard link (size checked against `du -B1`), the same names twice, a
  stale file in `files/`; a read-only folder and a missing name (nothing lost, no info left);
  the trash not trashed; the top directory's trash (`.Trash-uid`, `.Trash` without sticky bit or
  as a link refused, `.Trash/uid` with it; paths relative); `mount_top`; Delete in the browser,
  the cursor moving on and back.
- Slip, fixed before anything else: the shortcuts test presses every listed key, so Delete
  trashed its temporary files into a real `/tmp/.Trash-1000` (tmpfs is not the home's disk).
  The fixture now uses a trash inside its temporary folder and makes its files again; the stray
  trash was removed. The author's home trash was not touched.

**Measured** (see benchmarks): 1 001 items in 24-25 ms, `gio trash` 69-71 ms. The
`.trashinfo` files match gio's for awkward names.

**Decisions**
- No permanent delete (Shift+Delete) and no trash view in the sidebar in this step: the first
  needs its own confirmation card, the second (with restore) is a step of its own.
- The trash goes through the transfer queue rather than a worker: trashing a folder on a slow
  disk is quick, but its `du` can take a while, and the order with a copy running matters.

**Tested by the author**: on screen, in `~/nordend-trash-test` and on DATA. `trash-list`
(trash-cli, installed for this) lists the five items Nordend trashed, the home ones with their
absolute paths and `x.txt` from DATA's `.Trash-1000` (relative `Path=`); `trash-restore` put
`Viaggio` back in its folder. The read-only folder's file stayed. `directorysizes` gave
`Viaggio` 0 bytes: right, on btrfs a folder and an empty file take no blocks (`du -B1` says 0
too).

**Open**
- No check that a folder's contents can be deleted later (GLib's `check_removing_recursively`):
  a folder with a read-only subfolder goes to the trash and then needs `chmod` to be emptied.
- Bind mounts of one file system: the top directory is found by device, so a rename across them
  fails (EXDEV) and is reported, as in GLib.

---

## 2026-10-29 — Giving decoded photos back (ROADMAP 6.3c)

**Done**
- `core::give_back_large_blocks()`: `mallopt(M_MMAP_THRESHOLD, 16 MB)`, first thing in `main()`
  (and in `nordend-snapshot`, which has `--default-malloc` to compare). Blocks of 16 MB or more
  get mappings of their own and go back to the system when freed; glibc's dynamic threshold
  would otherwise grow to the decode buffers' size and serve them from the workers' arenas.
- Quick Look drops the fitted pixels once they are a texture (the size stays for the caption).
- The memory report also gives the peak (`VmHWM`).
- Tests (173 with the raw samples): eight 20 MB blocks allocated and freed leave nothing kept
  (checked to fail without the call: 21 MB kept); skipped under ASan and TSan, whose malloc
  replaces glibc's. Quick Look's pixels need GL to be uploaded, so that one is checked with
  `nordend-snapshot --memory` ("pixels kept 0.0 MB"), not a unit test.

**Measured** (see benchmarks): offscreen, a screenful of new thumbnails 205-215 ms instead of
188-201 ms (+7 %), 152 MB afterwards instead of 386 MB; Quick Look over 20 photos 155 MB
instead of 584 MB. Limiting the thumbnails made at once (4 or 2) lowers the peak but costs 20 %
or twice the time: not kept. The thumbnail texture budget (256 MB, in VRAM) stays.

**Tested by the author**: the five steps on screen (`giro.sh dopo`): 111, 120, 141, 143 and
143 MB back home, instead of 545 MB; peak 240 MB. Thumbnail textures reached 120 MB of VRAM
(257 thumbnails, grid and info pane sizes), kept under the budget.

---

## 2026-10-29 — Memory with photos (ROADMAP 6.3b)

Asked for after `top` showed 290 MB (6.2) and 412 MB (6.3) resident. Measure first; fixes are
their own step, with the author's OK.

**Done**
- `core::read_memory_report` / `describe` (`core/memory`): `smaps_rollup` (RSS, anonymous,
  private, shared), `smaps` grouped by mapping (`[heap]`, `[anon]`, libraries, fonts, DRM),
  `mallinfo2` (in use, freed but kept, arenas, mmapped), the DRM fdinfo (`drm-memory-vram`,
  `-gtt`, `-cpu`, one count per client id).
- Nordend's own counts: `Thumbnails::usage()` (slots, textures, bytes, pixels waiting),
  `QuickLook::usage()` (slots, texture bytes, pixels kept), `Renderer::atlas_bytes()`,
  `Browser::memory_lines()` (folders, entries).
- The app logs the report on SIGUSR1 (the signalfd now reads which signal came); the snapshot
  tool prints it with `--memory`, and `--trim` calls `malloc_trim(0)` first and times it.
- A test reads the report around a 64 MB block. 172 test cases with the raw samples.
- A script for the author's run (the first try had no reports: the `pkill` in a second terminal
  was forgotten): it starts Nordend with a fresh cache, prompts each step and sends the signal
  itself, checking the report reached the log.

**Measured** (see benchmarks, with all the numbers)
- On screen, the author's five steps: home 111 MB, `vero` 130 MB, the grid with every thumbnail
  526 MB, after Quick Look 545 MB, **back home still 545 MB**. Of it, 430 MB is memory malloc has
  been given back and keeps: only 21 MB are in use.
- heaptrack: the kept memory is the thumbnails' decode buffers (the ORF's embedded JPEG decoded
  whole by wuffs: about 30 MB of pixels and 15 MB of work buffer each, eight workers at once).
  Freed at once; glibc's dynamic mmap threshold grows to their size, so they are served from the
  workers' arenas, which glibc does not give back.
- Not the cause: thumbnail textures (14-89 MB, and in VRAM), the 3 GB copy (11.6 MB peak),
  libraries (89 MB, shared), GPU memory (separate from the RSS).
- With the mmap threshold fixed at 16 MB (`GLIBC_TUNABLES`): the same steps stay at 111, 120, 139,
  139, 140 MB, a 405 MB saving; offscreen the grid's first screenful of new thumbnails takes
  199-201 ms instead of 183-189 ms.

**Tested by the author**: the five steps on screen, both runs, through the script (the numbers
above); the step ticked on the author's OK.

**Proposed** (a step of its own, after the author's OK)
1. `mallopt(M_MMAP_THRESHOLD, 16 MB)` at startup (the app and the tools): -405 MB with photos,
   +12 ms on a screenful of new thumbnails; 1 MB saves a little more (138 MB) for +25 ms.
2. The transient peak while thumbnails are made is still eight decodes at once (about 370 MB for
   a moment): fewer concurrent full-size decodes, or decoding the preview scaled down
   (libjpeg-turbo's DCT scaling, which would also be faster), *to be measured*.
3. Quick Look keeps the fitted pixels after uploading them (10.5 MB for three slots): drop them.
4. Thumbnail textures stay on the GPU after leaving a folder, up to the 256 MB budget (89 MB
   seen): a smaller budget, or dropping a folder's thumbnails when it is left, *to be measured*.

---

## 2026-10-29 — Copy and move (ROADMAP 6.3)

**Done**
- `fs::run_transfer` (`fs/transfer`), the engine, blocking:
  - a move on one file system is `renameat2(RENAME_NOREPLACE)`, instant (falls back to copying
    on EXDEV, a mount point below the source);
  - a copy, or a move between file systems, copies data with `copy_file_range` in 8 MB pieces
    (read/write when the kernel refuses across file systems) into a hidden
    `.nordend-part-<pid>-<n>` next to the target, renamed to its name only when complete; a new
    folder is built the same way, as a whole. Cancelled or failed: the temporary is removed, so
    nothing half-written ever carries a real name;
  - between file systems the copy is `fsync`ed (and its folder) before the source is deleted; a
    folder's source goes only if all of it arrived;
  - permissions, access and modification times (nanoseconds) and symbolic links are kept;
    special files are reported, not copied;
  - darktable sidecars travel with their photo (`sidecars_of`, now split out of
    `sidecar_renames` with `sidecar_name`), named after the photo's final name; a sidecar picked
    with its photo goes with it once; a taken sidecar name is a conflict on the photo;
  - conflicts go to a `resolve` callback: replace (a file replaced only once the new one is
    complete, by an atomic rename over it; folders merged, same names replaced), skip, keep both
    (`free_name`: "P1 2.ORF" with "P1 2.ORF.xmp", "Trip 2"), cancel. A file never replaces a
    folder nor the reverse. A copy into its own folder keeps both by itself; a move into its own
    folder does nothing;
  - refused before anything moves: a folder into itself or below ("Cannot copy Trip into
    itself"), or more bytes than the destination's free space ("Not enough space: 3.4 GB
    needed, 1.2 GB free").
- `fs::TransferQueue`: one thread, one transfer at a time in order. Progress reaches the loop at
  most every 100 ms; a conflict is posted as a question and the thread waits for the answer
  (cancel and destruction answer it); the result is posted. Callbacks check an `alive` flag.
- `Browser`: Ctrl+C / Ctrl+X take the selection (or the cursor's entry); cut entries fade in all
  three views (`CutMarks`, `ItemState::cut`, thumbnails drawn at 45 %); Escape keeps them where
  they are. Ctrl+V submits a copy or a move into the folder shown (a cut is pasted once). The
  status bar shows "Copying 163 files · 2.1 GB of 3.4 GB · 180 MB/s · 8 s left" (rate measured
  from the first byte, restarted after a question), a 2 px bar along its top and an × that
  stops the transfer; the result is one line ("Copied 342 files (3.1 GB)", "Stopped: 40 files
  copied so far", "Copied 161 files; 2 could not be: ..."), and what arrived is selected when
  its folder is shown (`Folder::expect_names`). `loading()` counts transfers.
- `views::ConflictDialog`: a card ("“P1.ORF” is already in album"), a note on what Replace does
  (or that it cannot, file against folder), "Do the same for the rest" (A), Skip (S), Replace
  (R), Keep both (Enter), Escape stops. It takes every key and click while open.
- Shortcuts: Ctrl+C, Ctrl+X, Ctrl+V, and the card's keys under a new `kConflict` scope (a test
  presses each on a real conflict). The overlay's columns were rebalanced (Grid moved left).
- Tools: `nordend-transfer [--move] [--force-copy] SRC DEST [NAME...]` (the engine, timed);
  `nordend-snapshot --transfer TEXT` and `--conflict NAME` to look at the bar and the card.
- Tests (171 with the raw samples, 13 new): copy (contents, nanosecond times, permissions,
  links, recursive folders, sidecars, progress totals), move on one disk (same inode), move
  between disks forced (new inode, sources gone), each resolution, sidecar names on keep both,
  folder merge, file against folder, own-folder copy, into itself, not enough space (a 1 PiB
  sparse file), cancel after the first piece (no temporary left, source whole), a read-only
  destination, the queue (question answered later, destroyed while asking), and in the browser:
  copy and paste with selection, cut and Escape, move once, each answer, "for the rest", stop,
  every listed key. Release, ASan, TSan pass (transfer and paste ones 6 times in Release and
  TSan); snapshots under ASan and TSan; tidy and format clean.

**Measured** (see benchmarks): the author's `vero` folder (342 files, 3.1 GB) from the SATA SSD
into `/tmp` (tmpfs), page cache warm, three runs each: Nordend 1.38-1.39 s (about 2.2 GB/s),
`cp -a` 1.38-1.40 s. The same speed.

**Tested by the author**
- On screen: the 342-file copy of `vero` with progress, rate and time left (`diff -r` equal,
  dates kept), a cancelled copy leaving no temporary, the conflict card (skip, replace, keep both
  for the rest, Escape), a cut fading and Escape, a move on one disk and one onto the DATA disk,
  the three refusals (into itself, not enough space, read-only), F1, `top` at 0.0 % CPU
  afterwards: "il resto funziona tutto".
- `top` showed 412 MB resident after the 3 GB copy and browsing the photos: memory with photos is
  still *to be measured* (open since 5.8; next, before 6.4, is the proposal).

**Open**
- Cold-cache throughput (after `drop_caches`, the author's `sudo`) and a real move between disks
  (an SD card or a USB disk) are for the author's test.
- No drag and drop yet: proposed as a next step on the same engine.
- The temporary is visible (dimmed, hidden name) in the destination while a file is copied.
- ~~Merging folders replaces same-named files without asking again inside them.~~ Asked since 2026-11-15 (0.8.0).
- ~~No key stops a transfer (the × only)~~ Shift+Escape since 2026-11-15 (0.8.0); copying files between Nordend and other apps is 6.5.

---

## 2026-10-29 — New folder and rename (ROADMAP 6.2)

**Done**
- `fs/operations`: `name_problem` (empty, `.`/`..`, `/`, NUL, more than 255 bytes),
  `make_folder` ("New Folder", else "New Folder 2"...: `mkdir` itself decides, the next name on
  EEXIST, so two makers never collide), `rename_entry` (`renameat2(RENAME_NOREPLACE)`, with a
  check-then-rename fallback only on file systems that answer EINVAL/ENOSYS) and
  `sidecar_renames`: a regular file takes its darktable sidecars along, `X.ORF.xmp` and the
  duplicates `X_NN.ORF.xmp` (two digits or more), unless a file has the duplicate's name
  (`X_1234.ORF` next to `X.ORF`: that sidecar is its own). If a sidecar's new name is taken,
  nothing is renamed; if one fails after the photo moved, the message says which.
- `ui::TextField`: one line of UTF-8 text with a caret and a selection; typing (dead keys and
  compose arrive as `KeyEvent::text`), Backspace, Delete, arrows, Home/End (Up/Down too), Shift
  to select, Ctrl to go by words (spaces, dots, dashes, underscores end them), Ctrl+A; a click
  places the caret, Shift+click extends, a double click selects all. Scrolls sideways to keep
  the caret in sight. The caret does not blink, so an open field costs no frames.
- `views::NameEditor` + `EditSlot`: the browser names the entry; the view showing it (column
  rows, grid cells, details rows) leaves the name out and notes where it would be, and the
  editor draws the field there after the view. The name is selected without its extension (a
  folder's whole name). Enter confirms, Escape cancels, a press outside confirms and then does
  what it does. A bad name is refused at once; a good one goes to a worker and the field waits
  (border dimmed, keys swallowed): on success it closes, on failure ("P1.ORF already exists",
  "Permission denied") it stays for another try. While it is open every key is the field's.
- `Browser`: F2 (`start_rename`) and Ctrl+Shift+N (`new_folder`), both closing Quick Look and
  doing nothing in the sidebar (generalised: in the sidebar a command not listed for it is
  nothing, as Space already was). `loading()` also counts new folders and renames on their way.
  A field whose entry disappears (another program) closes.
- `Folder::expect_name`: the cursor waits for an entry Nordend just made (a plain `select_name`
  gives up at the next change). After a rename the cursor follows by itself (the watcher reports
  renames), and a new folder renamed before the watcher saw it moves the wait to the new name:
  found by a test in the columns, where typing is faster than inotify's settle.
- Shortcuts: a "Files" group (F2, Ctrl+Shift+N, and the field's Enter/Escape and Ctrl+arrows under
  a new `kEditor` scope). The overlay listed its groups by hand and left "Files" out (seen in a
  snapshot): `overlay_groups()` now feeds the test, which fails on a group the overlay does not
  show. The "nothing else does anything" sweep now includes Ctrl+Shift.
- `nordend-snapshot --keys`: a single letter types itself ("F2,L,a,k,e").
- Tests (158 with the raw samples, 11 new): names, new folder names, sidecar matching (decoys
  included), renames that must not replace (the photo or a sidecar), folders without sidecars,
  a read-only folder, the text field's keys and UTF-8, F2 in all three views with sidecars,
  refused and failed names, Escape, Ctrl+Shift+N in all three views, F2 without a cursor and in
  the sidebar, the editor's shortcuts. Release, ASan, TSan pass (the browser ones 6 times in
  Release and TSan); snapshots under ASan and TSan; tidy and format clean.

**Measured**: scrolling 10 000 entries (600 frames at 2880x1620, three runs) is unchanged:
details 0.37-0.50 ms, grid 0.30-0.32 ms, columns 0.25-0.27 ms median; details with a field open
0.50 ms.

**Tested by the author**
- On screen: F2 with the extension left out, accents typed, an ORF renamed with its two
  sidecars, a taken name and a `/` refused with the field kept, Escape, Ctrl+Shift+N in the three
  views, a click outside, clicks in the field, a read-only folder's messages, F1's "Files", and
  `top` at 0.0 % CPU with the field open: "funziona tutto perfetto".
- `top` showed 290 MB resident in a folder with an ORF (117 MB measured on 2026-10-28 in a source
  folder): previews and thumbnails held as textures, likely; memory with photos is still *to be
  measured* (an open point since 5.8).

**Open**
- Renaming only the case of a name on a case-insensitive file system (an exFAT SD card) is
  refused as "already exists": `RENAME_NOREPLACE` sees the same entry. A two-step rename would do
  it; not done yet.
- Paste into the field comes with the clipboard (6.5); no undo (after the MVP's operation queue).
- The pointer does not turn into a text cursor over the field.
- Caret moves by code points, not grapheme clusters (an emoji with a modifier takes two steps).

---

## 2026-10-29 — Open with the default application (ROADMAP 6.1)

**Decision** (with the author, DESIGN "Apertura dei file"): no `xdg-open`, no `gio open`; Nordend
reads the two freedesktop specs itself. Measured first on this machine (xdg-utils 1.2.1, generic
mode under Umbriel): `xdg-open` waits for the application to quit (it runs it as a child of its
shell), ignores `Terminal=true` (Helix, the default for text/plain, would start without a
terminal and fail silently) and takes the type from `file`, which differs from ours (`.xmp`:
`text/xml` against `application/xml`).

**Done**
- New module `platform/`:
  - `desktop_entry`: the [Desktop Entry] keys Nordend needs, string escapes, lists, the localized
    `Name` by the spec's locale matching; `Environment` (XDG dirs, desktops, locale, PATH,
    `$TERMINAL`, read once at startup); `find_program`.
  - `exec`: `split_exec` (the spec's double quotes, plus single quotes and backslashes as GLib's
    shell parser reads them), `expand_exec` (`%f %F %u %U %i %c %k %%`, deprecated codes dropped,
    a list code gives one process, a single one a process per file, no code appends the file as
    GLib does), `in_terminal` (`$TERMINAL`, `xdg-terminal-exec`, then foot, ghostty, kitty,
    alacritty, wezterm, konsole, gnome-terminal, xterm: forms of the ones not installed here *to
    be verified*).
  - `applications`: GLib's order: per type, then its parents (aliases resolved, subclasses
    breadth first), the defaults of every dir, then added associations and cached entries minus
    removed ones; the first installed wins (not Hidden, an Application, `TryExec` and the `Exec`
    program in the PATH; the highest copy of an ID decides and hides the lower ones).
  - `launcher`: `pidfd_spawnp` (glibc 2.39) with `POSIX_SPAWN_SETSID`, an empty signal mask and
    default dispositions (Nordend blocks SIGINT/SIGTERM for its signalfd: without this every
    application it starts would inherit them blocked), stdio on `/dev/null`,
    `addclosefrom_np(3)`, `addchdir_np`. The pidfd sits in the event loop; the child is reaped
    there (`waitid(P_PIDFD)`): no thread, no zombie, children survive Nordend.
  - `opener`: types (the view's, else detected), applications and command lines on a worker
    (`plan_open`, pure), processes on the loop thread, each with its own activation token; one
    line reported.
- `ui::Activation` (xdg-activation-v1, offered by Umbriel): a token tied to the serial of the last
  key or button press (`Seat::input_serial()`) and to the window's surface, passed as
  `XDG_ACTIVATION_TOKEN` and `DESKTOP_STARTUP_ID`; given up after 500 ms.
- `Browser`: Enter (and keypad Enter) on a file opens the selected files (folders in the
  selection left out; a cursor outside the selection opens only itself), with the types the view
  already knows; on a folder the view goes in as before. A double click on a file does the same in
  the three views. `Browser::set_open_handler` keeps views free of `platform`.
- `StatusBar::show_message`: a line for 4 s in place of the status ("Opening 5 files with
  Darktable…" in the text color, problems in the error color): no application for a type, no
  terminal, a program that cannot start, or one that quits with an error within 2 s.
- `MimeDatabase::parents()` (the subclasses file, as `g_content_type_get_parents`); duplicate
  parent lines from several mime dirs are no longer stored twice.
- `nordend-open` (dev tool): `--dry-run FILE...` prints types, applications, folders and command
  lines; `--default TYPE...`, `--types`; without options it opens for real (no token).
- `nordend-snapshot --message TEXT` (`!TEXT`: an error) to look at the status bar's message.
- Shortcuts table: Enter is now "Open (files in their app)".
- Tests (147 with the raw samples, 11 new): desktop entry parsing and locales, lists, quoting,
  field codes, the terminal order, defaults/associations/cache by priority, desktop-specific
  lists, removed associations, parent types, aliases, hiding by ID, Hidden/TryExec/missing
  program/wrong Type, IDs from subfolders, the plan (grouping, terminal, problems), the launcher
  (exit status, signal, missing program, environment, folder, empty signal mask read from
  `/proc/self/status`), the opener end to end with fake XDG dirs and scripts, and the browser's
  Enter. Release, ASan, TSan pass (timing-based ones 8 times in Release and TSan); tidy and format
  clean.

**Measured** (see benchmarks)
- Reading every desktop entry and list: 0.42-0.48 ms for 21 entries, so it is done again on every
  open (on a worker): new applications and changed defaults count at once, nothing is watched.
- Against `gio mime TYPE` (GLib 2.88.3) on every type of the shared-mime-info database and every
  alias (1 232 names, 564 with an application): 0 differences. The first run had 7; they taught
  two things about GLib, both now done the same way (and checked with gio on scratch XDG dirs):
  - the entries declaring a type come from `mimeinfo.cache`, not from the entries' `MimeType`
    keys: an entry missing from the cache is not offered, a stale cache line still is, and a
    user copy of an entry in a dir without a cache hides the system copy's associations (only
    `mimeapps.list` defaults still reach it);
  - types in the cache and in `mimeapps.list` are filed under their canonical name, merged in
    file order (`image/x-targa` and `image/x-tga` both reach `image/x-tga`; swayimg comes first
    because its alias line comes first).
- Binary: 2 254 728 bytes (1 918 968 stripped), +275 KB; 18 direct libraries, unchanged.

**Tested by the author**
- On screen: an ORF in darktable, five ORFs in one darktable, a JPEG in swayimg (double click
  too), a text file in Helix inside foot, the focus on every new window (Umbriel honours the
  token), the zip's error, Enter on a folder, F1, no zombies, swayimg left open after Ctrl+Q:
  "funziona tutto, anche il focus".
- A file swayimg cannot decode (`broken.jpg`) did not give an error: the author's swayimg config
  has `imagelist.adjacent = true`, so swayimg loads the folder, skips the broken file, shows the
  next one (an ORF) and exits 0. Right from Nordend's side: the application started and is
  running; only a quick non-zero exit is reported.

**Open**
- "Open with…" (every application for a type, choosing one) needs a menu: a later step, on the
  same `Applications`.
- The terminal cannot be set in the config yet (`$TERMINAL` can): it comes with the external
  editor's `editor.terminal` (DESIGN appendix).
- `DBusActivatable=true` applications start from their `Exec` line (none installed here).
- `Path` of an entry wins; otherwise the process starts in the first file's folder (handy for
  terminal applications; GLib keeps the caller's folder).
- Whether Umbriel gives the focus to the new window with the token: to be seen on screen.

---

## 2026-10-28 — Status bar and shortcuts (ROADMAP 5.11)

**Done**
- `views::StatusBar` under every view: at the left the folder's status (moved from the top
  bar: "12 items", "1 item", "3 of 12 selected", the error) and "824.7 GB free of 1.0 TB"
  (`statvfs` on a worker, `f_bavail`: what the user may write); at the right a button per view
  (layout-columns, layout-grid, list-details; the one shown marked) and "?" (help).
- The free space is read again when the folder or its listing changes:
  `DirectoryModel::revision()` counts the notifications, so a copy into the folder shown
  (any program) refreshes it.
- `views::shortcuts()`: one table of every shortcut (group, keys as shown, action, where it
  works, modifiers, keysyms, the browser's command if any). The browser runs its commands from
  it (Ctrl+1/2/3, Ctrl+I, Ctrl+B, F6, Space, F1/?) and passes a view or the sidebar only the
  chords listed for it (`listed()`). The views' `key()` now returns whether it used the key.
  Consequence: chords that worked by accident are gone (Alt+Left, Shift+Enter, Ctrl+Escape,
  Alt+Page Down... did the same as the plain key).
- `views::ShortcutsOverlay`: F1, "?" (Shift ignored: it needs it on most layouts) or the "?"
  button show the table on a card, two columns of groups; F1, "?", Escape or a click close it,
  and nothing under it reacts meanwhile.
- Tests (136 with the raw samples): every chord of every shortcut does something in every view
  it is listed for, in the sidebar and in Quick Look (checked to fail with a bogus Ctrl+Z
  entry); a sweep of ~70 keys with no modifier, Ctrl, Shift, Alt finds nothing that works
  without being listed; Ctrl+Q stays the window's; the overlay swallows keys; the status texts;
  the free space read once per listing and again after a file arrives. Release (6 runs of the
  new tests), ASan, TSan pass; snapshots under ASan and TSan; tidy and format clean.

**Measured**: nothing per frame (see benchmarks).

**Tested by the author**
- On screen (screenshots with Noctalia's `screenshot-window`): the status bar, the view
  buttons, the shortcuts overlay, the free space after a copy, and the breadcrumb fix below:
  "funziona tutto".

**Breadcrumb fix** (found by the author on screen, from 5.10): in the columns, a click on a step
whose column was open only focused it, and the deeper columns stayed. Now
`ColumnView::focus_folder` closes the columns after the next one and that one, the folder we
came from, shows again without a cursor (test updated).

**Open**
- Ctrl+Q is in the table but handled by the app (`main.cpp`), so the tests cannot drive it.
- The sweep leaves out Ctrl+Shift and Ctrl+Alt combinations: they are not listed, so the
  browser filters them, but no test sends them.
- Buttons have no tooltips.

---

## 2026-10-27 — A breadcrumb (ROADMAP 5.10)

Asked by the author with the status bar, the shortcuts overlay and a settings panel; agreed
order: breadcrumb (5.10), status bar and shortcuts (5.11), phase 6, then settings with the
remembered state (7.0b). System information (distro, Noctalia, Umbriel) goes to the settings'
"About", not the status bar.

**Done**
- `views::Breadcrumb`, drawn by the `Browser` above every view (the views no longer draw a
  title bar: they get the bounds under it). The folder's path as steps: the home as its icon
  when the folder is in it, else the root as the file system's icon, then the folders' names
  separated by chevrons; the last step (the folder shown) brighter. Too long: the first step,
  "…", and as many of the last steps as fit; the last one is cut in the middle when even it
  does not fit. Hover box on the steps; the status ("12 items"...) stays at the right until
  5.11 moves it.
- A click on a step: `Browser::go_to(folder, child)`. In the grid and the details the folder
  opens with the cursor on the step after it. In the columns, the column showing that folder
  is focused (its cursor is already on the way down; the columns after it stayed: fixed with
  5.11, they close); above the
  first column, the columns are revealed from it down to the step after it.
- The pointer goes to the sidebar, the breadcrumb or the view, and stays with the one that got
  a press until the release: a drag of the info pane's edge that crosses the sidebar no longer
  loses its release.
- The details table leaves out the type, then the date, then the size when the name would be
  narrower than its 160 px minimum. It overlapped before (with the info pane, under about
  700 px of view); the sidebar made that common at ordinary window widths.
- Tests (130 with the raw samples): the steps from home or root, going up in the grid, the
  details and the columns (focused column, revealed from above). Release, ASan, TSan pass;
  snapshots under ASan and TSan; tidy and format clean.

**Measured**: no measurable cost per frame (see benchmarks).

**Tested by the author**
- On screen: the columns (focusing an open column, revealing from above the first), the grid
  and the details, the home icon, a narrow window: "funziona tutto quello che dici".

**Open**
- The "…" is not clickable (the steps it hides are reachable from the first one).

---

## 2026-10-27 — The places sidebar (ROADMAP 5.9)

Asked by the author before phase 6: the classic sidebar was in neither the DESIGN nor the
ROADMAP (only udisks2, after the MVP). Added to both with their OK.

**Done**
- `fs::load_places` (`places.*`): Home; the XDG user dirs that exist, from `user-dirs.dirs`
  (Desktop, Documents, Downloads, Music, Pictures, Videos; templates and public share left
  out; without the file, the folders with those English names in the home, as on the author's
  machine, which has no `user-dirs.dirs`); the file system; GTK bookmarks
  (`~/.config/gtk-3.0/bookmarks`, local `file://` ones, percent-decoded); mounts under
  `/run/media`, `/media`, `/mnt` from `/proc/self/mountinfo` (octal escapes decoded). Labels are
  the folders' names, so localized user dirs show as they are on disk.
- `fs::PlacesWatcher`: reloads when the mount table signals POLLPRI (in the one `poll()`) and
  when `user-dirs.dirs` or the bookmarks change (`core::FileWatcher`, only for folders that
  exist, since it creates missing ones); tells the browser only when the list differs.
  `/proc` files report size 0, so the mount table is read in chunks, not by
  `core::read_text_file`.
- `views::Sidebar`: sections PLACES / BOOKMARKS / DEVICES, the place holding the current folder
  marked (longest matching path, whole names: Pictures before Home before the file system),
  hover, a click opens the place in the view shown (`Browser::open`), scrolls when taller than
  the window, right edge draggable (140-400 px, default 200, double click restores), left out
  when the view would keep less than 480 px.
- `Browser`: draws it at the left, the view in the rest; routes the pointer (leave sent to
  whichever loses it; a drag stays with the sidebar). Ctrl+B shows/hides it. F6 moves the
  keyboard in (the cursor starts on the current place) and out; inside, Up/Down/Home/End move,
  Enter opens and goes back to the view, Escape goes back; a click in the view also takes the
  keyboard back. Ctrl+1/2/3, Ctrl+I, Ctrl+B work from the sidebar too.
- Keyboard: the proposal said "Ctrl+B and arrows"; Ctrl+B both showing and entering was
  ambiguous, so entering is F6 (as in GTK file managers).
- `nordend-snapshot` lists the places of `$HOME`/`$XDG_CONFIG_HOME`; "Ctrl+B" and "F6" in
  `--keys`.
- Tests (127 with the raw samples): parsing user dirs, bookmarks and mounts; loading with and
  without `user-dirs.dirs`; the watcher following a bookmarks change; every place icon in the
  font; `place_holding`; F6/Down/Enter/Escape/Ctrl+B through the browser. Release (8 runs of
  the places tests), ASan, TSan pass; snapshots under ASan and TSan; tidy and format clean.

**Measured** (see benchmarks): the sidebar costs 0.03-0.06 ms per frame; the mount table's
POLLPRI fires once per mount or unmount and never while idle.

**Tested by the author**
- On screen: the three views, Ctrl+B, F6, dragging the edge. A loop-mounted ext4 image under
  `/mnt` appeared under DEVICES and went away on `umount` without a restart; so did an NTFS
  disk mounted by hand (ntfs3, read-only) under `/run/media`.
- Idle CPU with the window open: 0 ticks in 30 s (`/proc/PID/stat` utime+stime).
- Found while testing: a folder with a localized name ("Scaricati") does not show without
  `user-dirs.dirs` (only the English names are guessed): the file has to name it.

**Open**
- Mounting, unmounting and ejecting: udisks2 (ROADMAP 11). Mounts show the "database" icon,
  removable or not (telling them apart needs sysfs or udisks).
- Adding and removing bookmarks from Nordend (Ctrl+D): a possible follow-up.
- While the keyboard is in the sidebar, the view's selection still looks focused.
- The width and the shown/hidden state are not remembered across runs.
- The home is not watched: a standard-named folder created while Nordend runs shows after a
  restart (or a change to `user-dirs.dirs`).

---

## 2026-10-27 — The info pane's width (5.8, follow-up)

Asked by the author after testing 5.8.

**Done**
- In the grid and the details, the line between the view and the info pane can be dragged:
  the pointer turns into ew-resize over it (4 px either side), the line turns primary while
  grabbed, a double click brings the pane back to 300 px (as for the columns). The width is
  `InfoPane`'s, so both views share it; it stays within 240-720 px, and the view keeps at least
  320 px (`InfoPane::width_in`: the pane narrows, then is left out). In the grid the cells per
  row change while dragging and the cursor's row stays where it is (`keep_place`).
- The preview follows the pane: as wide as the pane (at most half its height), so a wider pane
  shows a larger photo; the rows keep to their centered 360 px column.
- `nordend-snapshot --info-width W`. Test (118 with the raw samples): the width's limits and
  `width_in`. Release (5 runs), ASan, TSan pass; snapshots with a 600 px pane walking an ORF
  folder in the grid and the details under ASan and TSan; tidy and format clean.

**Tested by the author**
- On screen, in the grid and the details: dragging, limits, double click, narrow windows:
  "perfetto, funziona tutto". With this, phase 5 is complete.

**Open**
- The columns' pane is not draggable: it is their last column and takes what is left.
- The width is not remembered across runs.

---

## 2026-10-27 — A preview in the info pane (ROADMAP 5.8)

Asked by the author: Ctrl+I only where the pane is optional, a preview in it, the content
centered and structured, more information behind a "more details" control.

**Done**
- `views::InfoPane` (public now, owned by the `Browser`, shared by the three views): the
  content is one centered column (at most 360 px) with, from the top: the preview (a photo's
  or raw file's thumbnail in a square reserved at once, so nothing moves when it arrives; a
  text file's first 14 lines on a small page; else the icon), name and type, then sections:
  INFORMATION (size or items, pixel dimensions, created, modified), PHOTO (camera, lens,
  exposure "1/2000 s · F5.6 · ISO 200", focal length, date taken, the darktable rating), and
  "More details" (a click) for MORE: permissions, owner, location, link target, and the
  exposure program, compensation, metering, white balance, flash, software. Nothing selected:
  the folder itself; several: how many and how big. It scrolls (wheel, touchpad) when taller
  than the window. What the entry says shows at once; the rest is read on a worker
  (`preview::summarize`), the thumbnail comes from the grid's `Thumbnails` store at the size
  the square needs (xx-large at scale 2).
- `image::read_photo_info`: EXIF as exiv2 prints it, size upright, the maker left out when
  the model names it or the maker is a long name ("OM-1", "Canon EOS 5DS", "SONY ILCE-7M2"),
  and `Xmp.xmp.Rating` from `FILE.xmp` (darktable; -1 is "Rejected"). Checked on the 22 raw
  samples and the author's OM-1 ORF, JPEG and WebP: 0.1-7.6 ms each.
- `preview::Info` has the birth time (statx); `exiv2` is set up once for both its users.
- Ctrl+I acts on the grid and the details only; the columns always show the pane, their last
  column.
- `nordend-snapshot --info-expanded` and `--walk N` (the cursor walks down a frame at a time,
  workers' results delivered between frames; only frames are timed).
- Tests (117 with the raw samples): the shot read from a new fixture `shot.jpg` (written by
  `make.sh` with exiftool, with a sidecar rated 3), a plain PNG, a missing file; the summary of
  a photo, a long text file (40 lines kept) and a folder; Ctrl+I leaves the columns alone.
  Release (5 runs), ASan, TSan pass; `nordend-snapshot` walking an ORF folder with the pane
  expanded in all three views under ASan and TSan; tidy and format clean.

**Measured** (docs/benchmarks.md), the "Fatto quando": walking a folder of 163 ORF one entry
per frame at 2880x1620 with the pane: 0.41-0.61 ms median, 0.62-1.39 ms p95, 3.7 ms at most
(thumbnail uploads) per frame, cold and warm cache. Once the cursor stops, the shot appears in
about 4 ms and the thumbnail in about 107 ms the first time (xx-large made from the 3200x2400
preview), 10 ms when cached.

**Decisions**
- One pane, the same everywhere: only its place changes with the view.
- Types are still MIME names; dimensions of Panasonic raw files are the sensor's (GX8:
  5264x3904), as exiv2 reports them.

**Tested by the author**
- On screen, walking ORF folders in the three views, "More details", Ctrl+I: "molto molto
  bene, perfetto, funziona tutto". Step 5.8 closed. Asked next: a draggable divider to widen
  the pane in the grid and the details.

**Open**
- The first thumbnail at pane size takes about 0.1 s per ORF: the grid's smaller one could stand
  in meanwhile, as in Quick Look.
- Fuji RAF dimensions are not reported; some exposure times print as decimals ("0.769231 s").
- Human-readable type names, a hand cursor over "More details", remembering it across runs.

---

## 2026-10-27 — Info pane in every view (ROADMAP 5.7)

Asked by the author after testing 5.6; shortcut and behaviour agreed before starting.

**Done**
- The columns' info pane is now `draw_info_pane` (`src/views/src/info_pane.*`), shared: the
  columns draw it after their last column as before, the grid and the details at their right,
  300 px wide, the view narrower by as much. Besides a file and a multiple selection, it shows a
  folder under the cursor (icon, type, date) and, with nothing selected, the folder itself
  ("Items"). It is left out when the view would keep less than 320 px.
- Ctrl+I shows and hides it, one setting for the three views (`Browser::set_info_visible`),
  shown at start. In the grid the cells per row change: the zoom's anchor (now `keep_place`)
  keeps the cursor's row where it was on screen.
- Tests (115 with the raw samples): Ctrl+I toggles it in every view and through view switches,
  cursor and selection untouched, Caps Lock's keysym included. Release (5 runs), ASan, TSan
  pass; `nordend-snapshot` toggling the pane in grid, details and columns under ASan and TSan;
  tidy and format clean.

**Measured** (docs/benchmarks.md): scrolling the 10 030-entry folder at 2880x1620 with the pane
open or closed: details 0.33-0.46 ms median (it varies between runs either way), 0.50-0.54 ms
p95; grid 0.28-0.30 ms median, 0.46-0.48 ms p95. Checked on screen offscreen: hiding the pane in
a grid scrolled to entry 5 000 keeps the cursor's row in place (5 → 7 cells per row).

**Tested by the author**
- On screen, in the three views, over photo folders: "funziona tutto". Step 5.7 closed.

**Open**
- The pane could show the thumbnail of an image; the setting is not remembered across runs.

---

## 2026-10-27 — Details view (ROADMAP 5.6)

**Done**
- `views::DetailsView` (Ctrl+3): a row per entry with name (icon, name cut in the middle), size
  (right-aligned, "—" for folders), date and type, under a header. A click on a title sorts by
  it (a chevron shows the direction), a second click reverses; dragging a column's left edge
  resizes it (the pointer becomes ew-resize, the name takes what is left, every column keeps a
  minimum). Keys and mouse as in the grid, with Right/Left opening the folder / the parent as
  in the columns. Selection, hover, scrolling with inertia, Quick Look over it: as elsewhere.
- `Browser` has three modes and switches between any two (Ctrl+1/2/3) handing over the same
  `Folder`: cursor, selection and sniffed types stay.
- Sorting: `fs::SortKey::type` (by type name, types the name does not tell last, then the
  name) and `Folder::set_order` (cursor and selection follow their entries by name, the view
  jumps to the cursor). By size, directories keep their name order: their own size is their
  listing's (found by a test: on tmpfs it depends on the content).
- `nordend-snapshot --sort FIELDS` clicks titles offscreen ("modified,modified": newest first);
  `--bench` scrolls the details.
- Tests (114 with the raw samples): switching through all three views keeps the folder, cursor
  and selection; sorting by size, reversed, by type; the cursor stays on its entry; a folder
  opened in the details is sorted the same way, and the columns show it so; Right/Enter and
  Left/Backspace; type order with unknown types last; directories by size. Release (5 runs),
  ASan, TSan pass; `nordend-snapshot` over the details (sorted, benchmark, Quick Look, switching
  views) under ASan and TSan; tidy and format clean.

**Measured** (docs/benchmarks.md), the "Fatto quando": a 10 030-entry folder (sparse files of
random sizes and dates) sorts by size in 1.1 ms, by date in 1.1-2.0 ms, by type in 3.2 ms; it
scrolls at 0.31-0.45 ms per frame (median), 0.53 ms p95, at 1440x810 and 2880x1620.

**Decisions**
- The order belongs to the details view and is applied to each folder it shows; a folder keeps
  it in the other views (the columns show the same folder sorted the same way). The columns and
  the grid have no sort control yet.
- Types are shown as MIME names ("image/x-olympus-orf"): readable descriptions need
  shared-mime-info's comments, which the database does not load yet.
- By type, the type the name tells is used (sniffed types arrive later and would make rows
  jump).

**Tested by the author**
- On screen, over photo folders: sorting by every column and reversed, resizing columns,
  keys, scrolling, switching views: "funziona tutto". Step 5.6 closed. Asked next: the info
  pane of the columns in the grid and the details too, shown and hidden with a shortcut.

**Open**
- Human-readable type names; remembering the column widths and the order across runs (config
  or state file).

---

## 2026-10-27 — Text previews and the information card (ROADMAP 5.5)

**Done**
- New module `src/preview` (already in DESIGN): the `Provider` interface (`can_handle`, `kind`,
  `load(request, cancel)`) and three providers, chosen by `provider_for(mime)` in this order:
  images and camera raw files (`image::load_to_fit`, as before), text (the whole text/plain
  family: source code, JSON, XML, shell scripts, darktable `.xmp` sidecars), and the
  information card, which takes everything else. Quick Look keeps one `preview::Content`
  (image, text or information) per entry instead of an image; the provider is part of the slot
  key, so an entry whose type is sniffed later gets the right one.
- Text: the first 256 KB, split into lines (`\n` and `\r\n`), tabs expanded to 4 columns,
  lines cut at 1 KB on a character boundary, a UTF-8 BOM dropped; a NUL byte means binary (or
  UTF-16), and the card is shown instead. Drawn on a page up to 120 characters wide, with line
  numbers, long lines ending in an ellipsis; only the visible lines are shaped. The page
  scrolls with the wheel and the touchpad (the same `Scroller` as the views, with inertia);
  arrows still walk the folder. The caption says how many lines ("first N lines" when cut).
- Monospace text: `FontSystem` has a second fallback chain, looked up on first use, sharing the
  fonts both chains have; `Typeface::monospace` on `layout` and `draw_text`. New config key
  `font.monospace` (default "monospace": DejaVu Sans Mono here).
- The information card reads, on a worker: permissions as `ls -l` shows them (in monospace),
  owner and group names, a link's target, and a folder's number of entries.
- `nordend-snapshot --bench` scrolls Quick Look's text page when one is open.
- Tests (110 with the raw samples): lines, CRLF, tabs, BOM, binary and UTF-16, cuts by bytes and
  by line length (UTF-8 kept whole), permissions with the sticky bit, folder entries, links
  (dangling too), the provider per type; Quick Look shows text and a folder's card, and a wheel
  turn over text does not close it. Release (5 runs), ASan, TSan pass; `nordend-snapshot` over
  text, XMP, binary, folder and link, and the text benchmark, under ASan and TSan; tidy and
  format clean.

**Measured** (docs/benchmarks.md): a 1.6 MB log read (its first 256 KB, 3 196 lines) in
0.67 ms, a 10 000-entry folder counted in 4.3 ms; scrolling that log's page at 2880x1620:
0.82 ms median per frame, 1.03 ms p95.

**Found**: Quick Look over a card (also on the previous commit) makes TSan report a race
inside `libdrm_amdgpu`, between Mesa's gl0 thread and a glyph upload: both sides are driver
code. With the author's OK the suppression now covers `libdrm_amdgpu` too; it relies on GL
being called from the main thread only, as the renderer already requires.

**Decisions**
- The provider interface follows DESIGN, plus `kind()`: the view must know what to draw before
  the content arrives (the thumbnail for an image, nothing for text, which takes a few ms, the
  card at once for the rest).
- Text is not wrapped: code reads better with whole lines, and the ellipsis shows a line goes
  on. Tabs are 4 columns.

**Tested by the author**
- On screen, over source code, long files, folders, binaries and darktable sidecars, scrolling
  with touchpad and wheel: "tutto perfetto". Step 5.5 closed. Asked for later: syntax
  highlighting and text selection in the preview (ROADMAP 15, DESIGN "Dopo l'MVP").

**Open**
- Text in other encodings (Latin-1) shows replacement characters; UTF-16 gets the card. (Fixed
  in 3b-1, 2026-11-08.)
- No syntax highlighting, no horizontal scrolling, no selection or copy in the text page
  (highlighting and selection: ROADMAP 15).

---

## 2026-10-27 — Raw previews (ROADMAP 5.4)

The "Fatto quando" (Quick Look of an ORF < 100 ms) was already met in 5.3 (51-55 ms); this step
went through the open points of 5.2 with the rawsamples.ch files of other cameras.

**Done**
- TIFF previews: `EmbeddedPreview` now carries `data` (a JPEG or a TIFF) and `image::decode_preview`
  decodes either, cropped. Our reader for the simple kind raw files carry (uncompressed, chunky,
  8-bit RGB, in strips) in `src/image/src/tiff.{hpp,cpp}`, with the TIFF integer reader moved
  there from `decode.cpp`. A TIFF is taken only when no JPEG is large enough and the TIFF is
  larger: the Hasselblad 3FR now has a thumbnail and a Quick Look (320x240, its only preview).
- Canon's TIFF previews are never taken: extracted and looked at, they are sensor data without
  white balance (green, dark), 16 bits on the 1D X and 5DS. So the Canon 5DS large thumbnail
  stays at ~370 ms (its next preview is the 50 MP JPEG).
- Panasonic crop: the GX8 stores a 4:3 preview whatever the aspect ratio, with the frame in its
  first IFD (CropTop/Left/Bottom/Right, tags 0x2F-0x32, which exiv2 0.28.9 does not expose),
  relative to the sensor borders (0x04-0x07). Read by us; the crop applies to every preview of
  the file, and the full size reported is the cropped one (16:9: 5184x2920). The GX7 has no
  crop tags (it stores the preview cropped).
- Previews shaped unlike the largest one (over 2 %) are dropped: the 4:3 EXIF thumbnail of 3:2,
  16:9 and 1:1 photos has black bars (Canon, Nikon, Sony, GX7 1:1, LX3 16:9; seen in the grid,
  then measured). A centered crop was tried on paper and rejected: the bars are not exactly
  where the aspect ratio puts them (Nikon: 104 content rows, not 106.7), a dark line would stay.
- `image/tiff` is in `thumbs::can_make` (Nikon TIFF, 3FR; a TIFF without a preview is tried once
  and remembered as failed).
- `decode_file` reads 16 bytes and sniffs before reading the rest: Quick Look of a raw file
  whose preview is smaller than the screen no longer reads (and zeroes) the whole file first.
- Tests (104 in total): a TIFF-preview fixture (96x64 in strips of 7 rows, from `make.sh`),
  cut TIFF, crop in and out of bounds, `can_make`; one test over the raw samples, skipped when
  the folder is missing: every file and size gives a decodable preview of the size it says;
  3FR TIFF, no Canon TIFF, no barred EXIF thumbnail, GX8 crops, GX7 untouched. Release (5
  runs), ASan, TSan pass, also `nordend-snapshot` (grid and Quick Look over the samples, Quick
  Look over JPEG/WebP) under ASan and TSan; tidy and format clean.

**Measured** (docs/benchmarks.md): Quick Look of the 3FR 42 → 0.4 ms, Nikon TIFF 89 → 2.3 ms,
GX8 18 → 11 ms, ARW 16 → 13 ms; the ORF unchanged (51.6 ms). Normal-size (128) thumbnails of
3:2 and 1:1 photos got slower, since the barred EXIF thumbnail is skipped: Canon 5DS 9 → 372 ms,
1D X 9 → 143 ms, ARW 7.5 → 22 ms. Large (256), which the grid uses at scale 2, was already
that slow before.

**Decisions**
- Correct shape over speed for the normal size: a thumbnail with black bars is wrong forever (it
  is cached), the cost is paid once per file.
- TIFF previews are a last resort, behind JPEGs, because only some can be read and some are
  not images at all (Canon).

**Tested by the author**
- On screen, with a fresh cache over the raw samples (grid: every file has a thumbnail, no
  black bars, GX8 in its aspect ratio; Quick Look of the GX8 and the 3FR) and over ORF folders:
  "funziona tutto come hai detto". Step 5.4 closed.

**Open**
- Canon 5DS / 1D X: thumbnails and Quick Look decode the full-size JPEG (370 / 143 ms). Only a
  JPEG decoder with reduced-scale decoding would fix it (TurboJPEG 1/8: measured in 5.2 at half
  the cost for an OM-1 JPEG); not needed for the author's ORFs.
- Thumbnails already in `~/.cache/thumbnails` from before (barred, or GX8 uncropped) stay until
  the file changes: the freedesktop cache has no version. Deleting the folder remakes them.
- The 3FR shows at 320x240 in Quick Look: never enlarged, as every image.

---

## 2026-10-27 — Quick Look (ROADMAP 5.3)

**Done**
- `image::load_to_fit(file, w, h)`: the image to show in w x h physical pixels: an embedded
  preview when it is at least that large (or the file is raw), else the whole image; scaled
  first, turned after; reports the full image's size (exiv2's pixel size for previews).
  `EmbeddedPreview` now carries the main image's size.
- `views::QuickLook`, owned by `Browser`: Space (no modifiers) opens it on the cursor entry of
  the current folder (focused column, or the grid's). It follows the cursor: every other key goes
  to the view underneath (arrows, Page, Home/End, also Enter or Ctrl+1/2) and Quick Look shows
  where the cursor lands, closing when it is on nothing; Space, Escape or a click close it
  (Escape does not reach the view: a multiple selection survives). Over a scrim with a 140 ms
  fade: images and raw files fitted to the window and never enlarged past their pixels, rounded,
  with a shadow and a caption (name, full size, file size). Two stages: the cached thumbnail at
  once (stretched where the image will land), then the sharp image. The entries before and after
  are made in advance (nearby priority); everything else is cancelled. Other entries get an
  information card (icon, name, type, size, date); text previews are ROADMAP 5.5.
- `image::scale_to_fit` rewritten as a streaming area filter: no intermediate image (it was 83 MB
  for 3200x2400 → 2160x1620), an opaque fast path, one reciprocal per pixel: 84 ms → 27 ms.
  Thumbnails gain too (xx-large from an ORF preview: 26 → 16 ms).
- Textures dropped outside a draw are kept until the next draw, so GL deletes always happen with
  the context current.
- 4 new test cases (101 in total): open on the cursor, arrows follow, upright size, information
  card, Escape and Space close; Escape does not collapse a selection, Ctrl+Space stays
  selection; over the grid, a click closes; an image whose type is not known yet is shown once
  sniffed. Release (5 runs), ASan, TSan pass, also `nordend-snapshot` with Quick Look open over
  JPEGs and ORFs under ASan and TSan; tidy clean apart from reference members.

**Found by the tests**: `a.png` has no type from its name alone: shared-mime-info gives `*.png`
to both image/png (weight 50) and image/apng (40), so, as in GLib, the content decides and the
type arrives when the views sniff the visible rows. Quick Look decided only once whether an
entry was an image; now `follow()` checks again every frame (cheap, idempotent) and asks for the
sniffing of the shown entry and its neighbours itself.

**Measured** (docs/benchmarks.md): an OM-1 ORF fitted to a 2880x1620 screen in 51-55 ms (the
5.4 target is < 100 ms), a 20 MP JPEG in 212 ms (its preview is smaller than the screen, so the
whole image is decoded; the thumbnail shows meanwhile).

**Decisions**
- Quick Look follows the view's cursor rather than keeping its own position: one cursor, and
  closing leaves it on the last entry seen (as Finder).
- The sharp stage is made for the image area of the last draw (the window size), not the
  image's full size: no zoom yet.

**Tested by the author**
- On screen, in columns and grid, over ORF, WebP, JPEG and the raw samples: "tutto perfetto,
  fluidità ottima, caricamento fulmineo". Step 5.3 closed.

**Open**
- GIF and WebP animations show their first frame.
- No zoom or 1:1 view; a window made larger after opening keeps the image made for the old size
  until the next entry.

---

## 2026-10-27 — Thumbnails (ROADMAP 5.2)

**Done**
- Measured first (docs/benchmarks.md): TurboJPEG's DCT scaling only halves the cost of an OM-1
  JPEG (145 ms with wuffs, 75 ms at 1/8), while the files carry a 1600x1200 preview (JPEG) or a
  3200x2400 one (ORF) that decodes in 8 / 30 ms. With the author's OK: no libjpeg-turbo, exiv2
  now (planned for 5.4) to find the embedded previews. `nordend-bench-jpeg` stays as a dev tool,
  built only when libjpeg-turbo-devel is installed.
- `image::embedded_preview(path, min_side)`: exiv2's previews (EXIF thumbnail, raw previews),
  plus the Olympus / OM System maker-note preview that exiv2's PreviewManager does not list for
  JPEGs: at TIFF start + `Exif.MakerNote.Offset` + `Exif.OlympusCs.PreviewImageStart` (checked
  against exiftool on a JPEG and an ORF). Picks the smallest one big enough; reports the main
  image's orientation, which the previews share (they are stored as the sensor sees, checked on
  screen).
- `image::scale_to_fit` (area average, alpha weighted, 2x2 halving first), `image::encode_png`
  (our writer on zlib, level 1, per-row filter by minimum sum; tEXt chunks) and
  `image::png_text`. A shared JPEG segment walker gives EXIF and frame size.
- New module `src/thumbs` (already in DESIGN): the freedesktop cache. MD5 of the file URI (our
  RFC 1321 code), URI escaped exactly as GLib's `g_filename_to_uri` (checked with `gio`), sizes
  normal/large/x-large/xx-large, valid while Thumb::URI and Thumb::MTime match, written through
  a 0600 temporary file and a rename, directories 0700, failures remembered in
  `fail/nordend-<version>/` until the file changes, the cache never thumbnails itself. Source
  order: valid cached thumbnail, embedded preview big enough, whole image, else the largest
  preview (raw files). Scaled first, turned upright after. `thumbs::can_make(mime)`: the five
  decoded formats and the camera raw types.
- UI: `ui::Texture` (RGBA, premultiplied on upload, mipmapped) and `Renderer::draw_image`
  (textured quad cut to rounded corners by the box distance function, clipped like the rest).
- `views::Thumbnails`: thumbnails as textures for the views. Asked for per frame by what is
  drawn, made on workers (visible priority) through the cache, cancelled when no longer drawn,
  textures kept within 256 MB (least recently drawn dropped first); textures are created while
  drawing. The grid shows them in the icon's square at the cache size that covers the icon in
  physical pixels; the icon shows until the thumbnail is ready. The app uses
  `~/.cache/thumbnails`; `nordend-snapshot --thumbnails DIR` takes another cache (none by default).
- `nordend-thumb [--size ...] [--cache DIR] [--make] [--ppm OUT] FILE...`.
- Fixture `with-thumbnail.jpg` (480x320 with a 192x128 EXIF thumbnail, orientation 6); `make.sh`
  now writes PNGs without date chunks (reproducible). 10 new test cases (97 in total): scaling
  and alpha, PNG round trip with text, embedded preview and orientation, MD5 (RFC suite and the
  spec's example), GLib URI escaping, sizes, cache hit / miss on mtime change / preview or
  decode by size / permissions, failures remembered and retried, the cache not thumbnailing
  itself. Release, ASan and TSan pass, also `nordend-snapshot` making thumbnails on all workers
  under ASan and TSan; tidy clean apart from reference members.

**Measured** (docs/benchmarks.md): a thumbnail from an OM-1 JPEG in about 12 ms (large), from
an ORF in about 36 ms; a screenful of the grid in 0.15-0.4 s with an empty cache, 12-22 ms warm;
scrolling with thumbnails 0.62 ms per frame.

**Decisions**
- zlib level 1 for the thumbnail PNGs: 5 times faster than level 6 for files 13 % larger.
- Thumbnails are made only for the types listed in `thumbs::can_make`; other images (SVG, TIFF,
  ...) keep their icon rather than filling the failure cache.
- The thumbnail cache is the shared one (`~/.cache/thumbnails`), as the ROADMAP asks; no
  private cache.

**Tested by the author**
- On screen: thumbnails in the grid, scrolling, every cell size, switching views, the cache
  reused on the next start, `nordend-thumb` reading from the cache: "funziona tutto". Step 5.2
  closed.

**Open**
- `views::Thumbnails` has no unit test: it needs a GL context for its textures; it is covered by
  the snapshots (also under ASan/TSan).
- The Olympus maker-note path is covered by real files only (no small fixture carries one).
- `nordend-bench-dir` makes empty files: a folder of 10 000 real-looking images would stress the
  request/cancel path; not done yet.
- Thumbnails are not removed when their file is deleted (the spec leaves that to cleaners).
- Raw samples from rawsamples.ch (22 files, Canon, Fuji, Hasselblad, Nikon, Panasonic, Sony;
  kept by the author in `DATA/fotografia/raw_text_examples`, not in the repo): 20 of 22 get a
  thumbnail from their JPEG preview (5-25 ms at large). Found, for ROADMAP 5.4: (1) Hasselblad
  3FR carries only an uncompressed TIFF preview (320x240), which we skip; Canon 5DS has a TIFF
  preview of 556x370 next to its 50 MP JPEG, so "large" decodes the 50 MP one (366 ms): reading
  simple uncompressed TIFF previews would fix both. (2) Panasonic GX8 stores the 4:3 sensor
  preview for every aspect ratio and records the crop in tags (`Crop*`); the GX7 stores it
  already cropped. (3) `image/tiff` is not in `can_make` (the D800 TIFF has a 570x375 JPEG
  preview); 3FR is detected as `image/tiff` too.

---

## 2026-10-27 — Image decoding (ROADMAP 5.1)

**Done**
- New module `src/image` (`nordend::image`, added to DESIGN's architecture with the author's
  OK): `decode(bytes)` / `decode_file(path)` give RGBA pixels with straight alpha, the format and
  the EXIF orientation, or an error; never throw on bad input; thread-safe for the workers.
  `sniff()` tells the format from the first bytes. Images over 200 MP are refused before any
  pixel memory is allocated.
- PNG, JPEG, GIF with wuffs, vendored (author's OK) from google/wuffs `v0.4.0-alpha.12`, file
  unmodified in `third_party/wuffs`, listed in `THIRD_PARTY.md`. Built as its own static library
  with only the PNG/JPEG/GIF modules and the `wuffs_aux` API, without our warnings; decoding goes
  straight into the Image's vector (no copy).
- WebP with libwebp (still images, the first frame of animations through the demuxer, EXIF
  chunk) and JPEG XL with libjxl (first frame, orientation reported rather than applied, so all
  formats go through the same turn). New build dependencies: `libwebp-devel`, `libjxl-devel`.
- EXIF orientation: a small TIFF reader for the orientation tag (both byte orders, bounds
  checked) and `apply_orientation()` for the eight cases. wuffs does not report JPEG metadata
  (its `set_report_metadata` is empty for JPEG), so the JPEG segments before the image data are
  walked for the APP1 "Exif" one.
- `nordend-decode [--runs N] [--stored] [--ppm OUT] FILE...`: format, size, orientation, read
  and decode times; the PPM to look at the result.
- Fixtures in `tests/data/image` (a 48x32 six-block image in every format, an orientation-6
  JPEG, an animated WebP, a truncated JPEG), generated by `make.sh` there. 6 new test cases (87
  in total): formats, same pixels from every format, alpha, orientation applied or not, the
  eight orientations, EXIF in both byte orders and malformed, truncated/missing/too large files.
  Release, ASan, TSan pass (and `nordend-decode` under ASan on real 20 MP photos); tidy clean
  apart from reference members.

**Measured** (docs/benchmarks.md): a 20 MP OM-1 JPEG decodes in about 149 ms as stored, 218 ms
turned upright; PNG 229 ms, WebP 210 ms, JPEG XL 394 ms (one thread) at the same size.

**Decisions**
- The full-size EXIF turn (about 65 ms at 20 MP) stays out of the hot paths: thumbnails turn
  after scaling, Quick Look on the GPU. `DecodeOptions::apply_orientation = false` is there for
  that.
- wuffs's JPEG has no decoding at reduced size; libjpeg-turbo does (DCT scaling). Whether to
  use it for thumbnails is decided in 5.2, with a real measurement (ImageMagick suggests a large
  gain, *to be verified*).

**Tested by the author**
- Tests pass on their machine; `nordend-decode` on two OM-1 JPEGs: 3888x5184, orientation 8,
  214-218 ms; the decoded photo, opened in swayimg, stands upright with the right colors; every
  fixture decodes, the truncated JPEG fails cleanly. Step 5.1 closed.

**Open**
- JPEG XL decodes on one thread; libjxl's parallel runner could help Quick Look (5.3).
- No cancellation inside a decode: callers check their token before and after.
- EXIF orientation of PNG (eXIf chunk) comes through wuffs's metadata report; not tested with a
  real file yet.

---

## 2026-10-27 — Grid view (ROADMAP 4.4)

**Done**
- `views::Folder`: the per-folder state split out of `Column` (model, cursor, selection, anchor,
  sniffed types), with nothing about drawing. Views hold it by `shared_ptr`, so the same object
  passes between the columns and the grid: cursor, selection and sniffed types stay, nothing
  reloads. Where the cursor sits on screen is the view's job: the Folder only records how to
  bring it into sight (`take_reveal()`: glide after a move, jump after it lands or is asked for
  by name), and each view applies it at its next draw with its own geometry. `Column` is now
  only drawing, scrolling and hit testing.
- `views::GridView`: one folder as a grid of cells (icon and name, middle-ellipsized), filled row
  by row, stretched to the width, virtualized by rows like the list. Six sizes, 48 to 256 px
  (default 96): Ctrl+plus/minus, Ctrl+wheel, Ctrl+0; a zoom keeps the cursor (or the first
  visible cell) where it was on screen. Keys: arrows (Up/Down by a row, not past the first or
  last row), Page Up/Down, Home/End, the selection keys of the column view; Enter, Alt+Down or a
  double click open a folder, Backspace, Alt+Up or mouse back open the parent with the cursor on
  where we were. Plain Space stays free for Quick Look.
- `views::Browser`: owns both views; Ctrl+1 columns, Ctrl+2 grid. The grid takes the focused
  column's folder; the column view meanwhile is suspended (its folders' changes are not synced
  while hidden). Coming back, `ColumnView::show(folder)` brings the columns up to date and
  focuses the column holding that folder; if the grid went elsewhere, the columns unfold from
  the deepest column that leads to the grid's folder (its parent, when none does) and the grid's
  folder object becomes the last column as it is.
- Title bar and the item colors are shared by both views (`draw_helpers`, `item_style`).
- `nordend-snapshot --keys "Ctrl+2,..."` reaches the grid; `--bench` scrolls the grid when it
  is shown.
- 4 new test cases (81 in total): the grid shares the column's folder and the columns follow its
  changes; Enter/Backspace in the grid and the columns rebuilt around the grid's folder (also
  from above the first column); cell sizes and their limits. Release (10 runs), ASan, TSan
  (5 runs) pass; tidy clean apart from the reference members the views already had.

**Measured**: scrolling the 10 000-entry folder at 2880x1620, 0.33 ms median at the default size,
0.84 ms with the smallest cells all selected (docs/benchmarks.md).

**Decisions**
- Ctrl+1 / Ctrl+2 as in Nautilus (the Linux habit), not Finder's Cmd+1..4.
- The grid has no info pane: Quick Look (5.3) is its preview.
- A folder opened from the grid starts without a cursor (the first arrow puts it on the first
  cell); the columns put it on the first row when entering, because the next column shows it.
- Cells are at least 132 px wide, so a `P1234567.ORF` name fits at the smallest size.

**Tested by the author**
- On screen: switching columns ↔ grid with the selection kept, keys and clicks in the grid,
  zoom, touchpad and wheel scrolling, opening folders and going back: "all smooth", and the
  test suite passes on their machine. Step 4.4 closed, and with it phase 4's views.

**Open**
- The cell size is not remembered across sessions (a config entry, later).
- Keys pressed before the grid's first draw step one cell at a time (the row width is known at
  the draw): only the snapshot tool can do that.
- Thumbnails replace the icons in phase 5; names on one line for now (Finder uses two).

---

## 2026-10-26 — Selection (ROADMAP 4.3)

**Done**
- `views::Column` has a selection next to its cursor: a set of names plus an anchor, both kept by
  name like the cursor (they follow renames, lose deleted entries, and names that do not come
  back after a reload are dropped). Moving the cursor takes a `SelectMode`: replace (plain click,
  arrows), extend (Shift: from the anchor to the cursor), keep (Ctrl+arrows: cursor alone), toggle
  (Ctrl+click). Plus `select_all` (Ctrl+A), `collapse_selection` (Escape: back to the cursor's
  entry) and Ctrl+Space (toggle the cursor's entry, for non-contiguous selection from the
  keyboard). Plain Space is left free for Quick Look (5.3).
- The column invariant now reads "what column i has selected, when it is one entry": with several
  entries selected (or the cursor away from the selection) no column opens on the right and the
  info pane sums the selection up (count, folders and files, size of the files; folder sizes are
  not computed). The title shows "N of M selected".
- Drawing: selected rows are filled (primary in the focused column, quiet elsewhere); when the
  cursor is not the whole selection, a ring marks it.
- `nordend-snapshot --keys "Right,Shift+Down,Ctrl+a"` presses keys in the column view before the
  snapshot (xkb key names, Ctrl+/Shift+/Alt+ prefixes): offscreen checks of states that need
  input.
- 3 new test cases (77 in total): Shift ranges (grow, shrink back, Escape), Ctrl moves and
  toggles, Ctrl+A, plain Space ignored, toggling and ranges by row, selection across a rename and
  a deletion (inotify). Release, ASan, TSan pass (column tests 10 times in Release, 5 in TSan);
  tidy clean.

**Measured**: scrolling a 10 000-entry column at 2880x1620, 0.26 ms median with nothing selected,
0.52 ms with everything selected (docs/benchmarks.md).

**Decisions**
- A Shift range replaces the selection with anchor..cursor (Finder, Nautilus); Ctrl+click is the
  way to add to it.
- Selection lives in the focused column only in practice: clicking another column replaces its
  selection there; columns on the left keep theirs, which is the path to the focused one.
- No rubber-band (drag) selection: not in the ROADMAP; with the drag and drop of later phases.

**Tested by the author**
- On screen in the photo library: clicks with and without modifiers, keyboard ranges and toggles,
  Ctrl+A, Escape, the summary pane: "works by the book". Step 4.3 closed.

**Open**
- The summary counts what the listing holds; folder sizes would need a recursive walk (a worker
  job, later, if wanted).

---

## 2026-10-26 — Miller columns (ROADMAP 4.2)

**Done**
- `views::Column`: one folder as a virtualized list of icon, name and a chevron for folders,
  built from the 4.1 list (same scroller, same visible-rows drawing, same sniffing of visible
  entries). It has a cursor, kept by name: it follows its entry when rows move or the entry is
  renamed, is dropped when the entry goes, and can name an entry not loaded yet (pending: it
  lands when the entry arrives). Moving it glides the list just enough to keep it in view; a
  cursor that lands later jumps there, centered.
- `views::ColumnView`: Miller columns. One invariant does the work (`sync_after`): the column
  after column i always shows what column i's cursor is on (same folder: kept as is; another
  folder: a new column; a file or nothing: no column, the info pane shows the file). Keys and
  clicks only move cursors and focus. Up/Down, Page Up/Down, Home/End move the cursor (a folder
  opens at once in the next column); Right/Enter go into it; Left goes back one column (the
  column left behind stays open, without cursor), and from the first column opens the parent as
  a new first column, with the cursor on where we were (Backspace, Alt+Up, mouse back do the
  same). A click puts the cursor on a row (an empty area clears it).
- Resizing: drag a column's right edge (ew-resize cursor, the edge lights up), 140-800 px; a
  double click on the edge restores 260 px. A new column takes the width of the one it replaces,
  so a widened column stays wide while browsing.
- Horizontal scrolling: a second `ui::Scroller` for the row of columns, which glides by itself
  to show the focused column and what it opens. Touchpad (with inertia), tilt wheel and
  Shift+wheel scroll it by hand; a touchpad gesture locks to the axis it starts on and to the
  column it starts over, so a vertical swipe does not drift sideways. A parent column opened from
  the left slides in. Thin scrollbar at the bottom when the columns do not fit.
- Info pane, after the last column when its cursor is on a file: the file's icon (64 px), name,
  MIME type, size and date. It is the place the previews of phase 5 will take.
- `ui::Scroller::glide_to` and `destination()` (where a glide is heading: keeping a cursor in
  view while a key repeats must count from there, not from the current offset).
- `views::ListView` is gone: the columns replace it in the app and in `nordend-snapshot`
  (`--list` became `--columns DIR [--reveal PATH]`).
- 5 new test cases (74 in total): navigation with the arrows, Left from the first column, reveal,
  a folder renamed and then deleted under the cursor (inotify), `glide_to`. Release, ASan, TSan
  pass (column tests 10 times in Release, 5 in TSan); tidy clean.

**Measured**: scrolling a 10 000-entry last column with the whole view drawn, 0.19 ms median at
960x640, 0.23 ms at 2880x1620, as the list (docs/benchmarks.md).

**Decisions**
- Each column is its own DirectoryModel (its own watch and load), created when the cursor lands
  on a folder: holding Down through a hundred folders opens and cancels a hundred loads. Loads
  cancel cleanly and each costs well under a millisecond for ordinary folders; to measure on
  screen before adding any delay.
- No selection yet beyond the cursor (ROADMAP 4.3), and nothing opens files (6.1).

**Tested by the author**
- On screen: navigation, resizing, horizontal scrolling, info pane, and a folder created,
  renamed and removed from a terminal while shown: "everything works". Step 4.2 closed.

**Open**
- When the columns shrink (a cursor moved to a file in a left column), the horizontal offset is
  clamped to the new width at once instead of gliding: to judge on screen.
- The info pane shows the MIME type name (`image/x-olympus-orf`), not a readable description:
  shared-mime-info's comments live in the XML files, not parsed yet.

---

## 2026-10-26 — Virtualized scrolling list (ROADMAP 4.1)

**Done**
- `ui::Scroller`: scrolling physics with no clock of its own (time comes with input and
  frames, so tests replay it exactly). Wheel: 48 px per notch toward a target, gliding there
  (exponential approach, 50 ms time constant); notches during a glide add up. Touchpad: 1:1
  while the fingers move, then inertia from the release velocity (movement of the last 100 ms),
  decaying with a 330 ms time constant, stopping under 15 px/s or at an edge. Clamped to the
  content. Frames are requested only while a glide or inertia runs: idle stays at zero CPU.
- New module `views`. `views::ListView` shows a DirectoryModel: title (folder, item count,
  loading, error), column headers, rows of icon, name (middle ellipsis), size (SI units) and
  date ("2026-10-26 14:03", local), hover highlight, a thin scrollbar. Only the rows inside the
  viewport are drawn (`visible_rows`). Entries the name does not type are sniffed on a worker
  when they become visible (batches of 64, dropped when another folder opens): the "visible
  entries" half of ROADMAP 3.2. Double click on a folder opens it; Backspace, Alt+Up or the
  mouse back button go to the parent; arrows, Page Up/Down glide, Home/End jump.
- `nordend [DIR]` now opens DIR (default: home) in the list; `--test-scene` keeps the renderer
  scene. The 3.4 icon grid (`--icons`) is gone: the list replaces it.
- `nordend-snapshot --list DIR [--bench FRAMES]`: the list offscreen, and a scrolling benchmark
  (top to bottom at constant speed, glFinish after every frame). Also fixed: the first draft of
  the release velocity counted the first finger sample, overestimating by 20 % (caught by a
  test).
- ThreadSanitizer: Mesa's gallium GL thread reports races inside libgallium in every GL
  program (12 reports with the old test scene already). They are suppressed by a
  `__tsan_default_suppressions` entry for libgallium only; with it, the list benchmark and the
  tests report nothing in our threads.
- 6 new test cases (69 in total): wheel glide and accumulation, edges, inertia distance and
  stop, no coasting after a slow move or a pause, extent changes, size formatting, visible rows.
  Release, ASan, TSan pass; tidy clean.

**Measured** (offscreen, Release, glFinish per frame, 600 frames scrolling the whole list)

| List | Buffer | median | p95 | max |
|------|--------|-------:|----:|----:|
| 10 000 entries | 960x640 | 0.20 ms | 0.28 ms | 5.6 ms (first frame, glyph rasterization) |
| 10 000 entries | 2880x1620 (1920x1080 at 1.5) | 0.25 ms | 0.45 ms | 1.5 ms |
| 123 entries (photo folder) | 960x640 | 0.17 ms | 0.21 ms | 5.9 ms |

A 60 Hz frame has 16.7 ms: drawing the list takes about 1.5 % of it.

**Tested by the author**
- On screen: wheel, touchpad inertia, keys, opening folders: "the touch experience is
  magnificent", the keyboard handling "very smart". Step 4.1 closed. At the author's request the
  README gained a Features section, with scrolling as "Natural touch".

**Open**
- Text layouts are cached up to 8 192 and then the cache is cleared whole: fine at these numbers,
  to revisit (LRU) if long scrolls through huge folders show a hitch.

---

## 2026-10-26 — File-type icons (ROADMAP 3.4)

**Done**
- Icons are Tabler line icons, as in Noctalia (DESIGN: "Icone UI: Tabler"), drawn from an icon
  font and tinted by the palette. The font is found in the XDG data dirs: Nordend's own copy
  (`nordend/fonts/tabler-icons.ttf`, none yet) first, then Noctalia's
  (`noctalia/assets/fonts/noctalia-tabler.ttf`, the full set: 5 958 icons). Nothing is copied
  into the repository. Without a font Nordend runs without icons and says so in the log.
- Icons are looked up by glyph name in the font (`FT_Get_Name_Index`: the font keeps Tabler's
  names), so no codepoint table and no JSON parser.
- `FontSystem::add_font_file` (outside the fontconfig fallback chain: text never picks it),
  `glyph_by_name`, `glyph_layout` (one glyph with its bounding box centered in a size x size box:
  Tabler glyphs sit off-center in their em square). `ui::IconSet` finds the font, caches glyphs,
  draws by name; an unknown name draws "file".
- `fs::icon_name(db, entry)`, in order: kind (folder, folder-symlink, link-off for a dangling
  link, plug for devices/sockets/fifos); darktable `.xmp` sidecars (adjustments-horizontal:
  shared-mime-info has no type for them); types worth their own icon, matched with `is_a` so
  subtypes count (image/x-dcraw -> aperture for every camera RAW format, PDF, SVG, Markdown,
  SQLite, desktop files, source code and config formats -> file-code); then the freedesktop
  generic icon (`MimeDatabase::generic_icon`: the generic-icons file, else
  `<media>-x-generic`) mapped to Tabler (archives, office documents, spreadsheets,
  presentations, executables, fonts, disc images, images, video, audio, text). An empty file
  gets the icon of its name's type (its MIME type stays x-zerosize, as in GLib).
- `nordend --icons DIR`: the window shows DIR's entries in a grid, icon and name, live (the 3.3
  model), with entries the name does not type sniffed on a worker and redrawn. Not a view: no
  scrolling or selection (phase 4). `nordend-snapshot --icons DIR` draws the same offscreen.
- Fixed in `nordend-snapshot`: with a colors file (6th argument) the width, height and scale
  were ignored.
- 3 new test cases (63 in total): kinds, 21 file types on the system database, every icon name
  in use exists in the font (skipped without the font). Release, ASan, TSan pass; tidy clean.
- Checked offscreen at scale 1 and 1.5, default and Nord palettes: a sample folder with 28
  types, and `DATA/fotografia/liguria` (ORF, ORF.xmp, a subfolder).

**Tested by the author**
- `nordend --icons` on the photo folder and on the repository, live changes and a theme switch:
  "everything perfect, consistent and beautiful". Step 3.4 closed; phase 3 complete.

**Open**
- Proposal for ROADMAP 7.0 (other desktops, no Noctalia): ship a subset of Tabler (MIT) with
  Nordend, only the icons in use, in `nordend/fonts/tabler-icons.ttf`, listed in
  `THIRD_PARTY.md`. Needs the author's OK (copying third-party material).
- Special folders (home, Downloads, Pictures from xdg-user-dirs) could get their own icons in the
  views.

---

## 2026-10-26 — inotify watcher and directory model (ROADMAP 3.3)

**Done**
- `fs::DirectoryWatcher`: one inotify instance for every watched directory (the kernel caps
  instances per user, about 128, and Miller columns open several). Watch descriptors are shared
  when one directory is watched twice; events are delivered per directory, one batch per read,
  on the loop thread: created, deleted, moved_from/moved_to with the cookie, changed
  (close_write, attrib), directory_gone (delete_self, move_self, unmount), overflow.
- `fs::DirectoryModel`: what a view will show. `open()` watches first, then loads in chunks
  (3.1), so nothing that happens during the load is lost; changes seen meanwhile are re-checked
  when the load ends. Changed names are gathered for 30 ms, stat'ed together on a worker
  (`fs::read_entries`) and applied in one batch (`Listing::replace`: one erase pass, one merge):
  no I/O on the loop thread, and a burst is a few updates. Notifications (`ModelChange`) carry
  names, not indices: added, removed, updated, renamed (old, new) when moved_from/moved_to pair
  up, plus reset (open, error, reload) and loaded.
- Directory deleted or moved: the model empties with an error (ENOENT). Queue overflow: full
  reload. inotify watch limit reached (ENOSPC): the directory is still shown, without live
  updates, with a warning.
- `nordend-watch DIR` (not installed): loads a directory and prints changes live.
- 7 new test cases (60 in total): load and order, create / write / delete / mkdir, rename
  inside, moves out and in, a burst of 500 files, changes during the load (no loss, no
  duplicates), directory deleted, a directory that cannot be opened, two models sharing a watch.
  Ten Release runs without a failure (timing-based tests); ASan and TSan pass; tidy clean.

**Measured**
- 500 files created back to back: one notification. 200 files created by a shell loop
  (about 150 ms): five updates of 17-49 changes, one every 30 ms. 200 files removed with one
  `rm`: one update.

**Tested by the author** (`nordend-watch` on a test folder in `~`, steps one second apart)
- create -> `+`, rename -> `old -> new`, append -> `~`, mkdir -> `+`; 1000 files created by a
  fish loop: 32 updates of about 32 files, one every 30 ms, ending at 1002 entries; `rm file*`:
  one update of 1000 removals; moved out -> `-`; folder deleted -> error. Step 3.3 closed.
- A first attempt ran two watchers at once and pasted every command in one go: doubled,
  interleaved output, still correct. `nordend-watch` now lists names only for updates of up to
  10 changes and summarises bigger ones on one line.

---

## 2026-10-26 — MIME types (ROADMAP 3.2)

**Done**
- `fs::MimeDatabase`: our own reader of shared-mime-info's `globs2`, `magic` (binary format:
  indents, masks, word sizes, ranges), `aliases` and `subclasses`, from `$XDG_DATA_HOME/mime`
  and each `$XDG_DATA_DIRS/mime` (`__NOGLOBS__` / `__NOMAGIC__` honoured). No `mime.cache`, no
  library. Types are interned ids (`MimeId`); the database is immutable and shared by workers.
- Detection follows GLib's `g_content_type_guess` + xdgmime, rule for rule, so Nordend agrees
  with GTK apps and `gio`. Each rule below fixed a real disagreement found by comparing:
  - name first: a literal name wins; otherwise the longest matching suffix; full fnmatch patterns
    only without a suffix match; case-sensitive globs beat case-insensitive ones (`main.c` vs
    `*.C`); ties by weight, then pattern length, then file order (`*.json` -> application/json);
  - several types from the name, at any weight, mean the content decides (`*.py` with a
    `python3` shebang);
  - a magic match of priority >= 80 wins; a weaker one only breaks ties between name types,
    preferring the name type that is a subtype of it (`libEGL.so.1`: shared library, not
    executable);
  - text: no control byte but tab/LF/CR in the first 128 bytes, else GLib's looks_like_text;
  - empty regular files are `application/x-zerosize` whatever their name;
  - security: content that looks like a `.desktop` launcher in a file not named `*.desktop` is
    `text/plain`.
- The loader fills `Entry::mime` from kind and name only (no file opened); entries the name does
  not decide stay unknown and `detect()` reads their head (up to the magic extent, 18.7 KB here,
  capped at 64 KB) when a view needs them.
- `nordend-mime PATH...` (not installed) prints the detected types; `nordend-bench-dir` gained a
  "mime" column (types from names) and types entries in the async path.
- Suffix lookup made allocation-free (transparent hash) and limited to positions whose byte can
  start a suffix pattern: 5.9 -> 1.7 ms for 10k names.
- 8 new test cases (53 in total) on a synthetic two-directory database: globs, case, weights,
  `__NOGLOBS__`, aliases, subclasses, magic (children, mask, word size, range), detection order,
  loader types. Release, ASan, TSan pass; tidy clean.

**Measured**
- Agreement with `gio info -a standard::content-type`: **0 differences on about 4 750 files**
  (`/usr/bin`, `/usr/lib`, `/usr/lib/python3.14`, `/etc`, `/usr/include`, xkb symbols, fonts, a
  photo folder, and a sample of 387 files with 261 different extensions from `DATA`).
- Database load: 1.0 ms (1 231 globs, 507 magic sections).
- Types from names: 1.7 ms for 10k entries (warm, median of 20); 66 % of the generated folder is
  decided by name (the `.ORF.xmp` sidecars have no glob in shared-mime-info).
- By content, warm: 163 `.xmp` sidecars 7 ms; `/usr/bin` (1 475 files, nearly all without
  extension) 52 ms. This is why content detection is left to the views, for visible entries, on
  workers.

**Tested by the author**
- Tests green; `DATA/fotografia/liguria` (123 entries: ORF, ORF.xmp sidecars, a subfolder)
  compared file by file with `gio`: no difference. Step 3.2 closed.
- DESIGN updated with the author's OK: own parser of globs2 and magic, GLib's detection order.

---

## 2026-10-26 — Async directory loader (ROADMAP 3.1)

**Done**
- ROADMAP 2.6 (template PR to Noctalia) postponed to after 7.3: a builtin template makes sense for
  an installable app. The template keeps working from `void-noctalia`.
- `WorkerPool::submit_streaming`: work gets an `emit(value)`; values reach the loop thread in
  order, before `done`, with the same cancel / pool-gone rules. Both submit paths share `deliver`.
- New module `fs` (`nordend::fs`):
  - `Entry`: name (bytes as on disk), kind, `is_link`, size, mtime in ns, `hidden()`. A link takes
    its target's kind; a dangling link is `other`; an entry that vanishes during the read is skipped.
  - `read_directory`: `opendir`/`readdir` + `fstatat` per entry (a second one for links), chunks
    of 128 doubling up to 4096; cancellation checked every 64 entries and before every chunk.
  - `load_directory`: the same on a worker (priority visible), chunks and result on the loop thread.
  - Sorting: `natural_compare` (digit runs by value, ASCII case ignored, ties by bytes so the order
    is total), `SortOrder` (name / size / modified, descending, directories first and not reversed),
    `Listing`: each chunk sorted and merged (`inplace_merge`), `set_order` re-sorts.
    Known limit: no locale collation, accented letters sort after z.
- `nordend-bench-dir` (not installed): `--make N DIR` creates a camera-like folder (ORF, ORF.xmp
  sidecars, JPG, subfolders); a run measures readdir alone, readdir + stat, sort by name, and the
  async path to the first merged chunk and to the complete sorted list. Run 1 apart (may be cold),
  min / median / max over the rest.
- 12 new test cases (45 in total). Release, ASan, TSan pass (bench too); tidy clean.

**Measured** (warm cache, Release, 8 workers, 20 runs, median ms)

| Directory | Entries | readdir | + stat | sort | 1st chunk | complete |
|-----------|--------:|--------:|-------:|-----:|----------:|---------:|
| generated, tmpfs | 10 000 | 2.08 | 15.44 | 3.61 | 0.52 | 16.93 |
| `/usr/lib`, btrfs on NVMe | 1 862 | 0.51 | 4.49 | 0.49 | 0.77 | 5.19 |
| `/usr/bin`, btrfs on NVMe | 1 493 | 0.40 | 2.89 | 0.31 | 0.79 | 3.26 |
| `DATA/fotografia/vero`, ext4 on SSD | 327 | 0.13 | 0.52 | 0.07 | 0.40 | 0.75 |

- DESIGN target "10k folder: first frame < 50 ms, full list in background": the first chunk is
  ready in about 0.5 ms and the whole sorted list in about 17 ms, warm. stat is most of the
  cost (about 1.3 us per entry, more for links: `/usr/lib`); the sort is about 3.6 ms for 10k.
- `/usr/bin` run 1: 19 ms for readdir + stat against 2.9 ms afterwards: a cold inode cache costs
  much more than the work itself.

**Tested by the author** (10k generated files on the SATA SSD, ext4)
- Warm, median of 20: readdir 3.69, + stat 18.01, sort 3.47, 1st chunk 0.80, complete 19.51 ms.
- Cold (after drop_caches), run 1: + stat 79.09 ms. The tool then read synchronously before the
  async path, so the async columns were already warm: the bench now runs the async path first.
  Rerun cold: **1st chunk 1.72 ms, complete 81.27 ms** (warm median 0.75 / 19.59 ms). Disk
  latency stays off the first frame.
- Natural order in `--list` checked ("Session 2" before "Session 10", IMG_2, IMG_5, ... IMG_11).
- Results collected in `docs/benchmarks.md`, summary in the README (author's request).
- Step 3.1 closed.

---

## 2026-10-26 — Noctalia theme (ROADMAP 2.5)

**Done**
- Noctalia template `nordend` (in `void-noctalia/config/noctalia/templates/nordend`, user
  template entry in its `config.toml`): `mode` plus a `[colors]` table written by a `for` loop over
  every Noctalia token (`name = "#rrggbb"`), output `~/.config/nordend/colors.toml`. Nordend reads
  the roles it knows and ignores the rest, so the template never has to change when Nordend uses
  a new role: good for the upstream PR (2.6). Checked with `noctalia theme <image> -r in:out`: 79
  lines, 48 Material tokens + hover + terminal tokens, parsed by Nordend with no problem.
- How Noctalia writes outputs (5.3.0, `template_engine.cpp`, `renderFile`): only when the content
  changed, in place (`std::ofstream`, truncate + write), no temp file + rename.
- `theme::Palette`: 33 roles in Noctalia's names, plus dark/light. Defaults = Noctalia's own
  built-in "Noctalia" palette, dark, expanded the way Noctalia does it (values dumped with a
  scratch build of its `fixed_palette.cpp`; listed in `THIRD_PARTY.md`). `parse_palette` /
  `load_palette`: missing roles keep the default and are listed in one line; bad values
  (`#rrggbb`/`#rrggbbaa` only) are reported where they are; extra tokens are ignored.
- `theme::Theme`: loads at startup, reloads on change. A missing file means the default palette;
  a file that does not parse keeps the palette in use (no flash of default colors).
- `core::FileWatcher`: inotify on the parent directory (created if missing), so a file that does
  not exist yet, rename-replacement and removal are seen. `IN_CLOSE_WRITE`, not `IN_MODIFY`
  (which fires after the truncation, before the content). Events are coalesced: one reload 50 ms
  after the last event. A queue overflow counts as a change.
- `core::read_text_file`, shared by config and palette loading.
- The window clears to `surface`; test scene, button and status lines use palette roles.
  `nordend-snapshot` takes an optional colors file (default palette otherwise, so snapshots stay
  reproducible); both the default and a generated palette checked offscreen.
- 10 new test cases (33 in total): palette parsing, reload rules, watcher (coalescing, other
  files, rename, removal then rewrite, missing directory). Release, ASan, TSan pass; tidy clean.

**Tested by the author**
- Tests green. Template deployed, `noctalia msg config-reload` + `templates-apply` write
  `~/.config/nordend/colors.toml` (Nord). Palette changes in Noctalia reach the open window at
  once (seven reloads in one session).
- Broken file at startup: warning with line/column, default palette. With the window open:
  `templates-apply` restores Nord; a broken file keeps the current palette; removal gives the
  default palette; `templates-apply` again brings Nord back. Step 2.5 closed.
- `void-noctalia`: template and config entry committed there.

---

## 2026-10-26 — Config (ROADMAP 2.4)

**Done**
- `core::load_config` / `parse_config` (toml++ 3.4, Void package `tomlplusplus-devel`, linked as
  its shared library and included only in `config.cpp`). Path: `$XDG_CONFIG_HOME/nordend/config.toml`,
  else `~/.config/nordend/config.toml` (a relative XDG value is ignored, as the spec says).
- Reading never fails: missing file = defaults; syntax error = the whole file ignored; unknown
  key or section, wrong type, empty string or out-of-range value = reported, that key keeps its
  default, the rest applies. Every problem is one line `file:line:column: what; using X`, sorted
  in file order (toml++ tables iterate by key, so problems are collected and sorted).
- First keys, only things Nordend already uses: `font.family` (fontconfig pattern, default
  `sans-serif`), `pointer.double_click_ms` (100-2000, default 400), `pointer.double_click_distance`
  (0-50 logical px, default 4). The Seat constants became `Seat::set_multi_click()`.
- Command line: `--config FILE`, `--check-config` (problems on stderr, verdict on stdout, status 1
  if any problem; no Wayland connection), unknown options exit with status 2 and a usage text.
  Problems are also logged as warnings at startup.
- `docs/config.example.toml`: every key with its default; a unit test checks it parses clean and
  matches the built-in defaults, so it cannot drift.
- 12 new test cases (23 in total). Release, ASan and TSan pass; tidy and format clean.
- GCC 14 `-Wnull-dereference` fires inside libstdc++ for `std::string(istreambuf_iterator...)`:
  the file is read with a sized `read()` instead.

**Tested by the author**
- Tests green; `--check-config` on a missing file (status 0), the example (ok, 0) and a file with a
  second `[pointer]` table (toml++: "cannot redefine existing table", whole file ignored, 1).
- In the window: `family = "serif"` picks DejaVu Serif, `double_click_ms = 1500` turns two slow
  clicks into a double click; no warnings in the log. Step 2.4 closed.

---

## 2026-10-26 — Event loop and worker pool (ROADMAP 2.3)

**Done**
- `core::EventLoop`: one `poll()` over fd sources, timers (timerfd, one-shot or repeating), and
  `post()` from any thread (mutex-guarded queue + eventfd). Sources can be added/removed from
  inside callbacks (removal is deferred to the next iteration; a source removed earlier in the
  same dispatch is skipped). `FdOptions::before_poll` / `notify_always` carry libwayland's
  prepare_read / read_events / cancel_read protocol, now inside `Display::attach()`.
  `FdOptions` lives at namespace scope: GCC rejects a nested struct with default member
  initializers as a default argument of the enclosing class.
- `core::WorkerPool`: fixed threads (default half the hardware threads, at least 2: 8 here),
  three FIFO queues by priority (visible, nearby, prefetch), `CancelToken`; results are posted to
  the loop and delivered only if neither the job was cancelled nor the pool destroyed. Destruction
  drops queued jobs and joins running ones.
- `main.cpp`: temporary loop removed. SIGINT/SIGTERM blocked before any thread exists (so no
  worker can receive them), signalfd is a loop source; Window gained a close handler; Seat
  `attach()`es its key repeat timer.
- First unit tests (doctest, Void package `doctest-devel`: `doctest` alone ships only the
  license): 11 cases, 5043 assertions. Loop: post order from another thread, timers, removal from a
  callback, sources added from a callback, before_poll/notify_always. Pool: threads of work and
  delivery, priority order, cancel while queued / while running, destruction with 100 queued jobs,
  2000 jobs across all threads delivered exactly once. A use-after-free in a test (detached thread
  touching a destroyed blocker) was caught in review before the first run.
- Results: Release and ASan pass; ThreadSanitizer 5 runs out of 5 with no warning.
- ROADMAP: new step 7.0, compositor compatibility (cursor fallback, client-side decorations,
  checklist on Umbriel, niri, KDE, GNOME), after the author asked about niri.

**Tested by the author**
- The app behaves as before on the new loop: keys, pointer, Ctrl+Q, close. Step 2.3 closed.

**Open**
- Run on the author's niri VM: postponed by the author, to do before ROADMAP 7.0.

---

## 2026-10-26 — Pointer (ROADMAP 2.2)

**Done**
- `wl_seat` bound at v8 for `axis_value120`. `Seat` gets a `wl_pointer` when the seat has one:
  enter/leave/motion/button delivered at once as `PointerEvent`s (logical surface coordinates,
  modifiers); scroll axes, axis source, axis_stop and value120 gathered until `wl_pointer.frame`
  and delivered as one scroll event (surface pixels + wheel notches + touchpad flag + stop flag
  for future kinetic scrolling).
- Click counting: same button, within 400 ms and 4 px (Wayland shares no double-click setting;
  configurable in 2.4).
- Cursor shapes through `cursor-shape-v1` (bound v1; Umbriel offers v2), set again on every
  enter as the protocol requires. Its XML references `zwp_tablet_tool_v2`, so tablet-v2 glue is
  generated too. The listener fills `axis_relative_direction` (v9) and `warp` (v11) with null:
  libwayland 1.26's headers know them, but they are never sent to a v8 client.
- Test scene: a button with hover color + hand cursor and a click counter, and a status line
  with the last press (button, click count, position) or scroll.
- Verified by Claude: Release/ASan builds clean, tidy clean, no-display path.

**Tested by the author**
- Hover color + hand cursor, left/middle/right presses, multi-click counting (slow clicks or a
  moved pointer restart at 1), wheel: one notch = 15 px and value120 = 1.00 per notch.
  Step 2.2 closed.
- Click counts are unbounded (x10 on rapid clicking): consumers map 1/2/3 to their actions.
- Twice two presses arrived 13 ms apart (179.772 -> 179.785, 180.624 -> 180.637): faster than a
  human double click. Likely switch chatter in the mouse, not Nordend; if it shows up as
  accidental double-clicks in the views, consider a small debounce (< 30 ms) on presses.

---

## 2026-10-26 — Keyboard (ROADMAP 2.1)

**Done**
- `Display` binds the first `wl_seat` (v7, Umbriel offers v9). `Seat` (ui) gets a `wl_keyboard`
  when the seat has one, compiles the compositor's keymap (fd mapped `MAP_PRIVATE`, as required
  since seat v7) with xkbcommon, tracks modifiers, and turns key presses into `KeyEvent`s:
  keysym, UTF-8 text, Ctrl/Shift/Alt/Super, repeat flag. Control characters are not text.
- Dead keys / compose via `xkb_compose` with the locale's table (LC_ALL, LC_CTYPE, LANG).
- Key repeat from `repeat_info` (rate, delay) through a `timerfd`, polled by the temporary loop;
  at most 2 repeats per wake-up so a stalled loop does not burst-type; stops on release and on
  focus loss.
- Test scene shows the last key; Ctrl+Q quits (first keyboard command).
- Verified by Claude: Release/ASan builds clean, tidy clean, no-display path.

**Tested by the author** (Umbriel, layout 'Italian', repeat 25/s after 600 ms)
- è é ò ç à ° ù § + * from the Italian keys, Ctrl+Shift+A without text, arrows/F-keys/Escape
  without text. Repeat measured in the log: first repeat 600 ms after the press, then every
  40 ms (25/s), stops on release. Step 2.1 closed.

---

## 2026-10-26 — Text (ROADMAP 1.5)

**Done**
- `FontSystem` (ui): fontconfig fallback chain for a family (default `sans-serif`, like Noctalia:
  DejaVu Sans here, 184 fallbacks), text split into runs by font coverage, harfbuzz shaping per
  run with the whole text as context, FreeType rasterization (light hinting, grayscale AA) at the
  physical pixel size. Marks, ZWJ, variation selectors, skin-tone modifiers and tags stay in the
  font of the previous character. Emoji-presentation characters (or followed by VS16) prefer a
  color font: fontconfig ranks a monochrome symbol font above Noto Color Emoji, which gave
  grey emoji and a tofu skin-tone modifier before the fix.
- Own UTF-8 decoder (U+FFFD per invalid byte, same policy as harfbuzz) for itemization.
- Truncation at whole clusters: `Ellipsis::end` and `Ellipsis::middle` (Finder-style, keeps the
  extension of a file name).
- Layout cache (8192 entries, cleared when full). Color emoji strikes (CBDT, 109 px) are
  downscaled on the CPU with an area filter.
- Renderer: second pipeline for glyphs (textured instanced quads, coverage R8 + color RGBA8
  atlases 2048x2048, shelf packing, 1 px padding; when an atlas is full, pending glyphs are drawn
  and the cache starts over). Box/glyph batches flush on switch to keep paint order.
- Test scene: sizes 11-32, accents (precomposed and decomposed), emoji with ZWJ family and skin
  tone, CJK (Noto Sans CJK installed by the author), invalid UTF-8, end/middle truncation.
- LeakSanitizer: fontconfig keeps 320 bytes of global state after the first FcFontSort, constant
  with 1 or 5 calls and freed only by FcFini (standalone repro, fontconfig 2.17.1). Suppressed via
  `__lsan_default_suppressions` compiled into sanitizer builds only; FcFini is not called because
  it would break any other fontconfig user in the process.
- Checked by Claude on snapshots at 1, 1.25 (ASan), 1.5 (ASan), 2 (ASan): all samples correct,
  no sanitizer report.
- DESIGN: text stack is harfbuzz + FreeType + fontconfig, no pango/cairo.

**Tested by the author**
- Release and ASan on screen: all samples correct; ASan exit 0, only the fontconfig suppression
  used. Startup to font + GL ready: 38 ms (debug log timestamps). Step 1.5 closed: phase 1 done.

**Open**
- Not done yet: bidirectional reordering (RTL), subpixel glyph positioning, font family from
  config (ROADMAP 2.4).

---

## 2026-10-26 — Drawing primitives (ROADMAP 1.4)

**Done**
- `Renderer` (ui): batched, instanced quads; one shader evaluates the signed distance to a
  rounded box with per-corner radii in physical pixels. 1-pixel antialiasing from coverage,
  inside borders from an inner offset, soft shadows from a Gaussian falloff of the distance
  (erf approximation; exact on straight edges, close at corners). Premultiplied alpha. Up to
  4096 instances per draw call; the buffer is orphaned each flush.
- Logical-pixel API (`Rect`, `Corners`, `Color`, `BoxStyle`); box edges and border widths snap to
  whole physical pixels (a 1 px border is never thinner than one physical pixel).
- Clip stack via scissor (axis-aligned; rounded clipping not needed yet).
- `Window` owns a `Renderer` and calls a draw handler each frame; the temporary
  `NORDEND_SCALE_TEST` pattern is gone.
- Test scene (`src/app/test_scene.cpp`): solid and fractional rects, radii, per-corner radii, pill,
  borders (1, 2, 4 px, border-only), shadows (sigma 4/12/24), translucent overlap, nested clips,
  physical-pixel hairlines.
- `nordend-snapshot`: renders the test scene offscreen through a surfaceless EGL context into an
  FBO and writes a PPM. Lets Claude check rendering without touching the author's screen.
- Checked by Claude on snapshots at scale 1, 1.25 (ASan), 1.5, 2 (ASan): shapes, AA, borders and
  hairlines crisp; no sanitizer report. Found and fixed a paint-order bug in the scene (a wide
  shadow painted over the neighbouring card).

**Tested by the author**
- Release and ASan on screen, with resizing: everything works, exit 0, no sanitizer report.
  Step 1.4 closed.
- Side finding: switching Noctalia to light does not recolor open foot windows. Not an override:
  Noctalia rewrites `~/.config/foot/themes/noctalia` (light palette, in `[colors-dark]`), but foot
  reads its config only at startup; its runtime switch (SIGUSR1/2) only toggles between the
  already-loaded `[colors-dark]`/`[colors-light]`. New foot windows get the new colors. Nordend
  must do better: live reload of `colors.toml` (ROADMAP 2.5).

---

## 2026-10-26 — Fractional scaling (ROADMAP 1.3)

**Done**
- Umbriel's globals listed with a scratch registry dump: it offers `wp_fractional_scale_manager_v1`,
  `wp_viewporter`, `wp_cursor_shape_manager_v1` v2, `zwp_text_input_manager_v3`, `wl_compositor`
  v5 (so no `preferred_buffer_scale`), among others. Author's monitor: DP-3, 2560x1440@59.95,
  scale 1.
- `Display` binds viewporter and fractional-scale (optional). `Window` keeps the scale as
  numerator/120, renders a physical-size buffer (logical x scale, rounded half away from zero)
  and sets the viewport destination to the logical size on every frame.
- Temporary `NORDEND_SCALE_TEST=1`: 1-physical-pixel line pattern to check that the buffer maps
  1:1 onto the screen. Removed when ROADMAP 1.4 brings a real test scene.

**Tested by the author** (Umbriel `[output.DP-3] scale = ...`, `NORDEND_SCALE_TEST=1`)
- 1.25: 2048x1152 logical -> 2560x1440 buffer fullscreen; 1.5: 837x878 -> 1256x1317 (1255.5 rounded
  half away from zero); 2.0: 624x638 -> 1248x1276. Lines crisp, no moiré. Step 1.3 closed.
- Interactive resize logs frames ~16.7 ms apart: one frame per refresh at 60 Hz, as designed.
- A shimmer of the 1-px line pattern while resizing from a left corner: the pattern is anchored to
  the moving left edge; an optical effect of the test pattern, re-check with real content in 1.4.
- Umbriel config (void-noctalia + deployed): `[appearance.title_bar] mode = "on"` for every window;
  the Nordend-only `title_bar = "forced"` rule removed as redundant.

**Open**
- No integer-scale fallback (`wl_output.scale` / `preferred_buffer_scale`) for compositors without
  fractional-scale: those render at scale 1. Add it if Nordend ever targets such a compositor.

---

## 2026-10-26 — EGL rendering and frame pacing (ROADMAP 1.2)

**Done**
- `EglContext`: platform display from the wl_display, opaque RGB888 config, OpenGL ES 3.0
  context (ES 3 for instancing and R8 textures later; DESIGN updated).
- `Window` renders with `wl_egl_window` + EGL surface; the shm buffer and the `wl_shm` binding
  are gone.
- Frame pacing: `eglSwapInterval(0)` so swaps never block the loop; at most one frame in flight,
  the next one waits for the frame callback; frames only when dirty (configure or
  `request_redraw`). Configure acks are applied by the next frame, so interactive resize runs at
  display rate.
- EGL attribute tables use `// clang-format off`: clang-format cannot lay out key/value tables.
- Verified by Claude: Release and ASan builds without warnings, tidy/format clean, no-display path.

**Tested by the author**
- "Everything works, no lag": interactive resize now smooth. Step 1.2 closed.
- GL: AMD Radeon RX 6650 XT (radeonsi, navi23, ACO), OpenGL ES 3.2, Mesa 26.2.5, EGL 1.5.
- Startup to GL context ready: 30 ms (from the debug log timestamps; not yet a proper benchmark).

**Open**
- A hidden window gets no frame callbacks, so a configure arriving while hidden is acked but
  committed only when it becomes visible again. Fine for now; revisit if Umbriel complains.

---

## 2026-10-26 — First Wayland window (ROADMAP 1.1, in progress)

**Done**
- Module layout as in quark++: `src/<module>/include/nordend/<module>/`, one static library per
  module. `core`: stderr logger, level from `$NORDEND_LOG`. `ui`: `Display` (connection, registry,
  globals bound at capped versions), `Window` (xdg-shell toplevel, server-side decoration request,
  configure/resize, close), temporary `ShmBuffer` for a solid background until EGL (1.2).
- wayland-scanner generates xdg-shell and xdg-decoration glue at build time.
- `WlPtr<T>`: RAII for proxies. The scanner's `*_destroy` helpers are `static inline`; used as
  template arguments they gave the owning types internal linkage (`-Wsubobject-linkage`), so the
  deleters are out-of-line overloads in `wl_ptr.cpp`.
- Temporary event loop in `main.cpp`: libwayland prepare_read/poll protocol + signalfd, so
  Ctrl+C/SIGTERM exit through every destructor.
- Verified by Claude: build without warnings, clang-tidy and clang-format clean, no-display error
  path (exit 1), SIGTERM path (exit 0).

**Mistake**
- A test meant to run without a display unset `WAYLAND_DISPLAY`; libwayland falls back to
  `wayland-0`, so a window opened on the author's screen (closed with SIGTERM). Rule added to
  CLAUDE.md: use `WAYLAND_DISPLAY=nordend-test-none`.

**Tested by the author on Umbriel**
- Window, server-side decorations, resize, close button: OK.
- No title bar by default: Umbriel is a scrolling tiler; `Mod+W` (`column-toggle-tabbed` in the
  author's Umbriel config) shows the tab with the "Nordend" title. Expected, not a bug.

- ASan/UBSan build (after installing `libsanitizer-devel`): maximize, fullscreen, interactive
  resize as a floating window with a forced title bar, close button: no sanitizer report, exit 0.
  Step 1.1 closed.
- Umbriel config (in void-noctalia): window rule `match.app_id = "^nordend$"`, `title_bar = "forced"`
  for testing; works.

**Measured: resize lag**
- The author saw lag while interactively resizing (Firefox does not lag). Cost of one
  `ShmBuffer` at 2560x1440 (memfd + ftruncate + mmap + fill + munmap, 50 runs, scratch benchmark):
  **14.1 ms Release, 41.5 ms ASan -O0**. A new buffer is made for every configure during a resize,
  with no frame pacing, so in the ASan build that is ~24 fps at best.
- Not fixing the shm path, which is temporary: ROADMAP 1.2 replaces it with EGL
  (`wl_egl_window_resize` + GPU clear) and frame callbacks. Re-measure resize there.

---

## 2026-10-26 — CMake skeleton (ROADMAP 0.1, 0.3)

**Done**
- DESIGN approved by the author.
- `CMakeLists.txt`: C++20, Release by default, `compile_commands.json`, `-Werror` with a strict
  warning set (conversion, sign, old-style casts, null deref, ...), `NORDEND_SANITIZER` and
  `NORDEND_CLANG_TIDY` options. wayland-client, wayland-egl, egl, glesv2 and xkbcommon found via
  pkg-config (not linked yet).
- `src/app/main.cpp`: exits 0, answers `--version`.
- Verified: Release build with no warnings, exit 0, `--version`, clang-format clean, clang-tidy clean.

**Open**
- Sanitizer build fails to link: `libasan` / `libubsan` runtimes not installed. Needed before
  ROADMAP 1.1 (package `libsanitizer-devel`, to be verified).

---

## 2026-10-26 — Project kickoff

**Done**
- Surveyed the installed stack of Noctalia (wayland-client, EGL/GLESv2, harfbuzz/pango, toml++,
  Luau, fzy, wuffs, libwebp, libjxl; MIT) and Umbriel (wlroots 0.20, Lua 5.4; MIT).
- Drafted `docs/DESIGN.md`; created `docs/ROADMAP.md`, `docs/buglog.md`, this devlog, `README.md`
  and `.gitignore`.
- Initialized git (`main`, no remote), MIT license, `.editorconfig`; copied the quark++ style
  (`.clang-format`, `.clang-tidy`, `.clangd`, `scripts/format.sh`) with includes regrouped for `nordend/`.
- Toolchain: clang-format / clang-tidy 21.1.8 installed (`clang-tools-extra`); `.clang-format` parses.
  The default Void mirror (Helsinki, `repo-default`) timed out on HTTPS while ping and port 80 worked:
  switched to `repo-de` via `/etc/xbps.d/00-repository-main.conf`.

**Decisions**
- C++20, CMake, stack aligned with Noctalia.
- Finder-style column view (Miller columns) + grid.
- Server-side decorations.
- `nordend` color template proposed upstream to Noctalia as a PR.
- Future scripting in Luau.
- External editor (helix) moved to the end: not a must-have.
- Languages: code, comments, commits, README, buglog and devlog in English; DESIGN and ROADMAP in Italian.
- Claude is credited in the README as copilot, not listed as a commit co-author. `CLAUDE.md` stays
  out of the repository.
- Nordend's code is written from scratch in C++; copying from Noctalia/Umbriel only case by case,
  always announced to the author first and tracked in `THIRD_PARTY.md`.
- GitHub: private `pankaspe/nordend-fm`; repo-local noreply email (account email privacy).

**Open**
- DESIGN approval (ROADMAP 0.1).
