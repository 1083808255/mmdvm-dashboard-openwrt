#!/bin/sh
# 一键编译 MMDVM HLK-7628N（MT7628NN，32MB Flash + 128MB RAM）固件
# 在构建机 192.168.8.200 上运行：
#   ./build-firmware-hlk7628.sh
#   BASE_SRC=~/openwrt-23.05.6 JOBS=8 ./build-firmware-hlk7628.sh
#
# 说明：
#   - 首次运行从 BASE_SRC 复制独立源码树（共用 dl 下载目录）
#   - 目标 ramips/mt76x8，profile hilink_hlk-7628n
#   - 应用 DTS（I2C/GPIO0-3/serial1/128MB/console 移到 ttyS2）
#   - 应用 02_network：单网口全部作为 LAN
#   - 同步本地包：mmdvmhost / dmrgateway / mmdvm-dashboard / dmrstream /
#     mmdvm-board-7628 / air780e-monitor / nextiondriver
#   - dmrstream 的 mbelib-neo 必须禁用 MIPS16（见 packages/dmrstream/src/CMakeLists.txt），
#     ramips 平台若用 MIPS16 编译会在运行几秒后段错误
set -eu

BASE_SRC=${BASE_SRC:-$HOME/openwrt-23.05.6}
WORKDIR=${WORKDIR:-$HOME/openwrt-23.05.6-hlk7628}
SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
JOBS=${JOBS:-8}
STAMP=$(date +%Y%m%d-%H%M)
# 版本线：V1.xx 是热点集成盒子，V0.6xx 是单模块。两条线的构建产物目录、OTA 目录、
# 清单文件名、release tag 全部独立，互不覆盖、互不通过 OTA 升级。
FWV_EARLY=$(tr -d ' \t\r\n' < "$SCRIPT_DIR/VERSION" 2>/dev/null || true)
case "$FWV_EARLY" in
	V1.*) FW_LINE=v1 ;;
	*)    FW_LINE="" ;;
esac
if [ -n "$FW_LINE" ]; then
	OUTDIR=${OUTDIR:-$HOME/firmware-out/hlk7628-$FW_LINE-$STAMP}
else
	OUTDIR=${OUTDIR:-$HOME/firmware-out/hlk7628-$STAMP}
fi
TARGET_BIN=bin/targets/ramips/mt76x8

die() {
	echo "ERROR: $*" >&2
	exit 1
}

# ---- 改动记录门禁：每次构建前必须通过 ----
# 台账：本目录 改动记录.md。存在「实现状态=未实现」→ 拒绝构建；
# 存在「固件构建版本=未构建」→ 打印本次将纳入的改动后继续。
LEDGER="$SCRIPT_DIR/改动记录.md"
if [ ! -f "$LEDGER" ]; then
	echo "警告: 未找到改动记录台账 $LEDGER，本次改动将无法追溯" >&2
else
	PENDING=$(awk -F'|' '/^\|/{for(i=1;i<=NF;i++) gsub(/^[ \t]+|[ \t]+$/,"",$i); if($2 ~ /^[0-9]+$/ && $6=="未实现") print $2" "$4}' "$LEDGER")
	if [ -n "$PENDING" ]; then
		echo "ERROR: 改动记录存在「实现状态=未实现」的条目，拒绝构建：" >&2
		printf '%s\n' "$PENDING" | sed 's/^/  - /' >&2
		die "请先实现并在改动记录.md 中更新状态"
	fi
	UNBUILT=$(awk -F'|' '/^\|/{for(i=1;i<=NF;i++) gsub(/^[ \t]+|[ \t]+$/,"",$i); if($2 ~ /^[0-9]+$/ && $8=="未构建") print $2" "$4"（验证:"$7"）"}' "$LEDGER")
	if [ -n "$UNBUILT" ]; then
		echo "==> 本次构建纳入以下历史未构建改动："
		printf '%s\n' "$UNBUILT" | sed 's/^/  * /'
		echo "==> 构建完成后请把上述条目的「固件构建版本」改为本次版本号"
	fi
fi

[ -d "$BASE_SRC" ] || die "基础源码树不存在：$BASE_SRC"
[ -d "$SCRIPT_DIR/packages" ] || die "缺少 packages 目录：$SCRIPT_DIR/packages"

