#!/bin/zsh
# Builds the OBS plugin. The mod comes from `python3 scripts/build-mod.py macos`, which runs in Docker.
set -euo pipefail
song_root="${0:A:h:h}"
cd "$song_root"
: ${DEPENDENCY_ROOT:="$song_root/tools/pinned"}
python3 scripts/fetch-dependencies.py mac --destination "$DEPENDENCY_ROOT"
export OBS_SDK="${OBS_SDK:-$DEPENDENCY_ROOT/obs-sdk}"
export SIMDE_INCLUDE="${SIMDE_INCLUDE:-$DEPENDENCY_ROOT/simde}"
zsh scripts/build-obs-plugin.sh
