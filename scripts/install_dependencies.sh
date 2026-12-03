#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
VENDORS_DIR="${ROOT_DIR}/vendors"

if [[ "$(uname -s)" != "Darwin" ]]; then
    echo "WARNING: This script is tailored for macOS (detected $(uname -s)). Continuing anyway..."
fi

ARCH="$(uname -m)"
if [[ "${ARCH}" == "arm64" ]]; then
    VCPKG_TRIPLET="${VCPKG_TRIPLET:-arm64-osx}"
else
    VCPKG_TRIPLET="${VCPKG_TRIPLET:-x64-osx}"
fi

mkdir -p "${VENDORS_DIR}"

echo "============================================================================"
echo "Installing NoxNet dependencies (macOS, ${VCPKG_TRIPLET}) into:"
echo "  ${VENDORS_DIR}"
echo "============================================================================"

# ----------------------------------------------------------------------------
# vcpkg + gamenetworkingsockets, glm
# ----------------------------------------------------------------------------
VCPKG_ROOT="${VENDORS_DIR}/vcpkg"
if [[ ! -x "${VCPKG_ROOT}/vcpkg" ]]; then
    if [[ ! -d "${VCPKG_ROOT}/.git" ]]; then
        echo "[1/1] Cloning vcpkg into \"${VCPKG_ROOT}\"..."
        rm -rf "${VCPKG_ROOT}"
        git clone https://github.com/Microsoft/vcpkg.git "${VCPKG_ROOT}"
    else
        echo "[1/1] vcpkg repository already cloned, bootstrapping..."
    fi
    (cd "${VCPKG_ROOT}" && ./bootstrap-vcpkg.sh -disableMetrics)
else
    echo "[1/1] vcpkg executable already present."
fi

VCPKG_CACHE_DIR="${TMPDIR:-/tmp}/vcpkg-cache"
mkdir -p "${VCPKG_CACHE_DIR}"
export VCPKG_BINARY_SOURCES="clear;files,${VCPKG_CACHE_DIR},readwrite"

echo "Ensuring gamenetworkingsockets and glm (${VCPKG_TRIPLET}) are installed via vcpkg..."
"${VCPKG_ROOT}/vcpkg" install gamenetworkingsockets glm --triplet="${VCPKG_TRIPLET}"

echo
echo "All NoxNet dependencies are ready in \"${VENDORS_DIR}\"."
