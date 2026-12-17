# Nordend's website

The source of [0rgl.github.io/nordend](https://0rgl.github.io/nordend/), the website of
[Nordend](https://github.com/0rgl/nordend), a native file manager for Wayland. It lives on the
`site` branch of Nordend's repository.

Jekyll builds it in GitHub Actions (`.github/workflows/pages.yml` on `main`) when a release is
published, by hand, and daily. The changelog, the charts and the release number come from the
latest Nordend release at build time (`scripts/fetch.sh`), so they are never copied here by hand.
The screenshots are in `assets/shots`.

To build it locally:

```sh
git clone --depth 1 --branch v0.16.7 https://github.com/0rgl/nordend release
sh scripts/fetch.sh release v0.16.7 2026-12-14
bundle install
bundle exec jekyll serve
```

The site loads no fonts, scripts or analytics from other servers.
