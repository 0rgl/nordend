---
layout: default
description: Nordend is a native file manager for Wayland, written in C++ without GTK, Qt or GLib.
---

<section class="hero">
  <img src="{{ '/assets/img/nordend.svg' | relative_url }}" alt="" width="88" height="88">
  <h1>Nordend</h1>
  <p class="lead">A native file manager for Wayland, quick to start and careful with your files.</p>
  <div class="buttons">
    <a class="button primary" href="{{ site.repo }}#install">Install {{ site.data.release.version }}</a>
    <a class="button" href="{{ '/features/' | relative_url }}">See what it does</a>
    <a class="button" href="{{ site.repo }}">Source on GitHub</a>
  </div>
  <div class="install">
    <pre><code>curl -fsSL https://0rgl.github.io/nordend/setup | sh</code></pre>
    <p>One command for most distributions. It shows what it runs and asks before it uses <code>sudo</code>. <a href="{{ site.repo }}/blob/main/scripts/nordend-setup">Read the script</a> first if you like.</p>
  </div>
</section>

<figure class="shot">
  <picture>
    <source media="(prefers-reduced-motion: reduce)" srcset="{{ '/assets/shots/split-csv.webp' | relative_url }}">
    <img src="{{ '/assets/shots/tour.webp' | relative_url }}" width="1400" height="838" alt="A tour of Nordend: the details table, columns, the thumbnail grid, Quick Look on a photo and on Markdown, split view, the context menu, the command palette, Find Files and Go to Path">
  </picture>
  <figcaption>Nordend in thirteen screenshots. All of them are on the <a href="{{ '/screenshots/' | relative_url }}">screenshots</a> page.</figcaption>
</figure>

## What Nordend is

Nordend is a file manager written from scratch for Wayland. It talks to the compositor directly and draws everything itself with OpenGL ES, so it does not need GTK, Qt or GLib. The first frame appears in about 26 ms, and the whole program uses about 21 MB of memory. When you are not using it, it does nothing.

It suits people with a lot of files: photographers with folders of raw photos, developers in source trees, and anyone who would rather use the keyboard. It picks up your desktop's colours by itself and can also be the Open and Save dialog of other applications.

<div class="stats">
  <div class="stat"><b>26 ms</b><span>to the first frame</span></div>
  <div class="stat"><b>6 ms</b><span>to list 10 000 files</span></div>
  <div class="stat"><b>2×</b><span>faster copies than <code>cp</code></span></div>
  <div class="stat"><b>21 MB</b><span>of memory at start</span></div>
  <div class="stat"><b>0 %</b><span>CPU while idle</span></div>
</div>

<p class="note">Measured on a Ryzen 7 9800X3D with an NVMe disk. Every number and its method are in the <a href="{{ site.repo }}/blob/main/docs/benchmarks.md">benchmarks</a>.</p>

## How it is made

<div class="grid">
  <div class="card">
    <h3>Light first</h3>
    <p>A new feature goes in only if it does not make Nordend slower or heavier. Nordend draws nothing while the screen stays the same, and gives memory back to the system when a job is done.</p>
  </div>
  <div class="card">
    <h3>Careful with files</h3>
    <p>Nordend asks before it overwrites a file, and a half-copied file never shows up under its real name. Files from outside are read by a separate, locked-down helper.</p>
  </div>
  <div class="card">
    <h3>Private</h3>
    <p>Nordend uses the network only for the shares you open. It collects no telemetry, does not check for updates and needs no account.</p>
  </div>
  <div class="card">
    <h3>Keyboard and mouse</h3>
    <p>Common actions have shortcuts, the palette (<kbd>Ctrl</kbd>+<kbd>K</kbd>) has every command, and <kbd>F1</kbd> lists them all. The mouse, drag and drop and the context menu work as in other file managers.</p>
  </div>
  <div class="card">
    <h3>Your desktop's colours</h3>
    <p>Colours come live from your GTK theme (Noctalia, Stylix, matugen, your own <code>gtk.css</code>) or from GNOME and Plasma. It runs on Hyprland, Niri, GNOME, Plasma and other Wayland desktops.</p>
  </div>
  <div class="card">
    <h3>Open source</h3>
    <p>Nordend is MIT licensed. CI tests every change on several distributions and under sanitizers, and every parser of untrusted data is fuzzed.</p>
  </div>
</div>

## Get it

Paste this into a terminal and press Enter at the menu:

```sh
curl -fsSL https://0rgl.github.io/nordend/setup | sh
```

On Fedora 44 and 45, Debian 13, Ubuntu 26.04 and 26.10, Arch and openSUSE Tumbleweed it installs Nordend's package, and new versions come with your system's updates. On other systems with apt, dnf, pacman, zypper or xbps it builds the latest release from source. Run the same line again to change the settings or uninstall Nordend.

Nordend is also in nixpkgs (unstable channels), and there is a template for Void Linux and a flake for Nix. The steps for each distribution are in the [install guide]({{ site.repo }}#install).
