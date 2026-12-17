#!/bin/sh
# Refreshes po/: nordend.pot from the texts marked in the sources (tr, trc, trn, trf, trnf,
# translatable) and from the desktop entry, then every language's .po merged with it. Run it after
# adding or changing a text the user sees; CI fails when nordend.pot is out of date.
set -eu
cd "$(dirname "$0")/.."

git ls-files 'src/*.cpp' 'src/*.hpp' | grep -v '^src/tools/' >po/.sources
xgettext --from-code=UTF-8 --language=C++ --add-comments=TRANSLATORS: --sort-by-file \
    --package-name=Nordend --msgid-bugs-address=https://github.com/0rgl/nordend/issues \
    --keyword= --keyword=tr --keyword=trc:1c,2 --keyword=trn:1,2 --keyword=translatable \
    --keyword=trf --flag=trf:1:c++-format \
    --keyword=trnf:1,2 --flag=trnf:1:c++-format --flag=trnf:2:c++-format \
    --files-from=po/.sources --output=po/nordend.pot
rm po/.sources
xgettext --join-existing --language=Desktop --package-name=Nordend \
    --msgid-bugs-address=https://github.com/0rgl/nordend/issues \
    --output=po/nordend.pot data/nordend.desktop

for po in po/*.po; do
    [ -e "$po" ] || continue
    msgmerge --quiet --update --backup=none --previous "$po" po/nordend.pot
done
