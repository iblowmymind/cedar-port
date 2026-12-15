#!/usr/bin/env bash
# fetch_cedarcd.sh OUTDIR [ISO]: fetch the CSL-93-16 Cedar CD-ROM tree.
#
# The Computer History Museum publishes the authoritative CD image as
# DISC_IMAGE_NUMBER_1.iso.  This downloader verifies that image and extracts it
# with xorriso's ISO9660/Rock Ridge reader, preserving the disc's capitalization,
# permissions, dotfiles, YMTRANS.TBL files, and symlinks.  The nested `.index.html`
# archive is not used: it omits those symlinks and several hundred metadata files.
#
# ISO may be a local path or URL.  Downloaded images are cached as OUTDIR.iso.
set -euo pipefail

ISO_URL=https://softwarepreservation.computerhistory.org/mesa/src/cedar/DISC_IMAGE_NUMBER_1.iso
ISO_SHA256=37fb2dbfc902a1364208a2b592e7a6c5ff8820ab3c7384db28af84e6b6ef5a69

if [ $# -lt 1 ] || [ $# -gt 2 ]; then
    sed -n '2,11p' "$0"
    exit 2
fi

OUT=$1
SOURCE=${2:-$ISO_URL}

sha256_file() {
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$1" | awk '{print $1}'
    elif command -v shasum >/dev/null 2>&1; then
        shasum -a 256 "$1" | awk '{print $1}'
    else
        echo "fetch_cedarcd: need sha256sum or shasum" >&2
        exit 1
    fi
}

case $SOURCE in
    http://*|https://*)
        ISO_PATH=${OUT%/}.iso
        if [ ! -f "$ISO_PATH" ] || [ "$(sha256_file "$ISO_PATH")" != "$ISO_SHA256" ]; then
            mkdir -p "$(dirname "$ISO_PATH")"
            TMP=$ISO_PATH.part
            rm -f "$TMP"
            echo "downloading $SOURCE"
            curl -fL --retry 3 --connect-timeout 30 -A 'cedar-port cedarcd fetcher' -o "$TMP" "$SOURCE"
            mv "$TMP" "$ISO_PATH"
        fi
        ;;
    *)
        ISO_PATH=$SOURCE
        ;;
esac

[ -f "$ISO_PATH" ] || { echo "fetch_cedarcd: no ISO at $ISO_PATH" >&2; exit 1; }
GOT=$(sha256_file "$ISO_PATH")
if [ "$GOT" != "$ISO_SHA256" ]; then
    echo "fetch_cedarcd: $ISO_PATH: sha256 $GOT, expected $ISO_SHA256" >&2
    exit 1
fi

command -v xorriso >/dev/null 2>&1 || {
    echo "fetch_cedarcd: xorriso is required (Linux: apt install xorriso; macOS: brew install xorriso)" >&2
    exit 1
}
mkdir -p "$OUT"
xorriso -report_about WARNING -osirrox on -indev "$ISO_PATH" -extract / "$OUT"
COUNT=$(find "$OUT" -mindepth 1 | wc -l | tr -d ' ')
echo "$COUNT CD entries extracted to $OUT"
