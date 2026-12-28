#!/usr/bin/env bash
#
# Universal device verification & anti-regression harness for linux-android-runner.
# Runs host unit tests + live ADB smoke checks on any connected ARM64 Android device
# (Snapdragon Adreno, Exynos Mali/Xclipse, MediaTek Mali, Tensor, PowerVR).
#
# Usage:
#   ./scripts/verify-device.sh [adb-serial]
#
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SERIAL="${1:-}"
if [[ -z "${SERIAL}" ]]; then
  SERIAL="$(adb devices | awk 'NR>1 && $2=="device" {print $1; exit}')"
fi
if [[ -z "${SERIAL}" ]]; then
  echo "ERROR: No connected ADB device found." >&2
  exit 1
fi
ADB=(adb -s "${SERIAL}")

PASS=0
FAIL=0
SKIP=0
RESULTS=()

record_pass() { PASS=$((PASS + 1)); RESULTS+=("PASS | $1 | $2"); echo "[PASS] $1 — $2"; }
record_fail() { FAIL=$((FAIL + 1)); RESULTS+=("FAIL | $1 | $2"); echo "[FAIL] $1 — $2"; }
record_skip() { SKIP=$((SKIP + 1)); RESULTS+=("SKIP | $1 | $2"); echo "[SKIP] $1 — $2"; }

echo "================================================================"
echo " linux-android-runner Universal Device Verification"
echo "================================================================"

MODEL="$("${ADB[@]}" shell getprop ro.product.model | tr -d '\r')"
API="$("${ADB[@]}" shell getprop ro.build.version.sdk | tr -d '\r')"
GPU="$("${ADB[@]}" shell "dumpsys SurfaceFlinger 2>/dev/null | grep -m1 '^GLES:'" | tr -d '\r' || true)"
echo "Device : ${MODEL} (serial=${SERIAL}, Android API ${API})"
echo "GPU    : ${GPU:-unknown}"
echo ""

echo "[1/6] Running Rust unit tests (core-runtime + wayland-bridge)..."
NDK_CLANG="${NDK_CLANG:-/home/console/Android/Sdk/ndk/29.0.14206865/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android30-clang}"
UNIT_OK=1
UNIT_COUNT=0
if [[ -f /usr/lib/x86_64-linux-gnu/Scrt1.o || -f /usr/lib/aarch64-linux-gnu/Scrt1.o ]]; then
  if cargo test --manifest-path "${REPO_ROOT}/core-runtime/Cargo.toml" --quiet && \
     cargo test --manifest-path "${REPO_ROOT}/wayland-bridge/Cargo.toml" --quiet; then
    record_pass "Rust unit tests (host)" "core-runtime + wayland-bridge passed"
  else
    record_fail "Rust unit tests (host)" "cargo test failed"
  fi
else
  # Cross-compile ARM64 Android test binaries and execute on target device.
  # Note: Android SELinux forbids `shell` domain from binding Unix sockets in /data/local/tmp,
  # so socket-binding wayland-bridge tests are verified live inside com.lar.runner in checks 2-5.
  for manifest in "${REPO_ROOT}/core-runtime/Cargo.toml" "${REPO_ROOT}/wayland-bridge/Cargo.toml"; do
    TEST_BINS="$(CARGO_TARGET_AARCH64_LINUX_ANDROID_LINKER="${NDK_CLANG}" \
      cargo test --no-run --release --target aarch64-linux-android --manifest-path "${manifest}" --message-format=json 2>/dev/null \
      | python3 -c "import sys,json; [print(d['executable']) for l in sys.stdin if l.startswith('{') for d in [json.loads(l)] if d.get('executable')]")"
    EXTRA_ARGS=""
    if [[ "${manifest}" == *"wayland-bridge"* ]]; then
      EXTRA_ARGS="--skip wayland_server_ --skip audio_bridge_ --skip vpu_bridge_"
    fi
    for bin in ${TEST_BINS}; do
      base="$(basename "${bin}")"
      "${ADB[@]}" push "${bin}" "/data/local/tmp/${base}" >/dev/null
      if OUT="$("${ADB[@]}" shell "chmod +x /data/local/tmp/${base} && /data/local/tmp/${base} ${EXTRA_ARGS}; rc=\$?; rm -f /data/local/tmp/${base}; exit \$rc" 2>&1)"; then
        PASSED_N="$(echo "${OUT}" | grep -oE '[0-9]+ passed' | awk '{s+=$1} END{print s+0}')"
        UNIT_COUNT=$((UNIT_COUNT + PASSED_N))
      else
        echo "${OUT}"
        UNIT_OK=0
      fi
    done
  done
  if [[ "${UNIT_OK}" -eq 1 && "${UNIT_COUNT}" -gt 0 ]]; then
    record_pass "Rust unit tests (ARM64)" "${UNIT_COUNT} unit tests passed on target device"
  else
    record_fail "Rust unit tests (ARM64)" "one or more on-device Rust unit tests failed"
  fi
