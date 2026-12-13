#!/bin/sh
# The VAD active-time cap as a unit setting: init/libreecho-waked.init passes
# the flag only when the unit sets a value, because a waked from an older wake
# payload rejects it and exits, and every value that is set but bad falls back
# or clamps instead of costing the device its wake word. The last check is the
# daemon's own range refusal, run only when the binary was built.
set -eu

T=$(mktemp -d /tmp/libreecho-waked-cap-XXXXXX)
INIT=$(pwd)/init/libreecho-waked.init
cleanup() {
    if [ -s "$T/waked.pid" ]; then kill "$(cat "$T/waked.pid")" 2>/dev/null || true; fi
    rm -rf "$T"
}
trap cleanup EXIT

mkdir -p "$T/bin" "$T/root/usr/local/sbin"
# Both runtime layouts: this branch's init checks the openwakeword folder, and
# the release line it merges onto checks the word pairs under wakeword/. The
# cap flag is what this test proves, so it must start under either.
STOCK=$T/root/usr/local/share/libreecho/openwakeword
mkdir -p "$STOCK"
for f in melspectrogram.onnx embedding_model.onnx alexa_v0.1.onnx; do
    echo onnx >"$STOCK/$f"
done
STOCK=$T/root/usr/local/share/libreecho/wakeword
word() {
    mkdir -p "$1"
    echo tflite >"$1/$2.tflite"
    echo json >"$1/$2.json"
}
word "$STOCK/alexa" alexa
word "$STOCK/vad" vad
: >"$T/payload"
printf '#!/bin/sh\nexit 0\n' >"$T/bin/mount"
cp "$T/bin/mount" "$T/bin/umount"
cat >"$T/bin/start-stop-daemon" <<'EOF'
#!/bin/sh
mode=; pidfile=; daemon=
while [ "$#" -gt 0 ]; do
    case "$1" in
        -S) mode=start ;; -K) mode=stop ;;
        -p) pidfile=$2; shift ;; -x) daemon=$2; shift ;;
        -R) shift ;; --) shift; break ;;
    esac
    shift
done
if [ "$mode" = stop ]; then
    kill "$(cat "$pidfile")" 2>/dev/null || true
    exit 0
fi
# The daemon stub records its arguments and exits at once; waiting for it here
# keeps the recording ahead of this shell and of whatever ends the start call,
# instead of racing it.
"$daemon" "$@" </dev/null >/dev/null 2>&1 &
echo "$!" >"$pidfile"
wait "$!" 2>/dev/null || true
EOF
# Records the arguments it was started with and exits, so no model is needed.
cat >"$T/root/usr/local/sbin/libreecho-waked" <<EOF
#!/bin/sh
echo "\$*" >>"$T/args"
exit 0
EOF
chmod +x "$T/bin/"* "$T/root/usr/local/sbin/libreecho-waked"
python3 -c 'import socket,sys; socket.socket(socket.AF_UNIX).bind(sys.argv[1])' "$T/mic.sock"

CAP_ENV=
run() {
    VAD_MAX_ACTIVE_MS="$CAP_ENV" \
    PATH="$T/bin:$PATH" PAYLOAD="$T/payload" RUNTIME_ROOT="$T/root" \
    PIDFILE="$T/waked.pid" LOGFILE="$T/waked.log" SOCKET="$T/wake.sock" \
    MIC_SOCKET="$T/mic.sock" REFERENCE_SOCKET="$T/ref.sock" \
    VAD_FLOOR_FILE="$T/none" VAD_MAX_ACTIVE_MS_FILE="$T/vad-max-active-ms" \
    AEC_FILE="$T/none" DUMP_FILE="$T/none" \
    WAKE_MODEL_FILE="$T/none" WAKE_MODEL_BASE="$T/models" \
    WAKE_SECOND_FILE="$T/none" \
    timeout 20 sh "$INIT" "$1" 2>>"$T/stderr"
}

# expect_cap <case> <value>: the started waked got exactly this cap.
expect_cap() {
    name=$1; value=$2
    : >"$T/args"
    : >"$T/stderr"
    run start
    line=$(tail -n 1 "$T/args")
    case "$line " in
        *"--vad-max-active-ms $value "*) ;;
        *) echo "FAIL $name: recorded: $line" >&2; cat "$T/stderr" >&2; exit 1 ;;
    esac
    run stop
    echo "waked init vad cap: $name"
}

# expect_no_cap <case>: the started waked got no cap flag at all.
expect_no_cap() {
    name=$1
    : >"$T/args"
    : >"$T/stderr"
    run start
    line=$(tail -n 1 "$T/args")
    case "$line" in
        *--vad-max-active-ms*)
            echo "FAIL $name: recorded: $line" >&2
            cat "$T/stderr" >&2
            exit 1
            ;;
    esac
    run stop
    echo "waked init vad cap: $name"
}

rm -f "$T/vad-max-active-ms"
expect_no_cap "no file and no environment leaves the build default alone"

echo 6000 >"$T/vad-max-active-ms"
expect_cap "a file value is passed through" 6000

: >"$T/stderr"
echo junk >"$T/vad-max-active-ms"
expect_no_cap "a junk file falls back to the build default"
grep -q "unreadable VAD active cap" "$T/stderr" || {
    echo "FAIL a junk file falls back to the build default: no fallback line" >&2
    cat "$T/stderr" >&2
    exit 1
}

: >"$T/vad-max-active-ms"
expect_no_cap "an empty file leaves the build default alone"
grep -q "empty VAD active cap" "$T/stderr" || {
    echo "FAIL an empty file leaves the build default alone: no empty-value line" >&2
    cat "$T/stderr" >&2
    exit 1
}

echo 0 >"$T/vad-max-active-ms"
expect_cap "a cap below 1 is clamped up to 1" 1

echo 999999 >"$T/vad-max-active-ms"
expect_cap "a cap above the ceiling is clamped down" 60000

rm -f "$T/vad-max-active-ms"
CAP_ENV=5000
expect_cap "the environment sets the cap when no file exists" 5000

echo 6000 >"$T/vad-max-active-ms"
expect_cap "the file wins over the environment" 6000
CAP_ENV=
rm -f "$T/vad-max-active-ms"

BIN=$(pwd)/build/libreecho-waked
if [ -x "$BIN" ]; then
    for bad in 0 60001; do
        status=0
        "$BIN" --vad-max-active-ms "$bad" >/dev/null 2>"$T/bad" || status=$?
        [ "$status" -eq 2 ] || {
            echo "FAIL --vad-max-active-ms $bad exited $status, not 2" >&2
            cat "$T/bad" >&2
            exit 1
        }
        grep -q "invalid VAD max active" "$T/bad" || {
            echo "FAIL --vad-max-active-ms $bad printed no invalid-value line" >&2
            cat "$T/bad" >&2
            exit 1
        }
        echo "waked vad cap: --vad-max-active-ms $bad refused"
    done
elif [ "${WAKED_REQUIRED:-}" = "1" ]; then
    echo "FAIL build/libreecho-waked was not built" >&2
    exit 1
else
    echo "SKIP build/libreecho-waked not built; the argument range check did not run"
fi
