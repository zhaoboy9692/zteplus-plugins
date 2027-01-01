#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DIST="$ROOT/dist"
rm -rf "$DIST"
mkdir -p "$DIST"

build_plugin() {
  local ID="$1"
  local NAME="$2"
  local DESC="$3"
  local TITLE="$4"
  local VERSION="1.0.0"
  local PDIR="$ROOT/plugins/$ID"
  local STAGE="$DIST/stage-$ID"

  echo "===> Building $ID ($VERSION) for linux/arm64..."
  rm -rf "$STAGE"
  mkdir -p "$STAGE/bin" "$STAGE/assets"

  (cd "$ROOT" && CGO_ENABLED=0 GOOS=linux GOARCH=arm64 go build -trimpath -ldflags="-s -w" -o "$STAGE/bin/$ID" "./plugins/$ID/cmd")
  cp -a "$PDIR/assets/." "$STAGE/assets/"

  # Compress binary with BusyBox-safe xz parameters (crc32 + 2MiB dict)
  xz -7 --lzma2=dict=2MiB --check=crc32 -f "$STAGE/bin/$ID"
  xz -t "$STAGE/bin/$ID.xz"

  # Generate manifest.json with exact file SHA256 map
  python3 - "$STAGE" "$ID" "$NAME" "$VERSION" "$DESC" "$TITLE" <<'PYEOF'
import sys, os, json, hashlib

stage, pid, name, ver, desc, title = sys.argv[1:7]
files = {}
for root, _, fns in os.walk(stage):
    for fn in sorted(fns):
        if fn == "manifest.json":
            continue
        full = os.path.join(root, fn)
        rel = os.path.relpath(full, stage).replace("\\", "/")
        h = hashlib.sha256(open(full, "rb").read()).hexdigest()
        files[rel] = h

manifest = {
    "format": 1,
    "id": pid,
    "name": name,
    "version": ver,
    "revision": 1,
    "min_host_version": "2.2.0",
    "description": desc,
    "icon": "assets/icon.svg",
    "author": "zhaoboy9692",
    "homepage": "https://github.com/zhaoboy9692/zteplus-plugins",
    "arch": "arm64",
    "kind": "service",
    "entry": f"bin/{pid}",
    "entry_mode": "xz_runtime",
    "reload": "sighup",
    "healthcheck": {
        "http_path": "/health",
        "interval_s": 30,
        "timeout_s": 5,
        "retries": 3
    },
    "files": dict(sorted(files.items())),
    "restart": "on_failure",
    "memory_mb": 24,
    "cpu_affinity": "non_cpu0",
    "web_ui": {
        "auto_port": True,
        "path": "/",
        "mount": "menu",
        "title": title
    },
    "mcp": {
        "expose_status": True
    }
}
with open(os.path.join(stage, "manifest.json"), "w", encoding="utf-8") as f:
    json.dump(manifest, f, ensure_ascii=False, indent=2)
    f.write("\n")
PYEOF

  local OUT="$DIST/${ID}-${VERSION}-arm64.rpkg"
  COPYFILE_DISABLE=1 tar -cf "$OUT" -C "$STAGE" manifest.json assets bin
  ls -lh "$OUT"
}

build_plugin \
  "static-ip-guard" \
  "自动固定 IP 管理" \
  "自动巡检新接入局域网设备并写入中兴原厂 DHCP 静态绑定表，支持在线设备一键固定、手动绑定与租约调整。" \
  "固定 IP 管理"

build_plugin \
  "pppoe-redial" \
  "PPPoE 定时重拨换 IP" \
  "支持一键安全重拨换 IP、每日固定时间或间隔小时自动定时重拨，实时展示 PPPoE/出口 IP 与历史记录。" \
  "重拨换 IP"

(cd "$DIST" && shasum -a 256 *.rpkg > SHA256SUMS.txt && cat SHA256SUMS.txt)
echo "=== ALL PLUGINS BUILT ==="
