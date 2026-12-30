#!/usr/bin/env bash
# Make an independent ESP-IDF v6.1.1 tree for WillOS. Never patch the source
# SDK, or flash a device. Requires a complete already installed Linux/WSL SDK.
set -euo pipefail
if [[ $# != 2 ]]; then
    echo "usage: $0 EXISTING-IDF-v6.1.1 NEW-SDK-DIRECTORY" >&2
    exit 2
fi
source_sdk=$(realpath -e -- "$1")
dest=$(realpath -m -- "$2")
repo=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)
patches="$repo/firmware/patches"
if [[ -e "$dest" || -L "$dest" || "$dest" == "$source_sdk" || "$dest" == "$source_sdk/"* ]]; then
    echo "Refusing existing destination or one nested in source SDK: $dest" >&2
    exit 2
fi
if [[ ! -d "$source_sdk/.git" || "$(git -C "$source_sdk" describe --tags --exact-match HEAD)" != "v6.1.1" ]]; then
    echo "Source must be a complete ESP-IDF v6.1.1 Git checkout" >&2
    exit 2
fi
test -f "$source_sdk/export.sh"
test -d "$(dirname "$dest")"
cp -a --reflink=auto -- "$source_sdk" "$dest"
apply_once() {
    local name=$1
    if git -C "$dest" apply --reverse --check "$patches/$name" 2>/dev/null; then
        echo "already present: $name"
    else
        git -C "$dest" apply --check "$patches/$name"
        git -C "$dest" apply "$patches/$name"
        echo "applied: $name"
    fi
}
# A complete tree already contains the supplementary changes that overlap
# the base patch, so checking the reverse of the base patch alone may fail.
if ! git -C "$dest" apply --reverse --check "$patches/esp-idf-v6.1.1-c61-trap16.patch" 2>/dev/null; then
    apply_once esp-idf-v6.1.1-c61.patch
    apply_once esp-idf-v6.1.1-c61-mmu16.patch
    apply_once esp-idf-v6.1.1-c61-trap16.patch
fi
git -C "$dest" apply --reverse --check "$patches/esp-idf-v6.1.1-c61-mmu16.patch"
git -C "$dest" apply --reverse --check "$patches/esp-idf-v6.1.1-c61-trap16.patch"
grep -Eq 'WILL_CODE_FAULT.*WILL_PMA_WINDOW' "$dest/components/bootloader/project_include.cmake"
grep -q 'WILL_BOOT_PMA_LAYOUT' "$dest/components/esp_hw_support/port/esp32c61/cpu_region_protect.c"
printf 'READY: %s\nActivate: source %q\n' "$dest" "$dest/export.sh"
