#!/bin/sh
set -eu

script=$0
while [ -L "$script" ]; do
    script_dir=$(CDPATH= cd -P "$(/usr/bin/dirname "$script")" && pwd)
    link=$(/usr/bin/readlink "$script")
    case "$link" in
        /*) script=$link ;;
        *) script=$script_dir/$link ;;
    esac
done
repo=$(CDPATH= cd -P "$(/usr/bin/dirname "$script")/.." && pwd)

exec "$repo/build/seed/tinfold" run "$repo/compiler/src/main.tin" -- "$@"
