# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Yuri Fernandes
# Read by the other scripts: where things are. Each can be set beforehand.

APP="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PS5_WORKER="$(dirname "$APP")"
ID=PPSA99078
HOMEBREW=/data/homebrew
SCRATCH=/data/ps5-node/tmp

export PS5_WORKER
export PS5_PAYLOAD_SDK="${PS5_PAYLOAD_SDK:-$PS5_WORKER/vendor/sdk-dl/ps5-payload-sdk}"
# The ps5-node-port repository, with its kit built.
PS5_NODE_PORT="${PS5_NODE_PORT:-$(dirname "$PS5_WORKER")/ps5-node-port}"
# The app template, fetched by template.sh.
TEMPLATE="${TEMPLATE:-$APP/.template}"

# For the scripts that talk to the console.
need_console() {
  if [ -z "${PS5_HOST:-}" ] && [ -f "$PS5_WORKER/.env" ]; then
    set -a; . "$PS5_WORKER/.env"; set +a
  fi
  : "${PS5_HOST:?set it here or in .env at the root of the repository}"
  export PS5_HOST
}
# The console's address stays out of what is printed.
hide() { sed "s/${PS5_HOST//./\\.}/<console>/g"; }
ctl() { timeout 100 python3 "$PS5_WORKER/daemon/ps5ctl.py" "$@" 2>&1 | hide; }
# Runs a script with the Node payload already on the console.
node_payload() { timeout 80 bash "$PS5_NODE_PORT/tests/node/run.sh" -t 60 "$@" 2>&1 | hide; }
