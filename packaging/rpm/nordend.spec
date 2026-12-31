# Nordend's RPM spec for Fedora and openSUSE. Build it with:
#   spectool -g -C ~/rpmbuild/SOURCES packaging/rpm/nordend.spec
#   sudo dnf builddep packaging/rpm/nordend.spec
#   rpmbuild -ba packaging/rpm/nordend.spec
# On openSUSE, zypper source-install --build-deps-only or osc build in place of dnf builddep.
# --without check skips the tests. .github/workflows/rpm.yml builds it from every commit, on the
# Fedora releases it lists; Packit (.packit.yaml) builds each published release in the COPR
# project 0rgl0/nordend (https://copr.fedorainfracloud.org/coprs/0rgl0/nordend/). The Open Build
# Service builds it for openSUSE Tumbleweed in home:0rgl:nordend.
#
# Looked after by 0rgl (https://github.com/0rgl): for questions or problems with the RPM, open
# an issue and mention @0rgl.

%bcond check 1

%if 0%{?suse_version}
%global __builder ninja
%global _vpath_builddir build
%endif

Name:           nordend
Version:        0.22.2
Release:        1%{?dist}
Summary:        Native Wayland file manager

# MIT: Nordend, fzy, Tabler Icons, Noctalia palette, Luciole adaptations; MIT OR Apache-2.0: wuffs
License:        MIT AND (MIT OR Apache-2.0)
URL:            https://github.com/0rgl/nordend
Source0:        %{url}/archive/v%{version}/%{name}-%{version}.tar.gz

# See THIRD_PARTY.md; not packaged in Fedora or openSUSE, no upstream switch for system copies.
Provides:       bundled(wuffs) = 0.4.0~alpha.12
Provides:       bundled(fzy) = 1.1
Provides:       bundled(tabler-icons-fonts) = 3.50.0

BuildRequires:  gcc
BuildRequires:  gcc-c++
BuildRequires:  cmake
BuildRequires:  pkgconfig
BuildRequires:  desktop-file-utils
%if 0%{?suse_version}
BuildRequires:  ninja
BuildRequires:  gettext-tools
BuildRequires:  hicolor-icon-theme
BuildRequires:  Mesa-libGLESv3-devel
%else
BuildRequires:  ninja-build
BuildRequires:  gettext
%endif
BuildRequires:  pkgconfig(wayland-client)
BuildRequires:  pkgconfig(wayland-egl)
BuildRequires:  pkgconfig(wayland-cursor)
BuildRequires:  pkgconfig(wayland-scanner)
BuildRequires:  pkgconfig(wayland-protocols)
BuildRequires:  pkgconfig(egl)
BuildRequires:  pkgconfig(glesv2)
BuildRequires:  pkgconfig(xkbcommon)
BuildRequires:  pkgconfig(harfbuzz)
BuildRequires:  pkgconfig(freetype2)
BuildRequires:  pkgconfig(fontconfig)
BuildRequires:  pkgconfig(tomlplusplus)
BuildRequires:  pkgconfig(libwebp)
BuildRequires:  pkgconfig(libwebpdemux)
BuildRequires:  pkgconfig(libjxl)
BuildRequires:  pkgconfig(libheif) >= 1.21
BuildRequires:  pkgconfig(libpcre2-8)
BuildRequires:  pkgconfig(zlib)
%if %{with check}
BuildRequires:  cmake(doctest)
BuildRequires:  pkgconfig(shared-mime-info)
%if 0%{?suse_version}
BuildRequires:  dbus-1-daemon
BuildRequires:  Mesa-dri
BuildRequires:  Mesa-libEGL1
BuildRequires:  dejavu-fonts
BuildRequires:  adwaita-icon-theme
# heif_test decodes AVIF photos
BuildRequires:  libheif-dav1d
%else
BuildRequires:  dbus-daemon
BuildRequires:  mesa-dri-drivers
BuildRequires:  mesa-libEGL
BuildRequires:  dejavu-sans-fonts
# renderer_runs_test draws with the monospace typeface
BuildRequires:  dejavu-sans-mono-fonts
BuildRequires:  adwaita-cursor-theme
%endif
%endif

Requires:       shared-mime-info
Requires:       hicolor-icon-theme
Recommends:     %{name}-heif%{?_isa} = %{version}-%{release}
Recommends:     udisks2
Recommends:     xdg-desktop-portal
# Network shares, phones and cameras
Suggests:       gvfs-fuse
%if 0%{?suse_version}
Suggests:       gvfs-backends
Suggests:       gvfs-backend-samba
Suggests:       gvfs-backend-gphoto
%else
Suggests:       gvfs-smb
Suggests:       gvfs-mtp
Suggests:       gvfs-gphoto2
%endif

