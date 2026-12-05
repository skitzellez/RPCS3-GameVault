#!/bin/bash
# Copyright (c) 2026 Skitzelles - part of Game Vault, https://github.com/skitzellez/xbox-game-vault
# RPCS3 for Game Vault TEST build on the home server (incremental, no shader-share key, no LTO), packed + signed here.
# usage: uwp/package/local_build.sh <version e.g. 0.1.35.1662> [branch]   (push the branch first)
set -e
V=$1; BR=${2:-gv-ps3-share}
SSH="ssh -i $HOME/.ssh/homeserver_ed25519 -o IdentitiesOnly=yes gamerdad@192.168.1.95"
R=$(cd "$(dirname "$0")/../.." && pwd)
/c/Users/GamerDad/AppData/Local/Programs/Python/Python312/python.exe $HOME/.claude/tools/wake_homeserver.py >/dev/null 2>&1 || true
$SSH "~/rpcs3build/build.sh $BR > ~/rpcs3build/last.log 2>&1; tail -3 ~/rpcs3build/last.log" | tee /dev/stderr | grep -q "BUILD OK"
rm -rf "$R/dist/layout-local-$V"; mkdir -p "$R/dist/layout-local-$V"
$SSH "cd ~/rpcs3build/appx-layout && tar cf - ." | tar xf - -C "$R/dist/layout-local-$V"
powershell -NoProfile -ExecutionPolicy Bypass -File "$(cygpath -w "$R/uwp/package/pack_gamevault.ps1")" "local-$V" "$V"