if [ ! -d "$WORKDIR" ]; then
	echo "==> 创建 7628 独立源码树：$WORKDIR"
	mkdir -p "$WORKDIR"
	rsync -a \
		--exclude=/build_dir --exclude=/staging_dir --exclude=/tmp \
		--exclude=/bin --exclude=/dl --exclude=/.git --exclude=/.config \
		"$BASE_SRC"/ "$WORKDIR"/
	ln -sfn "$BASE_SRC/dl" "$WORKDIR/dl"
fi

cd "$WORKDIR"
echo "==> 更新 feeds"
[ -f feeds.conf ] || cp feeds.conf.default feeds.conf
./scripts/feeds update -a >/dev/null 2>&1 || die "feeds 更新失败"
./scripts/feeds install -a >/dev/null 2>&1 || die "feeds 安装失败"

# LuCI 登录页不预填用户名：用户要求登录框必须手动输入账号
echo "==> LuCI 登录页清空预填用户名"
LUCI_DISP="$WORKDIR/feeds/luci/modules/luci-base/ucode/dispatcher.uc"
if [ -f "$LUCI_DISP" ]; then
	sed -i "s/duser: 'root'/duser: ''/" "$LUCI_DISP"
	grep -q "duser: ''" "$LUCI_DISP" || die "LuCI 登录名预填补丁未生效"
fi

echo "==> 同步固件包"
for p in mmdvmhost dmrgateway dmrstream mmdvm-board-7628 air780e-monitor nextiondriver; do
	rm -rf "$WORKDIR/package/$p"
	cp -a "$SCRIPT_DIR/packages/$p" "$WORKDIR/package/$p"
done
# 仪表盘：本机型独立源码（互不相干，无构建期注入）
rm -rf "$WORKDIR/package/mmdvm-dashboard"
cp -a "$SCRIPT_DIR/packages/mmdvm-dashboard" "$WORKDIR/package/mmdvm-dashboard"

# 包源码是 cp -a 过来的，时间戳沿用源文件的 mtime。如果源文件内容变了但 mtime
# 比 build_dir 里的 .built 早（本地编辑后没重新保存、或从别处拷来），OpenWrt 会
# 认为不需要重编，产物里一直留着旧二进制——实测 mmdvm-screen.c 改了 NX_CHUNK 后
# 连续两次构建出的镜像 sha256 完全相同。这里直接清掉 build_dir，逼它重新编译。
for p in mmdvmhost dmrgateway dmrstream mmdvm-board-7628 air780e-monitor nextiondriver mmdvm-dashboard; do
	rm -rf "$WORKDIR"/build_dir/target-*/"$p" "$WORKDIR"/build_dir/target-*/"$p"-*
done

echo "==> 生成整机固件版本号"
# 固件版本与仪表盘版本保持一致（如 V0.607）
FWV=$(tr -d ' \t\r\n' < "$SCRIPT_DIR/VERSION" 2>/dev/null || true)
[ -n "$FWV" ] || { echo "ERROR: 缺少仪表盘 VERSION" >&2; exit 1; }
mkdir -p "$WORKDIR/files/etc/mmdvm"
printf '%s\n' "$FWV" > "$WORKDIR/files/etc/mmdvm/fw.version"

# 整机 OTA（sysupgrade）保留用户配置：仪表盘设置（含 BM API Key）、
# 实时语音与 OTA 源配置、两台服务的 ini；可重建的缓存与固件资源不保留
# 呼号库必须保留：中文库 + 全球 cache + 呼号索引合计约 10.4MB，升级后首次开机要重新下载，
# 期间占用单核与带宽，保留可让升级后立刻可用。
mkdir -p "$WORKDIR/files/etc"
cat > "$WORKDIR/files/etc/sysupgrade.conf" <<'SYSKEEP'
## 整机 OTA 升级时保留的用户配置
/etc/mmdvm/dashboard.json
/etc/mmdvm/livecfg.json
/etc/mmdvm/MMDVM.ini
/etc/mmdvm/DMRGateway.ini
/etc/NextionDriver.ini
## NextionDriver 的组列表：groups.txt 由 ipk 提供但会被 overlay 覆盖删除，必须保留。
## 呼号库不再放这里：MMDVMHost / NextionDriver / 仪表盘统一读 /etc/mmdvm/ 下的
## ids-world.csv 与 ids-cn.csv，见下面三项。
/etc/NextionDriver/groups.txt
## 呼号库（约 22.6MB）：重建代价极高，保留
/etc/mmdvm/ids-world.csv
/etc/mmdvm/dashboard_ids_by_call
/etc/mmdvm/ids-cn.csv
## 最近刷入的串口屏固件包名（页面显示用，几字节）
/etc/mmdvm/screen-last.json
SYSKEEP