%description
Nordend is a native file manager for Wayland, written in C++23 on Wayland and
OpenGL ES, without GTK or Qt. Previews are decoded by a sandboxed helper
process.

The package also ships nordend-portal, a file chooser backend for
xdg-desktop-portal (enabled per user with nordend --set-file-chooser) that also
serves org.freedesktop.FileManager1 once a user runs
nordend --set-file-manager.

%package        heif
Summary:        HEIC and AVIF photos in Nordend
Requires:       %{name}%{?_isa} = %{version}-%{release}
%if 0%{?suse_version}
Recommends:     libheif-dav1d
%else
# The HEVC decoder HEIC needs, from RPM Fusion
Recommends:     libheif-freeworld
%endif

%description    heif
The sandboxed helper process that reads HEIC and AVIF photos for Nordend.

%prep
%autosetup -n nordend-%{version} -p1
cp -p third_party/wuffs/LICENSE-MIT wuffs-LICENSE-MIT
cp -p third_party/wuffs/LICENSE-APACHE wuffs-LICENSE-APACHE
cp -p third_party/fzy/LICENSE fzy-LICENSE
cp -p third_party/tabler-icons/LICENSE tabler-icons-LICENSE

%build
# openSUSE's %%cmake_build runs where %%cmake left it, so both stay in %%build.
%cmake %{!?suse_version:-G Ninja} \
    -DBUILD_SHARED_LIBS=OFF \
    -DNORDEND_WERROR=OFF \
    -DNORDEND_INSTALL_SETUP=OFF \
    -DNORDEND_BUILD_TESTS=%{?with_check:ON}%{!?with_check:OFF}
%if %{with check}
%cmake_build
%else
%cmake_build %{!?suse_version:--target} nordend nordend-preview nordend-heif nordend-portal
%endif

%install
%cmake_install
%find_lang %{name}

%check
desktop-file-validate %{buildroot}%{_datadir}/applications/nordend.desktop
%if %{with check}
test -x %{_vpath_builddir}/tests/nordend-tests
%ctest
%endif

%files -f %{name}.lang
%license LICENSE
%license wuffs-LICENSE-MIT wuffs-LICENSE-APACHE fzy-LICENSE tabler-icons-LICENSE
%doc README.md CHANGELOG.md THIRD_PARTY.md docs/config.example.toml
%{_bindir}/nordend
%dir %{_libexecdir}/nordend
%{_libexecdir}/nordend/nordend-portal
%{_libexecdir}/nordend/nordend-preview
%{_datadir}/nordend/
%exclude %{_datadir}/nordend/engines/heif.toml
%{_datadir}/applications/nordend.desktop
%{_datadir}/icons/hicolor/scalable/apps/nordend.svg
%dir %{_datadir}/xdg-desktop-portal
%dir %{_datadir}/xdg-desktop-portal/portals
%{_datadir}/xdg-desktop-portal/portals/nordend.portal
%dir %{_datadir}/dbus-1
%dir %{_datadir}/dbus-1/services
%{_datadir}/dbus-1/services/org.freedesktop.impl.portal.desktop.nordend.service
# The folders CMakeLists.txt installs the completions to.
%{_datadir}/bash-completion/completions/nordend.bash
%if 0%{?suse_version}
%dir %{_datadir}/fish
%dir %{_datadir}/fish/vendor_completions.d
%endif
%{_datadir}/fish/vendor_completions.d/nordend.fish
%{_datadir}/zsh/site-functions/_nordend

%files heif
%license LICENSE
%{_libexecdir}/nordend/nordend-heif
%{_datadir}/nordend/engines/heif.toml

%changelog
* Thu Dec 31 2026 0rgl <30941756+0rgl@users.noreply.github.com> - 0.22.2-1
- Newer files on NFS and Samba shares survive a move; very deep folders no
  longer crash with musl

* Thu Dec 31 2026 0rgl <30941756+0rgl@users.noreply.github.com> - 0.22.1-1
- Photos in the colours of their ICC profile; the openSUSE package builds
  again

* Thu Dec 31 2026 0rgl <30941756+0rgl@users.noreply.github.com> - 0.22.0-1
- HEIC and AVIF photos, in the new nordend-heif package; TTF and OTF fonts
  in Quick Look; Extract Here on several archives; a click on a
  notification opens the folder with the result

* Tue Dec 29 2026 0rgl <30941756+0rgl@users.noreply.github.com> - 0.21.1-1
- Commands in the trash, the question about a taken name and a drag act
  only on the files that were chosen; nordend-setup keeps the installed
  files when the disk is full

* Tue Dec 29 2026 0rgl <30941756+0rgl@users.noreply.github.com> - 0.21.0-1
- Ctrl+Z brings replaced files back, and an undo that was stopped can be
  finished; large folders load faster; folders open while files are
  dragged over them; each previewed file is read by its own process

