#!/bin/sh
# Exercise the installed script in a private filesystem with fake network/time commands.
set -eu

HERE=$(cd "$(dirname "$0")/.." && pwd)
SCRIPT=${CNK_BLIP_SCRIPT:-$HERE/packaging/openwrt/files/usr/bin/cnk-blip}
TMP=$(mktemp -d) || exit 1
trap 'rm -rf "$TMP"' EXIT INT TERM
mkdir -p "$TMP/bin"

cat > "$TMP/bin/date" <<'EOF'
#!/bin/sh
case "$1" in
  +%F) if [ -e "$CNK_TEST_FLIP" ]; then echo 2026-01-02; else echo 2026-01-01; fi ;;
  '+%Y-%m-%d %H:%M:%S') if [ -e "$CNK_TEST_FLIP" ]; then echo '2026-01-02 00:00:02'; else echo '2026-01-01 23:59:58'; fi ;;
  +%T) echo 00:00:02 ;;
  *) exec /bin/date "$@" ;;
esac
EOF
cat > "$TMP/bin/mountpoint" <<'EOF'
#!/bin/sh
[ -e "$CNK_TEST_MOUNTED" ]
EOF
cat > "$TMP/bin/ping" <<'EOF'
#!/bin/sh
[ "${CNK_TEST_FLIP_ON_PING:-0}" = 1 ] && : > "$CNK_TEST_FLIP"
[ "${CNK_TEST_MOUNT_ON_PING:-0}" = 1 ] && : > "$CNK_TEST_MOUNTED"
printf '64 bytes from test: time=%s.0 ms\n' "${CNK_TEST_RTT:-10}"
EOF
cat > "$TMP/bin/ip" <<'EOF'
#!/bin/sh
exit 0
EOF
cat > "$TMP/bin/nslookup" <<'EOF'
#!/bin/sh
exit 0
EOF
cat > "$TMP/bin/wget" <<'EOF'
#!/bin/sh
exit 0
EOF
chmod 755 "$TMP/bin"/*

run_case() {
  name=$1
  mkdir -p "$TMP/$name/persist" "$TMP/$name/fallback"
  export CNK_TEST_FLIP="$TMP/$name/flip"
  export CNK_TEST_MOUNTED="$TMP/$name/mounted"
  export CNK_BLIP_LOGDIR="$TMP/$name/persist"
  export CNK_BLIP_FALLBACK_DIR="$TMP/$name/fallback"
  export CNK_BLIP_MOUNT_ROOT="$TMP/$name/mountroot"
  export CNK_BLIP_LOCK="$TMP/$name/lock"
  export CNK_BLIP_RING="$TMP/$name/ring"
  export CNK_BLIP_HEARTBEAT_SEC=1
  PATH="$TMP/bin:$PATH" sh "$SCRIPT" >"$TMP/$name/output" 2>&1 &
  pid=$!
  sleep 3
  kill "$pid" 2>/dev/null || true
  wait "$pid" 2>/dev/null || true
}

export CNK_TEST_RTT=250 CNK_TEST_FLIP_ON_PING=1 CNK_TEST_MOUNT_ON_PING=0
mkdir -p "$TMP/rotate/persist"
: > "$TMP/rotate/mounted"
: > "$TMP/rotate/persist/blips-2026-01-01.log"
chmod 644 "$TMP/rotate/persist/blips-2026-01-01.log"
run_case rotate
# The first log is written before ping flips the fake date; heartbeat follows it.
[ -f "$TMP/rotate/persist/blips-2026-01-02.log" ] || { echo 'FAIL: log did not roll to new day'; exit 1; }
grep -q 'PROBE_START' "$TMP/rotate/persist/blips-2026-01-01.log" || { echo 'FAIL: initial day missing'; exit 1; }
grep -q 'HEARTBEAT' "$TMP/rotate/persist/blips-2026-01-02.log" || { echo 'FAIL: new day heartbeat missing'; exit 1; }
[ "$(ls -l "$TMP/rotate/persist/blips-2026-01-01.log" | cut -c1-10)" = '-rw-------' ] || { echo 'FAIL: old log mode was not tightened'; exit 1; }
[ "$(ls -l "$TMP/rotate/persist/blips-2026-01-02.log" | cut -c1-10)" = '-rw-------' ] || { echo 'FAIL: log mode is not 600'; exit 1; }
grep -q 'RING' "$TMP/rotate/persist/blips-2026-01-02.log" || { echo 'FAIL: ring evidence wrote to old day'; exit 1; }

export CNK_TEST_RTT=10 CNK_TEST_FLIP_ON_PING=0 CNK_TEST_MOUNT_ON_PING=0
run_case unmounted
[ -f "$TMP/unmounted/fallback/blips-2026-01-01.log" ] || { echo 'FAIL: missing tmpfs fallback'; exit 1; }
[ -z "$(find "$TMP/unmounted/persist" -type f -print)" ] || { echo 'FAIL: wrote under unmounted data path'; exit 1; }

export CNK_TEST_MOUNT_ON_PING=1
run_case recovered
grep -q 'PROBE_START' "$TMP/recovered/fallback/blips-2026-01-01.log" || { echo 'FAIL: fallback not used before mount'; exit 1; }
grep -q 'HEARTBEAT' "$TMP/recovered/persist/blips-2026-01-01.log" || { echo 'FAIL: persistent logging did not recover'; exit 1; }

export CNK_TEST_MOUNT_ON_PING=0 CNK_TEST_RTT=250
run_case slow
grep -q 'SLOW_SAMPLE' "$TMP/slow/fallback/blips-2026-01-01.log" || { echo 'FAIL: single-dimension slow sample missing'; exit 1; }
grep -q 'RING' "$TMP/slow/fallback/blips-2026-01-01.log" || { echo 'FAIL: slow sample lacks ring evidence'; exit 1; }
! grep -q ' BEGIN ' "$TMP/slow/fallback/blips-2026-01-01.log" || { echo 'FAIL: slow sample changed hard-event threshold'; exit 1; }

echo 'cnk-blip: rotation, mount fallback/recovery, permissions and slow samples passed'
