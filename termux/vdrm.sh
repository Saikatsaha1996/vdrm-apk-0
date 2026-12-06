#!/system/bin/sh
set -e

DIR="$(cd "$(dirname "$0")" && pwd)"

# Runtime directory: VDRM_DIR -> TMPDIR -> /tmp
RUNTIME_DIR="${VDRM_DIR:-${TMPDIR:-/tmp}}"
mkdir -p "$RUNTIME_DIR" 2>/dev/null || true

# Shared frame buffer/file path (override with VDRM_FRAME_FILE if needed)
FRAME_FILE="${VDRM_FRAME_FILE:-$RUNTIME_DIR/vdrm_frame.raw}"
export VDRM_DIR="$RUNTIME_DIR"
export VDRM_FRAME_FILE="$FRAME_FILE"

# Classpath for companion loader APK (if using app_process)
LOADER_APK="${VDRM_LOADER_APK:-$DIR/vdrmLoader.apk}"
export CLASSPATH="${CLASSPATH:-$LOADER_APK}"

# If invoked with "loader" as first arg, run app_process cleanly without Termux LD_PRELOAD
if [ "$1" = "loader" ]; then
    shift
    unset LD_LIBRARY_PATH LD_PRELOAD
    exec /system/bin/app_process -Xnoimage-dex2oat / --nice-name="vdrm_loader" com.example.vdrmbridge.Loader "$@"
fi

# Otherwise run target DRM/test binary with libvdrm.so preloaded
LIB_VDRM="${VDRM_LIB:-$DIR/libvdrm.so}"
export LD_PRELOAD="$LIB_VDRM${LD_PRELOAD:+:$LD_PRELOAD}"
exec "$@"