* Mon Dec 28 2026 0rgl <30941756+0rgl@users.noreply.github.com> - 0.20.0-1
- Network shares (Samba, SFTP, FTP, WebDAV) and phones in the sidebar,
  through gvfs; Delete on a share asks first; a file is not replaced
  through its short name on FAT

* Sat Dec 26 2026 0rgl <30941756+0rgl@users.noreply.github.com> - 0.19.5-1
- Files written to gvfs and kio-fuse folders are checked; a trashed .xmp
  stays with its own photo; a link does not replace the file it leads
  to; archives with extremely deep folders are refused; shares that stop
  answering no longer block jobs, the file chooser or the sidebar

* Thu Dec 24 2026 0rgl <30941756+0rgl@users.noreply.github.com> - 0.19.2-1
- File commands act only on the file shown in Quick Look; a dropped move
  no longer lets the other program delete the originals; Replace writes
  the new file to the disk first; a disk in use cannot be ejected; nine
  smaller fixes

* Wed Dec 23 2026 0rgl <30941756+0rgl@users.noreply.github.com> - 0.19.1-1
- Files no longer lost when moved between two paths to the same folder,
  changed during a move, trashed while Empty Trash is asking, or edited
  after opening from an archive; only copies to and from phones and
  gvfs or kio-fuse folders; an option to open every tab in split view

* Wed Dec 23 2026 0rgl <30941756+0rgl@users.noreply.github.com> - 0.19.0-1
- A cancelled move of a folder to another disk no longer loses files;
  Find Files results as a folder; LUKS disks in the sidebar; names that
  FAT, exFAT and NTFS refuse are changed; swapped folders not followed;
  a tab bar that scrolls; alternating row colours

* Tue Dec 22 2026 0rgl <30941756+0rgl@users.noreply.github.com> - 0.18.0-1
- A settings panel over a settings.toml overlay; Set Default Application
  from Open With; recovery from GPU resets and a software rendering mode;
  texture sizes checked before upload; less memory in Quick Look;
  archives on NFS, NTFS-3G and FUSE; the new texts translated

* Fri Dec 18 2026 0rgl <30941756+0rgl@users.noreply.github.com> - 0.17.1-1
- Globs in Find Files; video thumbnails from the shared cache; Udisks and
  systemd mounts reconnect after the system bus comes back; oversized
  FileManager1 calls refused; preview helpers non-dumpable

* Thu Dec 17 2026 0rgl <30941756+0rgl@users.noreply.github.com> - 0.17.0-1
- Nordend's own D-Bus client instead of sdbus-c++; --activate focuses the
  running window; systemd .mount network shares guarded like fstab ones;
  copies onto rclone mounts under the final name; C++23 with GCC 14

* Mon Dec 14 2026 0rgl <30941756+0rgl@users.noreply.github.com> - 0.16.7-1
- Thumbnails made before 0.16.6 no longer flash stretched in Quick Look

* Mon Dec 14 2026 0rgl <30941756+0rgl@users.noreply.github.com> - 0.16.6-1
- Quick Look switches pictures without a stretched thumbnail or a blank
  frame

* Sun Dec 13 2026 0rgl <30941756+0rgl@users.noreply.github.com> - 0.16.5-1
- Documents, Markdown and PDF metadata in Quick Look; copy and open the shown
  file from Quick Look; Ctrl+Alt+N for an empty file; a split view button

* Thu Dec 10 2026 0rgl <30941756+0rgl@users.noreply.github.com> - 0.16.0-1
- Split view; pause and per-job cancel of transfers; quitting asks while a
  transfer runs; programs start without blocking the window

* Wed Dec 09 2026 0rgl <30941756+0rgl@users.noreply.github.com> - 0.15.1-1
- Builds and runs on musl; programs, preview helpers and the file picker start
  with only the descriptors they are given

* Wed Dec 09 2026 0rgl <30941756+0rgl@users.noreply.github.com> - 0.15.0-1
- A share that stops answering no longer freezes the window; nothing is written
  under an fstab mount point with nothing mounted; Shift+Delete and moves leave
  disks mounted inside a folder alone; a copy ends when its disk has it;
  scrollbars fade out; [syntax] sets the code colours

* Sun Dec 06 2026 0rgl <30941756+0rgl@users.noreply.github.com> - 0.14.2-1
- The sidebar's Devices section is Drives, with the file system in it; Go to
  Link Target in the menu of a symbolic link

* Sun Dec 06 2026 0rgl <30941756+0rgl@users.noreply.github.com> - 0.14.1-1
- New File in a filtered file chooser can be named; the Disk Usage buttons show
  their whole labels; nordend-setup checks for msgfmt; the spec builds on
  openSUSE Tumbleweed