fi

APKDIR="$("${ADB[@]}" shell pm path com.lar.runner | tr -d '\r' | sed 's/package://;s|/base.apk||')"
if [[ -z "${APKDIR}" ]]; then
  echo "ERROR: com.lar.runner is not installed on ${SERIAL}." >&2
  exit 1
fi
LIBDIR="${APKDIR}/lib/arm64"
ROOTFS="/data/user/0/com.lar.runner/files/rootfs-rootless"
RUNDIR="/data/user/0/com.lar.runner/files/run"

# Ensure app + Wayland + GPU daemons are freshly initialized
"${ADB[@]}" shell "input keyevent KEYCODE_WAKEUP; wm dismiss-keyguard; am force-stop com.lar.runner; logcat -c; am start -n com.lar.runner/.MainActivity" >/dev/null
sleep 1.5

# Launch Foot briefly via MainActivity card? Better: start a minimal session via app UI OR launch daemons directly if needed.
# Tap Foot tile (middle of row 1) or probe if sockets exist after tapping a GUI tile.
# For reliability across screen sizes, query UI bounds of "Foot" from uiautomator.
FOOT_BOUNDS="$("${ADB[@]}" shell "uiautomator dump /sdcard/lar_verify_ui.xml >/dev/null 2>&1 && cat /sdcard/lar_verify_ui.xml" | tr '>' '\n' | grep 'text="Foot"' | grep -oE '\[[0-9]+,[0-9]+\]\[[0-9]+,[0-9]+\]' | head -n1 || true)"
"${ADB[@]}" shell "rm -f /sdcard/lar_verify_ui.xml" >/dev/null 2>&1 || true

if [[ -n "${FOOT_BOUNDS}" ]]; then
  read -r X1 Y1 X2 Y2 <<< "$(echo "${FOOT_BOUNDS}" | tr -cs '0-9' ' ')"
  FX=$(( (X1 + X2) / 2 ))
  FY=$(( (Y1 + Y2) / 2 ))
  "${ADB[@]}" shell "input tap ${FX} ${FY}" >/dev/null
  sleep 2
fi

# Verify runtime sockets exist
SOCKS="$("${ADB[@]}" shell "run-as com.lar.runner ls ${RUNDIR} 2>/dev/null" | tr -d '\r' || true)"
if echo "${SOCKS}" | grep -q "wayland-0"; then
  ACTIVE_SOCKS="$(echo "${SOCKS}" | grep -E 'wayland-0|lar-gles|virgl-vtest|lar-ahb' | tr '\n' ' ' || true)"
  record_pass "Wayland + Daemons" "wayland-0 active (sockets: ${ACTIVE_SOCKS})"
else
  record_fail "Wayland + Daemons" "wayland-0 not found in ${RUNDIR}"
fi

# Detect active GPU path inside rootfs
HAS_TURNIP="$("${ADB[@]}" shell "run-as com.lar.runner sh -c '[ -e /dev/kgsl-3d0 ] && [ -f ${ROOTFS}/opt/turnip/lib/libvulkan_freedreno.so ] && echo 1 || echo 0'" | tr -d '\r')"
HAS_NATIVE_GLES="$("${ADB[@]}" shell "run-as com.lar.runner sh -c '[ -S ${RUNDIR}/lar-gles.sock ] && [ -f ${ROOTFS}/opt/lar-gles/libEGL.so.1 ] && echo 1 || echo 0'" | tr -d '\r')"

