#!/usr/bin/env bash
# The four no-network checks of PLAN.md section 9. Run from anywhere; needs a built ./whisper_blood.
# Supports macOS (Metal + sandbox-exec) and Linux (Vulkan + unshare -rn). Exit 1 on any failure.
set -uo pipefail
cd "$(dirname "$0")/.." || exit 1
export PATH="$HOME/.blood/bin:$PATH"
OS=$(uname -s)
B=models/ggml-base.en.bin
PROFILE='(version 1)(allow default)(deny network*)'
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
fails=0
total=0
note() { total=$((total + 1)); if [ "$1" -eq 0 ]; then echo "ok   $2"; else echo "FAIL $2"; fails=$((fails + 1)); fi; }

# 1. Blood refuses network code in a package without the .Net capability.
want='cannot provide `std.sys.Net`: package does not declare capability `.Net`'
out=$(cd tests/no_net && blood build no_net.main -o "$tmp/no_net" 2>&1)
code=$?
echo "$out" | sed 's/^/     /' | head -3
[ "$code" -ne 0 ] && echo "$out" | grep -qF "$want" && [ ! -e "$tmp/no_net" ]
note $? "1. tests/no_net does not build (exit $code) and names the missing .Net capability"
if grep -q '\.Net' src/package.blood gate0/package.blood tests/no_net/package.blood; then
  note 1 "1. no manifest declares .Net"
else
  note 0 "1. no manifest declares .Net"
fi

# 2. The C bridge includes only platform GPU and standard C headers.
if [ "$OS" = "Darwin" ]; then
  expected='#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "metal_bridge.h"
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>'
  bridge_files=(src/metal_bridge.m src/metal_bridge.h)
else
  expected='#include "metal_bridge.h"
#include "vk_defs.h"
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stddef.h>
#include <stddef.h>
#include <stdint.h>
#include <stdint.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>'
  bridge_files=(src/vulkan_bridge.c src/vk_defs.h src/metal_bridge.h)
fi
got=$(grep -hE '^[[:space:]]*#[[:space:]]*(include|import)' "${bridge_files[@]}" | sed 's/^[[:space:]]*//' | LC_ALL=C sort)
if [ "$got" = "$(printf '%s\n' "$expected" | LC_ALL=C sort)" ]; then
  note 0 "2. bridge sources include only the fixed list ($(echo "$got" | wc -l | tr -d ' ') lines)"
else
  diff <(printf '%s\n' "$expected" | LC_ALL=C sort) <(echo "$got") | sed 's/^/     /'
  note 1 "2. bridge includes differ from the fixed list"
fi

# 3. No network symbol in the binary. `mmap` must be there, so an empty list cannot pass.
if [ "$OS" = "Darwin" ]; then
  syms=$(nm -u whisper_blood)
  has_mmap=$(echo "$syms" | grep -x '_mmap' || true)
else
  syms=$(nm -D -u whisper_blood)
  has_mmap=$(echo "$syms" | grep -E '(^|[[:space:]])mmap(@|$)' || true)
fi
bad=$(echo "$syms" | grep -iE 'socket|connect|getaddrinfo|nw_|CFNetwork|NSURL' || true)
[ -n "$has_mmap" ] && [ -z "$bad" ]
note $? "3. undefined symbols ($(echo "$syms" | wc -l | tr -d ' ')), none for the network${bad:+: $bad}"

# 4. The same output under a sandbox that blocks the network. The profile must really block it.
if [ "$OS" = "Darwin" ]; then
  run_isolated() { sandbox-exec -p "$PROFILE" "$@"; }
  probe=$(run_isolated /usr/bin/python3 -c "import socket; socket.socket().connect(('127.0.0.1', 9))" 2>&1 | tail -1)
  echo "$probe" | grep -q 'Operation not permitted'
  note $? "4. the sandbox blocks a local connect: $probe"
else
  run_isolated() { unshare -rn "$@"; }
  probe=$(run_isolated python3 -c "import socket; socket.socket().connect(('127.0.0.1', 9))" 2>&1 | tail -1)
  echo "$probe" | grep -qiE 'Network is unreachable|Connection refused|Operation not permitted'
  note $? "4. unshare -rn isolates network namespace: $probe"
fi

wavs=()
for w in audio/jfk.wav audio/1284_240.wav; do
  [ -f "$w" ] && wavs+=("$w")
done
for wav in "${wavs[@]}"; do
  for fmt in "" --srt; do
    ./whisper_blood transcribe "$B" "$wav" $fmt > "$tmp/plain.txt" 2> "$tmp/plain.err"
    c1=$?
    run_isolated ./whisper_blood transcribe "$B" "$wav" $fmt > "$tmp/box.txt" 2> "$tmp/box.err"
    c2=$?
    [ "$c1" -eq 0 ] && [ "$c2" -eq 0 ] && [ -s "$tmp/plain.txt" ] && cmp -s "$tmp/plain.txt" "$tmp/box.txt"
    note $? "4. $wav ${fmt:-text}: same output in and out of the sandbox (exit $c1 and $c2, $(wc -c < "$tmp/box.txt" | tr -d ' ') bytes)"
  done
done

echo "$((total - fails)) of $total no-network checks passed"
[ "$fails" -eq 0 ]
