#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# APAP codec test with real libsodium decryption of the macOS-sealed vectors.
# Builds a host libsodium once from $LIBSODIUM_SRC (default: the ESP-IDF
# managed_components copy) into $SODIUM_HOST (default
# ~/.cache/fable-sodium-host).
set -eu
cd "$(dirname "$0")/../.."
lib="${LIBSODIUM_SRC:-$PWD/managed_components/espressif__libsodium/libsodium}"
obj="${SODIUM_HOST:-$HOME/.cache/fable-sodium-host}"
if [ ! -f "$obj/src/libsodium/.libs/libsodium.a" ]; then
  mkdir -p "$obj"
  (cd "$obj" && sh "$lib/configure" --disable-shared --enable-minimal \
    --disable-dependency-tracking --disable-asm >/dev/null && make -j 6 >/dev/null)
fi
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
cc -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined \
  -DTEST_WITH_SODIUM -I main/audio -I "$lib/src/libsodium/include/sodium" \
  -I "$lib/src/libsodium/include" -I "$obj/src/libsodium/include" \
  tests/host/test_apap.c main/audio/audio_apap.c main/audio/audio_apap_open.c \
  "$obj/src/libsodium/.libs/libsodium.a" -o "$out/test_apap"
"$out/test_apap"