COMMON_ENV=(
  --mode rootless
  --rootfs "${ROOTFS}"
  --exec-shim "${LIBDIR}/liblar_exec_shim.so"
  --bind "${RUNDIR}:${RUNDIR}"
  --bind "${RUNDIR}:/run/lar"
  --env "LAR_RUN_DIR=${RUNDIR}"
  --env "XDG_RUNTIME_DIR=${RUNDIR}"
  --env "WAYLAND_DISPLAY=wayland-0"
  --env "GLIBC_TUNABLES=glibc.pthread.rseq=0"
  --env "MOZ_ENABLE_WAYLAND=1"
  --env "MOZ_WEBRENDER=1"
  --env "MOZ_ACCELERATED=1"
)
if [[ "${HAS_TURNIP}" == "1" ]]; then
  COMMON_ENV+=(
    --env "LD_LIBRARY_PATH=/opt/turnip/lib"
    --env "LD_PRELOAD=${RUNDIR}/liblar_zink_wsi.so"
    --env "VK_DRIVER_FILES=/opt/turnip/share/vulkan/icd.d/freedreno_icd.aarch64.json"
    --env "GALLIUM_DRIVER=zink"
    --env "MESA_LOADER_DRIVER_OVERRIDE=zink"
    --env "TU_DEBUG=noubwc"
  )
  BACKEND_LABEL="Turnip+Zink"
elif [[ "${HAS_NATIVE_GLES}" == "1" ]]; then
  COMMON_ENV+=(
    --env "LD_LIBRARY_PATH=/opt/lar-gles"
    --env "LAR_GLES_SOCK=/run/lar/lar-gles.sock"
    --env "VTEST_SOCKET_NAME=/run/lar/virgl-vtest"
    --env "VK_DRIVER_FILES=/usr/share/vulkan/icd.d/virtio_icd.json"
    --env "VN_DEBUG=vtest"
  )
  BACKEND_LABEL="Native GLES3 + Venus"
else
  BACKEND_LABEL="Fallback/VirGL"
fi
echo "Active backend for checks: ${BACKEND_LABEL}"

echo "[2/6] Running Firefox glxtest -w (EGL + GLES hardware identity)..."
if "${ADB[@]}" shell "run-as com.lar.runner test -x ${ROOTFS}/usr/lib/firefox-esr/glxtest" 2>/dev/null; then
  GLXOUT="$("${ADB[@]}" shell "run-as com.lar.runner ${LIBDIR}/libcore_runtime.so ${COMMON_ENV[*]} -- /usr/lib/firefox-esr/glxtest -w 2>&1" | tr -d '\r' || true)"
  VENDOR="$(echo "${GLXOUT}" | awk '/^VENDOR$/{getline; print; exit}')"
  RENDERER="$(echo "${GLXOUT}" | awk '/^RENDERER$/{getline; print; exit}')"
  if echo "${GLXOUT}" | grep -q "^TEST_TYPE$" && [[ -n "${RENDERER}" ]] && ! echo "${GLXOUT}" | grep -q "^ERROR$"; then
    record_pass "glxtest -w" "VENDOR=${VENDOR} RENDERER=${RENDERER}"
  else
    record_fail "glxtest -w" "unexpected output: $(echo "${GLXOUT}" | tail -n 6 | tr '\n' ' ')"
  fi
else
  record_skip "glxtest -w" "firefox-esr not installed in rootfs"
fi

echo "[3/6] Running es2gears_wayland (6s live GPU + zero-copy AHB FPS check)..."
GEARS_BIN="$("${ADB[@]}" shell "run-as com.lar.runner sh -c 'ls ${ROOTFS}/usr/bin/es2gears_wayland* 2>/dev/null | head -n1'" | tr -d '\r' || true)"
if [[ -n "${GEARS_BIN}" ]]; then
  GEARS_GUEST="${GEARS_BIN#${ROOTFS}}"
  GEARSOUT="$("${ADB[@]}" shell "run-as com.lar.runner timeout 7 ${LIBDIR}/libcore_runtime.so ${COMMON_ENV[*]} -- /usr/bin/stdbuf -oL ${GEARS_GUEST} 2>&1" | tr -d '\r' || true)"
  FPS="$(echo "${GEARSOUT}" | grep -oE '[0-9]+\.[0-9]+ FPS' | tail -n1 || true)"
  FPS_INT="${FPS%%.*}"
  if [[ -n "${FPS_INT}" && "${FPS_INT}" -ge 45 ]]; then
    record_pass "es2gears_wayland" "${FPS}"
  else
    record_fail "es2gears_wayland" "low/missing FPS (got '${FPS:-none}')"
  fi
else
  record_skip "es2gears_wayland" "mesa-utils-extra not installed in rootfs"
fi

