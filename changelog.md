---
layout: default
title: Changelog
description: Every Nordend release, newest first.
---

# Changelog

Every release of Nordend, newest first. Downloads and release notes are on [GitHub]({{ site.repo }}/releases).

{% capture changelog %}{% include changelog.md %}{% endcapture %}
{{ changelog | markdownify }}
