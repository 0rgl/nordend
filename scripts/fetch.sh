#!/bin/sh
# fetch.sh <Nordend checkout> <tag> <date>: takes the changelog, the charts, the setup script and
# the release number from a Nordend checkout, so the site never keeps copies of its own.
set -eu
src=$1
tag=$2
date=$3
site=$(cd "$(dirname "$0")/.." && pwd)
blob="https://github.com/0rgl/nordend/blob/$tag"

mkdir -p "$site/_includes" "$site/_data" "$site/assets/img"
sed -n '/^| Version/,$p' "$src/CHANGELOG.md" |
    sed -E "s#\]\((docs/|CHANGELOG\.md|README\.md|packaging/|scripts/)#](${blob}/\1#g" \
        >"$site/_includes/changelog.md"
for image in "$src"/docs/images/chart-*.svg "$src/data/nordend.svg"; do
    cp "$image" "$site/assets/img/"
done
# The script of 0.21.0 cannot be piped into sh: until the next release, the branch has its own copy.
[ "$tag" = v0.21.0 ] || cp "$src/scripts/nordend-setup" "$site/setup"
printf 'tag: "%s"\nversion: "%s"\ndate: "%s"\n' "$tag" "${tag#v}" "$date" >"$site/_data/release.yml"
