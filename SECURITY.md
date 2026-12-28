# Security

## Reporting a vulnerability

Please report it privately with [Report a vulnerability](https://github.com/0rgl/nordend/security/advisories/new) on the Security tab. Do not open a public issue for it.

Say which version you use (`nordend --version`), what an attacker could do and how to reproduce it. A sample file helps, but remove anything private from it first.

The advisory is published together with the release that has the fix. It credits you unless you ask otherwise.

## Supported versions

Only the latest release gets security fixes.

## In scope

- A file that breaks out of the `nordend-preview` cage or runs code in Nordend itself.
- An archive that writes outside the folder it is extracted to.
- A file name, or a link swapped in during a copy or move, that makes Nordend delete, overwrite or move the wrong file.
- A program that starts without you asking for it.
- A network share, a phone or a D-Bus message that causes any of these.
- A password that leaks.
