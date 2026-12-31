---
layout: default
title: Security
description: How Nordend keeps your files and your system safe.
---

# Security

A file manager opens everything you download, receive or plug in. Nordend is built on the assumption that some of those files are broken or hostile, and that a bug in a parser must not reach the rest of your system.

## Untrusted files stay in a cage

Nordend never parses a file from outside in its main process. Photos, raw files, text, documents and archives are read by `nordend-preview`, a small helper that Nordend locks down before giving it any data:

- **seccomp** allows only the system calls the helper needs. It cannot open files, and it cannot make memory executable.
- **landlock** closes the file system, and resource limits cap its memory.
- Each file is read by a process of its own. It receives that one file, already open, returns pixels or text in sealed memory, and ends. It cannot see other files or fake their previews.

HEIC and AVIF photos are read by `nordend-heif`, a second helper in the same cage. It is a package of its own on most distributions, so you can remove it.

If a file crashes the helper, you lose that one preview. Nordend keeps running.

## Our own readers, fuzzed

TIFF, DNG, the raw camera containers, lossless JPEG, ICC colour profiles, archives, text, documents, Markdown and PDF are read by Nordend's own code. Each reader runs under libFuzzer whenever it changes and again before the release that ships the change, and every real finding becomes a test. PNG, JPEG and GIF are decoded by [wuffs](https://github.com/google/wuffs), a library whose language rules out out-of-bounds reads and writes. Fonts are read by FreeType, inside the cage.

## Your files are never overwritten

- Renames use `RENAME_NOREPLACE`, so an existing file is never replaced, not even one that appeared a moment ago.
- Copies are written under a hidden name and appear only when complete. A cancelled copy leaves nothing behind.
- Moving between disks deletes the original only after the copy is safely on the disk.
- With Replace, a copy is written to the disk before the old file goes to the trash, and Ctrl+Z brings the old file back. Network shares and some other places have no trash, so the old file is deleted there, and the question says so.
- Replace is refused when a link leads to the file it would replace.
- Files restored from the trash together never replace each other.
- A file that changes while it is being moved to another disk stays where it was.
- While Quick Look is open, file commands act only on the file it shows.
- A disk that a file operation uses cannot be unmounted, locked or ejected from Nordend.
- Nordend does not write to phones and cameras or delete files on them. It only copies files from them.
- Files are copied to and from gvfs and kio-fuse folders, never moved, because a failed write there can look like a finished one.
- Delete on a network share asks first, because a share has no trash.
- Before a move deletes a file from a network share, Nordend asks the server whether another computer has changed it.
- Files written to gvfs or kio-fuse folders are checked afterwards. Nordend names the ones that did not arrive or could not be checked.
- Extracting an archive can never write outside the folder you chose, and archive bombs are asked about first.
- An archive with more than 256 levels of folders, or with a file list over 256 MB, is not opened.
- A zip whose entries share the same bytes is refused.

## Nothing runs or connects by surprise

- <kbd>Enter</kbd> on a script opens it as text. A program that may not run yet is asked about first.
- Files copied from WebDAV, Samba and FTP shares are not marked as programs.
- Nordend makes no network connections of its own: no telemetry, no update checks. gvfs connects to a network share when you open it.
- A share's password goes to gvfs only. Nordend does not save or log it, and gvfs saves it only if you tick "Remember password".
- An unknown certificate or SSH key has to be accepted with a click. Enter refuses it.

## Checked on every change

The test suite runs in CI on Fedora, Debian, Ubuntu, Arch, openSUSE, Void, Alpine (musl) and Nix, with GCC and clang, under AddressSanitizer and UndefinedBehaviorSanitizer. ThreadSanitizer and clang-tidy run before every merge, and the fuzzers before every release.

