#!/bin/sh
# 打包仪表盘 OTA 更新包（在构建机或 Linux 上运行）
# 用法：
#   ./ota/pack.sh                                  # 机型 hlk7628，版本号取该机型包内 VERSION
#   ./ota/pack.sh V0.666 "修复某某问题" hlk7628
#   MODEL=all ./ota/pack.sh                        # 一次打包全部 5 个机型（各用自身 VERSION，已发布的自动跳过）
#   MODEL=ax5 ./ota/pack.sh V0.666 "备注"
# 机型：hlk7628 / ax5 / r3g / n1 / x86（每机型独立源码、独立版本，产物互不覆盖）
# 产物：
#   ota/dist/dashboard-<机型>-<版本>.tar.gz
#   ota/dist/dashboard-<机型>.json        # 设备检查更新时读取的清单
#   ota/dist/dashboard-<机型>.json.gh     # GitHub 备用源清单
set -eu

ROOT=$(cd "$(dirname "$0")/.." && pwd)
MODEL=${3:-${MODEL:-hlk7628}}
# all：一次打包 5 个机型，避免发版时漏传某个机型。
# 各机型只用自己的 VERSION，互不影响；已发布版本自动跳过（退出码 3）；单机型失败不阻塞其它机型。
if [ "$MODEL" = "all" ]; then
  if [ -n "${1:-}" ]; then
    echo "错误：all 模式不接受统一版本号，各机型版本互相独立；请用各机型 VERSION，或指定单个机型打包" >&2
    exit 2
  fi
  FAILED=""
  for m in hlk7628 ax5 r3g n1 x86; do
    rc=0
    "$0" "" "${2:-}" "$m" || rc=$?
    case "$rc" in
      0) echo "完成：$m" ;;
      3) echo "跳过：$m（当前版本已发布）" ;;
      *) echo "失败：$m（退出码 $rc）" >&2; FAILED="$FAILED $m" ;;
    esac
  done
  [ -z "$FAILED" ] || { echo "以下机型打包失败：$FAILED" >&2; exit 1; }
  exit 0
fi
case "$MODEL" in
  hlk7628) DEV=mt7628 ;;
  ax5|r3g|n1|x86) DEV=$MODEL ;;
  *) echo "错误：未知机型 $MODEL（可选 hlk7628 ax5 r3g n1 x86）" >&2; exit 1 ;;
esac
PKGDIR="$ROOT/firmware-build/devices/$DEV/packages/mmdvm-dashboard"
SRC="$PKGDIR/files/www-dash"
[ -f "$SRC/app.html" ] || { echo "错误：缺少机型源码 $SRC/app.html" >&2; exit 1; }
[ -f "$PKGDIR/Makefile" ] || { echo "错误：缺少 $PKGDIR/Makefile" >&2; exit 1; }

VER=$(printf '%s' "${1:-$(cat "$SRC/VERSION")}" | tr -d '\r\n' | sed 's/^[[:space:]]*//; s/[[:space:]]*$//')
NOTES=${2:-"仪表盘更新 $VER（$MODEL）"}
NAME="dashboard-$MODEL"
# 端点列表以该机型 Makefile 的 DASH_ENDPOINTS 为唯一来源
ENDPOINTS=$(sed -n 's/^DASH_ENDPOINTS:=//p' "$PKGDIR/Makefile" | tr -d '\r')
[ -n "$ENDPOINTS" ] || { echo "错误：$PKGDIR/Makefile 缺少 DASH_ENDPOINTS" >&2; exit 1; }
# 更新包下载地址前缀（默认走 Gitee，GitHub 保留为备用源）
BASE=${OTA_BASE_URL:-https://gitee.com/xyinmaster/dashboard-ota/raw/main}
GH_BASE=${OTA_GH_BASE_URL:-https://ghproxy.net/https://raw.githubusercontent.com/1083808255/dashboard-ota/main}
OUT="$ROOT/ota/dist"
STAGE=$(mktemp -d)
trap 'rm -rf "$STAGE"' EXIT

die() { echo "错误：$*" >&2; exit 1; }
json_escape() {
  printf '%s' "$1" | sed -e 's/\\/\\\\/g' -e 's/"/\\"/g' -e ':a' -e 'N' -e '$!ba' -e 's/\n/\\n/g'
}

# 版本与路径安全校验：版本号会进入 tar 文件名和 JSON，不能带路径分隔符/引号
case "$VER" in
  ''|*[!A-Za-z0-9._-]*) die "版本号不合法：$VER（只允许字母、数字、点、下划线、连字符）" ;;
esac
case "$BASE$GH_BASE" in
  *'"'*|*'\'*) die "更新源地址含有非法字符" ;;
esac

# 同一版本已经发布时跳过该机型（不影响其它机型），避免旧设备因 otaNewer() 判断同版本而不升级
if [ -f "$OUT/$NAME.json" ] && grep -q "\"version\": \"$VER\"" "$OUT/$NAME.json"; then
  echo "跳过：$MODEL 的 $VER 已存在于 ota/dist/$NAME.json（请递增该机型 VERSION 后再打包）"
  exit 3
fi

mkdir -p "$STAGE/api" "$OUT"
cp "$SRC/app.html" "$STAGE/app.html"
cp "$SRC/index.html" "$STAGE/index.html"
cp "$SRC/api/api.uc" "$STAGE/api/api.uc"
printf '%s\n' "$VER" > "$STAGE/VERSION"

TAR="$OUT/$NAME-$VER.tar.gz"
tar -czf "$TAR" -C "$STAGE" app.html index.html api/api.uc VERSION
SHA=$(sha256sum "$TAR" | awk '{print $1}')
SIZE=$(wc -c < "$TAR" | tr -d ' ')

# 打包后自检：tar 内源码必须与该机型源码逐字节一致
rm -rf "$STAGE/check"
mkdir -p "$STAGE/check"
tar -xzf "$TAR" -C "$STAGE/check"
cmp -s "$STAGE/check/app.html" "$SRC/app.html" || die "包内 app.html 与 $MODEL 源码不一致"
cmp -s "$STAGE/check/api/api.uc" "$SRC/api/api.uc" || die "包内 api.uc 与 $MODEL 源码不一致"
[ "$(tr -d '\r\n' < "$STAGE/check/VERSION")" = "$VER" ] || die "包内 VERSION 与发布版本 $VER 不一致"

J_VER=$(json_escape "$VER")
J_NOTES=$(json_escape "$NOTES")
J_SHA=$(json_escape "$SHA")
J_URL=$(json_escape "$BASE/$NAME-$VER.tar.gz")
J_GH_URL=$(json_escape "$GH_BASE/$NAME-$VER.tar.gz")
J_EP=$(printf '%s' "$ENDPOINTS" | awk '{for(i=1;i<=NF;i++) printf "%s\"%s\"", (i>1?",":""), $i}')

write_manifest() {
  _out=$1
  _url=$2
  cat > "$_out" <<EOF
{
  "version": "$J_VER",
  "url": "$_url",
  "sha256": "$J_SHA",
  "size": $SIZE,
  "notes": "$J_NOTES",
  "endpoints": [$J_EP]
}
EOF
}

write_manifest "$OUT/$NAME.json" "$J_URL"
write_manifest "$OUT/$NAME.json.gh" "$J_GH_URL"

echo "已生成：$TAR"
echo "已生成：$OUT/$NAME.json"
echo "已生成：$OUT/$NAME.json.gh"