echo "==> 应用 DTS"
cp "$SCRIPT_DIR/targets/mt7628an_hilink_hlk-7628n.dts" \
	"$WORKDIR/target/linux/ramips/dts/mt7628an_hilink_hlk-7628n.dts"

# ---- 8250_mtk 启用（uart1 支持 921600）----
# uart1 默认由 of_serial 驱动，最高只到 115200 档位无法整数分频到 921600。
# 改用 8250_mtk 才能用 MTK 扩展寄存器（HIGHS + 256 分频基数）实现 921600。
# 三处改动 + 三个内核 patch 缺一不可，缺任一项会 probe 失败或整机变砖：
#   970 Kconfig 放开 RALINK 依赖（否则 8250_mtk 根本不会编进内核）
#   971 DEBUG0 忙等加超时（MT7628 上该寄存器恒为非零，原代码死循环导致变砖）
#   972 按 DT serialN 别名分配端口号（否则 uart1 抢占 ttyS0，/dev/ttyS1 错位）
echo "==> 应用 8250_mtk 内核 patch"
for p in 970-serial-8250-mtk-fix.patch \
         971-serial-8250-mtk-debug0-timeout.patch \
         972-serial-8250-mtk-of-alias-line.patch; do
	cp "$SCRIPT_DIR/targets/kernel-patches-5.15/$p" \
		"$WORKDIR/target/linux/ramips/patches-5.15/$p"
done

echo "==> uart1 compatible 改为 mediatek,mt6577-uart"
# 注意：dtsi 里 uartlite / uart1 / uart2 三处 compatible 都是 "ns16550a"，
# 只能改 uart1 节点内那一处，否则 uartlite 与 console 用的 uart2 也会被抢走。
DTSI="$WORKDIR/target/linux/ramips/dts/mt7628an.dtsi"
if ! grep -q 'mediatek,mt6577-uart' "$DTSI"; then
	awk '
		/uart1: uart1@d00/ { in_uart1 = 1 }
		in_uart1 && /compatible = "ns16550a";/ {
			sub(/"ns16550a";/, "\"mediatek,mt6577-uart\", \"ns16550a\";")
			in_uart1 = 0
		}
		{ print }
	' "$DTSI" > "$DTSI.new"
	mv "$DTSI.new" "$DTSI"
fi
[ "$(grep -c 'mediatek,mt6577-uart' "$DTSI")" = "1" ] || die "dtsi uart1 compatible 改动数量异常"

echo "==> 内核配置启用 CONFIG_SERIAL_8250_MT6577"
KCFG="$WORKDIR/target/linux/ramips/mt76x8/config-5.15"
grep -qx 'CONFIG_SERIAL_8250_MT6577=y' "$KCFG" || echo 'CONFIG_SERIAL_8250_MT6577=y' >> "$KCFG"
grep -qx 'CONFIG_SERIAL_8250_MT6577=y' "$KCFG" || die "config-5.15 未写入 8250_MT6577"

# 复位键长按 10 秒恢复出厂。
# 不能放进 ipk：/etc/rc.button/reset 由 base-files 提供，opkg 会报文件冲突。
# 放到源码树 files/ 覆盖层，镜像组装时直接覆盖 base-files 的同名文件。
echo "==> 覆盖复位键处理脚本（长按 10 秒恢复出厂）"
mkdir -p "$WORKDIR/files/etc/rc.button"
cp "$SCRIPT_DIR/packages/mmdvm-board-7628/files/etc/rc.button/reset" \
	"$WORKDIR/files/etc/rc.button/reset"
chmod +x "$WORKDIR/files/etc/rc.button/reset"