echo "[4/6] Running mpv Vulkan 720p60 zero-copy regression check..."
if "${ADB[@]}" shell "run-as com.lar.runner test -x ${ROOTFS}/usr/bin/mpv" 2>/dev/null; then
  MPVOUT="$("${ADB[@]}" shell "run-as com.lar.runner timeout 14 ${LIBDIR}/libcore_runtime.so ${COMMON_ENV[*]} -- /usr/bin/mpv --vo=gpu-next --gpu-api=vulkan --gpu-context=waylandvk --profile=fast --no-audio --length=5 av://lavfi:testsrc2=size=1280x720:rate=60 2>&1" | tr '\r' '\n' || true)"
  DROPS_2S="$(echo "${MPVOUT}" | grep -m1 'V: 00:00:02' | grep -oE 'Dropped: [0-9]+' | awk '{print $2}' || true)"
  DROPS_END="$(echo "${MPVOUT}" | grep -oE 'Dropped: [0-9]+' | tail -n1 | awk '{print $2}' || true)"
  DROPS_2S="${DROPS_2S:-0}"
  DROPS_END="${DROPS_END:-0}"
  STEADY_DROPS=$(( DROPS_END - DROPS_2S ))
  if (( STEADY_DROPS < 0 )); then STEADY_DROPS=0; fi
  if echo "${MPVOUT}" | grep -q "Exiting... (End of file)" && [[ "${STEADY_DROPS}" -le 6 ]]; then
    record_pass "mpv Vulkan 720p60" "completed cleanly (steady-state drops: ${STEADY_DROPS}, startup: ${DROPS_2S})"
  else
    record_fail "mpv Vulkan 720p60" "steady_drops=${STEADY_DROPS} (total=${DROPS_END}), tail=$(echo "${MPVOUT}" | tail -n 3 | tr '\n' ' ')"
  fi
else
  record_skip "mpv Vulkan 720p60" "mpv not installed in rootfs"
fi

echo "[5/6] Checking Firefox ESR Hardware WebRender startup (no EGL errors/crashes)..."
if "${ADB[@]}" shell "run-as com.lar.runner test -x ${ROOTFS}/usr/lib/firefox-esr/firefox-esr" 2>/dev/null; then
  "${ADB[@]}" shell "logcat -c" >/dev/null
  FFOUT="$("${ADB[@]}" shell "run-as com.lar.runner timeout 8 ${LIBDIR}/libcore_runtime.so ${COMMON_ENV[*]} --env MOZ_DISABLE_AUTO_SAFE_MODE=1 --env MOZ_DISABLE_CONTENT_SANDBOX=1 -- /usr/lib/firefox-esr/firefox-esr about:blank 2>&1" | tr -d '\r' || true)"
  LOG_TAIL="$("${ADB[@]}" logcat -d -s WaylandBridgeEGL WaylandBridge LarGlesServer | tr -d '\r' || true)"
  if echo "${FFOUT}" | grep -qE "Failed to create EGLContext|Fallback WR to SW-WR|ExceptionHandler::GenerateDump"; then
    record_fail "Firefox WebRender" "EGL/WR failure or crash detected"
  elif echo "${LOG_TAIL}" | grep -q "onToplevelCreated.*Firefox" && echo "${LOG_TAIL}" | grep -q "ZERO-COPY"; then
    record_pass "Firefox WebRender" "Hardware WR + zero-copy AHB active, zero crashes"
  else
    record_fail "Firefox WebRender" "missing Firefox toplevel or ZERO-COPY log"
  fi
else
  record_skip "Firefox WebRender" "firefox-esr not installed in rootfs"
fi

echo "[6/6] Checking clean daemon teardown (zero lingering processes)..."
"${ADB[@]}" shell "am force-stop com.lar.runner" >/dev/null
sleep 1
LEFTOVER="$("${ADB[@]}" shell "run-as com.lar.runner ps -o PID,NAME 2>/dev/null | grep -E 'liblar_gles_server|libvirgl_server|libcore_runtime|ld-linux'" | tr -d '\r' || true)"
if [[ -z "${LEFTOVER}" ]]; then
  record_pass "Clean teardown" "0 lingering GPU/Linux daemons"
else
  record_fail "Clean teardown" "lingering processes: ${LEFTOVER}"
fi

echo ""
echo "================================================================"
echo " Summary for ${MODEL} (${BACKEND_LABEL}): ${PASS} PASS, ${FAIL} FAIL, ${SKIP} SKIP"
echo "================================================================"
for r in "${RESULTS[@]}"; do
  echo "  ${r}"
done

[[ "${FAIL}" -eq 0 ]]
