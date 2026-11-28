#!/usr/bin/env bash
set -euo pipefail

# Garant DevLab — Linux Hardware Monitor
# Build & Run (Debug)

PROJECT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
BUILD_DIR="$PROJECT_DIR/build/debug"
APP="$BUILD_DIR/linux-hw-monitor"

cd "$PROJECT_DIR"

echo "======================================"
echo " Garant DevLab — Linux Hardware Monitor"
echo "======================================"

# Configure CMake (only if needed)
if [[ ! -f "$BUILD_DIR/CMakeCache.txt" ]]; then
    echo "[1/3] Configuring CMake..."

    cmake -S "$PROJECT_DIR" \
          -B "$BUILD_DIR" \
          -G Ninja \
          -DCMAKE_BUILD_TYPE=Debug
fi

# Build application
echo "[2/3] Building..."

cmake --build "$BUILD_DIR" --parallel 4

# Verify executable
if [[ ! -x "$APP" ]]; then
    echo "ERROR: Application executable not found."
    exit 1
fi

# Launch application
echo "[3/3] Launching..."
echo

exec "$APP" "$@"