echo "==> 应用 02_network（单网口全部作为 LAN）"
NET="$WORKDIR/target/linux/ramips/mt76x8/base-files/etc/board.d/02_network"
if ! grep -q 'hilink,hlk-7628n)' "$NET"; then
	awk '
		BEGIN { done = 0 }
		/^\tasus,rt-ac1200\|\\$/ && !done {
			print "\thilink,hlk-7628n)"
			print "\t\tucidef_add_switch \"switch0\" \\"
			print "\t\t\t\"0:lan\" \"1:lan\" \"2:lan\" \"3:lan\" \"4:lan\" \"6@eth0\""
			print "\t\t;"
			done = 1
		}
		{ print }
	' "$NET" > "$NET.new"
	mv "$NET.new" "$NET"
	# 删掉上游 hilink 归入“带 WAN”分组的那一行
	sed -i '/^\thilink,hlk-7628n|\\$/d' "$NET"
fi

cd "$WORKDIR"

echo "==> 默认 LAN 地址改为 192.168.7.1（x86 方案除外）"
mkdir -p "$WORKDIR/files/bin"
sed 's/192\.168\.1\.1/192.168.7.1/' \
	"$WORKDIR/package/base-files/files/bin/config_generate" \
	> "$WORKDIR/files/bin/config_generate"
chmod +x "$WORKDIR/files/bin/config_generate"

echo "==> 写入 7628 目标配置"
cat > .config <<'EOF'
CONFIG_TARGET_ramips=y
CONFIG_TARGET_ramips_mt76x8=y
CONFIG_TARGET_ramips_mt76x8_DEVICE_hilink_hlk-7628n=y
# CONFIG_TARGET_MULTI_PROFILE is not set
EOF

for opt in \
	CONFIG_BUSYBOX_CUSTOM=y \
	CONFIG_BUSYBOX_CONFIG_STTY=y \
	CONFIG_PACKAGE_kmod-usb-core=y \
	CONFIG_PACKAGE_kmod-usb2=y \
	CONFIG_PACKAGE_kmod-usb-ohci=y \
	CONFIG_PACKAGE_kmod-usb-serial=y \
	CONFIG_PACKAGE_kmod-usb-serial-ch341=y \
	CONFIG_PACKAGE_kmod-usb-serial-cp210x=y \
	CONFIG_PACKAGE_kmod-usb-serial-ftdi=y \
	CONFIG_PACKAGE_kmod-usb-serial-pl2303=y \
	CONFIG_PACKAGE_kmod-usb-acm=y \
	CONFIG_PACKAGE_kmod-usb-net=y \
	CONFIG_PACKAGE_kmod-usb-net-cdc-ether=y \
	CONFIG_PACKAGE_kmod-usb-net-rndis=y \
	CONFIG_PACKAGE_usb-modeswitch=y \
	CONFIG_PACKAGE_kmod-i2c-core=y \
	CONFIG_PACKAGE_kmod-i2c-mt7628=y \
	CONFIG_PACKAGE_i2c-tools=y \
	CONFIG_PACKAGE_kmod-lib-lzo=y \
	CONFIG_PACKAGE_kmod-lib-lz4=y \
	CONFIG_PACKAGE_zram-swap=y \
	CONFIG_PACKAGE_usbutils=y \
	CONFIG_PACKAGE_picocom=y \
	CONFIG_PACKAGE_stm32flash=y \
	CONFIG_PACKAGE_wireless-regdb=y \
	CONFIG_PACKAGE_ca-bundle=y \
	CONFIG_PACKAGE_libustream-openssl=y \
	CONFIG_PACKAGE_uclient-fetch=y \
	CONFIG_PACKAGE_ucode=y \
	CONFIG_PACKAGE_ucode-mod-fs=y \
	CONFIG_PACKAGE_ucode-mod-math=y \
	CONFIG_PACKAGE_ucode-mod-ubus=y \
	CONFIG_PACKAGE_ucode-mod-uci=y \
	CONFIG_PACKAGE_uhttpd=y \
	CONFIG_PACKAGE_uhttpd-mod-ucode=y \
	CONFIG_PACKAGE_uhttpd-mod-ubus=y \
	CONFIG_PACKAGE_luci=y \
	CONFIG_LUCI_LANG_zh_Hans=y \
	CONFIG_PACKAGE_mmdvmhost=y \
	CONFIG_PACKAGE_dmrgateway=y \
	CONFIG_PACKAGE_mmdvm-dashboard=y \
	CONFIG_PACKAGE_dmrstream=y \
	CONFIG_PACKAGE_mmdvm-board-7628=y \
	CONFIG_PACKAGE_air780e-monitor=y \
	CONFIG_PACKAGE_nextiondriver=y \
	CONFIG_PACKAGE_unzip=y \
	CONFIG_PACKAGE_iconv=y; do
	grep -qx "$opt" .config || echo "$opt" >> .config
