#!/usr/bin/env bash
# The profile symlink atomically identifies both JSON and the prepared shell plan.
set -euo pipefail
here=$(readlink -f -- "$0"); here=${here%/*}
config=${XDG_CONFIG_HOME:+$XDG_CONFIG_HOME/cachyborne}
profile=${config:-$here/local/config}/game_profile.json
if [[ -L $profile ]]; then
    prepared=$(readlink -- "$profile")
    plan=${prepared%/*}/launch.sh
    if [[ -f $plan ]]; then
        source "$plan"
        exit 1
    fi
fi
# Legacy JSON, diagnostics or an unconfigured installation.
exec python3 "$here/launcher/cachyborne.py" launch "$@"
