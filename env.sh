# Shared settings for the scripts in this repo. Source this file; do not run it.
#
# This emulator boots the payload built by vw-rcd330-desay-b-version-air, and some steps use that project's Docker
# images and work volume (its Linaro GCC 4.7 and radio-compatible kernel tree). By default the project is
# expected next to this one; point WCP_REPO (or just WCP_PAYLOAD) elsewhere if it is not.
set -euo pipefail
EMU_ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
OUT=$EMU_ROOT/out
LOGS=$OUT/logs   # console, register logs and test logs
WCP_REPO=${WCP_REPO:-$EMU_ROOT/../vw-rcd330-desay-b-version-air}
PAYLOAD=${WCP_PAYLOAD:-$WCP_REPO/out/payload}
WORK_VOLUME=${WCP_WORK_VOLUME:-rcd330-wcp-work}
EMU_VOLUME=${EMU_VOLUME:-rcd330-emu}
# The unpacked stock update: os/ (uImage, dra7-mib2-g.dtb) and rootfs/. Made in vw-rcd330-desay-b-version-air
# (scripts/unpack_firmware.sh, into its firmware/extracted), from the same .bin that project builds from.
EXTRACTED=${EXTRACTED:-$WCP_REPO/firmware/extracted}
export WCP_PAYLOAD=$PAYLOAD EXTRACTED

# need_image NAME: stop with a hint when a Docker image from vw-rcd330-desay-b-version-air is missing.
need_image() {
    docker image inspect "$1" >/dev/null 2>&1 && return 0
    case $1 in
    rcd330-emu) echo "Docker image $1 is missing: run emulator/prepare.sh in vw-rcd330-desay-b-version-air first" >&2 ;;
    *)          echo "Docker image $1 is missing: run ./build.sh in vw-rcd330-desay-b-version-air first" >&2 ;;
    esac
    exit 2
}

# need_payload [SUBDIR]: stop with a hint when the vw-rcd330-desay-b-version-air build output is missing.
need_payload() {
    [ -e "$PAYLOAD/${1:-wcp}" ] && return 0
    echo "no payload at $PAYLOAD/${1:-wcp}: run ./build.sh in vw-rcd330-desay-b-version-air (or set WCP_PAYLOAD)" >&2
    exit 2
}

# need_extracted DIR: stop with a hint when the unpacked stock update is missing.
need_extracted() {
    [ -d "$1/rootfs" ] && [ -f "$1/os/uImage" ] && return 0
    echo "no unpacked stock update at $1 (os/uImage, rootfs/): run scripts/unpack_firmware.sh in vw-rcd330-desay-b-version-air" >&2
    exit 2
}
