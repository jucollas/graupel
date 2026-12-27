#!/usr/bin/env bash
# Creates .venv with the Python packages the scripts need (DuckDB as the
# reference system and data generator, matplotlib for plots).
# Uses uv when it is installed, otherwise python3 -m venv + pip.
set -euo pipefail
cd "$(dirname "$0")/.."

if command -v uv > /dev/null; then
  uv venv --python 3.12 .venv
  uv pip install --python .venv/bin/python -r scripts/requirements.txt
else
  python3 -m venv .venv
  .venv/bin/pip install -r scripts/requirements.txt
fi
.venv/bin/python -c "import duckdb, matplotlib; print('duckdb', duckdb.__version__, '/ matplotlib', matplotlib.__version__)"
