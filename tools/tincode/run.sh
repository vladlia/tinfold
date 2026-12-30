#!/usr/bin/env bash
# Builds and starts TinCode: `run.sh [--web] [folder or file...]`. Without paths, it opens the last windows.
# --web first rebuilds the editor's page, which needs Node. Quit the app or press Control-C to stop.
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

if [[ "${1:-}" == "--web" ]]; then
  shift
  echo "==> Building the page..."
  (
    cd "${root}/kit/web"
    npm ci
    npm run build
  )
fi

echo "==> Building TinCode..."
app="${root}/src/macos"
swift build --package-path "${app}" --product TinCode
exec "$(swift build --package-path "${app}" --show-bin-path)/TinCode" "$@"