* Thu Dec 03 2026 0rgl <30941756+0rgl@users.noreply.github.com> - 0.14.0-1
- Built-in Disk Usage analyzer (Treemap + GPU GLES3 Sunburst)
- Parallel getdents64 folder measurement with SSD/HDD storage detection (6.1x faster)
- Automatic SaveFile format filter extension matching, switching and appending
- Sidebar used-space bars, bind-mount filtering, x-gvfs-* hints, hidden mount-root
  lost+found and expanded FUSE classification

* Wed Dec 02 2026 0rgl <30941756+0rgl@users.noreply.github.com> - 0.13.7-1
- Compound .tar.* extensions treated as one everywhere names are edited or
  numbered; Enter on an unchanged name with several selected gives it to
  the others; each rename field tracks its own outcome; darktable sidecars
  indexed once per folder (20 000 photos in 60 ms) and taken only for
  regular files; Unicode case folding in plan_one_name(); Compress and
  Create Link hidden in read-only folders

* Tue Dec 01 2026 0rgl <30941756+0rgl@users.noreply.github.com> - 0.13.6-1
- F2 with several entries selected gives them one name in place, numbered
  only where extensions repeat; the batch rename card is Batch Rename and
  Shift+F2; a band leaves the cursor where it ended; programs link only
  the libraries they use

* Tue Dec 01 2026 0rgl <30941756+0rgl@users.noreply.github.com> - 0.13.5-1
- Pictures and text dropped from other programs saved as files; several
  entries renamed at once (find and replace, regular expressions,
  numbering); Ctrl+Z keeps what was done while undoing; F2 changes only
  the case of a name on FAT and exFAT

* Mon Nov 30 2026 0rgl <30941756+0rgl@users.noreply.github.com> - 0.13.0-1
- Nordend in Polish, German, French, Spanish, Portuguese, Italian, Swedish
  and Russian; shortcuts on non-Latin layouts; the menu's Paste for files
  copied in another window

* Sun Nov 29 2026 0rgl <30941756+0rgl@users.noreply.github.com> - 0.12.0-1
- Typing the start of a name moves the cursor to it; a view and a sort order remembered for
  each folder, off by default ([view] per_folder); places and disks moved and hidden from the
  sidebar's menu

* Sun Nov 29 2026 0rgl <30941756+0rgl@users.noreply.github.com> - 0.11.0-1
- 21 MiB less video memory per window; the compositor told which part of each frame changed;
  copies of large files leave the page cache as they found it and end when the data is on the
  disk; pictures premultiplied on the workers; text layouts looked up without allocating

* Sat Nov 28 2026 0rgl <30941756+0rgl@users.noreply.github.com> - 0.10.3-1
- Thumbnails of large files made at most two at a time, while the picture shown in Quick Look
  never waits for them; a thumbnail that scrolls out of view stops being made, even mid-picture

* Fri Nov 27 2026 0rgl <30941756+0rgl@users.noreply.github.com> - 0.10.2-1
- Names sorted in the locale's alphabetical order; thumbnails removed with their files, and kept
  out of the cache for removable disks and folders named in config.toml; two inotify instances
  per window instead of 13; two windows keep each other's changes in state.toml; safety fixes
  for programs from archives, restoring from another disk's trash and the preview helper's cage

* Thu Nov 26 2026 0rgl <30941756+0rgl@users.noreply.github.com> - 0.10.1-1
- Alt with a drop asks to Move, Copy or Link Here; a click on the folder shown last opens the
  path field; the sidebar's places and disks ordered and hidden from config.toml; safety fixes
  for the preview helper's answers, copied setuid programs, the state files' permissions and
  archive links; the repository moved to github.com/0rgl/nordend-fm

* Mon Nov 23 2026 pankaspe <7622507+pankaspe@users.noreply.github.com> - 0.10.0-1
- Create Link in the menu; a folder tree under the sidebar's places; Ctrl+L to type a path;
  Ctrl+S to select by pattern; the file chooser takes the selected files when the cursor's file
  went away

* Fri Nov 20 2026 pankaspe <7622507+pankaspe@users.noreply.github.com> - 0.9.5-1
- Scripts of your own in the context menu; Ctrl+Shift+I and Ctrl+Shift+T; completions for
  bash, zsh and fish; access times left alone; a disk not powered off says why

* Fri Nov 20 2026 pankaspe <7622507+pankaspe@users.noreply.github.com> - 0.9.1-1
- AppImages run; Find Files ranks names first and takes terms; text fields copy, cut and
  select; pasting into a folder reached through a link

* Mon Nov 16 2026 pankaspe <7622507+pankaspe@users.noreply.github.com> - 0.9.0-1
- Archives: zip, tar and tar.gz browsed, extracted and made; .iso images mounted

* Sun Nov 15 2026 0rgl <30941756+0rgl@users.noreply.github.com> - 0.8.1-1
- First RPM packaging of Nordend
