#!/bin/sh
# Checks that Build-Depends in packaging/debian/nordend.dsc matches packaging/debian/control.
set -eu
cd "$(dirname "$0")/.."

extract_build_depends() {
    awk '
        BEGIN { in_field = 0; out = "" }
        /^#/ { next }
        /^$/ { if (in_field) exit }
        /^Build-Depends:/ {
            in_field = 1
            sub(/^Build-Depends:[ \t]*/, "")
            out = $0
            next
        }
        in_field && /^[ \t]/ {
            out = out " " $0
            next
        }
        in_field { exit }
        END {
            gsub(/[ \t\r\n]+/, " ", out)
            sub(/^ /, "", out)
            sub(/ $/, "", out)
            print out
        }
    ' "$1"
}

control_deps="$(extract_build_depends packaging/debian/control)"
dsc_deps="$(extract_build_depends packaging/debian/nordend.dsc)"

if [ -z "$control_deps" ] || [ -z "$dsc_deps" ]; then
    echo "check-debian-dsc: Build-Depends missing in control or nordend.dsc" >&2
    exit 1
fi

if [ "$control_deps" != "$dsc_deps" ]; then
    echo "check-debian-dsc: Build-Depends mismatch between packaging/debian/control and packaging/debian/nordend.dsc" >&2
    echo "  control: $control_deps" >&2
    echo "  dsc:     $dsc_deps" >&2
    exit 1
fi
