# Contributing to Nordend

Thanks for looking at Nordend. It is young and changing fast, and it is built with a clear idea
of what it should be: native, light, fast and safe. This page says how to help without wasting
your time.

## Before you write code

- **Bug reports are always welcome.** Open an issue with what you did, what you expected, what
  happened, and the output of `nordend --about`.
- **Security problems: report them privately**, see [SECURITY.md](SECURITY.md).
- **Small fixes: send a pull request.** A typo, a crash, a wrong result, a build problem on your
  system.
- **Features are welcome too: open an issue first.** Say what you would like and how you would
  do it, so we can agree on the shape before you write it. That way your pull request has a
  clear path to being merged, with you as the author of the commit and your name in the devlog
  and the release notes. Issues marked **good first issue** are a good place to start.
- **The core steps on the roadmap need an agreed shape first**: the file picker, the preview
  engines and the formats they read, the sandbox, plugins, network shares. These parts have to
  fit together, so we settle the design in the issue before any code is written, and then a pull
  request is welcome. An idea or a reference branch that shaped the work is credited, even when
  none of its code is merged.

## What fits Nordend

- **No toolkit, no GLib.** Nordend talks to Wayland, EGL and GLES itself. A new library is a
  decision of its own, discussed in an issue.
- **Open file formats are read by Nordend's own code**, in its caged preview engine (seccomp and
  landlock), never in the main process.
- **Plugins will be Luau only**, caged, for things outside Nordend (a local model, a service, a
  mount tool). There is no C++ plugin interface.
- **Idle means idle**: no CPU when nothing moves, and memory measured, not guessed.
- **Settings live in `config.toml`**, which Nordend never writes. A new key goes into the key
  table (`src/core/include/nordend/core/config_keys.hpp`) with its default and hint, into
  `docs/config.example.toml` and into the reader in `src/core/src/config.cpp`; the compiler then
  points at each `switch` that has to handle it, in the settings overlay and the panel's labels.
  The panel saves its changes in `settings.toml` beside `config.toml`.

## A pull request

- One change per pull request, as small as it can be.
- Name the pull request and its commits after
  [Conventional Commits](https://www.conventionalcommits.org/): `fix(trash): keep the selection on
  the chosen file`. The types are `feat`, `fix`, `perf`, `refactor`, `docs`, `test`, `build`, `ci`
  and `chore`. The part in parentheses is optional. If you are not sure, the maintainer will fix
  the title.
- Code: C++23 (what GCC 14 and clang support), the existing style. Run `clang-format -i` on the files you touch.
- Tests: add or change them with the code (`tests/`, doctest).
- The CI builds every pull request with GCC and clang (`-Werror`), runs the tests, and runs them
  again under AddressSanitizer and UBSan. A green CI means it builds and passes the tests;
  every pull request is still read and tried by hand before it is merged, changed or declined.
- To run the same checks at home:

  ```sh
  clang-format --dry-run --Werror $(git ls-files 'src/*.cpp' 'src/*.hpp' 'tests/*.cpp' 'tests/*.hpp')
  cmake -B build -G Ninja && cmake --build build && build/tests/nordend-tests
  cmake -B build-asan -G Ninja -DCMAKE_BUILD_TYPE=Debug -DNORDEND_SANITIZER=address,undefined
  cmake --build build-asan && build-asan/tests/nordend-tests
  ```

- Docs that ship with Nordend (`README.md`, `docs/`) and the packaging are kept by the
  maintainer: leave them out of your pull request unless it is about them.

## Texts and translations

- Every text Nordend's windows show goes through gettext (`nordend/core/i18n.hpp`):
  `core::tr("Paste")`, `core::trf("Copied {} files", n)` in place of `std::format`, and
  `core::trnf("{} file", "{} files", n, n)` for a count. A whole sentence is one text, so a
  translation can change its order. Logs, `--help` and other programs' output stay English.
- Code that runs in the preview helper only marks a text with `core::translatable(...)`: the
  helper never reads the catalogs, and Nordend translates the text where it shows it.
- After adding or changing a text, run `scripts/update-po.sh`: it refreshes `po/nordend.pot` and
  every language's `.po`. The CI checks that the template is up to date.
- A new language: `msginit --locale=xx_XX.UTF-8 --input=po/nordend.pot --output-file=po/xx.po`,
  then its code in `po/LINGUAS`. The build checks every catalog with `msgfmt --check`.

## License

By contributing you agree that your contribution is licensed under the MIT license, as Nordend
is.
