#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"

EXE_PATH="${1:-${REPO_ROOT}/release/nexus.exe}"
DIST_DIR="${DIST_DIR:-${REPO_ROOT}/dist}"
VERSION="${VERSION:-}"

if [ ! -f "${EXE_PATH}" ]; then
    echo "nexus.exe not found at ${EXE_PATH}" >&2
    exit 1
fi

if [ -z "${VERSION}" ]; then
    VERSION="$(git -C "${REPO_ROOT}" describe --tags --always --dirty 2>/dev/null || true)"
    if [ -z "${VERSION}" ]; then
        VERSION="$(date -u +%Y%m%dT%H%M%SZ)"
        echo "Warning: git metadata unavailable; using timestamp version ${VERSION}. Set VERSION for release builds." >&2
    fi
fi

SAFE_VERSION="$(printf '%s' "${VERSION}" | tr -c 'A-Za-z0-9._-' '-')"
PACKAGE_NAME="${PACKAGE_NAME:-nexus-node-windows-x86_64-${SAFE_VERSION}}"
STAGE_DIR="${DIST_DIR}/${PACKAGE_NAME}"
ZIP_NAME="${PACKAGE_NAME}.zip"

rm -rf "${STAGE_DIR}"
mkdir -p "${STAGE_DIR}" "${DIST_DIR}"

cp "${EXE_PATH}" "${STAGE_DIR}/nexus.exe"
cp "${REPO_ROOT}/config/nexus.conf.windows-localhost-mining" "${STAGE_DIR}/nexus.conf.example"
cp "${REPO_ROOT}/docs/release/windows-node/README.md" "${STAGE_DIR}/README.md"
cp "${REPO_ROOT}/docs/current/mining/encrypted-mining-transports.md" "${STAGE_DIR}/encrypted-mining-transports.md"
cp "${REPO_ROOT}/LICENSE" "${STAGE_DIR}/LICENSE"
git -C "${REPO_ROOT}" rev-parse HEAD > "${STAGE_DIR}/SOURCE_COMMIT.txt"

copy_if_missing() {
    local src="$1"
    local dest="${STAGE_DIR}/$(basename "${src}")"

    if [ ! -e "${dest}" ]; then
        cp "${src}" "${dest}"
    fi
}

list_mingw_runtime_dlls() {
    # Supported MSYS2 environments for this release package are MINGW64, UCRT64,
    # and CLANG64. System DLLs and unsupported MSYS2 runtimes are intentionally
    # excluded from the portable ZIP.
    # MSYS2 ldd usually reports mapped DLLs as:
    #   libfoo.dll => /mingw64/bin/libfoo.dll (...)
    # Some MinGW variants can also emit the DLL path as the first field, so
    # inspect both $3 and $1 and keep only known MinGW runtime directories.
    ldd "${EXE_PATH}" 2>/dev/null | awk '
        function is_runtime_dll(path) {
            return path ~ /\/(mingw64|ucrt64|clang64)\/bin\/.*\.dll$/
        }
        /=>/ && is_runtime_dll($3) { print $3 }
        is_runtime_dll($1) { print $1 }
    ' | sort -u
}

copy_runtime_dlls() {
    if [ -n "${DYNAMIC_DLL_DIR:-}" ] && [ -d "${DYNAMIC_DLL_DIR}" ]; then
        while IFS= read -r dll; do
            copy_if_missing "${dll}"
        done < <(find "${DYNAMIC_DLL_DIR}" -maxdepth 1 -type f -name '*.dll' | sort)
    fi

    if ! command -v ldd >/dev/null 2>&1; then
        return
    fi

    while IFS= read -r dll; do
        dll="$(printf '%s' "${dll}" | tr '\\' '/')"
        case "${dll}" in
            */mingw64/bin/*.dll|*/ucrt64/bin/*.dll|*/clang64/bin/*.dll)
                copy_if_missing "${dll}"
                ;;
        esac
    done < <(list_mingw_runtime_dlls)
}

copy_runtime_dlls

if [ -n "${MINGW_PREFIX:-}" ] && [ -d "${MINGW_PREFIX}/share/licenses" ]; then
    mkdir -p "${STAGE_DIR}/third-party-licenses"
    for package in db gcc-libs libgcc 'libstdc++' libwinpthread openssl zlib; do
        if [ -d "${MINGW_PREFIX}/share/licenses/${package}" ]; then
            cp -R "${MINGW_PREFIX}/share/licenses/${package}" "${STAGE_DIR}/third-party-licenses/"
        fi
    done
    pacman -Q > "${STAGE_DIR}/MSYS2_PACKAGES.txt"
fi

(
    cd "${STAGE_DIR}"
    find . -type f ! -name SHA256SUMS.txt -print0 \
        | sort -z \
        | xargs -0 sha256sum > SHA256SUMS.txt
)

(
    cd "${DIST_DIR}"
    rm -f "${ZIP_NAME}" "${ZIP_NAME}.sha256"
    zip -r "${ZIP_NAME}" "${PACKAGE_NAME}"
    sha256sum "${ZIP_NAME}" > "${ZIP_NAME}.sha256"
)

echo "Created ${DIST_DIR}/${ZIP_NAME}"
echo "Created ${DIST_DIR}/${ZIP_NAME}.sha256"
