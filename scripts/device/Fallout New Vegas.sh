#!/bin/sh
# Ports-menu entry: runs fnv/play.sh, detached from the frontend when fnv/target.conf says how (play.sh stops the
# frontend, which would otherwise take this script and the game down with it); then this returns at once.
D=$(dirname "$(readlink -f "$0")")/fnv
. "$D/target.conf" || exit 1
[ -n "$T_DETACH_RESET" ] && eval "$T_DETACH_RESET" 2>/dev/null
if [ -n "$T_DETACH" ]; then eval "$T_DETACH sh \"\$D/play.sh\""; else exec sh "$D/play.sh"; fi