done

echo "==> 解析依赖"
make defconfig >/dev/null

grep -qx 'CONFIG_TARGET_ramips_mt76x8_DEVICE_hilink_hlk-7628n=y' .config \
	|| die "目标配置未生效，请检查源码树 mt76x8 支持"
grep -qx 'CONFIG_PACKAGE_kmod-i2c-mt7621=y' .config \
	|| echo "WARN: kmod-i2c-mt7621 未启用，请检查内核依赖"

echo "==> 开始编译（-j$JOBS）"
make -j"$JOBS"

echo "==> 收集产物"
mkdir -p "$OUTDIR"
cp "$TARGET_BIN"/*hilink_hlk-7628n*sysupgrade*.bin "$OUTDIR"/ 2>/dev/null || true
cp "$TARGET_BIN"/*hilink_hlk-7628n*initramfs-kernel.bin "$OUTDIR"/ 2>/dev/null || true
cp "$TARGET_BIN"/*.manifest "$OUTDIR"/ 2>/dev/null || true
cp "$TARGET_BIN"/*.buildinfo "$OUTDIR"/ 2>/dev/null || true
for p in mmdvmhost dmrgateway mmdvm-dashboard dmrstream mmdvm-board-7628 air780e-monitor nextiondriver; do
	cp "$TARGET_BIN"/packages/${p}_*.ipk "$OUTDIR"/ 2>/dev/null || true
	cp bin/packages/mipsel_24kc/*/${p}_*.ipk "$OUTDIR"/ 2>/dev/null || true
done

# V1.xx 走独立清单名、独立 release tag（fw-v1-<版本>）、独立发布镜像名
# （7628-v1-V<版本>-…），与单模块 V0.6xx 的 fw-hilink_hlk-7628n.json /
# fw-<版本> / 7628-V<版本>-… 完全分开，两边同名文件不会互相覆盖。
# 只认 openwrt-* 原厂名，避免重复构建时把上一轮复制出的 7628-v1-* 当成源
FW_BIN=$(ls "$OUTDIR"/openwrt-*sysupgrade*.bin 2>/dev/null | head -1 || true)
if [ -n "$FW_BIN" ] && [ -n "$FW_LINE" ]; then
	PUB_NAME="7628-$FW_LINE-$FWV-squashfs-sysupgrade.bin"
	cp -f "$FW_BIN" "$OUTDIR/$PUB_NAME"
	FW_BIN="$OUTDIR/$PUB_NAME"
fi
(
	cd "$OUTDIR"
	sha256sum * > SHA256SUMS
)

echo "==> 生成整机 OTA 清单"
if [ -n "$FW_BIN" ]; then
	FW_SIZE=$(wc -c < "$FW_BIN" | tr -d ' ')
	FW_SHA=$(sha256sum "$FW_BIN" | awk '{print $1}')
	FW_NAME=$(basename "$FW_BIN")
	if [ -n "$FW_LINE" ]; then
		MANIFEST="fw-hilink_hlk-7628n-$FW_LINE.json"
		TAG="fw-$FW_LINE-$FWV"
	else
		MANIFEST="fw-hilink_hlk-7628n.json"
		TAG="fw-$FWV"
	fi
	cat > "$OUTDIR/$MANIFEST" <<EOF
{
  "version": "$FWV",
  "versionName": "$FWV",
  "board": "hilink,hlk-7628n",
  "target": "ramips/mt76x8",
  "url": "https://gitee.com/xyinmaster/mmdvm-openwrt-ota/releases/download/$TAG/$FW_NAME",
  "sha256": "$FW_SHA",
  "size": $FW_SIZE,
  "notes": "HLK-7628N 整机固件 $FWV"
}
EOF
	if [ -n "$FW_LINE" ]; then
		echo "==> 本次为 V1 集成盒子线：清单 $MANIFEST 发布到 OTA 仓库 fw-v1/ 目录"
		echo "    Release tag: $TAG，附件名: $FW_NAME"
	else
		echo "==> 本次为单模块线：清单 $MANIFEST 发布到 OTA 仓库 fw/ 目录"
		echo "    Release tag: $TAG，附件名: $FW_NAME"
	fi
fi

ls -lh "$OUTDIR"
echo "==> 完成：$OUTDIR"
