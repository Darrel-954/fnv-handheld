#!/bin/sh
# Ports-menu entry for Skyrim: runs skyrim/play.sh, detached from the frontend when skyrim/target.conf says how (play.sh
# stops the frontend, which would otherwise take this script and the game down with it); then this returns at once.
D=$(dirname "$(readlink -f "$0")")/skyrim
. "$D/target.conf" || exit 1
[ -n "$T_DETACH_RESET" ] && eval "$T_DETACH_RESET" 2>/dev/null
[ -z "$T_DETACH" ] && exec sh "$D/play.sh"
eval "$T_DETACH sh \"\$D/play.sh\"" 2>/dev/null && exit 0
# T_DETACH failed (a user unit needs a user systemd manager, which exists only during a login session): the fallback
[ -n "$T_DETACH_FALLBACK_RESET" ] && eval "$T_DETACH_FALLBACK_RESET" 2>/dev/null
[ -n "$T_DETACH_FALLBACK" ] && eval "$T_DETACH_FALLBACK sh \"\$D/play.sh\"" 2>/dev/null && exit 0
# neither could start it (no systemd or sudo, e.g. ZyperOS, whose launcher already gives the port its own session):
# run it here (issue #2)
exec sh "$D/play.sh"
