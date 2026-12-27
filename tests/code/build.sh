#!/bin/bash
set -eo pipefail
target=${1:-esp32c61}
mode=${2:-probe}
case "$target/$mode" in
    esp32c61/trap-chain|esp32c61/trap-illegal|esp32c61/trap-sweep|esp32c61/trap|esp32c61/trap-radio|esp32c61/trap-miss|esp32c61/probe|esp32c61/radio|esp32s3/radio|esp32c61/miss) ;;
    *) echo "Unsupported WCODE target or mode: $target/$mode" >&2; exit 2 ;;
esac
pack=$(realpath "${PACK:-$HOME/will-pages-test}")
root=$(realpath -m "${WCODE_BUILD_ROOT:-$HOME}")
b="$root/will-code-$target-$mode"
radio=OFF
miss=OFF
defaults="sdkconfig.defaults"
if [ "$target" = esp32s3 ]; then defaults=sdkconfig.provider; fi
if [ "$mode" = trap-illegal ]; then defaults="$defaults;sdkconfig.illegal"; fi
case "$mode" in
    trap*)
        (cd "$pack" && sha256sum --check trap.sha256) || {
            echo "Rebuild the trusted pack with the trap-aware packer" >&2
            exit 2
        }
        defaults="$defaults;sdkconfig.trap" ;;
esac
if [ "$mode" = trap-sweep ]; then
    defaults="$defaults;sdkconfig.trap-probe;sdkconfig.trap-sweep"
elif [ "$mode" = trap ]; then
    defaults="$defaults;sdkconfig.trap-probe"
elif [ "$mode" = radio ] || [ "$mode" = trap-radio ]; then
    test -f "$pack/pair.h" || { echo "Missing $pack/pair.h" >&2; exit 2; }
    radio=ON
    defaults="$defaults;sdkconfig.radio"
elif [ "$mode" = miss ] || [ "$mode" = trap-miss ]; then
    miss=ON
fi
generator=${WCODE_GENERATOR:-}
if [ -f "$b/CMakeCache.txt" ]; then
    cached=$(sed -n 's/^CMAKE_GENERATOR:INTERNAL=//p' "$b/CMakeCache.txt")
    if [ -z "$cached" ] || { [ -n "$generator" ] && [ "$cached" != "$generator" ]; }; then
        echo "Generator mismatch in $b ($cached). Set WCODE_BUILD_ROOT to a fresh directory." >&2
        exit 2
    fi
    generator=$cached
fi
if [ -z "$generator" ]; then
    if command -v ninja >/dev/null; then generator=Ninja; else generator="Unix Makefiles"; fi
fi
case "$generator" in
    Ninja) tool=ninja ;;
    "Unix Makefiles") tool=make ;;
    *) echo "Unsupported generator: $generator" >&2; exit 2 ;;
esac
command -v "$tool" >/dev/null || { echo "Missing $tool. Use a new WCODE_BUILD_ROOT and an installed generator." >&2; exit 2; }
echo "WCODE build=$b generator=$generator"
idf.py -G "$generator" -C tests/code -B "$b" -D IDF_TARGET="$target" -D SDKCONFIG="$b/sdkconfig" \
   -D SDKCONFIG_DEFAULTS="$defaults" -D PACK="$pack" -D WCODE_MODE="$mode" -D RADIO="$radio" -D OFFLINE_MISS="$miss" build
