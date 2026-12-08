#!/bin/bash
# Build the capture-path daemons and helpers.
#
# Default: inside a container (the device-like linux/arm64 toolchain).
# HOST=1, or no docker on this machine: build natively into build/harness.
set -euo pipefail
H="$(cd "$(dirname "$0")/.." && pwd)"
UI=${UI:-$(cd "$H/../.." && pwd)}
B=$UI/build/harness

build_host() {
  local cc=${CC:-cc}
  local prefix=${SPEEX_PREFIX:-/usr}
  local include_dir=$prefix/include
  local archive=$prefix/lib/libspeexdsp.a

  # Objects are architecture-specific and make cannot see that the platform
  # changed, so a stale tree links binaries for the wrong ISA.  Start clean.
  rm -rf "$B"
  mkdir -p "$B"

  if [ ! -f "$archive" ]; then
    # Host systems usually ship only the speexdsp shared object.  The waked
    # rule links the exact path $(SPEEX_PREFIX)/lib/libspeexdsp.a, so give it
    # a private prefix whose .a is a symlink to the shared object.
    local shared=""
    local dir
    for dir in "$prefix/lib" "$prefix/lib64" /usr/lib /usr/lib64 \
               /usr/lib/x86_64-linux-gnu /usr/lib/aarch64-linux-gnu; do
      local candidate
      for candidate in "$dir"/libspeexdsp.so*; do
        [ -e "$candidate" ] || continue
        shared=$(readlink -f "$candidate")
        break 2
      done
    done
    if [ -z "$shared" ]; then
      echo "speexdsp not found (set SPEEX_PREFIX to its install prefix)" >&2
      exit 1
    fi
    local private=$B/speex
    mkdir -p "$private/lib" "$private/include"
    ln -sf "$shared" "$private/lib/libspeexdsp.a"
    if [ -d "$include_dir/speex" ]; then
      ln -sfn "$include_dir/speex" "$private/include/speex"
    elif [ -d /usr/include/speex ]; then
      ln -sfn /usr/include/speex "$private/include/speex"
    fi
    prefix=$private
  fi

  echo "== building daemons (host) =="
  (cd "$UI" && make -s BUILD="$B" SPEEX_PREFIX="$prefix" \
      "$B/libreecho-micd" "$B/libreecho-waked" "$B/libreecho-sttd" \
      "$B/libreecho-agentd" "$B/mock-llm-curl" "$B/mock-audio-adapter")

  # Harness-only helpers: the fake codec tools micd execs.
  "$cc" -O2 -Wall -Wextra -Wpedantic -std=c99 -I"$UI/src" -I"$UI/src/adapter" \
      "$H/src/fake-tinycap.c" "$UI/src/adapter/mic_array_render.c" -lm \
      -o "$B/fake-tinycap"
  "$cc" -O2 -Wall -Wextra -Wpedantic -std=c99 "$H/src/fake-tinymix.c" \
      -o "$B/fake-tinymix"

  echo "-- built:"
  ls -1 "$B/libreecho-micd" "$B/libreecho-waked" "$B/libreecho-sttd" \
      "$B/libreecho-agentd" "$B/mock-llm-curl" "$B/mock-audio-adapter" \
      "$B/fake-tinycap" "$B/fake-tinymix"
}

if [ "${HOST:-0}" = "1" ] || ! command -v docker >/dev/null 2>&1; then
  build_host
  exit 0
fi

# arm64 by default: it is native on Apple Silicon, so it is faster AND
# behaves correctly.  Under emulated linux/amd64, signal delivery is broken
# (a caught SIGTERM kills the process outright), which makes every daemon look
# like it crashes on shutdown, an artifact of the emulator, not the code.
PLATFORM=${PLATFORM:-linux/arm64}
case "$PLATFORM" in
  linux/arm64) ARCHLIB=aarch64-linux-gnu ;;
  linux/amd64) ARCHLIB=x86_64-linux-gnu ;;
  *) echo "unsupported PLATFORM=$PLATFORM" >&2; exit 2 ;;
esac
IMAGE=libreecho-voice-harness:4

if ! docker image inspect "$IMAGE" >/dev/null 2>&1; then
  echo "== building toolchain image =="
  docker build --platform "$PLATFORM" -t "$IMAGE" -f - "$H" >/dev/null <<'DOCKER'
FROM debian:bookworm-slim
RUN apt-get update && apt-get install -y --no-install-recommends \
      build-essential libspeexdsp-dev ca-certificates \
      python3 curl \
  && rm -rf /var/lib/apt/lists/*
DOCKER
fi

echo "== building daemons ($PLATFORM) =="
docker run --rm --platform "$PLATFORM" -e "ARCHLIB=$ARCHLIB" \
  -v "$UI":/work -v "$H":/harness:ro -w /work "$IMAGE" bash -euo pipefail -c '
B=build/harness
# Objects are architecture-specific and make cannot see that the platform
# changed, so a stale tree links binaries for the wrong ISA.  Start clean.
rm -rf $B
mkdir -p /tmp/speex/lib /tmp/speex/include
ln -sf /usr/lib/$ARCHLIB/libspeexdsp.a /tmp/speex/lib/libspeexdsp.a
ln -sf /usr/include/speex /tmp/speex/include/speex

make -s BUILD=$B SPEEX_PREFIX=/tmp/speex $B/libreecho-micd \
  $B/libreecho-waked $B/libreecho-sttd $B/libreecho-agentd $B/mock-llm-curl \
  $B/mock-audio-adapter

# Harness-only helpers: the fake codec tools micd execs.
gcc -O2 -Wall -Wextra -Wpedantic -std=c99 -Isrc -Isrc/adapter /harness/src/fake-tinycap.c src/adapter/mic_array_render.c -lm -o $B/fake-tinycap
gcc -O2 -Wall -Wextra -Wpedantic -std=c99 /harness/src/fake-tinymix.c -o $B/fake-tinymix
echo "-- built:"
ls -1 $B/libreecho-micd $B/libreecho-waked $B/libreecho-sttd \
  $B/libreecho-agentd $B/mock-llm-curl $B/mock-audio-adapter \
  $B/fake-tinycap $B/fake-tinymix
'
