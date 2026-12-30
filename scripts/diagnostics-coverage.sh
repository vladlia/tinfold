#!/bin/sh
# Check that every case named in docs/DIAGNOSTICS.md exists across evals/{mainline,ml,data}/,
# and that every E code in compiler/src appears in the document.
exec python3 "$(dirname "$0")/diagnostics-coverage.py"
