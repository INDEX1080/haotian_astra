#!/usr/bin/env bash
set -euo pipefail

PROJECT_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD_DIR="$PROJECT_ROOT/build"
DIST_DIR="$PROJECT_ROOT/dist"
OUT_ZIP="$DIST_DIR/haotian_astra_v1.0.zip"

rm -rf "$BUILD_DIR"
mkdir -p "$BUILD_DIR" "$DIST_DIR"

echo "[1/2] Compiling Xiaomi 15 Pro native C switching daemon (haotian_astra_d)..."
clang -O2 -march=armv8-a -Wall -Wextra \
    "$PROJECT_ROOT/daemon/haotian_astra_d.c" \
    -o "$BUILD_DIR/haotian_astra_d"
strip "$BUILD_DIR/haotian_astra_d" 2>/dev/null || true

echo "[2/2] Packaging KernelSU / Magisk / APatch module zip..."
python3 - "$PROJECT_ROOT" "$BUILD_DIR" "$OUT_ZIP" <<'PY'
import os, sys, zipfile

root, build_dir, out_zip = sys.argv[1], sys.argv[2], sys.argv[3]
mod_dir = os.path.join(root, "module")
web_dir = os.path.join(root, "webroot")
exec_files = {
    "META-INF/com/google/android/update-binary",
    "bin/haotian_astra_d",
    "astra.sh",
    "common.sh",
    "customize.sh",
    "post-fs-data.sh",
    "service.sh",
    "uninstall.sh",
}

def add_file(zf, src, arcname):
    with open(src, "rb") as f:
        data = f.read()
    zi = zipfile.ZipInfo(arcname)
    zi.compress_type = zipfile.ZIP_DEFLATED
    mode = 0o755 if arcname in exec_files else 0o644
    zi.external_attr = (0o100000 | mode) << 16
    zf.writestr(zi, data)

with zipfile.ZipFile(out_zip, "w", compression=zipfile.ZIP_DEFLATED) as zf:
    # Module root scripts & META-INF
    for dirpath, _, filenames in os.walk(mod_dir):
        for fn in sorted(filenames):
            full = os.path.join(dirpath, fn)
            rel = os.path.relpath(full, mod_dir).replace(os.sep, "/")
            add_file(zf, full, rel)

    # Native daemon binary
    add_file(zf, os.path.join(build_dir, "haotian_astra_d"), "bin/haotian_astra_d")

    # WebUI assets
    for dirpath, _, filenames in os.walk(web_dir):
        for fn in sorted(filenames):
            full = os.path.join(dirpath, fn)
            rel = "webroot/" + os.path.relpath(full, web_dir).replace(os.sep, "/")
            add_file(zf, full, rel)

    # GPLv3 LICENSE
    add_file(zf, os.path.join(root, "LICENSE"), "LICENSE")

print(f"Built: {out_zip} ({os.path.getsize(out_zip)} bytes)")
PY

rm -rf "$BUILD_DIR"
echo "Done."
