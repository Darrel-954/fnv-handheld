#!/bin/sh
# EmulationStation ports entry: hands off to play.sh in its own unit (it stops EmulationStation, which would otherwise
# take this script down with it), so this returns at once.
systemctl reset-failed fnv-play.service 2>/dev/null
D=$(dirname "$(readlink -f "$0")")/fnv
systemd-run --unit=fnv-play --collect sh "$D/play.sh"
