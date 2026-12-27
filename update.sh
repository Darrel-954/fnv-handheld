#!/usr/bin/env bash
# Linux shortcut for setup/update.sh (pull the latest changes and rebuild, reusing your saved choices).
exec bash "$(cd "$(dirname "$0")" && pwd)/setup/update.sh" "$@"
